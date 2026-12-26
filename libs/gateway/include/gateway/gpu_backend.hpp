#pragma once

#include <nlohmann/json.hpp>
#include <optional>
#include <string>

#include "model/model_info.hpp"

namespace inferdeck::gateway {

std::string compiled_gpu_backend();

/// Compute for models that do not name one: the GPU backend of this build, or the CPU when it has none.
/// HIP builds keep vulkan_gpu, so they still ask for an explicit rocm_gpu.
model::ModelCompute default_model_compute();

nlohmann::json gpu_backend_diagnostics();

std::optional<std::string> validate_model_compute(
    const model::ModelInfo& info);

}
