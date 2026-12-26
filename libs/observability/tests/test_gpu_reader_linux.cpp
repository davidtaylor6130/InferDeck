#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <fstream>
#include <string>
#include <utility>

#include "gpu_reader_linux.hpp"

using namespace inferdeck::observability;

namespace {

void write(const std::filesystem::path& path, const std::string& value) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream(path) << value << "\n";
}

}

TEST_CASE("amdgpu telemetry reports every card with its product name", "[observability][gpu]") {
  const auto root = std::filesystem::temp_directory_path() / ("inferdeck-drm-" + std::to_string(getpid()));
  const auto names = root / "amdgpu.ids";
  write(names, "# List of AMDGPU IDs\n1.0.0\n744C,\tC8,\tAMD Radeon RX 7900 XTX\n744C,\tCC,\tAMD Radeon RX 7900 XT");
  write(root / "card0/device/mem_info_vram_total", "536870912");
  write(root / "card0/device/mem_info_vram_used", "1048576");
  write(root / "card1/device/device", "0x744c");
  write(root / "card1/device/revision", "0xcc");
  write(root / "card1/device/mem_info_vram_total", "17179869184");
  write(root / "card1/device/mem_info_vram_used", "2147483648");
  write(root / "card1/device/gpu_busy_percent", "42");
  write(root / "card1/device/hwmon/hwmon3/temp1_input", "55000");
  write(root / "card1/device/hwmon/hwmon3/power1_average", "120000000");
  write(root / "card1-DP-1/status", "connected");

  auto gpus = detail::read_amdgpu(root, names);
  std::filesystem::remove_all(root);

  REQUIRE(gpus.size() == 2);
  if (gpus[0].card.vram_total_mb < gpus[1].card.vram_total_mb) std::swap(gpus[0], gpus[1]);
  CHECK(gpus[0].card.name == "AMD Radeon RX 7900 XT");
  CHECK(gpus[0].card.vram_usage_valid);
  CHECK(gpus[0].card.vram_total_mb == 16384.0);
  CHECK(gpus[0].card.vram_mb == 2048.0);
  CHECK(gpus[0].card.utilization_pct == 42.0);
  CHECK(gpus[0].temperature_c == 55.0);
  CHECK(gpus[0].power_w == 120.0);
  CHECK(gpus[1].card.name == "AMD GPU");
  CHECK(detail::read_amdgpu(root, names).empty());
}
