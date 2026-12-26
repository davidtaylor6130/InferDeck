#include <catch2/catch_test_macros.hpp>

#include "gateway/gpu_backend.hpp"
#include "gateway/model_gpu.hpp"

using inferdeck::gateway::compiled_gpu_backend;
using inferdeck::gateway::gpu_backend_diagnostics;
using inferdeck::gateway::validate_model_compute;
using inferdeck::model::ModelCompute;
using inferdeck::model::ModelInfo;

namespace {

// Route tests register models without a compute, so they need the one this build accepts.
[[maybe_unused]] const bool k_default_compute_set = [] {
    if (compiled_gpu_backend() != "CPU") {
        inferdeck::model::set_default_model_compute(inferdeck::gateway::default_model_compute());
    }
    return true;
}();

ModelInfo info_with(inferdeck::model::ModelCompute compute) {
    ModelInfo info{};
    info.name = "probe";
    info.compute = compute;
    return info;
}

}

TEST_CASE("compiled backend is a known selector value") {
    const auto backend = compiled_gpu_backend();
    CHECK((backend == "VULKAN" || backend == "HIP" || backend == "CUDA" || backend == "METAL" || backend == "CPU"));
}

TEST_CASE("backend diagnostics report compiled backend and device list") {
    const auto diag = gpu_backend_diagnostics();
    CHECK(diag.at("compiledBackend").get<std::string>() == compiled_gpu_backend());
    CHECK(diag.contains("deviceCount"));
    CHECK(diag.contains("devices"));
    CHECK(diag.at("devices").is_array());
}

TEST_CASE("model compute validation matches the compiled backend") {
    const std::string backend = compiled_gpu_backend();
    const bool gpu_build = backend != "CPU";
    CHECK_FALSE(validate_model_compute(info_with(ModelCompute::Cpu)).has_value());
    CHECK_FALSE(validate_model_compute(info_with(ModelCompute::Mixed)).has_value());
    CHECK(validate_model_compute(info_with(ModelCompute::VulkanGpu)).has_value() == (gpu_build && backend != "VULKAN"));
    CHECK(validate_model_compute(info_with(ModelCompute::RocmGpu)).has_value() == (gpu_build && backend != "HIP"));
    CHECK(validate_model_compute(info_with(ModelCompute::CudaGpu)).has_value() == (gpu_build && backend != "CUDA"));
    CHECK(validate_model_compute(info_with(ModelCompute::MetalGpu)).has_value() == (gpu_build && backend != "METAL"));
}

TEST_CASE("ggml backend selection does not override another runtime", "[radiance]")
{
    ModelInfo info = info_with(ModelCompute::RocmGpu);
    info.runtime = "radiance";
    CHECK_FALSE(validate_model_compute(info).has_value());
}

TEST_CASE("profile analysis reads the card a model is pinned to")
{
    inferdeck::observability::GpuStats stats;
    stats.available = true;
    stats.vram_total_mb = 32000;
    stats.cards = {{"AMD Radeon AI PRO R9700", 5, 30000, 32000, 0, true},
                   {"NVIDIA GeForce RTX 2060 SUPER", 60, 1500, 8192, 0, true}};
    auto info = info_with(ModelCompute{});
    CHECK(inferdeck::gateway::gpu_for_model(stats, info).vram_total_mb == 32000);
    info.device = "rtx 2060";
    const auto pinned = inferdeck::gateway::gpu_for_model(stats, info);
    CHECK(pinned.vram_total_mb == 8192);
    CHECK(pinned.vram_mb == 1500);
    CHECK(pinned.utilization_pct == 60);
    info.device = "RTX 9999";
    CHECK(inferdeck::gateway::gpu_for_model(stats, info).vram_total_mb == 32000);
}
