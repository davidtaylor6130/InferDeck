#pragma once

#include <filesystem>
#include <vector>

#include "observability/gpu_telemetry.hpp"

namespace inferdeck::observability::detail {

/// A card with the sensors that only the summary of the largest card shows.
struct LinuxGpu {
  GpuCard card;
  const char* provider{""};
  double temperature_c{};
  double hotspot_temperature_c{};
  double power_w{};
};

/// Reads every AMD GPU from the amdgpu driver files below drm_root. names_file is libdrm's list of product
/// names, which the Vulkan driver also uses, so a card has the same name in both.
std::vector<LinuxGpu> read_amdgpu(const std::filesystem::path& drm_root, const std::filesystem::path& names_file);

/// Reads every NVIDIA GPU through the driver's NVML library, when it is installed.
std::vector<LinuxGpu> read_nvidia();

/// Reads all graphics cards of this Linux host, largest first.
GpuStats read_linux_gpus();

}
