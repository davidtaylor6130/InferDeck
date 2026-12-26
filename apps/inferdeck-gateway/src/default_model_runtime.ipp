std::atomic<bool> g_gpu_lost_restart{false};
constexpr int gpu_lost_exit_code = 76;

std::atomic<long long> g_gpu_backoff_until{0};

long long unix_seconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

fs::path gpu_lost_stamp_path() { return executable_dir() / "gpu-lost-restarts.txt"; }

std::vector<long long> read_gpu_lost_stamps() {
    std::vector<long long> stamps;
    std::ifstream in(gpu_lost_stamp_path());
    for (long long value; in >> value;) stamps.push_back(value);
    return stamps;
}

void record_gpu_lost_restart() {
    auto stamps = read_gpu_lost_stamps();
    const auto now = unix_seconds();
    std::erase_if(stamps, [now](long long stamp) { return stamp > now + 5; });
    stamps.push_back(now);
    if (stamps.size() > 10) stamps.erase(stamps.begin(), stamps.end() - 10);
    std::ofstream out(gpu_lost_stamp_path(), std::ios::trunc);
    for (const auto stamp : stamps) out << stamp << std::endl;
    if (!out) foundation::LOG_WARN("gpu_lost_stamp_write_failed", "path={}", gpu_lost_stamp_path().string());
}

fs::path model_load_marker_path() { return executable_dir() / "default-model-load.pending"; }

bool gpu_backoff_active(const model::BackendCoordinator& coordinator) {
    if (coordinator.get_loaded_model()) g_gpu_backoff_until.store(0);
    return g_gpu_backoff_until.load() > unix_seconds();
}

void configure_gpu_lost_backoff(inferdeck::gateway::GatewayDeps& deps) {
    static bool first_boot = true;
    if (std::error_code error; first_boot && fs::remove(model_load_marker_path(), error)) {
        foundation::LOG_WARN("default_model_load_interrupted", "counted_as=gpu_lost_restart");
        record_gpu_lost_restart();
    }
    if (const auto until = std::exchange(first_boot, false)
            ? inferdeck::gateway::gpu_backoff_until(read_gpu_lost_stamps(), unix_seconds())
            : std::nullopt) {
        g_gpu_backoff_until.store(*until);
        foundation::LOG_WARN("gpu_lost_backoff", "until_unix={}", *until);
    }
    deps.auto_load_blocked = [&coordinator = deps.coordinator] { return gpu_backoff_active(coordinator); };
}

nlohmann::json build_health_json(const model::BackendCoordinator& coordinator, bool db_healthy) {
    auto body = inferdeck::gateway::health_body(coordinator.unhealthy_models(), coordinator.degraded_models(),
                                                gpu_backoff_active(coordinator), db_healthy);
    body["version"] = inferdeck::app::build_version;
    body["build_revision"] = inferdeck::app::build_revision;
    body["build_dirty"] = inferdeck::app::build_dirty;
    return body;
}

constexpr std::chrono::seconds gpu_step_limit{120};
constexpr std::chrono::seconds gpu_lost_exit_grace{10};
constexpr std::chrono::seconds shutdown_exit_limit{135};

[[noreturn]] void hard_exit(int code) {
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
#endif
    std::_Exit(code);
}

void start_process_watchdog() {
    std::thread([] {
        std::optional<std::chrono::steady_clock::time_point> exit_at;
        auto last_tick = std::chrono::steady_clock::now();
        auto check_from = last_tick;
        while (true) {
            std::this_thread::sleep_for(std::chrono::seconds{1});
            const auto now = std::chrono::steady_clock::now();
            if (g_stop.load() && !exit_at) exit_at = now + shutdown_exit_limit;
            if (exit_at && now >= *exit_at) hard_exit(g_gpu_lost_restart.load() ? gpu_lost_exit_code : 2);
            if (now - last_tick > std::chrono::seconds{10}) check_from = now + gpu_step_limit;
            last_tick = now;
            if (!g_stop.load() && now >= check_from) inferdeck::provider::report_stalled_devices(gpu_step_limit);
        }
    }).detach();
}

/// <summary>
/// Logs why the process is ending. A lost graphics card can throw inside a destructor, which ends up here, so
/// that case is recorded and restarts the service like every other device loss. It handles SIGABRT, because on
/// Windows std::set_terminate only covers the thread that calls it.
/// </summary>
void abort_handler(int) {
    bool gpu_lost = false;
    std::cerr << "=== abort called ===" << std::endl;
    FILE* f = open_crash_log();
    if (f) {
        fprintf(f, "=== abort called ===\n");
    }
    const std::exception_ptr active = std::current_exception();
    if (!active) {
        std::cerr << "Abort: no active exception" << std::endl;
        if (f) fprintf(f, "Abort: no active exception\n");
    } else {
        try {
            std::rethrow_exception(active);
        } catch (const std::exception& e) {
            std::cerr << "Abort: std::exception: " << e.what() << std::endl;
            if (f) fprintf(f, "Abort: std::exception: %s\n", e.what());
            gpu_lost = inferdeck::provider::is_fatal_device_error(e.what());
        } catch (...) {
            std::cerr << "Abort: unknown exception" << std::endl;
            if (f) fprintf(f, "Abort: unknown exception\n");
        }
    }
    if (f) fclose(f);
    if (gpu_lost) {
        try {
            if (!g_gpu_lost_restart.exchange(true)) {
                std::error_code marker_error;
                fs::remove(model_load_marker_path(), marker_error);
                record_gpu_lost_restart();
            }
        } catch (...) {
            std::cerr << "Abort: could not record the lost graphics card" << std::endl;
        }
        hard_exit(gpu_lost_exit_code);
    }
}

/// Installs the crash and stop handlers. Windows also needs its own crash filter and console events;
/// elsewhere the system writes the core dump.
void install_process_handlers() {
    std::signal(SIGABRT, abort_handler);
#ifdef _WIN32
    SymInitialize(GetCurrentProcess(), NULL, TRUE);
    SetUnhandledExceptionFilter(CrashHandler);
    SetConsoleCtrlHandler(console_control_handler, TRUE);
#endif
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);
}

void install_gpu_lost_handler() {
    inferdeck::provider::set_fatal_device_handler([](const std::string& runtime, const std::string& message) {
        if (g_gpu_lost_restart.exchange(true)) return;
        std::thread([] {
            std::this_thread::sleep_for(gpu_lost_exit_grace);
            hard_exit(gpu_lost_exit_code);
        }).detach();
        foundation::LOG_FATAL("gpu_device_lost_restart", "runtime={} error={}", runtime, message);
        std::error_code marker_error;
        fs::remove(model_load_marker_path(), marker_error);
        record_gpu_lost_restart();
        g_stop.store(true);
        if (auto* coordinator = g_coordinator.load()) coordinator->request_shutdown();
    });
}

std::thread start_default_model_loader(model::BackendCoordinator& coordinator,
                                       const inferdeck::gateway::ModelStore& model_store,
                                       std::string default_model, int preload_delay_ms) {
    static bool first_boot = true;
    const int delay_ms = std::exchange(first_boot, false) ? preload_delay_ms : 0;
    return std::thread([&coordinator, &model_store, default_model = std::move(default_model), delay_ms] {
        const auto aborted = [] { return g_stop.load() || g_reload.load(); };
        if (!inferdeck::gateway::wait_for_default_preload(
                std::chrono::milliseconds{delay_ms}, aborted,
                [&coordinator] {
                    return coordinator.get_loaded_model().has_value() || coordinator.swap_in_progress() ||
                           gpu_backoff_active(coordinator);
                })) {
            g_default_model_loading.store(false);
            return;
        }
        if (model_store.is_offloaded(default_model)) {
            foundation::LOG_INFO("default_model_load_skipped", "name={} reason=the model is on the NAS", default_model);
            g_default_model_loading.store(false);
            return;
        }
        foundation::LOG_INFO("default_model_load_begin", "name={}", default_model);
        model::AcquireSlotOptions options;
        options.timeout = std::chrono::minutes{5};
        options.priority = -100;
        options.cancelled = aborted;
        options.prepare = [&coordinator, default_model, aborted] {
            return coordinator.swap_to_cancellable(default_model, std::chrono::minutes{5}, aborted);
        };
        std::ofstream(model_load_marker_path()) << unix_seconds();
        auto slot = coordinator.acquire_slot(default_model, options);
        auto loaded = slot
            ? coordinator.release_slot(default_model, *slot)
            : foundation::Err<void>(slot.error().code, slot.error().message);
        std::error_code marker_error;
        fs::remove(model_load_marker_path(), marker_error);
        if (loaded) {
            foundation::LOG_INFO("default_model_load_complete", "name={}", default_model);
        } else {
            foundation::LOG_ERROR("default_model_load_failed", "name={} error={}",
                                  default_model, loaded.error().message);
        }
        g_default_model_loading.store(false);
    });
}

