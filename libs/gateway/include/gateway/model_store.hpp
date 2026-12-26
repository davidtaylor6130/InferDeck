#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "foundation/result.hpp"
#include "gateway/compute_resource.hpp"
#include "gateway/ensure_loaded_result.hpp"
#include "model/backend_coordinator.hpp"

namespace inferdeck::gateway {

struct StoreFile {
    std::string repo;
    std::string revision;
    std::string name;
    std::string sha256;
    std::uint64_t size{0};
    std::string runtime;
    std::string modality;
    std::vector<std::string> capabilities;
    std::string artifact_key;
};

struct StoreBundle {
    std::string id;
    std::string family;
    std::map<std::string, std::string> settings;
    int vram_required_mb{0};
};

struct StoreDownload {
    std::uint64_t id{0};
    StoreFile file;
    std::string model_name;
    std::string state{"queued"};
    std::string error;
    std::uint64_t bytes_downloaded{0};
    std::uint64_t bytes_total{0};
    std::string installed_path;
    std::vector<StoreFile> artifacts;
    std::optional<StoreBundle> bundle;
};

struct StoreQuantization {
    std::uint64_t id{0};
    std::string source_model;
    std::string output_model;
    std::string quantization;
    int threads{0};
    std::string state{"queued"};
    std::string error;
    std::string source_path;
    std::string output_path;
    std::uint64_t output_size{0};
    std::string output_sha256;
};

struct StoreTransfer {
    std::uint64_t id{0};
    std::string kind;
    std::vector<std::string> models;
    std::string state{"queued"};
    std::string error;
    std::uint64_t bytes_done{0};
    std::uint64_t bytes_total{0};
    std::chrono::steady_clock::time_point started{};
    std::chrono::steady_clock::time_point finished{};
    std::shared_ptr<std::atomic<bool>> cancelled;
    /// Set only by the owner; stopping the gateway sets cancelled but not this, so the transfer is kept.
    bool owner_cancelled{false};
    /// Bytes really copied or read by the current attempt, for the speed.
    std::uint64_t bytes_moved{0};
    std::chrono::steady_clock::time_point retry_at{};
    std::chrono::milliseconds backoff{0};
};

class IModelStoreTransport {
public:
    virtual ~IModelStoreTransport() = default;
    virtual foundation::Result<nlohmann::json> get_json(
        const std::string& url, const std::string& token) = 0;
    virtual foundation::Result<void> download(
        const std::string& url, const std::string& token,
        const std::filesystem::path& destination, std::uint64_t offset,
        const std::function<bool(std::uint64_t)>& progress) = 0;
};

std::unique_ptr<IModelStoreTransport> make_native_model_store_transport();

class IModelQuantizer {
public:
    virtual ~IModelQuantizer() = default;
    virtual foundation::Result<void> quantize(
        const std::filesystem::path& source,
        const std::filesystem::path& destination,
        const std::string& quantization,
        int threads) = 0;
};

std::unique_ptr<IModelQuantizer> make_native_model_quantizer();

class ModelStore {
public:
    ModelStore(std::filesystem::path root, std::filesystem::path archive_root, std::string token,
               model::BackendCoordinator& coordinator,
               std::unique_ptr<IModelStoreTransport> transport = {},
               std::unique_ptr<IModelQuantizer> quantizer = {},
               std::atomic<ComputeResource>* maintenance_resource = nullptr);
    ModelStore(std::filesystem::path root, std::string token,
               model::BackendCoordinator& coordinator,
               std::unique_ptr<IModelStoreTransport> transport = {},
               std::unique_ptr<IModelQuantizer> quantizer = {},
               std::atomic<ComputeResource>* maintenance_resource = nullptr);
    ~ModelStore();

    foundation::Result<nlohmann::json> search(
        const std::string& query, const std::string& runtime,
        const std::string& modality, int limit = 20,
        const std::string& sort = "trending",
        bool include_gated = false);
    foundation::Result<nlohmann::json> inspect(const std::string& repo);
    foundation::Result<std::uint64_t> install(
        const std::string& repo, const std::string& filename,
        const std::string& runtime, const std::string& modality,
        const std::string& model_name);
    /// Sets the JSON file of multi-repo bundle recipes (data/model-bundles.json).
    /// The file is re-read on every call, so edits apply without a restart.
    void set_bundle_recipes(std::filesystem::path path);
    /// Lists validated recipes; fails with the first invalid recipe named.
    foundation::Result<nlohmann::json> bundles() const;
    /// Resolves every recipe component across its repos and queues one bundle job.
    foundation::Result<std::uint64_t> install_bundle(
        const std::string& bundle_id, const std::string& model_name);
    foundation::Result<void> cancel(std::uint64_t id);
    foundation::Result<void> resume(std::uint64_t id);
    foundation::Result<void> remove(const std::string& model_name);
    foundation::Result<void> archive(const std::string& model_name);
    foundation::Result<std::uint64_t> quantize(
        const std::string& source_model,
        const std::string& output_model,
        const std::string& quantization,
        int threads = 0);

    /// <summary>
    /// Sets the NAS folder that model files move to, and the login for its share; empty root turns offload
    /// off. Safe while running. Queues the transfers kept from the last run once a folder is known.
    /// </summary>
    void set_offload_root(std::filesystem::path root, std::string username = {}, std::string password = {});
    [[nodiscard]] std::filesystem::path offload_root() const;
    [[nodiscard]] std::string offload_username() const;
    [[nodiscard]] std::string offload_password() const;
    /// <summary>True while any registered model has a file only on the NAS.</summary>
    [[nodiscard]] bool any_offloaded() const;
    [[nodiscard]] bool on_nas_or_moving(const std::string& model_name) const;
    /// <summary>Why the NAS folder cannot become root now; empty when it can.</summary>
    [[nodiscard]] std::string offload_root_change_reason(const std::filesystem::path& root) const;
    /// <summary>First wait before a failed transfer is tried again; it doubles to at most five minutes.</summary>
    void set_retry_delay(std::chrono::milliseconds delay);
    /// <summary>Queues a verified move of the models' own files to the NAS folder.</summary>
    foundation::Result<std::uint64_t> offload(const std::vector<std::string>& models);
    /// <summary>Queues a verified copy back; a matching queued restore is reused.</summary>
    foundation::Result<std::uint64_t> restore(const std::vector<std::string>& models);
    foundation::Result<void> cancel_transfer(std::uint64_t id);
    [[nodiscard]] bool is_offloaded(const std::string& model_name) const;
    [[nodiscard]] std::vector<StoreTransfer> transfers() const;
    [[nodiscard]] nlohmann::json storage(const std::unordered_set<std::string>& default_models = {}) const;

    [[nodiscard]] std::vector<StoreDownload> downloads() const;
    [[nodiscard]] std::vector<StoreQuantization> quantizations() const;
    [[nodiscard]] nlohmann::json installed() const;
    [[nodiscard]] nlohmann::json library() const;

private:
    struct OffloadedFile {
        std::string local;
        std::string remote;
        std::uint64_t size{0};
        std::string sha256;
    };
    struct NasSettings {
        std::filesystem::path root;
        std::string username;
        std::string password;
    };
    /// <summary>A file whose NAS copy and local file were verified by a transfer that has not finished.</summary>
    struct Copied {
        std::filesystem::path local;
        std::filesystem::file_time_type modified{};
        OffloadedFile entry;
    };
    struct NasProbe;
    struct OffloadPlan {
        std::vector<std::filesystem::path> files;
        std::vector<std::string> affected;
        std::vector<std::string> shared_with;
    };
    [[nodiscard]] std::optional<OffloadedFile> offloaded_file(const std::filesystem::path& path) const;
    [[nodiscard]] std::vector<std::filesystem::path> model_files(const model::ModelInfo& info) const;
    [[nodiscard]] OffloadPlan plan_offload(const std::vector<std::string>& models) const;
    [[nodiscard]] std::string offload_block_reason(const std::string& model_name) const;
    [[nodiscard]] bool in_transfer(const std::string& model_name) const;
    [[nodiscard]] std::optional<std::uint64_t> queued_restore(const std::vector<std::string>& models) const;
    [[nodiscard]] std::optional<std::uint64_t> queued_restore_locked(const std::vector<std::string>& models) const;
    std::uint64_t queue_transfer(const std::string& kind, const std::vector<std::string>& models,
                                 std::uint64_t bytes_total);
    void transfer_loop();
    void add_transfer_bytes(std::uint64_t id, std::uint64_t bytes, bool moved);
    [[nodiscard]] NasSettings nas_settings() const;
    void start_transfer_worker_locked();
    [[nodiscard]] std::uint64_t transfer_size(const std::string& kind, const std::vector<std::string>& models) const;
    void load_queue();
    void save_queue();
    void resume_queued();
    /// <summary>Deletes the partial copies of a transfer the owner cancelled.</summary>
    void remove_partials(const StoreTransfer& job);
    foundation::Result<void> run_offload(const StoreTransfer& job);
    foundation::Result<void> run_restore(const StoreTransfer& job);
    void load_ledger();
    foundation::Result<void> save_ledger();
    foundation::Result<StoreFile> resolve_file(

        const std::string& repo, const std::string& filename,
        const std::string& runtime, const std::string& modality);
    foundation::Result<std::vector<StoreFile>> resolve_bundle(
        const std::string& repo, const std::string& runtime,
        const std::string& modality, const std::string& bundle_name);
    foundation::Result<std::uint64_t> enqueue(
        std::vector<StoreFile> artifacts, const std::string& filename,
        const std::string& model_name, std::optional<StoreBundle> bundle);
    foundation::Result<void> start(std::uint64_t id, bool resuming = false);
    void worker_entry(std::uint64_t id,
                      const std::shared_ptr<std::atomic<bool>>& done) noexcept;
    foundation::Result<void> start_quantization(std::uint64_t id);
    void quantization_worker_entry(
        std::uint64_t id,
        const std::shared_ptr<std::atomic<bool>>& done) noexcept;
    void run_quantization(std::uint64_t id);
    void fail_quantization(std::uint64_t id, std::string error) noexcept;
    void finish_quantization(
        std::uint64_t id, std::string state, std::string error = {});
    void release_quantization_resource() noexcept;
    void run(std::uint64_t id);
    foundation::Result<void> begin_install_commit(std::uint64_t id);
    void run_bundle(std::uint64_t id, const StoreDownload& job,
                    const std::shared_ptr<std::atomic<bool>>& cancelled);
    void fail_job(std::uint64_t id, std::string error) noexcept;
    void finish_job(std::uint64_t id, std::string state, std::string error = {});
    void reap_completed_workers();
    void prune_completed_jobs_locked();
    void prune_completed_quantizations_locked();
    void load_manifest();
    foundation::Result<void> load_manifest_entry(
        const std::filesystem::path& root, const std::string& name,
        const nlohmann::json& entry);
    foundation::Result<void> save_manifest();
    foundation::Result<void> retire(const std::string& model_name, bool archive_artifact);

    static constexpr std::size_t kMaxActiveInstalls = 2;
    static constexpr std::size_t kMaxRetainedJobs = 100;

    std::filesystem::path root_;
    std::filesystem::path archive_root_;
    std::filesystem::path bundle_recipes_path_{"data/model-bundles.json"};
    std::string token_;
    model::BackendCoordinator& coordinator_;
    std::unique_ptr<IModelStoreTransport> transport_;
    std::unique_ptr<IModelQuantizer> quantizer_;
    std::atomic<ComputeResource>* maintenance_resource_{nullptr};
    std::atomic<bool> quantization_resource_reserved_{false};
    mutable std::mutex mutex_;
    std::unordered_map<std::uint64_t, StoreDownload> downloads_;
    std::unordered_map<std::uint64_t, StoreQuantization> quantizations_;
    std::unordered_map<std::uint64_t, std::shared_ptr<std::atomic<bool>>> cancellations_;
    std::unordered_map<std::uint64_t, std::thread> workers_;
    std::unordered_map<std::uint64_t, std::shared_ptr<std::atomic<bool>>> worker_done_;
    std::unordered_map<std::string, std::uint64_t> reserved_names_;
    std::unordered_set<std::uint64_t> committing_installs_;
    nlohmann::json installed_ = nlohmann::json::object();
    /// Manifest entries that could not be loaded; saved back unchanged.
    nlohmann::json unloaded_entries_ = nlohmann::json::object();
    std::mutex manifest_mutex_;
    std::uint64_t next_id_{1};
    NasSettings nas_;
    std::shared_ptr<NasProbe> nas_probe_;
    /// Transfers read from disk that wait for the NAS folder to be known.
    std::vector<std::pair<std::string, std::vector<std::string>>> pending_transfers_;
    /// Cancelled transfers whose partial copies the worker still has to delete.
    std::vector<StoreTransfer> cancelled_cleanup_;
    /// Used by the transfer worker only.
    std::map<std::uint64_t, std::vector<Copied>> verified_;
    std::mutex queue_file_mutex_;
    std::chrono::milliseconds retry_delay_{5000};
    std::optional<double> last_speed_;
    std::map<std::string, OffloadedFile> ledger_;
    bool ledger_unreadable_{false};
    std::vector<StoreTransfer> transfers_;
    std::condition_variable transfer_ready_;
    std::thread transfer_worker_;
    bool stopping_{false};
};

/// <summary>What an interrupted copy_verified leaves behind and reads again.</summary>
enum class CopyResume {
    /// Any failure removes destination.partial.
    None,
    /// The partial is kept; the part already copied is hashed from the source (moving to the NAS).
    FromSource,
    /// The partial is kept; the part already copied is hashed from the partial (bringing a file back).
    FromPartial,
};

/// <summary>Copies to destination.partial, re-reads it without the cache, compares SHA-256 and
/// renames. Returns the hash; never replaces an existing destination. With resume, an existing
/// partial is continued, resumed is told how much was kept, and a final mismatch after that copies
/// the file once more from the start. A mismatch is reported as ParseError.</summary>
foundation::Result<std::string> copy_verified(
    const std::filesystem::path& source,
    const std::filesystem::path& destination,
    const std::string& expected_sha256 = {},
    const std::shared_ptr<std::atomic<bool>>& cancelled = {},
    const std::function<void(std::uint64_t)>& progress = {},
    CopyResume resume = CopyResume::None,
    const std::function<void(std::uint64_t)>& resumed = {});

/// <summary>Connects to the NAS folder, then writes, reads, renames and deletes a probe file in it.
/// The error message is a plain reason for the owner.</summary>
foundation::Result<void> check_nas_folder(
    const std::filesystem::path& root, const std::string& username, const std::string& password);

/// <summary>Returns the load answer for a model on the NAS, starting its restore when auto swap is on.</summary>
std::function<std::optional<EnsureLoadedResult>(const std::string&)> offload_load_gate(
    ModelStore& store, bool auto_swap);

/// Moves a model file or folder to another drive: copies it beside destination,
/// checks size and SHA-256 of every file, then removes the source. The source is
/// untouched when anything fails before the copy is complete and verified.
foundation::Result<void> move_artifact_by_copy(
    const std::filesystem::path& source,
    const std::filesystem::path& destination);

/// Renames a model file or folder, or copies it when destination is on another drive.
foundation::Result<void> move_artifact(
    const std::filesystem::path& source,
    const std::filesystem::path& destination);

nlohmann::json to_json(const StoreDownload& download);
nlohmann::json to_json(const StoreQuantization& quantization);
nlohmann::json to_json(const StoreTransfer& transfer);

}
