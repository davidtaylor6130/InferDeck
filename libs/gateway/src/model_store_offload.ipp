namespace {

/// Left free on every drive, because Windows itself misbehaves on a full one.
constexpr std::uint64_t kSpaceMarginBytes = 2ULL * 1024 * 1024 * 1024;

std::string local_key(const std::filesystem::path& path) {
    std::error_code error;
    const auto canonical = std::filesystem::weakly_canonical(path, error);
    return error ? path.string() : canonical.string();
}

/// <summary>Returns every part of a split GGUF, or the path itself.</summary>
std::vector<std::filesystem::path> split_siblings(const std::filesystem::path& path) {
    static const std::regex pattern(R"(^(.*-)([0-9]{5})-of-([0-9]{5})(\.gguf)$)", std::regex::icase);
    const std::string name = path.filename().string();
    std::smatch match;
    if (!std::regex_match(name, match, pattern)) return {path};
    std::vector<std::filesystem::path> parts;
    const int count = std::stoi(match[3].str());
    for (int part = 1; part <= count; ++part) {
        std::ostringstream sibling;
        sibling << match[1].str() << std::setw(5) << std::setfill('0') << part
                << "-of-" << match[3].str() << match[4].str();
        parts.push_back(path.parent_path() / sibling.str());
    }
    return parts;
}

std::filesystem::path remote_path(const std::filesystem::path& offload_root,
                                  const std::filesystem::path& local) {
    std::string drive = local.root_name().string();
    std::erase(drive, ':');
    drive.erase(0, drive.find_first_not_of("\\/"));
    return offload_root / drive / local.relative_path();
}

/// <summary>Free bytes where path would be written; a UNC share needs the trailing separator.</summary>
std::uint64_t free_bytes(std::filesystem::path path, std::error_code& error) {
    std::error_code ignored;
    while (path.has_relative_path() && !std::filesystem::is_directory(path, ignored)) path = path.parent_path();
    const auto space = std::filesystem::space(path / "", error);
    return error ? 0 : space.available;
}

std::string gigabytes(std::uint64_t bytes) {
    std::ostringstream text;
    text << std::fixed << std::setprecision(1) << static_cast<double>(bytes) / 1e9 << " GB";
    return text.str();
}

/// <summary>Writes text and waits until it is on the disk, because local model files are deleted right after.</summary>
bool write_flushed(const std::filesystem::path& path, const std::string& text) {
#ifdef _WIN32
    const FileHandle output{CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                        FILE_ATTRIBUTE_NORMAL, nullptr)};
    DWORD written = 0;
    return output.value != INVALID_HANDLE_VALUE &&
           WriteFile(output.value, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) &&
           written == text.size() && FlushFileBuffers(output.value);
#else
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << text;
    output.flush();
    return output.good();
#endif
}

bool transfer_active(const StoreTransfer& transfer) {
    return transfer.state == "queued" || transfer.state == "running";
}

}

void ModelStore::set_offload_root(std::filesystem::path root) {
    offload_root_ = std::move(root);
}

std::optional<ModelStore::OffloadedFile> ModelStore::offloaded_file(
    const std::filesystem::path& path) const {
    std::lock_guard lock(mutex_);
    if (ledger_.empty()) return std::nullopt;
    const auto found = ledger_.find(lower(local_key(path)));
    if (found == ledger_.end()) return std::nullopt;
    return found->second;
}

std::vector<std::filesystem::path> ModelStore::model_files(const model::ModelInfo& info) const {
    std::vector<std::filesystem::path> files;
    std::unordered_set<std::string> seen;
    const auto add = [&](const std::filesystem::path& value) {
        if (value.empty()) return;
        for (const auto& part : split_siblings(value)) {
            std::error_code error;
            if (std::filesystem::is_symlink(part, error)) continue;
            if (!std::filesystem::is_regular_file(part, error) && !offloaded_file(part)) continue;
            const std::filesystem::path canonical = local_key(part);
            if (seen.insert(lower(canonical.string())).second) files.push_back(canonical);
        }
    };
    add(info.gguf_path);
    add(info.mmproj_path);
    for (const auto& [_, value] : info.artifacts) {
        if (std::filesystem::path(value).is_absolute()) add(value);
    }
    return files;
}

bool ModelStore::is_offloaded(const std::string& model_name) const {
    {
        std::lock_guard lock(mutex_);
        if (ledger_.empty()) return false;
    }
    const auto info = coordinator_.registry().get_info_result(model_name);
    if (!info) return false;
    for (const auto& file : model_files(*info)) {
        std::error_code error;
        if (!std::filesystem::is_regular_file(file, error) && offloaded_file(file)) return true;
    }
    return false;
}

bool ModelStore::in_transfer(const std::string& model_name) const {
    std::lock_guard lock(mutex_);
    return std::any_of(transfers_.begin(), transfers_.end(), [&](const auto& transfer) {
        return transfer_active(transfer) && std::ranges::find(transfer.models, model_name) != transfer.models.end();
    });
}

ModelStore::OffloadPlan ModelStore::plan_offload(const std::vector<std::string>& models) const {
    const auto requested = [&models](const std::string& name) {
        return std::ranges::find(models, name) != models.end();
    };
    std::unordered_set<std::string> stays_local;
    std::unordered_map<std::string, std::vector<std::string>> users;
    for (const std::string& name : coordinator_.registry().list()) {
        const auto info = coordinator_.registry().get_info_result(name);
        if (!info) continue;
        for (const std::string& kept : {info->draft_model_path, info->chat_template_path}) {
            if (!kept.empty()) stays_local.insert(lower(local_key(kept)));
        }
        const bool counts = requested(name) || !is_offloaded(name);
        if (!counts) continue;
        for (const auto& file : model_files(*info)) users[lower(file.string())].push_back(name);
    }
    OffloadPlan plan;
    std::unordered_set<std::string> seen;
    std::unordered_set<std::string> affected(models.begin(), models.end());
    std::unordered_set<std::string> shared_with;
    for (const std::string& name : models) {
        const auto info = coordinator_.registry().get_info_result(name);
        if (!info) continue;
        for (const auto& file : model_files(*info)) {
            const std::string key = lower(file.string());
            std::error_code error;
            if (!std::filesystem::is_regular_file(file, error) || stays_local.contains(key) ||
                (!offload_root_.empty() && foundation::is_path_within(offload_root_, file))) {
                continue;
            }
            bool shared = false;
            for (const std::string& user : users[key]) {
                if (requested(user)) continue;
                shared = true;
                shared_with.insert(user);
            }
            if (shared || !seen.insert(key).second) continue;
            plan.files.push_back(file);
            affected.insert(users[key].begin(), users[key].end());
        }
    }
    plan.affected.assign(affected.begin(), affected.end());
    plan.shared_with.assign(shared_with.begin(), shared_with.end());
    std::ranges::sort(plan.shared_with);
    return plan;
}

std::string ModelStore::offload_block_reason(
    const std::string& model_name, const std::unordered_set<std::string>& keep_local) const {
    if (offload_root_.empty()) return "set model_store.offload_root first";
    if (ledger_unreadable_) return "the list of moved models could not be read, restart the gateway";
    if (keep_local.contains(model_name)) return "default models stay local";
    if (coordinator_.is_loaded(model_name) || coordinator_.active_request_count(model_name) > 0) {
        return "model is loaded or in use";
    }
    if (in_transfer(model_name)) return "a transfer is already queued or running";
    if (maintenance_resource_ && maintenance_resource_->load() != ComputeResource::None) {
        return "quantization or benchmarking is running";
    }
    std::lock_guard lock(mutex_);
    for (const auto& [_, job] : quantizations_) {
        if (job.state == "queued" || job.state == "quantizing") return "quantization is running";
    }
    return {};
}

Result<std::uint64_t> ModelStore::offload(const std::vector<std::string>& models,
                                          const std::unordered_set<std::string>& keep_local) {
    if (models.empty()) return Err<std::uint64_t>(ErrorCode::InvalidArgument, "choose at least one model");
    for (const std::string& name : models) {
        if (!coordinator_.registry().get_info_result(name)) {
            return Err<std::uint64_t>(ErrorCode::NotFound, "model not found: " + name);
        }
        const std::string reason = offload_block_reason(name, keep_local);
        if (!reason.empty()) return Err<std::uint64_t>(ErrorCode::Unavailable, name + ": " + reason);
    }
    std::error_code error;
    if (!std::filesystem::is_directory(offload_root_, error)) {
        return Err<std::uint64_t>(ErrorCode::Unavailable, "the NAS folder is not reachable");
    }
    const OffloadPlan plan = plan_offload(models);
    if (plan.files.empty()) {
        std::string message = "no files can be moved";
        for (std::size_t index = 0; index < plan.shared_with.size(); ++index) {
            message += (index ? ", " : "; files are shared with ") + plan.shared_with[index];
        }
        return Err<std::uint64_t>(ErrorCode::AlreadyExists, message);
    }
    std::uint64_t total = 0;
    std::uint64_t needed = 0;
    for (const auto& file : plan.files) {
        const std::uint64_t size = local_file_size(file);
        total += size;
        if (!std::filesystem::exists(remote_path(offload_root_, file), error)) needed += size;
    }
    const std::uint64_t available = free_bytes(offload_root_, error);
    if (error || available < needed + kSpaceMarginBytes) {
        return Err<std::uint64_t>(ErrorCode::Unavailable, "not enough space on the NAS for " + gigabytes(needed));
    }
    return Ok(queue_transfer("offload", models, total * 2));
}

Result<std::uint64_t> ModelStore::restore(const std::vector<std::string>& models) {
    if (models.empty()) return Err<std::uint64_t>(ErrorCode::InvalidArgument, "choose at least one model");
    if (const auto queued = queued_restore(models)) return Ok(*queued);
    std::map<std::string, std::uint64_t> per_drive;
    std::map<std::string, std::filesystem::path> drive_folder;
    std::unordered_set<std::string> seen;
    std::uint64_t total = 0;
    for (const std::string& name : models) {
        const auto info = coordinator_.registry().get_info_result(name);
        if (!info) return Err<std::uint64_t>(ErrorCode::NotFound, "model not found: " + name);
        for (const auto& file : model_files(*info)) {
            std::error_code error;
            const auto entry = offloaded_file(file);
            if (!entry || std::filesystem::is_regular_file(file, error) ||
                !seen.insert(lower(file.string())).second) {
                continue;
            }
            const std::string drive = file.root_name().string();
            per_drive[drive] += entry->size;
            drive_folder[drive] = file.parent_path();
            total += entry->size;
        }
    }
    if (seen.empty()) return Err<std::uint64_t>(ErrorCode::AlreadyExists, "the model files are already local");
    for (const auto& [drive, needed] : per_drive) {
        std::error_code error;
        const std::uint64_t available = free_bytes(drive_folder[drive], error);
        if (error || available < needed + kSpaceMarginBytes) {
            const std::uint64_t shortfall = needed + kSpaceMarginBytes - std::min(available, needed);
            return Err<std::uint64_t>(ErrorCode::Unavailable,
                "not enough space on " + drive + " to bring the model back, free " + gigabytes(shortfall) + " more");
        }
    }
    return Ok(queue_transfer("restore", models, total * 2));
}

std::optional<std::uint64_t> ModelStore::queued_restore(const std::vector<std::string>& models) const {
    std::lock_guard lock(mutex_);
    return queued_restore_locked(models);
}

std::optional<std::uint64_t> ModelStore::queued_restore_locked(const std::vector<std::string>& models) const {
    for (const auto& transfer : transfers_) {
        if (transfer.kind == "restore" && transfer_active(transfer) && !transfer.cancelled->load() &&
            std::ranges::all_of(models, [&](const std::string& name) {
                return std::ranges::find(transfer.models, name) != transfer.models.end();
            })) {
            return transfer.id;
        }
    }
    return std::nullopt;
}

std::uint64_t ModelStore::queue_transfer(const std::string& kind,
                                         const std::vector<std::string>& models,
                                         std::uint64_t bytes_total) {
    std::lock_guard lock(mutex_);
    if (kind == "restore") {
        if (const auto queued = queued_restore_locked(models)) return *queued;
    }
    while (transfers_.size() >= kMaxRetainedJobs && !transfer_active(transfers_.front())) {
        transfers_.erase(transfers_.begin());
    }
    StoreTransfer transfer;
    transfer.id = next_id_++;
    transfer.kind = kind;
    transfer.models = models;
    transfer.bytes_total = bytes_total;
    transfer.cancelled = std::make_shared<std::atomic<bool>>(false);
    transfers_.push_back(transfer);
    if (!transfer_worker_.joinable()) transfer_worker_ = std::thread([this] { transfer_loop(); });
    transfer_ready_.notify_all();
    return transfer.id;
}

Result<void> ModelStore::cancel_transfer(std::uint64_t id) {
    std::lock_guard lock(mutex_);
    for (auto& transfer : transfers_) {
        if (transfer.id != id) continue;
        if (!transfer_active(transfer)) return Err<void>(ErrorCode::Unavailable, "the transfer has already finished");
        transfer.cancelled->store(true);
        if (transfer.state == "queued") {
            transfer.state = "cancelled";
            transfer.finished = std::chrono::steady_clock::now();
        }
        return Ok();
    }
    return Err<void>(ErrorCode::NotFound, "transfer not found");
}

void ModelStore::transfer_loop() {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        const auto next = std::ranges::find(transfers_, std::string("queued"), &StoreTransfer::state);
        if (next == transfers_.end()) {
            transfer_ready_.wait(lock);
            continue;
        }
        next->state = "running";
        next->started = std::chrono::steady_clock::now();
        const StoreTransfer job = *next;
        lock.unlock();
        Result<void> result = Ok();
        try {
            result = job.kind == "offload" ? run_offload(job) : run_restore(job);
        } catch (const std::exception& exception) {
            result = Err<void>(ErrorCode::Internal, exception.what());
        }
        if (!result) {
            foundation::LOG_WARN("model_transfer_failed", "kind={} error={}", job.kind, result.error().message);
        }
        lock.lock();
        const auto done = std::ranges::find(transfers_, job.id, &StoreTransfer::id);
        if (done == transfers_.end()) continue;
        done->finished = std::chrono::steady_clock::now();
        done->state = result ? "completed" : job.cancelled->load() ? "cancelled" : "failed";
        if (!result) done->error = result.error().message;
    }
}

void ModelStore::add_transfer_bytes(std::uint64_t id, std::uint64_t bytes) {
    std::lock_guard lock(mutex_);
    const auto transfer = std::ranges::find(transfers_, id, &StoreTransfer::id);
    if (transfer != transfers_.end()) transfer->bytes_done += bytes;
}

Result<void> ModelStore::run_offload(const StoreTransfer& job) {
    struct Copied {
        std::filesystem::path local;
        std::filesystem::file_time_type modified;
        OffloadedFile entry;
    };
    const auto progress = [this, &job](std::uint64_t bytes) { add_transfer_bytes(job.id, bytes); };
    const OffloadPlan plan = plan_offload(job.models);
    std::vector<Copied> copied;
    for (const auto& file : plan.files) {
        const std::filesystem::path remote = remote_path(offload_root_, file);
        std::error_code error;
        const std::uint64_t size = std::filesystem::file_size(file, error);
        if (error) return Err<void>(ErrorCode::IoError, "cannot read " + file.string());
        const auto modified = std::filesystem::last_write_time(file, error);
        if (error) return Err<void>(ErrorCode::IoError, "cannot read " + file.string());
        if (!std::filesystem::is_directory(offload_root_, error)) {
            return Err<void>(ErrorCode::Unavailable, "the NAS folder is not reachable");
        }
        std::string sha;
        if (std::filesystem::exists(remote, error)) {
            const auto source = hash_file_uncached(file, job.cancelled, progress);
            if (!source) return Err<void>(source.error().code, source.error().message);
            const auto stored = hash_file_uncached(remote, job.cancelled, progress);
            if (!stored) return Err<void>(stored.error().code, stored.error().message);
            if (*source != *stored) {
                return Err<void>(ErrorCode::AlreadyExists,
                    "a different file is already on the NAS, move it aside: " + remote.string());
            }
            sha = *source;
        } else {
            std::filesystem::create_directories(remote.parent_path(), error);
            if (error) return Err<void>(ErrorCode::IoError, "cannot create the NAS folder: " + error.message());
            const auto written = copy_verified(file, remote, {}, job.cancelled, progress);
            if (!written) return Err<void>(written.error().code, written.error().message);
            sha = *written;
        }
        if (std::filesystem::equivalent(file, remote, error) || error) {
            return Err<void>(ErrorCode::Unavailable, "the copy cannot be told apart from " + file.string());
        }
        copied.push_back({file, modified, {file.string(), remote.string(), size, sha}});
    }
    return coordinator_.run_while_unloaded(plan.affected, [&]() -> Result<void> {
        if (job.cancelled->load()) return Err<void>(ErrorCode::Cancelled, "cancelled");
        if (maintenance_resource_ && maintenance_resource_->load() != ComputeResource::None) {
            return Err<void>(ErrorCode::Unavailable, "quantization or benchmarking is running");
        }
        const OffloadPlan current = plan_offload(job.models);
        for (const auto& file : copied) {
            std::error_code error;
            if (std::ranges::find(current.files, file.local) == current.files.end() ||
                std::filesystem::file_size(file.local, error) != file.entry.size || error ||
                std::filesystem::last_write_time(file.local, error) != file.modified || error) {
                return Err<void>(ErrorCode::Unavailable,
                    "the model changed during the copy, local files were kept: " + file.local.string());
            }
        }
        {
            std::lock_guard lock(mutex_);
            for (const auto& file : copied) ledger_[lower(file.entry.local)] = file.entry;
        }
        const auto saved = save_ledger();
        if (!saved) return saved;
        for (const auto& file : copied) {
            std::error_code error;
            if (!std::filesystem::remove(file.local, error) || error) {
                return Err<void>(ErrorCode::IoError, "copied to the NAS but cannot delete " + file.local.string());
            }
        }
        return Ok();
    });
}

Result<void> ModelStore::run_restore(const StoreTransfer& job) {
    const auto progress = [this, &job](std::uint64_t bytes) { add_transfer_bytes(job.id, bytes); };
    for (const std::string& name : job.models) {
        const auto info = coordinator_.registry().get_info_result(name);
        if (!info) return Err<void>(ErrorCode::NotFound, "model not found: " + name);
        for (const auto& file : model_files(*info)) {
            std::error_code error;
            const auto entry = offloaded_file(file);
            if (!entry || std::filesystem::is_regular_file(file, error)) continue;
            std::filesystem::create_directories(file.parent_path(), error);
            if (error) return Err<void>(ErrorCode::IoError, "cannot create the model folder: " + error.message());
            const auto written = copy_verified(entry->remote, file, entry->sha256, job.cancelled, progress);
            if (!written) return Err<void>(written.error().code, written.error().message);
        }
    }
    return Ok();
}

void ModelStore::load_ledger() {
    const auto path = root_ / "offloaded.json";
    nlohmann::json ledger;
    {
        std::error_code error;
        if (!std::filesystem::exists(path, error) && !error) return;
        std::ifstream input(path, std::ios::binary);
        if (!input) {
            ledger_unreadable_ = true;
            foundation::LOG_ERROR("model_offload_ledger_unreadable", "path={}", path.string());
            return;
        }
        ledger = nlohmann::json::parse(input, nullptr, false);
    }
    bool valid = ledger.is_object();
    if (valid) {
        for (const auto& item : ledger.items()) {
            try {
                ledger_[lower(item.key())] = {item.key(), item.value().at("remote").get<std::string>(),
                                              item.value().at("size").get<std::uint64_t>(),
                                              item.value().at("sha256").get<std::string>()};
            } catch (const std::exception&) {
                valid = false;
            }
        }
    }
    if (valid) return;
    // The next offload writes a new ledger, so keep the unreadable one.
    std::error_code error;
    std::filesystem::copy_file(path, root_ / "offloaded.json.invalid",
                               std::filesystem::copy_options::overwrite_existing, error);
    foundation::LOG_ERROR("model_offload_ledger_invalid", "path={}", path.string());
}

Result<void> ModelStore::save_ledger() {
    nlohmann::json ledger = nlohmann::json::object();
    {
        std::lock_guard lock(mutex_);
        for (const auto& [_, file] : ledger_) {
            ledger[file.local] = {{"remote", file.remote}, {"size", file.size}, {"sha256", file.sha256}};
        }
    }
    const auto temporary = root_ / "offloaded.json.tmp";
    if (!write_flushed(temporary, ledger.dump(2))) {
        return Err<void>(ErrorCode::IoError, "cannot write the offload ledger");
    }
    return replace_file(temporary, root_ / "offloaded.json");
}

std::vector<StoreTransfer> ModelStore::transfers() const {
    std::lock_guard lock(mutex_);
    return {transfers_.rbegin(), transfers_.rend()};
}

nlohmann::json ModelStore::storage(const std::unordered_set<std::string>& keep_local) const {
    std::error_code error;
    const bool enabled = !offload_root_.empty();
    const bool reachable = enabled && std::filesystem::is_directory(offload_root_, error);
    nlohmann::json remote_free = nullptr;
    if (reachable) {
        const std::uint64_t available = free_bytes(offload_root_, error);
        if (!error) remote_free = available;
    }
    nlohmann::json models = nlohmann::json::array();
    std::map<std::string, std::filesystem::path> drives;
    for (const std::string& name : coordinator_.registry().list()) {
        const auto info = coordinator_.registry().get_info_result(name);
        if (!info) continue;
        const auto paths = model_files(*info);
        if (paths.empty()) continue;
        const OffloadPlan plan = plan_offload({name});
        nlohmann::json files = nlohmann::json::array();
        std::uint64_t movable = 0;
        for (const auto& file : paths) {
            const bool local = std::filesystem::is_regular_file(file, error);
            const auto entry = offloaded_file(file);
            const bool moves = std::ranges::find(plan.files, file) != plan.files.end();
            const std::uint64_t size = local ? local_file_size(file) : entry ? entry->size : 0;
            if (moves) movable += size;
            if (file.has_root_name()) drives.try_emplace(lower(file.root_name().string()), file.root_path());
            files.push_back({{"path", file.string()}, {"size", size},
                             {"location", local ? "local" : "nas"}, {"movable", moves}});
        }
        const std::string state = in_transfer(name) ? "moving" : is_offloaded(name) ? "offloaded" : "local";
        std::string reason = offload_block_reason(name, keep_local);
        if (reason.empty() && movable == 0) {
            reason = !plan.shared_with.empty() ? "files are shared with " + plan.shared_with.front()
                                               : "nothing to move";
        }
        models.push_back({{"name", name}, {"state", state}, {"movableBytes", movable},
                          {"files", std::move(files)}, {"sharedWith", plan.shared_with},
                          {"blockedReason", reason}});
    }
    nlohmann::json free_drives = nlohmann::json::array();
    for (const auto& [drive, root] : drives) {
        const std::uint64_t available = free_bytes(root, error);
        if (!error) free_drives.push_back({{"drive", root.string()}, {"freeBytes", available}});
    }
    nlohmann::json transfer_list = nlohmann::json::array();
    for (const auto& transfer : transfers()) transfer_list.push_back(to_json(transfer));
    return {{"root", offload_root_.string()}, {"enabled", enabled}, {"reachable", reachable},
            {"remoteFreeBytes", remote_free}, {"drives", std::move(free_drives)},
            {"models", std::move(models)}, {"transfers", std::move(transfer_list)}};
}

nlohmann::json to_json(const StoreTransfer& transfer) {
    nlohmann::json speed = nullptr;
    nlohmann::json seconds_left = nullptr;
    if (transfer.state == "running" && transfer.bytes_done > 0) {
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - transfer.started;
        if (elapsed.count() > 0) {
            const double rate = static_cast<double>(transfer.bytes_done) / elapsed.count();
            const std::uint64_t left = transfer.bytes_total - std::min(transfer.bytes_done, transfer.bytes_total);
            speed = rate;
            seconds_left = static_cast<std::uint64_t>(static_cast<double>(left) / rate);
        }
    }
    return {{"id", transfer.id}, {"kind", transfer.kind}, {"models", transfer.models},
            {"state", transfer.state}, {"error", transfer.error}, {"bytesDone", transfer.bytes_done},
            {"bytesTotal", transfer.bytes_total}, {"bytesPerSecond", speed}, {"secondsLeft", seconds_left}};
}

std::function<std::optional<EnsureLoadedResult>(const std::string&)> offload_load_gate(
    ModelStore& store, bool auto_swap) {
    return [&store, auto_swap](const std::string& name) -> std::optional<EnsureLoadedResult> {
        if (!store.is_offloaded(name)) return std::nullopt;
        if (!auto_swap) {
            return EnsureLoadedResult{false, 503, "model_offloaded",
                "model is on the NAS, bring it back from the Model Store first: " + name, ErrorCode::NotLoaded};
        }
        // Clients retry on their own, so a failed or cancelled restore must not start the whole copy again at once.
        constexpr std::chrono::minutes retry_after_failure{10};
        for (const StoreTransfer& transfer : store.transfers()) {
            if (transfer.kind != "restore" || std::ranges::find(transfer.models, name) == transfer.models.end()) continue;
            if ((transfer.state == "failed" || transfer.state == "cancelled") &&
                std::chrono::steady_clock::now() - transfer.finished < retry_after_failure) {
                return EnsureLoadedResult{false, 503, "model_restore_failed",
                    "bringing the model back from the NAS was " +
                        (transfer.state == "cancelled" ? std::string("cancelled") : "not possible: " + transfer.error) +
                        "; start it again from the Model Store: " + name, ErrorCode::NotLoaded};
            }
            break;
        }
        const auto id = store.restore({name});
        if (!id) {
            return EnsureLoadedResult{false, 503, "model_restore_failed", id.error().message, ErrorCode::NotLoaded};
        }
        std::string message = "model is being brought back from the NAS, try again later: " + name;
        for (const auto& transfer : store.transfers()) {
            if (transfer.id != *id) continue;
            const nlohmann::json state = to_json(transfer);
            if (transfer.state == "queued") message += " (waiting for another transfer)";
            else if (transfer.bytes_total > 0 && !state["secondsLeft"].is_null()) {
                message += " (" + std::to_string(transfer.bytes_done * 100 / transfer.bytes_total) + "% done, about " +
                           std::to_string(state["secondsLeft"].get<std::uint64_t>()) + " seconds left)";
            }
        }
        return EnsureLoadedResult{false, 503, "model_restoring", message, ErrorCode::NotLoaded};
    };
}
