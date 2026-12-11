#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "common.h"
#include "inference/domain.hpp"
#include "sampling.h"

using llama_token = int32_t;
struct llama_context;
struct llama_model;
struct llama_vocab;
struct common_speculative;
struct mtmd_context;
struct mtmd_input_chunk;

namespace inferdeck::llama_wrapper {

// One token produced by the scheduler for a caller to consume.
struct TokenEvent {
    llama_token id{0};
    float probability{0.0f};
    std::vector<std::pair<llama_token, float>> top_probabilities;
    bool is_done{false};
    bool is_error{false};
    std::string error_msg;
};

namespace detail {

constexpr bool generation_limit_reached(
    int generated_before_sample, int max_tokens) noexcept {
    return max_tokens <= 0 || generated_before_sample >= max_tokens - 1;
}

constexpr bool recurrent_checkpoint_usable(
    std::size_t checkpoint_bytes,
    int checkpoint_pos,
    int common_prefix_tokens,
    int prompt_tokens) noexcept {
    return checkpoint_bytes > 0 &&
           checkpoint_pos > 0 &&
           checkpoint_pos <= common_prefix_tokens &&
           checkpoint_pos <= prompt_tokens;
}

inline int recurrent_checkpoint_capture_pos(
    const std::vector<llama_token>& prompt_tokens,
    const std::vector<llama_token>& stable_prefix_tokens) noexcept {
    const std::size_t common =
        std::min(prompt_tokens.size(), stable_prefix_tokens.size());
    std::size_t i = 0;
    while (i < common && prompt_tokens[i] == stable_prefix_tokens[i]) {
        ++i;
    }
    return static_cast<int>(i);
}

inline std::int64_t step_clock_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

class StepTimer {
public:
    explicit StepTimer(std::atomic<std::int64_t>* started_ms) noexcept : started_ms_(started_ms) {
        if (started_ms_) started_ms_->store(step_clock_ms());
    }
    ~StepTimer() {
        if (started_ms_) started_ms_->store(0);
    }
    StepTimer(const StepTimer&) = delete;
    StepTimer& operator=(const StepTimer&) = delete;

private:
    std::atomic<std::int64_t>* started_ms_;
};

constexpr bool is_block_draft_type(std::string_view type) noexcept {
    return type == "dflash" || type == "dflash2";
}

constexpr int speculative_draft_margin(bool mtp, bool block_draft, int draft_tokens) noexcept {
    return mtp ? std::clamp(draft_tokens, 1, 4)
               : block_draft ? std::clamp(draft_tokens, 1, 16) : 0;
}

constexpr bool adaptive_mtp_enabled(
    bool available,
    std::size_t runnable_requests,
    int max_active_requests) noexcept {
    return available &&
           runnable_requests > 0 &&
           max_active_requests > 0 &&
           runnable_requests <=
               static_cast<std::size_t>(max_active_requests);
}

constexpr bool adaptive_mtp_request_eligible(
    bool request_eligible,
    bool available,
    std::size_t runnable_requests,
    int max_active_requests) noexcept {
    return request_eligible &&
           adaptive_mtp_enabled(
               available, runnable_requests, max_active_requests);
}

constexpr int batch_draft_allotment(
    int index, int candidates, int per_seq_max, int budget, std::size_t turn) noexcept {
    if (index < 0 || index >= candidates || per_seq_max <= 0 || budget <= 0) return 0;
    const int rotated = static_cast<int>(
        (static_cast<std::size_t>(index) + turn) % static_cast<std::size_t>(candidates));
    return std::min(per_seq_max,
                    budget / candidates + (rotated < budget % candidates ? 1 : 0));
}

struct SpeculationGate {
    float acceptance{1.0f};
    int cooldown{0};
};

constexpr float speculation_gate_min_acceptance = 0.3f;
constexpr float speculation_gate_probe_acceptance = 0.5f;
constexpr int speculation_gate_cooldown_steps = 32;

constexpr bool speculation_gate_step(SpeculationGate& gate) noexcept {
    if (gate.cooldown <= 0) return true;
    if (--gate.cooldown == 0) gate.acceptance = speculation_gate_probe_acceptance;
    return false;
}

constexpr void speculation_gate_record(
    SpeculationGate& gate, int drafted, int accepted) noexcept {
    if (drafted <= 0) return;
    const float rate = static_cast<float>(std::clamp(accepted, 0, drafted)) / drafted;
    gate.acceptance = 0.75f * gate.acceptance + 0.25f * rate;
    if (gate.acceptance < speculation_gate_min_acceptance) {
        gate.cooldown = speculation_gate_cooldown_steps;
    }
}

constexpr float generation_tokens_per_second(
    int completion_tokens, float generation_duration_ms) noexcept {
    return completion_tokens > 0 && generation_duration_ms > 0.0f
        ? completion_tokens * 1000.0f / generation_duration_ms
        : 0.0f;
}

constexpr std::int64_t bounded_pool_reservation(
    int prompt_positions, int max_tokens, int draft_margin) noexcept {
    return static_cast<std::int64_t>(std::max(0, prompt_positions)) +
           static_cast<std::int64_t>(std::max(0, max_tokens)) +
           static_cast<std::int64_t>(std::max(0, draft_margin));
}

constexpr bool bounded_pool_can_admit(
    std::int64_t reserved_positions,
    std::int64_t candidate_positions,
    std::int64_t capacity) noexcept {
    return reserved_positions >= 0 && candidate_positions >= 0 &&
           capacity > 0 && reserved_positions <= capacity - candidate_positions;
}

}

// One in-flight inference request managed by the scheduler.
// Caller creates this on their stack, fills the input fields, calls submit(),
// then drains out_queue until a TokenEvent with is_done=true arrives.
// The object MUST remain alive until after the done event is consumed.
struct SlotTask {
    std::shared_ptr<inference::RequestProgress> progress;
    // ---- Input (filled by caller before submit) ----
    int slot_id{-1};                          // also the llama sequence ID (0..n_slots-1)
    std::vector<llama_token> prompt_tokens;
    struct MediaChunk {
        int token_start{0};
        int token_count{0};
        int position_count{0};
        std::shared_ptr<mtmd_input_chunk> data;
    };
    std::vector<MediaChunk> media_chunks;
    int prompt_position_count{0};
    std::vector<int> last_prompt_tokens;      // previous call's tokens (KV reuse hint)
    std::shared_ptr<const std::vector<uint8_t>> recurrent_checkpoint;
    std::shared_ptr<const std::vector<uint8_t>> recurrent_draft_checkpoint;
    std::shared_ptr<const std::vector<uint8_t>> recurrent_replay_checkpoint;
    int checkpoint_pos{0};
    int checkpoint_capture_pos{0};
    common_sampler* sampler{nullptr};         // scheduler takes ownership; freed on completion
    int max_tokens{512};
    std::vector<llama_token> stop_tokens;     // single-token early-stop IDs
    const std::atomic<bool>* ext_cancel{nullptr};  // external cancel (e.g. client disconnect)
    std::atomic<bool> caller_cancel{false};   // set by caller to abort generation early
    std::atomic<bool> caller_stop{false};
    bool mtp_cache_synced{true};
    bool capture_probabilities{false};
    int top_probabilities{0};

    // ---- State (managed exclusively by scheduler thread) ----
    bool initialized{false};
    int prompt_pos{0};     // next prompt token index to add to batch
    bool prompt_done{false};
    int n_pos{0};          // current KV position (= n_prompt + n_generated so far)
    int n_generated{0};
    int i_batch{-1};       // index of this slot's last token in the current batch (-1 = not present)
    llama_token last_token{0};  // last sampled token (fed back as next generation input)
    std::vector<llama_token> spec_draft;
    std::vector<int> spec_i_batch;
    std::vector<uint8_t> spec_draft_checkpoint;
    int spec_draft_pos_max{-1};
    int n_drafted{0};
    int n_draft_accepted{0};
    detail::SpeculationGate spec_gate;
    bool spec_batched{false};
    bool mtp_eligible{false};
    bool admitted{false};
    std::int64_t reserved_positions{0};
    std::chrono::steady_clock::time_point started_at{};
    bool generation_started{false};
    std::chrono::steady_clock::time_point generation_started_at{};

    // ---- Output (written by scheduler before done event, read by caller after) ----
    int out_cached_prompt_tokens{0};
    std::shared_ptr<const std::vector<uint8_t>> out_recurrent_checkpoint;
    std::shared_ptr<const std::vector<uint8_t>> out_recurrent_draft_checkpoint;
    std::shared_ptr<const std::vector<uint8_t>> out_recurrent_replay_checkpoint;
    int out_checkpoint_pos{0};
    bool out_mtp_cache_synced{true};
    float out_prompt_duration_ms{0.0f};
    double out_prompt_decode_duration_ms{0.0};
    int out_prompt_decode_tokens{0};
    bool out_prompt_decode_invalid{false};
    float out_generation_duration_ms{0.0f};
    float out_first_token_duration_ms{0.0f};

    // ---- Async token channel ----
    std::mutex out_mtx;
    std::condition_variable out_cv;
    std::queue<TokenEvent> out_queue;
};

namespace detail {
int prepare_batch_order(std::vector<SlotTask*>& tasks, int capacity, std::size_t turn);
void record_prompt_decode(SlotTask& task, int prompt_tokens, int batch_tokens,
                          double duration_ms);
}

// Central continuous-batching scheduler for one loaded model.
// Owns the inference loop: collects tokens from all active SlotTasks each iteration,
// builds one llama_batch, calls llama_decode once, then samples and distributes results.
// All llama_decode calls happen exclusively on the scheduler's internal thread.
class ContinuousBatchScheduler {
public:
    // ctx, model, vocab: externally owned, must outlive this object.
    ContinuousBatchScheduler(
        llama_context* ctx, llama_model* model, const llama_vocab* vocab, int n_batch);
    ContinuousBatchScheduler(
        llama_context* ctx,
        llama_context* draft_ctx,
        common_speculative* speculative,
        mtmd_context* mtmd,
        llama_model* model,
        const llama_vocab* vocab,
        int n_batch,
        int mtp_max_active_requests,
        common_context_seq_rm_type draft_seq_rm_type,
        bool bounded_pool = false,
        int max_batch_draft_tokens = 8);
    ~ContinuousBatchScheduler();

    ContinuousBatchScheduler(const ContinuousBatchScheduler&) = delete;
    ContinuousBatchScheduler& operator=(const ContinuousBatchScheduler&) = delete;

    // Submit a task. Returns immediately; caller blocks on task.out_queue until done.
    // task must remain alive until its done event is consumed.
    void submit(SlotTask* task);

    // Signal the loop to stop and join the thread. Called on model unload.
    void stop();

    void set_cancel_all(const std::atomic<bool>* cancel_all) noexcept { cancel_all_ = cancel_all; }
    void set_step_clock(std::atomic<std::int64_t>* started_ms) noexcept { step_started_ms_.store(started_ms); }

    llama_context* ctx() const noexcept { return ctx_; }
    bool healthy() const noexcept { return !failed_.load() && !stop_.load(); }

private:
    void run_loop();
    void init_task(SlotTask* task);
    void admit_bounded_pool_tasks(
        const std::vector<SlotTask*>& tasks,
        std::vector<SlotTask*>& runnable,
        std::vector<std::pair<SlotTask*, std::string>>& rejected);
    bool reclaim_bounded_pool_capacity(
        const std::vector<SlotTask*>& tasks,
        const SlotTask* candidate,
        std::int64_t reserved,
        std::int64_t required);
    void push_event(SlotTask* task, TokenEvent ev);
    bool should_cancel(const SlotTask* task) const noexcept;
    void fail_all(std::string error);

    llama_context* ctx_;
    llama_context* draft_ctx_;
    common_speculative* speculative_;
    mtmd_context* mtmd_;
    llama_model* model_;
    const llama_vocab* vocab_;
    int n_batch_;
    int mtp_max_active_requests_;
    common_context_seq_rm_type draft_seq_rm_type_;
    bool bounded_pool_;
    int max_batch_draft_tokens_;
    int context_capacity_;
    int draft_context_capacity_;
    int draft_margin_;
    bool block_draft_;

    std::mutex sub_mtx_;
    std::condition_variable sub_cv_;
    std::vector<SlotTask*> active_;
    std::string terminal_error_;
    std::atomic<bool> failed_{false};
    std::atomic<bool> stop_{false};
    const std::atomic<bool>* cancel_all_{nullptr};
    std::atomic<std::atomic<std::int64_t>*> step_started_ms_{nullptr};
    std::thread thread_;
};

} // namespace inferdeck::llama_wrapper
