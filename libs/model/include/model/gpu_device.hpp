#pragma once

#include <cctype>
#include <cstddef>
#include <string>

#include <ggml-backend.h>

#include "foundation/result.hpp"
#include "model/gpu_name.hpp"

namespace inferdeck::model {

/// <summary>
/// Picks the graphics card a model runs on, for runtime DLLs built on ggml. Without a name this is the
/// card with the most memory, because ggml otherwise spreads a model over every card or takes the first.
/// Returns null when there is no discrete card and none was named, which keeps the runtime's own default.
/// </summary>
inline foundation::Result<ggml_backend_dev_t> find_gpu(const std::string& wanted)
{
    ggml_backend_dev_t best = nullptr;
    std::size_t best_total = 0;
    std::string found;
    for (std::size_t index = 0; index < ggml_backend_dev_count(); ++index)
    {
        ggml_backend_dev_t device = ggml_backend_dev_get(index);
        if (ggml_backend_dev_type(device) != GGML_BACKEND_DEVICE_TYPE_GPU) continue;
        const std::string name = ggml_backend_dev_description(device);
        found += (found.empty() ? "" : ", ") + name;
        if (!wanted.empty() && !gpu_name_matches(name, wanted)) continue;
        std::size_t free = 0;
        std::size_t total = 0;
        ggml_backend_dev_memory(device, &free, &total);
        if (best && total <= best_total) continue;
        best = device;
        best_total = total;
    }
    if (!best && !wanted.empty())
    {
        return foundation::Err<ggml_backend_dev_t>(foundation::ErrorCode::Unavailable,
            "no graphics card matches device \"" + wanted + "\"; found: " + (found.empty() ? "none" : found));
    }
    return best;
}

struct DiffusionPlacement
{
    std::string backend;
    std::string max_vram;
};

/// <summary>
/// Resolves the backend and memory limit settings stable-diffusion.cpp receives for a model. Its automatic
/// fit may store weights on any card, so every other card gets a limit of zero (keep 1024 GiB free). It looks
/// limits up by lower-case name before it normalises them.
/// </summary>
inline foundation::Result<DiffusionPlacement> place_diffusion_model(
    const std::string& backend, const std::string& max_vram, const std::string& wanted)
{
    const auto device = find_gpu(wanted);
    if (!device) return foundation::Err<DiffusionPlacement>(device.error().code, device.error().message);
    if (!*device) return DiffusionPlacement{backend, max_vram};
    DiffusionPlacement placement{pin_vulkan_backend(backend, ggml_backend_dev_name(*device)), max_vram};
    for (std::size_t index = 0; index < ggml_backend_dev_count(); ++index)
    {
        ggml_backend_dev_t other = ggml_backend_dev_get(index);
        const auto type = ggml_backend_dev_type(other);
        if (other == *device ||
            (type != GGML_BACKEND_DEVICE_TYPE_GPU && type != GGML_BACKEND_DEVICE_TYPE_IGPU)) continue;
        placement.max_vram += placement.max_vram.empty() ? "" : ",";
        for (const char letter : std::string(ggml_backend_dev_name(other)))
        {
            placement.max_vram += static_cast<char>(std::tolower(static_cast<unsigned char>(letter)));
        }
        placement.max_vram += "=-1024";
    }
    return placement;
}

}
