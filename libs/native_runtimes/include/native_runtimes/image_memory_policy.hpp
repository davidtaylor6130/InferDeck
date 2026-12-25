#pragma once

#include <string>
#include <string_view>

namespace inferdeck::native_runtimes {

constexpr int image_vae_tile_size(int width, int height) noexcept {
    return width > 512 || height > 512 ? 256 : 0;
}

/// Model profiles name Vulkan as the GPU backend. This returns the same assignment with the backend this
/// build contains, so one profile works everywhere. "cpu" and explicit device names stay as they are.
inline std::string diffusion_backend(std::string assignment) {
#ifdef INFERDECK_COMPILED_GPU_BACKEND
    constexpr std::string_view compiled = INFERDECK_COMPILED_GPU_BACKEND;
    const std::string_view backend = compiled == "CPU" ? "cpu" : compiled == "METAL" ? "metal"
        : compiled == "CUDA" ? "cuda" : "";
    for (const std::string_view name : {"vulkan0", "vulkan"}) {
        for (std::size_t at; !backend.empty() && (at = assignment.find(name)) != std::string::npos;) {
            assignment.replace(at, name.size(), backend);
        }
    }
#endif
    return assignment;
}

constexpr bool image_use_direct_convolution(std::string_view backend) noexcept {
    return backend == "vulkan";
}

}
