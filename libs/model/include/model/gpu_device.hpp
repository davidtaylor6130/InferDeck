#pragma once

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

/// <summary>Resolves the backend setting stable-diffusion.cpp receives for a model.</summary>
inline foundation::Result<std::string> vulkan_backend_for(const std::string& spec, const std::string& wanted)
{
    const auto device = find_gpu(wanted);
    if (!device) return foundation::Err<std::string>(device.error().code, device.error().message);
    return *device ? pin_vulkan_backend(spec, ggml_backend_dev_name(*device)) : spec;
}

}
