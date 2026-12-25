#include "gpu_reader_linux.hpp"

#include <dlfcn.h>

#include <array>
#include <fstream>
#include <optional>
#include <string>
#include <system_error>

namespace inferdeck::observability::detail {
namespace {

constexpr double bytes_per_mb = 1024.0 * 1024.0;

std::optional<double> read_number(const std::filesystem::path& path) {
  std::ifstream input(path);
  double value = 0.0;
  if (!(input >> value)) return std::nullopt;
  return value;
}

void read_amdgpu_sensors(const std::filesystem::path& device, GpuStats& stats) {
  std::error_code error;
  std::filesystem::directory_iterator entry(device / "hwmon", error);
  if (error || entry == std::filesystem::directory_iterator()) return;
  const std::filesystem::path sensors = entry->path();
  stats.temperature_c = read_number(sensors / "temp1_input").value_or(0.0) / 1000.0;
  stats.hotspot_temperature_c = read_number(sensors / "temp2_input").value_or(0.0) / 1000.0;
  stats.power_w = read_number(sensors / "power1_average").value_or(0.0) / 1000000.0;
}

using NvmlDevice = void*;
struct NvmlMemory { unsigned long long total, free, used; };
struct NvmlUtilization { unsigned int gpu, memory; };

/// The few NVML entry points telemetry needs, loaded at run time so no build depends on NVIDIA files.
class Nvml {
public:
  Nvml() : library_(dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL)) {
    if (!library_) return;
    int (*init)() = nullptr;
    ready_ = load(init, "nvmlInit_v2") && load(count, "nvmlDeviceGetCount_v2") &&
             load(handle, "nvmlDeviceGetHandleByIndex_v2") && load(memory, "nvmlDeviceGetMemoryInfo") &&
             load(utilization, "nvmlDeviceGetUtilizationRates") && load(name, "nvmlDeviceGetName") &&
             load(temperature, "nvmlDeviceGetTemperature") && load(power, "nvmlDeviceGetPowerUsage") && init() == 0;
  }
  bool ready() const { return ready_; }

  int (*count)(unsigned int*) = nullptr;
  int (*handle)(unsigned int, NvmlDevice*) = nullptr;
  int (*memory)(NvmlDevice, NvmlMemory*) = nullptr;
  int (*utilization)(NvmlDevice, NvmlUtilization*) = nullptr;
  int (*name)(NvmlDevice, char*, unsigned int) = nullptr;
  int (*temperature)(NvmlDevice, int, unsigned int*) = nullptr;
  int (*power)(NvmlDevice, unsigned int*) = nullptr;

private:
  template <typename Function>
  bool load(Function& function, const char* symbol) {
    function = reinterpret_cast<Function>(dlsym(library_, symbol));
    return function != nullptr;
  }

  void* library_;
  bool ready_{false};
};

}

GpuStats read_amdgpu(const std::filesystem::path& drm_root) {
  GpuStats best;
  std::error_code error;
  std::filesystem::directory_iterator entry(drm_root, error);
  for (; !error && entry != std::filesystem::directory_iterator(); entry.increment(error)) {
    const std::string card = entry->path().filename().string();
    if (!card.starts_with("card") || card.find('-') != std::string::npos) continue;
    const std::filesystem::path device = entry->path() / "device";
    const std::optional<double> total = read_number(device / "mem_info_vram_total");
    const std::optional<double> used = read_number(device / "mem_info_vram_used");
    if (!total || !used || *total / bytes_per_mb <= best.vram_total_mb) continue;
    GpuStats stats;
    stats.available = true;
    stats.provider = "linux_amdgpu";
    stats.vram_total_mb = *total / bytes_per_mb;
    stats.vram_mb = *used / bytes_per_mb;
    stats.vram_usage_valid = true;
    stats.utilization_pct = read_number(device / "gpu_busy_percent").value_or(0.0);
    std::ifstream product(device / "product_name");
    std::getline(product, stats.gpu_name);
    if (stats.gpu_name.empty()) stats.gpu_name = "AMD GPU";
    read_amdgpu_sensors(device, stats);
    best = stats;
  }
  return best;
}

GpuStats read_nvidia() {
  static const Nvml nvml;
  GpuStats best;
  unsigned int count = 0;
  if (!nvml.ready() || nvml.count(&count) != 0) return best;
  for (unsigned int index = 0; index < count; ++index) {
    NvmlDevice device = nullptr;
    NvmlMemory memory{};
    if (nvml.handle(index, &device) != 0 || nvml.memory(device, &memory) != 0) continue;
    const double total_mb = static_cast<double>(memory.total) / bytes_per_mb;
    if (total_mb <= best.vram_total_mb) continue;
    GpuStats stats;
    stats.available = true;
    stats.provider = "linux_nvml";
    stats.vram_total_mb = total_mb;
    stats.vram_mb = static_cast<double>(memory.used) / bytes_per_mb;
    stats.vram_usage_valid = true;
    NvmlUtilization utilization{};
    if (nvml.utilization(device, &utilization) == 0) stats.utilization_pct = utilization.gpu;
    std::array<char, 96> name{};
    stats.gpu_name = nvml.name(device, name.data(), static_cast<unsigned int>(name.size())) == 0
        ? name.data() : "NVIDIA GPU";
    unsigned int value = 0;
    if (nvml.temperature(device, 0, &value) == 0) stats.temperature_c = value;
    if (nvml.power(device, &value) == 0) stats.power_w = value / 1000.0;
    best = stats;
  }
  return best;
}

GpuStats read_linux_gpu() {
  const GpuStats amd = read_amdgpu("/sys/class/drm");
  const GpuStats nvidia = read_nvidia();
  GpuStats best = nvidia.vram_total_mb > amd.vram_total_mb ? nvidia : amd;
  best.reason = best.available
      ? "vram_total_mb=" + std::to_string(static_cast<int>(best.vram_total_mb))
      : "no_amdgpu_or_nvml_device";
  if (!best.available) best.provider = "none";
  return best;
}

}
