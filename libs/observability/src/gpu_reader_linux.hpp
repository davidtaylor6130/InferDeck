#pragma once

#include <filesystem>

#include "observability/gpu_telemetry.hpp"

namespace inferdeck::observability::detail {

/// Reads the AMD GPU with the most memory from the amdgpu driver files below drm_root.
GpuStats read_amdgpu(const std::filesystem::path& drm_root);

/// Reads the NVIDIA GPU with the most memory through the driver's NVML library, when it is installed.
GpuStats read_nvidia();

/// Reads the largest GPU of this Linux host. The result is unavailable when no supported driver reports one.
GpuStats read_linux_gpu();

}
