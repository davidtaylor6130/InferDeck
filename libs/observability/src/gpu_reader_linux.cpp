#include "gpu_reader_linux.hpp"

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

namespace inferdeck::observability::detail {
namespace {

constexpr double bytes_per_mb = 1024.0 * 1024.0;

std::optional<double> read_number(const std::filesystem::path& path) {
  std::ifstream input(path);
  double value = 0.0;
  if (!(input >> value)) return std::nullopt;
  return value;
}

std::string trimmed(const std::string& text) {
  const std::size_t first = text.find_first_not_of(" \t");
  return first == std::string::npos ? std::string{} : text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
}

/// Looks up "device, revision, name" by the hexadecimal identifiers the driver reports.
std::string amdgpu_name(const std::filesystem::path& device, const std::filesystem::path& names_file) {
  const auto identifier = [&device](const char* file) {
    std::ifstream input(device / file);
    unsigned long value = 0;
    input >> std::hex >> value;
    return value;
  };
  const unsigned long wanted_device = identifier("device");
  const unsigned long wanted_revision = identifier("revision");
  std::ifstream names(names_file);
  std::string line;
  while (std::getline(names, line)) {
    const std::size_t first = line.find(',');
    const std::size_t second = first == std::string::npos ? first : line.find(',', first + 1);
    if (second == std::string::npos || line.starts_with('#')) continue;
    if (std::strtoul(line.c_str(), nullptr, 16) == wanted_device &&
        std::strtoul(line.c_str() + first + 1, nullptr, 16) == wanted_revision) {
      return trimmed(line.substr(second + 1));
    }
  }
  return "AMD GPU";
}

void read_amdgpu_sensors(const std::filesystem::path& device, LinuxGpu& gpu) {
  std::error_code error;
  std::filesystem::directory_iterator entry(device / "hwmon", error);
  if (error || entry == std::filesystem::directory_iterator()) return;
  const std::filesystem::path sensors = entry->path();
  gpu.temperature_c = read_number(sensors / "temp1_input").value_or(0.0) / 1000.0;
  gpu.hotspot_temperature_c = read_number(sensors / "temp2_input").value_or(0.0) / 1000.0;
  gpu.power_w = read_number(sensors / "power1_average").value_or(0.0) / 1000000.0;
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

std::vector<LinuxGpu> read_amdgpu(const std::filesystem::path& drm_root, const std::filesystem::path& names_file) {
  std::vector<LinuxGpu> gpus;
  std::error_code error;
  std::filesystem::directory_iterator entry(drm_root, error);
  for (; !error && entry != std::filesystem::directory_iterator(); entry.increment(error)) {
    const std::string card = entry->path().filename().string();
    if (!card.starts_with("card") || card.find('-') != std::string::npos) continue;
    const std::filesystem::path device = entry->path() / "device";
    const std::optional<double> total = read_number(device / "mem_info_vram_total");
    const std::optional<double> used = read_number(device / "mem_info_vram_used");
    if (!total || !used) continue;
    LinuxGpu gpu;
    gpu.provider = "linux_amdgpu";
    gpu.card.name = amdgpu_name(device, names_file);
    gpu.card.vram_total_mb = *total / bytes_per_mb;
    gpu.card.vram_mb = *used / bytes_per_mb;
    gpu.card.vram_usage_valid = true;
    gpu.card.utilization_pct = read_number(device / "gpu_busy_percent").value_or(0.0);
    read_amdgpu_sensors(device, gpu);
    gpus.push_back(std::move(gpu));
  }
  return gpus;
}

std::vector<LinuxGpu> read_nvidia() {
  static const Nvml nvml;
  std::vector<LinuxGpu> gpus;
  unsigned int count = 0;
  if (!nvml.ready() || nvml.count(&count) != 0) return gpus;
  for (unsigned int index = 0; index < count; ++index) {
    NvmlDevice device = nullptr;
    NvmlMemory memory{};
    if (nvml.handle(index, &device) != 0 || nvml.memory(device, &memory) != 0) continue;
    LinuxGpu gpu;
    gpu.provider = "linux_nvml";
    gpu.card.vram_total_mb = static_cast<double>(memory.total) / bytes_per_mb;
    gpu.card.vram_mb = static_cast<double>(memory.used) / bytes_per_mb;
    gpu.card.vram_usage_valid = true;
    NvmlUtilization utilization{};
    if (nvml.utilization(device, &utilization) == 0) gpu.card.utilization_pct = utilization.gpu;
    std::array<char, 96> name{};
    gpu.card.name = nvml.name(device, name.data(), static_cast<unsigned int>(name.size())) == 0
        ? name.data() : "NVIDIA GPU";
    unsigned int value = 0;
    if (nvml.temperature(device, 0, &value) == 0) gpu.temperature_c = value;
    if (nvml.power(device, &value) == 0) gpu.power_w = value / 1000.0;
    gpus.push_back(std::move(gpu));
  }
  return gpus;
}

GpuStats read_linux_gpus() {
  std::vector<LinuxGpu> gpus = read_amdgpu("/sys/class/drm", "/usr/share/libdrm/amdgpu.ids");
  std::ranges::move(read_nvidia(), std::back_inserter(gpus));
  std::ranges::stable_sort(gpus, std::greater{}, [](const LinuxGpu& gpu) { return gpu.card.vram_total_mb; });
  GpuStats stats;
  stats.provider = "none";
  stats.reason = "no_amdgpu_or_nvml_device";
  if (gpus.empty()) return stats;
  const LinuxGpu& largest = gpus.front();
  stats.available = true;
  stats.provider = largest.provider;
  stats.temperature_c = largest.temperature_c;
  stats.hotspot_temperature_c = largest.hotspot_temperature_c;
  stats.power_w = largest.power_w;
  for (LinuxGpu& gpu : gpus) stats.cards.push_back(std::move(gpu.card));
  return stats;
}

}
