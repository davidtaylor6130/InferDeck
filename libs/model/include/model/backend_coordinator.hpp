#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "foundation/result.hpp"
#include "model/slot_policy.hpp"
#include "model/imodel.hpp"
#include "model/model_info.hpp"
#include "model/model_registry.hpp"

namespace inferdeck::model {

struct AcquireSlotOptions {
    std::chrono::milliseconds timeout{30000};
    bool block{true};
    int priority{0};
    bool background{false};
    std::function<bool()> cancelled{};
    std::string reservation_key{};
    std::function<foundation::Result<void>()> prepare{};
    std::function<foundation::Result<RequestDemand>()> demand{};
    std::function<foundation::Result<void>(
        const RequestDemand&, const LifecycleControl&)> prepare_capacity{};
};

struct QueueInfo {
    std::uint64_t id{0};
    std::string model;
    int priority{0};
    std::size_t position{0};
    std::int64_t queued_ms{0};
    std::int64_t remaining_ms{0};
};

/// <summary>One graphics card's memory as Windows reports it. Negative use means unknown.</summary>
struct GpuMemory {
    std::string name;
    int used_mb{-1};
    int total_mb{0};
    int process_committed_mb{0};
};

struct ResidencyInfo {
    std::string name;
    std::string runtime;
    std::string modality;
    std::string role;
    std::string compute;
    std::string residency;
    std::string admission_pool;
    int concurrency_limit{0};
    int memory_required_mb{0};
    bool eviction_eligible{false};
    int slots{0};
    int free_slots{0};
    int active_requests{0};
    int estimated_vram_mb{0};
    bool primary{false};
    bool resizing{false};
    bool concurrency_auto{false};
    int context_pool_capacity{0};
    bool healthy{true};
    /// Name of the graphics card the model is on; empty for a CPU model or when the card is unknown.
    std::string gpu{};
};

/// <summary>Load, queue and measured costs of one registered model. A cost of zero means not measured yet.</summary>
struct ModelReport {
    std::string name;
    bool loaded{false};
    bool healthy{true};
    int slots{1};
    int free_slots{0};
    int active{0};
    int queued{0};
    double load_ms{0.0};
    double request_ms{0.0};
    double prompt_ms_per_token{0.0};
    /// Time to free memory for a model that is not loaded; empty while a running request blocks it.
    std::optional<double> make_room_ms{0.0};
};

struct ModelIdentitySnapshot {
    std::string requested;
    std::string resolved;
    std::optional<std::string> selected;
    std::vector<std::string> resident;
    std::vector<std::string> executing;
};

class BackendCoordinator {
public:
    explicit BackendCoordinator(ModelRegistry& registry);

    foundation::Result<void> register_existing(const ModelInfo& info);
    foundation::Result<void> unregister(const std::string& name);
    /// <summary>Runs action with model loads blocked; refuses if any named model is loaded or active.</summary>
    foundation::Result<void> run_while_unloaded(
        const std::vector<std::string>& names,
        const std::function<foundation::Result<void>()>& action);
    /// <summary>
    /// Like run_while_unloaded, but unloads any loaded named model first, with model loads blocked until action
    /// returns. Never stops a running request: returns ResourceBusy while a named model has one.
    /// </summary>
    foundation::Result<void> run_after_unloading(
        const std::vector<std::string>& names,
        const std::function<foundation::Result<void>()>& action);

    foundation::Result<void> load(const std::string& name);
    foundation::Result<void> load_with_lock_deadline(
        const std::string& name,
        std::chrono::steady_clock::time_point deadline,
        const std::function<bool()>& cancelled);
    foundation::Result<void> unload_current();
    foundation::Result<void> unload(const std::string& name, const LifecycleControl& control = {});
    /// <summary>Unloads each on-demand model that no request has used for the given time.</summary>
    void unload_idle(std::chrono::milliseconds idle);

    foundation::Result<void> ensure_loaded(const std::string& name);
    foundation::Result<void> swap_to(const std::string& name);

    [[nodiscard]] bool is_loaded(const std::string& name) const;
    [[nodiscard]] bool is_ready(const std::string& name) const;
    [[nodiscard]] std::optional<std::string> get_loaded_model() const;
    [[nodiscard]] std::optional<std::string> selected_model() const;
    [[nodiscard]] ModelIdentitySnapshot identity_snapshot(
        std::string requested = {}, std::string resolved = {}) const;
    [[nodiscard]] std::vector<std::string> get_loaded_models() const;
    [[nodiscard]] std::vector<ResidencyInfo> residency() const;
    [[nodiscard]] std::vector<ModelReport> report(const std::string& only = {}) const;
    [[nodiscard]] std::vector<std::string> unhealthy_models() const;
    [[nodiscard]] std::vector<std::string> degraded_models() const;
    [[nodiscard]] int get_vram_usage() const;
    void set_vram_budget(int total_mb, int safety_margin_mb = k_default_vram_safety_margin_mb);
    void update_vram_observation(
        int used_mb, int total_mb, int process_committed_mb = 0,
        std::chrono::steady_clock::time_point sampled_at = std::chrono::steady_clock::now());
    /// <summary>Records every card, largest first. Models without a device setting count against the first.</summary>
    void update_gpu_memory(const std::vector<GpuMemory>& gpus,
                           std::chrono::steady_clock::time_point sampled_at);
    [[nodiscard]] int vram_budget_mb() const;
    [[nodiscard]] int vram_available_mb() const;
    [[nodiscard]] std::string last_resource_decision() const;
    [[nodiscard]] const IBackend* get_backend(const std::string& name) const;
    [[nodiscard]] const IModel* get_model(const std::string& name) const;

    [[nodiscard]] ModelRegistry& registry() noexcept { return registry_; }

    foundation::Result<int> acquire_slot(
        const std::string& name, const AcquireSlotOptions& opts = {});
    foundation::Result<void> release_slot(
        const std::string& name, int slot_id);
    void set_max_queue_size(std::size_t size);
    void set_swap_hysteresis(std::chrono::milliseconds hold,
                             std::chrono::milliseconds quantum);
    [[nodiscard]] std::size_t queued_request_count() const;
    [[nodiscard]] std::vector<QueueInfo> queue() const;
    std::uint64_t reserve_priority_session(const std::string& key,
                                           const std::string& model,
                                           std::chrono::milliseconds duration);
    bool refresh_priority_session(const std::string& key,
                                  std::uint64_t token,
                                  std::chrono::milliseconds duration);
    [[nodiscard]] std::optional<std::uint64_t> hold_priority_session(
        const std::string& key, const std::string& model);
    void complete_priority_session_hold(const std::string& key,
                                        std::uint64_t token,
                                        std::chrono::milliseconds duration);
    void release_priority_session(const std::string& key, std::uint64_t token,
                                  bool end_turn = false);
    [[nodiscard]] bool priority_session_matches(
        const std::string& key, const std::string& model) const;

    foundation::Result<RequestDemand> estimate_request_demand(
        const std::string& name, const InferenceRequest& req,
        const LifecycleControl& control = {}) const;
    foundation::Result<void> prepare_request_capacity(
        const std::string& name, const RequestDemand& demand,
        const LifecycleControl& control);

    foundation::Result<InferenceResult> predict(
        const std::string& name, int slot_id, const InferenceRequest& req,
        const std::atomic<bool>* cancel = nullptr);

    foundation::Result<InferenceResult> predict_stream(
        const std::string& name, int slot_id, const InferenceRequest& req,
        const IModel::TokenCallback& callback,
        const std::atomic<bool>* cancel = nullptr);

    foundation::Result<EmbeddingResult> embed(
        const std::string& name, int slot_id, const EmbeddingRequest& request,
        const std::function<bool()>& cancelled = {});
    foundation::Result<DecisionResult> decide(
        const std::string& name, int slot_id, const DecisionRequest& request,
        const std::function<bool()>& cancelled = {});
    foundation::Result<ImageGenerationResult> generate_images(
        const std::string& name, int slot_id, const ImageGenerationRequest& request,
        const std::function<bool(int)>& progress = {});
    foundation::Result<AudioGenerationResult> generate_audio(
        const std::string& name, int slot_id,
        const AudioGenerationRequest& request,
        const std::function<bool(int)>& progress = {});
    foundation::Result<VideoGenerationResult> generate_video(
        const std::string& name, int slot_id,
        const VideoGenerationRequest& request,
        const std::function<bool(int)>& progress = {});
    foundation::Result<void> validate_speech_request(
        const std::string& name, const SpeechRequest& request);
    foundation::Result<AudioResult> synthesize(
        const std::string& name, int slot_id, const SpeechRequest& request,
        const std::function<bool(const std::byte*, std::size_t)>& stream = {});
    foundation::Result<TranscriptionResult> transcribe(
        const std::string& name, int slot_id, const TranscriptionRequest& request,
        const std::function<bool(int)>& progress = {});

    int active_request_count() const;
    int active_request_count(const std::string& name) const;

    bool swap_in_progress() const noexcept { return swaps_in_progress_.load() > 0; }
    void request_swap_cancel(const std::string& target = {});
    void request_shutdown();
    bool shutting_down() const noexcept { return shutting_down_.load(); }
    void reset_swap_cancel() noexcept { swap_cancel_.store(false); }
    bool swap_cancel_requested() const noexcept { return swap_cancel_.load(); }

    foundation::Result<void> swap_to_cancellable(const std::string& name,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{30000},
        std::function<bool()> cancelled = {});

private:
    using clock = std::chrono::steady_clock;
    using time_point = clock::time_point;

    struct SlotWaiter {
        std::uint64_t id{0};
        std::string model;
        int priority{0};
        time_point enqueued{};
        time_point deadline{};
        std::function<bool()> cancelled{};
        std::string reservation_key{};
        bool preparing{false};
        bool prepared{false};
        std::optional<std::uint64_t> retry_after_generation{};
        bool resource_blocked{false};
        bool demand_prepared{false};
        bool capacity_prepared{false};
        std::optional<RequestDemand> demand;
        int max_aggregate_context{0};
        int max_aggregate_sequences{0};
        bool background{false};
    };

    struct ActiveLease {
        std::string model;
        int backend_slot{0};
        int context_reservation{0};
        int sequence_reservation{0};
        std::string reservation_key;
        int priority{0};
        bool background{false};
    };

    bool priority_media_active_locked() const;
    bool model_is_primary_locked(const std::string& name) const;
    bool model_is_priority_media_locked(const std::string& name) const;
    bool model_is_independent_sidecar_locked(const std::string& name) const;
    bool admission_pool_allows_locked(const std::string& name) const;
    bool request_waits_for_priority_media_locked(
        const std::string& name, const std::string& reservation_key) const;
    bool waiter_is_actionable_locked(const SlotWaiter& waiter) const;
    bool waiter_is_resource_barrier_locked(const SlotWaiter& waiter) const;
    bool swap_deferred_locked(const SlotWaiter& waiter, time_point now) const;
    bool waiter_is_next_locked(std::uint64_t id, time_point now) const;
    void erase_waiter_locked(std::uint64_t id);
    foundation::Result<int> issue_lease_locked(const std::string& name, int backend_slot, const RequestDemand* demand = nullptr,
        const std::string& reservation_key = {}, int priority = 0, bool background = false);
    foundation::Result<int> backend_slot_for_lease_locked(
        const std::string& name, int lease_id) const;
    foundation::Result<void> unload_with_control(
        const std::string& name, const LifecycleControl& control);
    foundation::Result<void> swap_to_with_control(
        const std::string& name, const LifecycleControl& control);
    foundation::Result<void> prepare_capacity_for(
        const std::string& name, const LifecycleControl& control,
        bool force_idle_reclaim = false);
    foundation::Result<void> require_priority_session_allows(
        const std::string& name);
    foundation::Result<bool> release_context_borrowers(
        const std::string& lender, const LifecycleControl& control, bool respect_hold);
    foundation::Result<void> prepare_request_capacity(
        const std::string& name, const RequestDemand& demand,
        const LifecycleControl& control, bool evict_borrowers);
    bool slot_growth_pays_locked(const std::string& name, time_point now) const;
    bool slot_growth_holds_locked(const std::string& name, time_point now) const;
    bool yields_for_growth_locked(const std::string& name, time_point now) const;
    void grow_slots(const std::string& name, const std::function<bool()>& cancelled);
    void record_request_cost(const std::string& name, const foundation::Result<InferenceResult>& result);
    /// <summary>Memory accounting for one card. The first card's budget is configured; others use their full size.</summary>
    struct GpuPool {
        std::string name{};
        int budget_mb{0};
        int used_mb{0};
        int total_mb{0};
        time_point sampled_at{};
        time_point invalidated_at{};
    };
    /// <summary>The card a loaded or loading model is on, or the one it would be loaded on now.</summary>
    const GpuPool* gpu_locked(const std::string& name) const;
    /// <summary>
    /// Chooses a card for a model that is not loaded. A fitted card named by its device setting wins. Otherwise a
    /// card with room, smallest first so the large card stays free for large models; then the card whose models to
    /// clear have been unused longest; then a card that is only busy. Never null: a model that fits no card is
    /// refused by the load check on the largest one.
    /// </summary>
    const GpuPool* place_locked(const std::string& name, const ModelInfo& info) const;
    /// <summary>Idle models on a card that could give up memory for `name`. Sets `reserved` when a voice session keeps one of them.</summary>
    std::vector<CapacityOption> capacity_options_locked(
        const std::string& name, const GpuPool* gpu,
        const std::unordered_set<std::string>& resize_failures, bool& reserved) const;
    std::optional<double> make_room_ms_locked(const std::string& name, const ModelInfo& info) const;
    bool observe_gpu_locked(GpuPool& gpu, const GpuMemory& memory, time_point sampled_at);
    /// <summary>Free memory now, or what would be free if each model in `planned` had that many slots
    /// (zero means unloaded).</summary>
    int available_vram_locked(const GpuPool* gpu, const PlannedSlots& planned = {}) const;
    bool live_vram_observation_fresh_locked(const GpuPool* gpu) const;
    bool live_vram_observation_usable_locked(const GpuPool* gpu) const;
    void invalidate_vram_observation_locked(const std::string& name);
    void select_primary_locked();

    mutable std::mutex mutex_;
    ModelRegistry& registry_;
    std::unordered_map<std::string, std::unique_ptr<IBackend>> instances_;
    /// Card name of every loaded or loading model.
    std::unordered_map<std::string, std::string> placed_;
    /// Cards a model recently failed to load on, and until when to avoid them.
    std::unordered_map<std::string, std::map<std::string, time_point>> refused_cards_;
    std::optional<std::string> current_loaded_;
    int active_requests_{0};
    std::unordered_map<std::string, int> active_requests_by_model_;
    std::unordered_map<std::string, int> background_requests_by_model_;
    std::unordered_map<std::string, int> validation_pins_;
    std::unordered_map<int, ActiveLease> active_leases_;
    std::unordered_map<std::string, int> active_context_reservation_by_model_;
    std::unordered_map<std::string, int> active_sequence_reservation_by_model_;
    std::int64_t next_lease_id_{1};
    std::unordered_set<std::string> draining_models_;
    std::unordered_set<std::string> resizing_models_;
    std::unordered_map<std::string, std::unordered_set<std::string>> context_borrowers_;
    std::unordered_set<std::string> reduced_lenders_;
    std::unordered_set<std::string> restore_wanted_;
    std::vector<GpuPool> gpus_{1};
    int configured_budget_mb_{0};
    int vram_safety_margin_mb_{k_default_vram_safety_margin_mb};
    std::string last_resource_decision_{};
    std::condition_variable cv_;
    std::deque<SlotWaiter> waiters_;
    std::uint64_t next_waiter_id_{1};
    std::uint64_t resource_generation_{0};
    std::size_t max_queue_size_{128};
    struct ModelUse {
        time_point loaded{};
        time_point last_used{};
        int priority{0};
    };
    std::unordered_map<std::string, ModelUse> model_use_;
    std::unordered_map<std::string, ModelCost> model_costs_;
    std::chrono::milliseconds swap_hold_{0};
    std::chrono::milliseconds swap_quantum_{0};
    struct PrioritySession {
        std::string model;
        time_point deadline{};
        std::uint64_t token{0};
        std::size_t active_holds{0};
        std::size_t refs{1};
        bool kept{false};
        bool live(time_point now) const {
            return active_holds > 0 || deadline > now;
        }
        bool retained(time_point now) const {
            return refs > 0 || live(now);
        }
    };
    std::unordered_map<std::string, PrioritySession> priority_sessions_;
    std::uint64_t next_priority_session_token_{1};
    mutable std::recursive_mutex swap_mutex_;
    std::recursive_mutex sidecar_mutex_;
    std::atomic<int> swaps_in_progress_{0};
    std::atomic<bool> swap_cancel_{false};
    std::mutex swap_tokens_mutex_;
    std::optional<std::pair<std::string, time_point>> pending_cancel_;
    std::vector<std::pair<std::string, std::shared_ptr<std::atomic<bool>>>> swap_tokens_;
    std::atomic<bool> shutting_down_{false};
};

} // namespace inferdeck::model
