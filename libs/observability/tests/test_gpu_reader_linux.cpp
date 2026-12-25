#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <fstream>
#include <string>

#include "gpu_reader_linux.hpp"

using namespace inferdeck::observability;

namespace {

void write(const std::filesystem::path& path, const std::string& value) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream(path) << value << "\n";
}

}

TEST_CASE("amdgpu telemetry reports the card with the most memory", "[observability][gpu]") {
  const auto root = std::filesystem::temp_directory_path() / ("inferdeck-drm-" + std::to_string(getpid()));
  write(root / "card0/device/mem_info_vram_total", "536870912");
  write(root / "card0/device/mem_info_vram_used", "1048576");
  write(root / "card1/device/mem_info_vram_total", "17179869184");
  write(root / "card1/device/mem_info_vram_used", "2147483648");
  write(root / "card1/device/gpu_busy_percent", "42");
  write(root / "card1/device/hwmon/hwmon3/temp1_input", "55000");
  write(root / "card1/device/hwmon/hwmon3/power1_average", "120000000");
  write(root / "card1-DP-1/status", "connected");

  const GpuStats stats = detail::read_amdgpu(root);
  std::filesystem::remove_all(root);

  CHECK(stats.available);
  CHECK(stats.vram_usage_valid);
  CHECK(stats.vram_total_mb == 16384.0);
  CHECK(stats.vram_mb == 2048.0);
  CHECK(stats.utilization_pct == 42.0);
  CHECK(stats.temperature_c == 55.0);
  CHECK(stats.power_w == 120.0);
  CHECK_FALSE(detail::read_amdgpu(root).available);
}
