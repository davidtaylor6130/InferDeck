#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>

namespace inferdeck::model {

/// <summary>True when `wanted` appears in a graphics card's name, ignoring case. The gateway's memory
/// accounting and the runtimes both use this, so a model is counted on the card it is loaded on.</summary>
inline bool gpu_name_matches(std::string_view name, std::string_view wanted)
{
    const auto same = [](unsigned char left, unsigned char right)
    {
        return std::tolower(left) == std::tolower(right);
    };
    return !wanted.empty() && !std::ranges::search(name, wanted, same).empty();
}

/// <summary>Replaces each Vulkan device in a stable-diffusion.cpp backend setting, such as
/// "diffusion=vulkan0,te=cpu", with the chosen card. A setting that names modules also gets the card as
/// its default, because stable-diffusion.cpp runs unnamed modules on the first card.</summary>
inline std::string pin_vulkan_backend(const std::string& spec, const std::string& device_name)
{
    constexpr std::string_view vulkan = "vulkan";
    std::string pinned = spec.contains('=') ? device_name + "," : "";
    std::size_t position = 0;
    while (true)
    {
        const std::size_t match = spec.find(vulkan, position);
        if (match == std::string::npos) return pinned + spec.substr(position);
        pinned += spec.substr(position, match - position) + device_name;
        position = match + vulkan.size();
        while (position < spec.size() && std::isdigit(static_cast<unsigned char>(spec[position]))) ++position;
    }
}

}
