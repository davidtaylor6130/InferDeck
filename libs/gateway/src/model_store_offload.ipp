namespace {

/// Left free on every drive, because Windows itself misbehaves on a full one.
constexpr std::uint64_t kSpaceMarginBytes = 2ULL * 1024 * 1024 * 1024;
constexpr std::chrono::milliseconds kMaxRetryDelay = std::chrono::minutes{5};
constexpr std::chrono::seconds kProbeWait{3};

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

std::filesystem::path partial_of(std::filesystem::path path) {
    path += ".partial";
    return path;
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

/// <summary>Checked again before each file, because other transfers and programs use the drive meanwhile.</summary>
Result<void> require_space(const std::filesystem::path& folder, const std::filesystem::path& destination,
                           std::uint64_t size) {
    const std::uint64_t needed = size - std::min(size, local_file_size(partial_of(destination)));
    std::error_code error;
    const std::uint64_t available = free_bytes(folder, error);
    if (!error && available >= needed + kSpaceMarginBytes) return Ok();
    return Err<void>(ErrorCode::Unavailable, error ? "cannot read the free space of " + folder.string()
        : "not enough space in " + folder.string() + ", " + gigabytes(needed) + " are needed");
}

bool transfer_active(const StoreTransfer& transfer) {
    return transfer.state == "queued" || transfer.state == "running" || transfer.state == "waiting";
}

/// <summary>A NAS that is away or a disk that failed may work later; anything else needs the owner.</summary>
bool retryable(ErrorCode code) {
    return code == ErrorCode::IoError || code == ErrorCode::Unavailable || code == ErrorCode::ResourceBusy;
}

double bytes_per_second(const StoreTransfer& transfer) {
    const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - transfer.started;
    return elapsed.count() > 0 ? static_cast<double>(transfer.bytes_moved) / elapsed.count() : 0.0;
}

}

/// <summary>The last answer about the NAS folder, refreshed by a thread that may outlive the store.</summary>
struct ModelStore::NasProbe {
    std::mutex mutex;
    std::condition_variable ready;
    bool running{false};
    bool checked{false};
    bool reachable{false};
    std::optional<std::uint64_t> free_bytes;
};

void ModelStore::set_offload_root(std::filesystem::path root, std::string username, std::string password) {
    const bool known = !root.empty();
    {
        std::lock_guard lock(mutex_);
        nas_ = {std::move(root), std::move(username), std::move(password)};
        nas_probe_ = std::make_shared<NasProbe>();
        // A new folder or login may be what a waiting transfer needed.
        for (auto& transfer : transfers_) transfer.retry_at = {};
        transfer_ready_.notify_all();
    }
    if (known) resume_queued();
}

ModelStore::NasSettings ModelStore::nas_settings() const {
    std::lock_guard lock(mutex_);
    return nas_;
}

std::filesystem::path ModelStore::offload_root() const { return nas_settings().root; }
std::string ModelStore::offload_username() const { return nas_settings().username; }
std::string ModelStore::offload_password() const { return nas_settings().password; }

void ModelStore::set_retry_delay(std::chrono::milliseconds delay) {
    std::lock_guard lock(mutex_);
    retry_delay_ = delay;
}

std::optional<ModelStore::OffloadedFile> ModelStore::offloaded_file(
    const std::filesystem::path& path) const {
    std::lock_guard lock(mutex_);
    if (ledger_.empty()) return std::nullopt;
    const auto found = ledger_.find(foundation::path_key(local_key(path)));
    if (found == ledger_.end()) return std::nullopt;
    return found->second;
}

bool ModelStore::any_offloaded() const {
    // Not the ledger: it also remembers files of models that were brought back and deleted later.
    return std::ranges::any_of(coordinator_.registry().list(),
                               [this](const std::string& name) { return is_offloaded(name); });
}

bool ModelStore::on_nas_or_moving(const std::string& model_name) const {
    return in_transfer(model_name) || is_offloaded(model_name);
}

std::string ModelStore::offload_root_change_reason(const std::filesystem::path& root) const {
    const NasSettings current = nas_settings();
    if (current.root.empty() ||
        foundation::path_key(root.lexically_normal().string()) == foundation::path_key(current.root.lexically_normal().string())) {
        return {};
    }
    {
        std::lock_guard lock(mutex_);
        if (std::ranges::any_of(transfers_, transfer_active)) return "wait for the running move or cancel it first";
    }
    return any_offloaded() ? "bring every model back before changing or removing the NAS folder" : std::string{};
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
            if (seen.insert(foundation::path_key(canonical.string())).second) files.push_back(canonical);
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
    const std::filesystem::path root = offload_root();
    const auto requested = [&models](const std::string& name) {
        return std::ranges::find(models, name) != models.end();
    };
    std::unordered_set<std::string> stays_local;
    std::unordered_map<std::string, std::vector<std::string>> users;
    for (const std::string& name : coordinator_.registry().list()) {
        const auto info = coordinator_.registry().get_info_result(name);
        if (!info) continue;
        for (const std::string& kept : {info->draft_model_path, info->chat_template_path}) {
            if (!kept.empty()) stays_local.insert(foundation::path_key(local_key(kept)));
        }
        const bool counts = requested(name) || !is_offloaded(name);
        if (!counts) continue;
        for (const auto& file : model_files(*info)) users[foundation::path_key(file.string())].push_back(name);
    }
    OffloadPlan plan;
    std::unordered_set<std::string> seen;
    std::unordered_set<std::string> affected(models.begin(), models.end());
    std::unordered_set<std::string> shared_with;
    for (const std::string& name : models) {
        const auto info = coordinator_.registry().get_info_result(name);
        if (!info) continue;
        for (const auto& file : model_files(*info)) {
            const std::string key = foundation::path_key(file.string());
            std::error_code error;
            if (!std::filesystem::is_regular_file(file, error) || stays_local.contains(key) ||
                (!root.empty() && foundation::is_path_within(root, file))) {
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

std::string ModelStore::offload_block_reason(const std::string& model_name) const {
    if (offload_root().empty()) return "set model_store.offload_root first";
    if (ledger_unreadable_) return "the list of moved models could not be read, restart the gateway";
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

Result<std::uint64_t> ModelStore::offload(const std::vector<std::string>& models) {
    if (models.empty()) return Err<std::uint64_t>(ErrorCode::InvalidArgument, "choose at least one model");
    for (const std::string& name : models) {
        if (!coordinator_.registry().get_info_result(name)) {
            return Err<std::uint64_t>(ErrorCode::NotFound, "model not found: " + name);
        }
        const std::string reason = offload_block_reason(name);
        if (!reason.empty()) return Err<std::uint64_t>(ErrorCode::Unavailable, name + ": " + reason);
    }
    const NasSettings nas = nas_settings();
    std::error_code error;
    if (!std::filesystem::is_directory(nas.root, error)) {
        const unsigned long code = foundation::connect_share(nas.root, nas.username, nas.password);
        if (!std::filesystem::is_directory(nas.root, error)) {
            return Err<std::uint64_t>(ErrorCode::Unavailable,
                "the NAS folder is not reachable" + (code != 0 ? ": " + foundation::share_error(code) : std::string{}));
        }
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
        const std::filesystem::path remote = remote_path(nas.root, file);
        if (!std::filesystem::exists(remote, error)) {
            needed += size - std::min(size, local_file_size(partial_of(remote)));
        }
    }
    const std::uint64_t available = free_bytes(nas.root, error);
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
                !seen.insert(foundation::path_key(file.string())).second) {
                continue;
            }
            const std::string drive = file.root_name().string();
            per_drive[drive] += entry->size - std::min(entry->size, local_file_size(partial_of(file)));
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

void ModelStore::start_transfer_worker_locked() {
    if (!transfer_worker_.joinable() && !stopping_) transfer_worker_ = std::thread([this] { transfer_loop(); });
    transfer_ready_.notify_all();
}

std::uint64_t ModelStore::queue_transfer(const std::string& kind,
                                         const std::vector<std::string>& models,
                                         std::uint64_t bytes_total) {
    std::uint64_t id = 0;
    {
        std::lock_guard lock(mutex_);
        if (kind == "restore") {
            if (const auto queued = queued_restore_locked(models)) return *queued;
        }
        while (transfers_.size() >= kMaxRetainedJobs && !transfer_active(transfers_.front())) {
            transfers_.erase(transfers_.begin());
        }
        StoreTransfer transfer;
        transfer.id = id = next_id_++;
        transfer.kind = kind;
        transfer.models = models;
        transfer.bytes_total = bytes_total;
        transfer.backoff = retry_delay_;
        transfer.cancelled = std::make_shared<std::atomic<bool>>(false);
        transfers_.push_back(std::move(transfer));
        start_transfer_worker_locked();
    }
    save_queue();
    return id;
}

std::uint64_t ModelStore::transfer_size(const std::string& kind,
                                        const std::vector<std::string>& models) const {
    std::uint64_t total = 0;
    if (kind == "offload") {
        for (const auto& file : plan_offload(models).files) total += local_file_size(file);
        return total * 2;
    }
    std::unordered_set<std::string> seen;
    for (const std::string& name : models) {
        const auto info = coordinator_.registry().get_info_result(name);
        if (!info) continue;
        for (const auto& file : model_files(*info)) {
            std::error_code error;
            const auto entry = offloaded_file(file);
            if (entry && !std::filesystem::is_regular_file(file, error) && seen.insert(foundation::path_key(file.string())).second) {
                total += entry->size;
            }
        }
    }
    return total * 2;
}

void ModelStore::load_queue() {
    const auto path = root_ / "transfers.json";
    std::ifstream input(path, std::ios::binary);
    if (!input) return;
    const nlohmann::json queue = nlohmann::json::parse(input, nullptr, false);
    try {
        for (const auto& item : queue) {
            const std::string kind = item.at("kind").get<std::string>();
            if (kind != "offload" && kind != "restore") continue;
            pending_transfers_.emplace_back(kind, item.at("models").get<std::vector<std::string>>());
        }
    } catch (const std::exception& error) {
        foundation::LOG_WARN("model_transfer_queue_invalid", "path={} error={}", path.string(), error.what());
    }
}

void ModelStore::save_queue() {
    std::lock_guard file_lock(queue_file_mutex_);
    nlohmann::json queue = nlohmann::json::array();
    {
        std::lock_guard lock(mutex_);
        for (const auto& [kind, models] : pending_transfers_) queue.push_back({{"kind", kind}, {"models", models}});
        for (const auto& transfer : transfers_) {
            if (transfer_active(transfer) && !transfer.owner_cancelled) {
                queue.push_back({{"kind", transfer.kind}, {"models", transfer.models}});
            }
        }
    }
    const auto temporary = root_ / "transfers.json.tmp";
    if (!write_flushed(temporary, queue.dump(2)) || !replace_file(temporary, root_ / "transfers.json")) {
        foundation::LOG_WARN("model_transfer_queue_not_saved", "path={}", (root_ / "transfers.json").string());
    }
}

void ModelStore::resume_queued() {
    std::vector<std::pair<std::string, std::vector<std::string>>> pending;
    {
        std::lock_guard lock(mutex_);
        pending = pending_transfers_;
    }
    if (pending.empty()) return;
    std::vector<std::uint64_t> sizes;
    for (const auto& [kind, models] : pending) sizes.push_back(transfer_size(kind, models));
    {
        std::lock_guard lock(mutex_);
        if (pending_transfers_.empty()) return;
        for (std::size_t index = 0; index < pending.size(); ++index) {
            StoreTransfer transfer;
            transfer.id = next_id_++;
            transfer.kind = pending[index].first;
            transfer.models = pending[index].second;
            transfer.bytes_total = sizes[index];
            transfer.backoff = retry_delay_;
            transfer.cancelled = std::make_shared<std::atomic<bool>>(false);
            transfers_.push_back(std::move(transfer));
        }
        pending_transfers_.clear();
        start_transfer_worker_locked();
    }
    foundation::LOG_INFO("model_transfers_resumed", "count={}", pending.size());
    save_queue();
}

Result<void> ModelStore::cancel_transfer(std::uint64_t id) {
    {
        std::lock_guard lock(mutex_);
        const auto transfer = std::ranges::find(transfers_, id, &StoreTransfer::id);
        if (transfer == transfers_.end()) return Err<void>(ErrorCode::NotFound, "transfer not found");
        if (!transfer_active(*transfer)) {
            return Err<void>(ErrorCode::Unavailable, "the transfer has already finished");
        }
        transfer->owner_cancelled = true;
        transfer->cancelled->store(true);
        if (transfer->state != "running") {
            transfer->state = "cancelled";
            transfer->error.clear();
            transfer->finished = std::chrono::steady_clock::now();
            cancelled_cleanup_.push_back(*transfer);
            start_transfer_worker_locked();
        }
    }
    save_queue();
    return Ok();
}

void ModelStore::remove_partials(const StoreTransfer& job) {
    std::vector<std::filesystem::path> partials;
    if (job.kind == "offload") {
        const std::filesystem::path root = offload_root();
        if (!root.empty()) {
            for (const auto& file : plan_offload(job.models).files) {
                partials.push_back(partial_of(remote_path(root, file)));
            }
        }
    } else {
        for (const std::string& name : job.models) {
            const auto info = coordinator_.registry().get_info_result(name);
            if (!info) continue;
            for (const auto& file : model_files(*info)) {
                if (offloaded_file(file)) partials.push_back(partial_of(file));
            }
        }
    }
    for (const auto& partial : partials) {
        std::error_code error;
        std::filesystem::remove(partial, error);
        if (error) {
            foundation::LOG_WARN("model_transfer_partial_not_removed", "path={} error={}",
                                 partial.string(), error.message());
        }
    }
}

void ModelStore::transfer_loop() {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        if (!cancelled_cleanup_.empty()) {
            const StoreTransfer cancelled = cancelled_cleanup_.front();
            cancelled_cleanup_.erase(cancelled_cleanup_.begin());
            lock.unlock();
            verified_.erase(cancelled.id);
            remove_partials(cancelled);
            lock.lock();
            continue;
        }
        const auto now = std::chrono::steady_clock::now();
        auto next = std::ranges::find(transfers_, std::string("queued"), &StoreTransfer::state);
        if (next == transfers_.end()) {
            next = std::ranges::find_if(transfers_, [now](const StoreTransfer& transfer) {
                return transfer.state == "waiting" && transfer.retry_at <= now;
            });
        }
        if (next == transfers_.end()) {
            std::optional<std::chrono::steady_clock::time_point> soonest;
            for (const auto& transfer : transfers_) {
                if (transfer.state == "waiting" && (!soonest || transfer.retry_at < *soonest)) soonest = transfer.retry_at;
            }
            if (soonest) transfer_ready_.wait_until(lock, *soonest);
            else transfer_ready_.wait(lock);
            continue;
        }
        const std::string previous_error = next->error;
        next->state = "running";
        next->error.clear();
        next->started = now;
        next->bytes_done = 0;
        next->bytes_moved = 0;
        const StoreTransfer job = *next;
        lock.unlock();
        Result<void> result = Ok();
        try {
            result = job.kind == "offload" ? run_offload(job) : run_restore(job);
        } catch (const std::exception& exception) {
            result = Err<void>(ErrorCode::Internal, exception.what());
        }
        lock.lock();
        const auto done = std::ranges::find(transfers_, job.id, &StoreTransfer::id);
        if (done == transfers_.end()) continue;
        // Stopped by the gateway, not the owner: it stays in the saved queue and keeps its partial copy.
        if (!result && stopping_ && !done->owner_cancelled) break;
        if (done->bytes_moved > 0) last_speed_ = bytes_per_second(*done);
        done->finished = std::chrono::steady_clock::now();
        if (result) {
            done->state = "completed";
        } else if (done->owner_cancelled) {
            done->state = "cancelled";
            cancelled_cleanup_.push_back(*done);
        } else if (retryable(result.error().code)) {
            const bool busy = result.error().code == ErrorCode::ResourceBusy;
            done->state = "waiting";
            done->error = busy ? "waiting for running requests to finish" : result.error().message;
            done->retry_at = done->finished + (busy ? retry_delay_ : done->backoff);
            if (!busy) done->backoff = std::min(done->backoff * 2, kMaxRetryDelay);
        } else {
            done->state = "failed";
            done->error = result.error().message;
        }
        const std::string state = done->state;
        const std::string reason = done->error;
        lock.unlock();
        if (state != "waiting") verified_.erase(job.id);
        if (!reason.empty() && reason != previous_error) {
            foundation::LOG_WARN("model_transfer_stopped", "kind={} state={} error={}", job.kind, state, reason);
        }
        if (state != "waiting") save_queue();
        lock.lock();
    }
}

void ModelStore::add_transfer_bytes(std::uint64_t id, std::uint64_t bytes, bool moved) {
    std::lock_guard lock(mutex_);
    const auto transfer = std::ranges::find(transfers_, id, &StoreTransfer::id);
    if (transfer == transfers_.end()) return;
    // A file copied a second time after a failed resume would otherwise pass the total.
    transfer->bytes_done = std::min(transfer->bytes_done + bytes, transfer->bytes_total);
    if (moved) transfer->bytes_moved += bytes;
}

Result<void> ModelStore::run_offload(const StoreTransfer& job) {
    const auto progress = [this, &job](std::uint64_t bytes) { add_transfer_bytes(job.id, bytes, true); };
    const auto resumed = [this, &job](std::uint64_t bytes) { add_transfer_bytes(job.id, bytes, false); };
    for (const std::string& name : job.models) {
        if (!coordinator_.registry().get_info_result(name)) {
            return Err<void>(ErrorCode::NotFound, "model not found: " + name);
        }
    }
    const NasSettings nas = nas_settings();
    if (nas.root.empty()) return Err<void>(ErrorCode::InvalidArgument, "no NAS folder is set");
    const OffloadPlan plan = plan_offload(job.models);
    std::vector<Copied>& copied = verified_[job.id];
    for (const auto& file : plan.files) {
        const std::filesystem::path remote = remote_path(nas.root, file);
        std::error_code error;
        const std::uint64_t size = std::filesystem::file_size(file, error);
        if (error) return Err<void>(ErrorCode::IoError, "cannot read " + file.string());
        const auto modified = std::filesystem::last_write_time(file, error);
        if (error) return Err<void>(ErrorCode::IoError, "cannot read " + file.string());
        if (!std::filesystem::is_directory(nas.root, error)) {
            const unsigned long code = foundation::connect_share(nas.root, nas.username, nas.password);
            if (!std::filesystem::is_directory(nas.root, error)) {
                return Err<void>(ErrorCode::Unavailable,
                    "the NAS folder is not reachable" + (code != 0 ? ": " + foundation::share_error(code) : std::string{}));
            }
        }
        const auto earlier = std::ranges::find(copied, file, &Copied::local);
        if (earlier != copied.end()) {
            if (earlier->modified == modified && earlier->entry.size == size &&
                std::filesystem::file_size(earlier->entry.remote, error) == size && !error) {
                resumed(size * 2);
                continue;
            }
            copied.erase(earlier);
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
            const auto space = require_space(nas.root, remote, size);
            if (!space) return space;
            const auto written = copy_verified(file, remote, {}, job.cancelled, progress,
                                               CopyResume::FromSource, resumed);
            if (!written) return Err<void>(written.error().code, written.error().message);
            sha = *written;
        }
        if (std::filesystem::equivalent(file, remote, error)) {
            return Err<void>(ErrorCode::InvalidArgument, "the copy cannot be told apart from " + file.string());
        }
        if (error) return Err<void>(ErrorCode::IoError, "cannot check the copy of " + file.string());
        copied.push_back({file, modified, {file.string(), remote.string(), size, sha}});
    }
    if (copied.empty()) return Ok();
    std::vector<const Copied*> removals;
    const auto check_commit = [&]() -> Result<void> {
        if (job.cancelled->load()) return Err<void>(ErrorCode::Cancelled, "cancelled");
        if (maintenance_resource_ && maintenance_resource_->load() != ComputeResource::None) {
            return Err<void>(ErrorCode::Unavailable, "quantization or benchmarking is running");
        }
        if (offload_root() != nas.root) return Err<void>(ErrorCode::Unavailable, "the NAS folder was changed");
        const OffloadPlan current = plan_offload(job.models);
        removals.clear();
        for (const Copied& file : copied) {
            std::error_code error;
            const bool present = std::filesystem::exists(file.local, error);
            const auto entry = offloaded_file(file.local);
            // Already deleted by an earlier commit that could not delete everything.
            if (!present && !error && entry && entry->sha256 == file.entry.sha256) continue;
            if (std::ranges::find(current.files, file.local) == current.files.end() ||
                std::filesystem::file_size(file.local, error) != file.entry.size || error ||
                std::filesystem::last_write_time(file.local, error) != file.modified || error) {
                return Err<void>(ErrorCode::InvalidArgument,
                    "the model changed during the copy, local files were kept: " + file.local.string());
            }
            removals.push_back(&file);
        }
        return Ok();
    };
    // Checked before anything is unloaded, so a refused move costs no model its place in memory.
    const auto possible = check_commit();
    if (!possible) return possible;
    for (const Copied* file : removals) {
        // Not under the coordinator's locks, because a share that hangs would hold up every request.
        std::error_code error;
        if (std::filesystem::file_size(file->entry.remote, error) != file->entry.size || error) {
            return Err<void>(ErrorCode::IoError, "the NAS copy is no longer there: " + file->entry.remote);
        }
    }
    return coordinator_.run_after_unloading(plan.affected, [&]() -> Result<void> {
        const auto still_possible = check_commit();
        if (!still_possible) return still_possible;
        {
            std::lock_guard lock(mutex_);
            for (const Copied* file : removals) ledger_[foundation::path_key(file->entry.local)] = file->entry;
        }
        const auto saved = save_ledger();
        if (!saved) return saved;
        for (const Copied* file : removals) {
            std::error_code error;
            if (!std::filesystem::remove(file->local, error) || error) {
                return Err<void>(ErrorCode::IoError, "copied to the NAS but cannot delete " + file->local.string());
            }
        }
        return Ok();
    });
}

Result<void> ModelStore::run_restore(const StoreTransfer& job) {
    const auto progress = [this, &job](std::uint64_t bytes) { add_transfer_bytes(job.id, bytes, true); };
    const auto resumed = [this, &job](std::uint64_t bytes) { add_transfer_bytes(job.id, bytes, false); };
    const NasSettings nas = nas_settings();
    std::error_code reachable;
    if (!nas.root.empty() && !std::filesystem::is_directory(nas.root, reachable)) {
        // The copy below reports the failure; this only logs on again after a restart or a dropped session.
        (void)foundation::connect_share(nas.root, nas.username, nas.password);
    }
    std::vector<Copied>& copied = verified_[job.id];
    for (const std::string& name : job.models) {
        const auto info = coordinator_.registry().get_info_result(name);
        if (!info) return Err<void>(ErrorCode::NotFound, "model not found: " + name);
        for (const auto& file : model_files(*info)) {
            std::error_code error;
            const auto entry = offloaded_file(file);
            if (!entry) continue;
            if (std::filesystem::is_regular_file(file, error)) {
                if (std::ranges::find(copied, file, &Copied::local) != copied.end()) resumed(entry->size * 2);
                continue;
            }
            std::filesystem::create_directories(file.parent_path(), error);
            if (error) return Err<void>(ErrorCode::IoError, "cannot create the model folder: " + error.message());
            if (!std::filesystem::is_regular_file(entry->remote, error)) {
                if (std::filesystem::is_directory(nas.root, error)) {
                    return Err<void>(ErrorCode::NotFound, "the file is no longer on the NAS: " + entry->remote);
                }
                return Err<void>(ErrorCode::Unavailable, "the NAS folder is not reachable");
            }
            const auto space = require_space(file.parent_path(), file, entry->size);
            if (!space) return space;
            const auto written = copy_verified(entry->remote, file, entry->sha256, job.cancelled, progress,
                                               CopyResume::FromPartial, resumed);
            if (!written) return Err<void>(written.error().code, written.error().message);
            copied.push_back({file, {}, *entry});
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
                ledger_[foundation::path_key(item.key())] = {item.key(), item.value().at("remote").get<std::string>(),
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

nlohmann::json ModelStore::storage(const std::unordered_set<std::string>& default_models) const {
    const NasSettings nas = nas_settings();
    const bool enabled = !nas.root.empty();
    bool reachable = false;
    nlohmann::json remote_free = nullptr;
    if (enabled) {
        std::shared_ptr<NasProbe> probe;
        {
            std::lock_guard lock(mutex_);
            probe = nas_probe_;
        }
        std::unique_lock lock(probe->mutex);
        if (!probe->running) {
            probe->running = true;
            // Detached, because a share that is away can hold these calls for a long time.
            std::thread([probe, nas] {
                std::error_code error;
                bool found = std::filesystem::is_directory(nas.root, error);
                if (!found) {
                    (void)foundation::connect_share(nas.root, nas.username, nas.password);
                    found = std::filesystem::is_directory(nas.root, error);
                }
                std::optional<std::uint64_t> available;
                if (found) {
                    const std::uint64_t bytes = free_bytes(nas.root, error);
                    if (!error) available = bytes;
                }
                std::lock_guard done(probe->mutex);
                probe->reachable = found;
                probe->free_bytes = available;
                probe->checked = true;
                probe->running = false;
                probe->ready.notify_all();
            }).detach();
        }
        // Only the first answer is waited for; after that the last one is shown while the next is fetched.
        probe->ready.wait_for(lock, kProbeWait, [&probe] { return probe->checked; });
        reachable = probe->reachable;
        if (probe->free_bytes) remote_free = *probe->free_bytes;
    }
    std::error_code error;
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
            if (file.has_root_name()) drives.try_emplace(foundation::path_key(file.root_name().string()), file.root_path());
            files.push_back({{"path", file.string()}, {"size", size},
                             {"location", local ? "local" : "nas"}, {"movable", moves}});
        }
        const std::string state = in_transfer(name) ? "moving" : is_offloaded(name) ? "offloaded" : "local";
        std::string reason = offload_block_reason(name);
        if (reason.empty() && movable == 0) {
            reason = !plan.shared_with.empty() ? "files are shared with " + plan.shared_with.front()
                                               : "nothing to move";
        }
        models.push_back({{"name", name}, {"state", state}, {"movableBytes", movable},
                          {"files", std::move(files)}, {"sharedWith", plan.shared_with},
                          {"loaded", coordinator_.is_loaded(name)}, {"isDefault", default_models.contains(name)},
                          {"blockedReason", reason}});
    }
    nlohmann::json free_drives = nlohmann::json::array();
    for (const auto& [drive, root] : drives) {
        const std::uint64_t available = free_bytes(root, error);
        if (!error) free_drives.push_back({{"drive", root.string()}, {"freeBytes", available}});
    }
    nlohmann::json transfer_list = nlohmann::json::array();
    nlohmann::json speed = nullptr;
    {
        std::lock_guard lock(mutex_);
        if (last_speed_) speed = *last_speed_;
    }
    for (const auto& transfer : transfers()) {
        if (transfer.state == "running" && transfer.bytes_moved > 0) speed = bytes_per_second(transfer);
        transfer_list.push_back(to_json(transfer));
    }
    return {{"root", nas.root.string()}, {"username", nas.username}, {"enabled", enabled},
            {"reachable", reachable}, {"remoteFreeBytes", remote_free}, {"bytesPerSecond", speed},
            {"drives", std::move(free_drives)}, {"models", std::move(models)},
            {"transfers", std::move(transfer_list)}};
}

nlohmann::json to_json(const StoreTransfer& transfer) {
    nlohmann::json speed = nullptr;
    nlohmann::json seconds_left = nullptr;
    if (transfer.state == "running" && transfer.bytes_moved > 0) {
        const double rate = bytes_per_second(transfer);
        if (rate > 0) {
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
            else if (transfer.state == "waiting") message += " (waiting: " + transfer.error + ")";
            else if (transfer.bytes_total > 0 && !state["secondsLeft"].is_null()) {
                message += " (" + std::to_string(transfer.bytes_done * 100 / transfer.bytes_total) + "% done, about " +
                           std::to_string(state["secondsLeft"].get<std::uint64_t>()) + " seconds left)";
            }
        }
        return EnsureLoadedResult{false, 503, "model_restoring", message, ErrorCode::NotLoaded};
    };
}
