#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace inferdeck::observability {

namespace detail {

struct GpuEngineCounterSample {
  std::string instance;
  double value{};
};

/// <summary>Keeps the counters of one card. `luid` is the adapter id as it appears in counter names.</summary>
std::vector<GpuEngineCounterSample> samples_for_adapter(
    const std::vector<GpuEngineCounterSample>& samples, std::string_view luid);

class GpuUtilizationWindow {
public:
  explicit GpuUtilizationWindow(std::int64_t window_ms = 4000);
  double add(std::int64_t timestamp_ms,
             const std::vector<GpuEngineCounterSample>& samples);

private:
  struct Entry {
    double duration_ms{};
    std::unordered_map<std::string, double> engines;
  };

  std::int64_t window_ms_;
  std::int64_t last_timestamp_ms_{};
  double duration_ms_{};
  bool initialized_{false};
  std::deque<Entry> entries_;
};

}

/// <summary>One graphics card's readings.</summary>
struct GpuCard {
  std::string name;
  double utilization_pct{};
  double vram_mb{};
  double vram_total_mb{};
  double process_vram_mb{};
  bool vram_usage_valid{false};
};

/// <summary>Readings of the largest card, which the single-card fields describe, and of every card.</summary>
struct GpuStats {
  bool available{false};
  std::string provider;
  std::string reason;
  std::int64_t timestamp_unix_ms{};
  std::string gpu_name;
  double utilization_pct{};
  double vram_mb{};
  bool vram_usage_valid{false};
  double process_vram_mb{};
  std::chrono::steady_clock::time_point sampled_at{};
  double vram_total_mb{};
  double temperature_c{};
  double power_w{};
  double fan_speed_pct{};
  double hotspot_temperature_c{};
  std::vector<GpuCard> cards;
};

class GpuTelemetry {
public:
  GpuTelemetry();
  ~GpuTelemetry();

  GpuTelemetry(const GpuTelemetry&) = delete;
  GpuTelemetry& operator=(const GpuTelemetry&) = delete;

  void set_helper_path(std::string path);
  void set_poll_interval(std::chrono::milliseconds interval);
  void set_max_staleness(std::chrono::milliseconds max_staleness);

  void start();
  void stop();
  bool running() const noexcept { return running_.load(); }

  GpuStats latest() const;
  std::optional<GpuStats> try_fetch_blocking(std::chrono::milliseconds timeout);

  void record_external_sample(const GpuStats& s);

private:
  void run_loop();

  std::string helper_path_;
  std::chrono::milliseconds poll_interval_{100};
  std::chrono::milliseconds max_staleness_{2000};

  mutable std::mutex lifecycle_mtx_;
  mutable std::mutex mtx_;
  std::condition_variable sample_cv_;
  std::condition_variable poll_cv_;
  GpuStats latest_;

  std::atomic<bool> running_{false};
  std::thread worker_;
};

}
