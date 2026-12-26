#include "gateway/gpu_backend.hpp"

#include "model/provider.hpp"

namespace inferdeck::gateway {

std::string compiled_gpu_backend() {
#ifdef INFERDECK_COMPILED_GPU_BACKEND
    return INFERDECK_COMPILED_GPU_BACKEND;
#else
    return "VULKAN";
#endif
}

model::ModelCompute default_model_compute() {
    const std::string compiled = compiled_gpu_backend();
    if (compiled == "CPU") return model::ModelCompute::Cpu;
    if (compiled == "CUDA") return model::ModelCompute::CudaGpu;
    if (compiled == "METAL") return model::ModelCompute::MetalGpu;
    return model::ModelCompute::VulkanGpu;
}

nlohmann::json gpu_backend_diagnostics() {
    nlohmann::json devices = nlohmann::json::array();
    const auto reply = model::invoke_provider_operation("llama_cpp", "devices", "{}");
    if (reply) {
        const nlohmann::json parsed = nlohmann::json::parse(*reply, nullptr, false);
        if (parsed.is_object() && parsed.contains("devices") && parsed["devices"].is_array()) {
            devices = parsed["devices"];
        }
    }
    const std::size_t count = devices.size();
    return {
        {"compiledBackend", compiled_gpu_backend()},
        {"deviceCount", count},
        {"devices", std::move(devices)},
    };
}

std::optional<std::string> validate_model_compute(
    const model::ModelInfo& info) {
    if (info.runtime != "llama_cpp") return std::nullopt;
    const std::string compiled = compiled_gpu_backend();
    // A CPU build runs GPU models on the CPU and health reports them as degraded, like a GPU build without a GPU.
    if (compiled == "CPU") return std::nullopt;
    const auto mismatch = [&](const std::string& required) -> std::optional<std::string> {
        return "model '" + info.name + "' requires the " + required +
               " GPU backend but this build uses " + compiled;
    };
    switch (info.compute) {
        case model::ModelCompute::Cpu:
        case model::ModelCompute::Mixed:
            return std::nullopt;
        case model::ModelCompute::VulkanGpu:
            return compiled == "VULKAN" ? std::nullopt : mismatch("Vulkan");
        case model::ModelCompute::RocmGpu:
            return compiled == "HIP" ? std::nullopt : mismatch("HIP/ROCm");
        case model::ModelCompute::CudaGpu:
            return compiled == "CUDA" ? std::nullopt : mismatch("CUDA");
        case model::ModelCompute::MetalGpu:
            return compiled == "METAL" ? std::nullopt : mismatch("Metal");
    }
    return std::nullopt;
}

}
