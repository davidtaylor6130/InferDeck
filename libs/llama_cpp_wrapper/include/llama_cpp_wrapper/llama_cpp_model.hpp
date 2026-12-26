#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "chat.h"
#include "common.h"
#include "model/imodel.hpp"
#include "model/model_info.hpp"
#include "llama_cpp_wrapper/continuous_batch_scheduler.hpp"

struct llama_model;
struct llama_context;
struct llama_vocab;
struct llama_sampler;
struct common_speculative;
struct common_chat_templates;
struct mtmd_context;
using llama_token = int32_t;

namespace inferdeck::llama_wrapper {

using ChatTemplateMeta = inferdeck::model::ChatTemplateMeta;

struct ChatTemplateResult {
  std::string prompt;
  std::vector<std::vector<uint8_t>> media;
  std::vector<std::string> stop_strings;
  common_chat_parser_params parser_params;
  bool parse_tool_calls{false};
  common_params_sampling sampling_params;
  ChatTemplateMeta meta;
};

struct LlamaCppConfig {
  int n_threads{8};
  int n_batch{512};
  int n_ubatch{512};
  bool use_mmap{false};
  bool use_mlock{false};
  std::optional<int> n_gpu_layers{};
  std::string flash_attn{"auto"};
  bool kv_offload{true};
  bool kv_unified{false};
  int vram_safety_margin_mb{model::k_default_vram_safety_margin_mb};
  bool op_offload{true};
  std::string cache_type_k{"q8_0"};
  std::string cache_type_v{"q8_0"};
  bool mtp_enabled{false};
  int mtp_draft_tokens{model::k_default_mtp_draft_tokens};
  float mtp_p_min{0.0f};
  int mtp_max_active_requests{1};
  int max_batch_draft_tokens{8};
  std::string speculative_type{};
  std::string draft_model_path{};
  bool swa_full{false};
  bool truncate_prompt{true};
  std::string chat_template{};
  std::string reasoning_format{};  // "auto", "deepseek", "deepseek_legacy", "none"
  inferdeck::model::SamplingConfig sampling{};  // server-side sampler defaults (issue #42)
};

class LlamaCppModel final : public inferdeck::model::IModel,
                            public inferdeck::model::IEmbeddingBackend {
public:
  LlamaCppModel(inferdeck::model::ModelInfo info, LlamaCppConfig cfg = {});
  ~LlamaCppModel() override;

  LlamaCppModel(const LlamaCppModel&) = delete;
  LlamaCppModel& operator=(const LlamaCppModel&) = delete;

  const inferdeck::model::ModelInfo& info() const noexcept override { return info_; }

  const inferdeck::model::ChatTemplateMeta& chat_template_meta() const noexcept override { return chat_template_meta_; }

  inferdeck::foundation::Result<inferdeck::model::RequestDemand> estimate_request_demand(
      const inferdeck::model::InferenceRequest& request) const override;
  inferdeck::foundation::Result<void> ensure_request_capacity(
      const inferdeck::model::RequestDemand& demand,
      const inferdeck::model::LifecycleControl& control) override;

  inferdeck::foundation::Result<void> load() override;
  inferdeck::foundation::Result<void> load(
      const inferdeck::model::LifecycleControl& control) override;
  inferdeck::foundation::Result<void> unload() override;
  bool is_loaded() const noexcept override { return loaded_.load(); }
  bool execution_healthy() const override;
  bool compute_degraded() const override { return loaded_.load() && compute_degraded_.load(); }
  std::int64_t execution_step_ms() const override;
  void request_cancel() override { cancel_all_.store(true); }

  int vram_usage_mb() const noexcept override;
  bool live_vram_accounting_complete() const override { return true; }
  int n_slots() const noexcept override { const int capacity = sequence_capacity_.load(); return capacity > 0 ? capacity : info_.n_slots; }
  int n_free_slots() const noexcept override;
  int context_pool_capacity() const noexcept override { return pool_capacity_.load(); }
  int min_slots() const noexcept override { return info_.concurrency_auto ? 1 : info_.min_slots; }
  bool can_resize_slots() const noexcept override;
  bool can_reclaim_idle_context() const override;
  int reclaimable_idle_context_mb() const override;
  inferdeck::foundation::Result<bool> reclaim_idle_context(
      int additional_reserve_mb,
      const inferdeck::model::LifecycleControl& control) override;
  int estimate_vram_mb(int slots) const noexcept override;
  inferdeck::foundation::Result<void> resize_slots(int slots) override;

  inferdeck::foundation::Result<int> acquire_slot() override;
  inferdeck::foundation::Result<void> release_slot(int slot_id) override;
  bool slot_busy(int slot_id) const noexcept override;
  inferdeck::foundation::Result<void> reset_all_slots() noexcept override;

  inferdeck::foundation::Result<inferdeck::model::InferenceResult> predict(
      int slot_id, const inferdeck::model::InferenceRequest& req) override;
  inferdeck::foundation::Result<inferdeck::model::InferenceResult> predict_cancellable(
      int slot_id, const inferdeck::model::InferenceRequest& req,
      const std::atomic<bool>* cancel) override;

  inferdeck::foundation::Result<inferdeck::model::InferenceResult> predict_stream(
      int slot_id, const inferdeck::model::InferenceRequest& req,
      const inferdeck::model::IModel::TokenCallback& callback,
      const std::atomic<bool>* cancel = nullptr) override;
  inferdeck::foundation::Result<inferdeck::model::EmbeddingResult> embed(
      int slot_id, const inferdeck::model::EmbeddingRequest& request,
      const std::function<bool()>& cancelled = {}) override;

  static std::string version();
  static void init_backend();
  static void shutdown_backend();

private:
  // Per-slot bookkeeping (no llama_context here â€” all slots share shared_ctx_)
  struct SlotState {
    int sequence_id{-1};
    bool busy{false};
    bool sequence_bound{false};
    std::vector<int> last_prompt_tokens;
    std::shared_ptr<const std::vector<uint8_t>> recurrent_checkpoint;
    std::shared_ptr<const std::vector<uint8_t>> recurrent_draft_checkpoint;
    std::shared_ptr<const std::vector<uint8_t>> recurrent_replay_checkpoint;
    int checkpoint_pos{0};
    bool mtp_cache_synced{true};
  };

  llama_model_params model_params() const;
  bool block_draft() const noexcept;
  int speculative_draft_tokens() const noexcept;
  void release_draft_locked();
  void release_draft_model_locked();
  common_params block_draft_params(int n_slots, const inferdeck::model::LifecycleControl& control) const;
  inferdeck::foundation::Result<void> load_draft_model_locked(const inferdeck::model::LifecycleControl& control);
  bool init_block_draft_locked(int n_slots);
  llama_context_params shared_context_params_locked(int capacity) const;
  inferdeck::foundation::Result<void> init_shared_context_locked(
      const llama_model_params& model_params,
      const inferdeck::model::LifecycleControl& control,
      std::optional<int> automatic_max_capacity = std::nullopt,
      std::optional<int> vram_safety_margin_mb = std::nullopt);
  // max_prompt_tokens > 0 enables history-aware truncation: oldest whole
  // non-system turns are dropped (preserving recency + coherence) until the
  // templated prompt fits the budget. 0 disables truncation.
  inferdeck::foundation::Result<ChatTemplateResult> apply_chat_template(
      const inferdeck::model::InferenceRequest& req, int max_prompt_tokens = 0) const;

  // Per-inference setup: tokenize, KV-state snapshot, sampler construction.
  struct PredictSetup {
    int sequence_id{-1};
    std::vector<llama_token> prompt_tokens;
    std::vector<SlotTask::MediaChunk> media_chunks;
    int prompt_position_count{0};
    std::vector<std::string> stop_strings;
    std::vector<llama_token> stop_tokens;
    common_chat_parser_params parser_params;
    bool parse_tool_calls{false};
    common_params_sampling sampling_params;
    common_sampler* smp{nullptr};
    int max_tokens{0};
    int n_ctx_seq{0};
    std::vector<int> last_prompt_tokens;
    std::shared_ptr<const std::vector<uint8_t>> recurrent_checkpoint;
    std::shared_ptr<const std::vector<uint8_t>> recurrent_draft_checkpoint;
    std::shared_ptr<const std::vector<uint8_t>> recurrent_replay_checkpoint;
    int checkpoint_pos{0};
    int checkpoint_capture_pos{0};
    bool mtp_cache_synced{true};
  };
  inferdeck::foundation::Result<PredictSetup> prepare_prompt(
      const inferdeck::model::InferenceRequest& req,
      int request_context_limit) const;
  inferdeck::foundation::Result<PredictSetup> prepare_inference(
      int slot_id, const inferdeck::model::InferenceRequest& req);

  // Drain task.out_queue until done, calling on_token for each produced token.
  // on_token returns false to request early stop.
  using OnToken = std::function<bool(const TokenEvent&)>;
  inferdeck::foundation::Result<void> drain_task(SlotTask& task, const OnToken& on_token);

  inferdeck::model::ModelInfo info_;
  /// <summary>Null-terminated device list for llama.cpp; empty until load picks a card.</summary>
  std::array<ggml_backend_dev_t, 2> gpu_devices_{};
  const int configured_slots_{info_.n_slots};
  LlamaCppConfig cfg_;
  std::atomic<bool> loaded_{false};
  std::atomic<bool> compute_degraded_{false};
  std::atomic<bool> partial_offload_{false};
  std::atomic<std::int64_t> step_started_ms_{0};
  std::atomic<bool> cancel_all_{false};
  std::mutex embed_mtx_;
  std::atomic<int> sequence_capacity_{0};
  std::atomic<int> sequence_capacity_limit_{0};
  std::atomic<int> pool_capacity_{0};
  std::atomic<int> reclaimed_context_vram_mb_{0};
  mutable std::mutex mtx_;        // guards slot state (acquire/release/status/last_prompt_tokens)
  llama_model* model_{nullptr};
  const llama_vocab* vocab_{nullptr};
  llama_context* shared_ctx_{nullptr};
  llama_context* draft_ctx_{nullptr};
  common_speculative* speculative_{nullptr};
  llama_model* draft_model_{nullptr};
  std::atomic<int> draft_footprint_mb_{0};
  mtmd_context* mtmd_{nullptr};
  std::unique_ptr<ContinuousBatchScheduler> scheduler_;
  std::vector<SlotState> slots_;
  std::filesystem::path resolved_gguf_path_;
  std::filesystem::path resolved_mmproj_path_;
  std::filesystem::path resolved_draft_path_;
  common_chat_templates* chat_templates_{nullptr};
  ChatTemplateMeta chat_template_meta_;
};

class LlamaCppModelError : public std::runtime_error {
public:
  enum class Kind { FileNotFound, BadGguf, InitFailed, OutOfMemory, SlotFull, InvalidSlot, DecodeFailed };
  LlamaCppModelError(Kind k, std::string msg)
      : std::runtime_error(std::move(msg)), kind(k) {}
  Kind kind;
};

}
