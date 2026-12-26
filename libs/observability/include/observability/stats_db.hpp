#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "observability/metrics.hpp"

namespace inferdeck::observability {

using RequestRow = RequestRecord;

struct SwapRow {
  std::int64_t timestamp_unix_ms{};
  std::string from_model;
  std::string to_model;
  double duration_ms{};
  bool success{};
  std::string error;
  std::string requested_model;
  std::string request_id;
  std::string api_key_id;
  std::string api_key_name;
};

struct ModelUsageRow {
  std::string model;
  std::int64_t requests{};
  std::int64_t successful_requests{};
  std::int64_t prompt_tokens{};
  std::int64_t cached_prompt_tokens{};
  std::int64_t completion_tokens{};
  std::int64_t measured_completion_tokens{};
  std::int64_t measured_prompt_tokens{};
  double total_duration_ms{};
  double total_generation_duration_ms{};
  double total_prompt_duration_ms{};
  double peak_tokens_per_second{};
  double peak_prompt_tokens_per_second{};
  std::int64_t last_timestamp_unix_ms{};
  double input_audio_seconds{};
  std::int64_t input_characters{};
  double output_audio_seconds{};
  std::int64_t input_image_count{};
  std::int64_t output_image_count{};
};

struct UsageBucketRow {
  std::string bucket;
  std::string model;
  std::int64_t prompt_tokens{};
  std::int64_t cached_prompt_tokens{};
  std::int64_t completion_tokens{};
  std::int64_t total_tokens{};
  std::int64_t requests{};
  std::int64_t successful_requests{};
  std::int64_t measured_completion_tokens{};
  std::int64_t measured_prompt_tokens{};
  double generation_duration_ms{};
  double prompt_duration_ms{};
  double peak_tokens_per_second{};
  double peak_prompt_tokens_per_second{};
  double input_audio_seconds{};
  std::int64_t input_characters{};
  double output_audio_seconds{};
  std::int64_t input_image_count{};
  std::int64_t output_image_count{};
};

struct AliasUsageRow {
  std::string alias;
  std::string model;
  std::int64_t requests{};
  std::int64_t prompt_tokens{};
  std::int64_t cached_prompt_tokens{};
  std::int64_t completion_tokens{};
  std::int64_t last_timestamp_unix_ms{};
};

struct ModelRecentUsage {
  std::string model;
  std::int64_t requests{};
  std::int64_t last_used_unix_ms{};
};

struct LifetimeTotals {
  std::int64_t requests{};
  std::int64_t swaps{};
  std::int64_t prompt_tokens{};
  std::int64_t completion_tokens{};
  double total_duration_ms{};
};

struct DashboardStatsSnapshot
{
  std::vector<ModelUsageRow> models;
  std::vector<UsageBucketRow> monthly;
  std::vector<UsageBucketRow> daily;
  std::vector<UsageBucketRow> hourly;
  std::vector<RequestRow> recent;
  std::vector<AliasUsageRow> aliases;
};

class StatsDb {
public:
  explicit StatsDb(const std::string& path);
  ~StatsDb();

  StatsDb(const StatsDb&) = delete;
  StatsDb& operator=(const StatsDb&) = delete;

  void record_request(const RequestRow& row);
  void record_swap(const SwapRow& row);

  std::vector<RequestRow> recent_requests(
      int limit = 100,
      const std::string& protocol_profile = {},
      const std::string& endpoint = {}) const;
  std::vector<SwapRow>    recent_swaps(int limit = 100) const;
  std::vector<ModelUsageRow> model_usage() const;
  /// <summary>Successful requests per resolved model since a time, with the last successful use.</summary>
  std::vector<ModelRecentUsage> model_usage_since(std::int64_t since_ms) const;
  std::vector<AliasUsageRow> alias_usage() const;
  LifetimeTotals lifetime_totals() const;
  std::vector<UsageBucketRow> monthly_usage(int months = 0) const;
  std::vector<UsageBucketRow> daily_usage(int days = 30) const;
  std::vector<UsageBucketRow> hourly_usage(int hours = 24) const;

  std::shared_ptr<const DashboardStatsSnapshot> dashboard_snapshot() const;

  bool healthy() const noexcept { return healthy_.load(); }
  const std::string& path() const noexcept { return path_; }

private:
  void open();
  void close();
  void finish_write(int result, const char* operation);
  std::vector<RequestRow> recent_requests_locked(int limit, const std::string& protocol_profile,
                                                const std::string& endpoint) const;
  std::vector<ModelUsageRow> model_usage_locked() const;
  std::vector<AliasUsageRow> alias_usage_locked() const;
  std::vector<UsageBucketRow> monthly_usage_locked(int months) const;
  std::vector<UsageBucketRow> bucketed_usage_locked(const char* fmt, std::int64_t since_ms) const;
  std::vector<UsageBucketRow> bucketed_usage(const char* fmt, std::int64_t since_ms) const;

  std::string path_;
  void* db_{nullptr};
  void* request_stmt_{nullptr};
  void* swap_stmt_{nullptr};
  mutable std::mutex mtx_;
  std::atomic<bool> healthy_{false};
  mutable std::shared_ptr<const DashboardStatsSnapshot> dashboard_cache_;
  mutable std::chrono::steady_clock::time_point dashboard_cache_expires_;
  mutable std::chrono::steady_clock::time_point dashboard_aggregates_valid_until_;
  mutable bool dashboard_dirty_{false};
};

}
