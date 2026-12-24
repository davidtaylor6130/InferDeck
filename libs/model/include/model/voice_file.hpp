#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "foundation/result.hpp"

namespace inferdeck::model {

/// <summary>Length of the speaker row a stored voice holds.</summary>
inline constexpr std::size_t kVoiceRowSize = 1024;

/// <summary>True for "voice_" plus 32 lowercase hex digits, the only form that may reach a file path.</summary>
inline bool is_voice_id(std::string_view id)
{
    constexpr std::string_view prefix = "voice_";
    return id.size() == prefix.size() + 32 && id.starts_with(prefix) &&
           std::all_of(id.begin() + prefix.size(), id.end(), [](char value)
           {
               return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
           });
}

/// <summary>Reads and checks <c>directory/id.json</c>.</summary>
inline foundation::Result<nlohmann::json> read_voice_file(const std::filesystem::path& directory,
                                                         std::string_view id)
{
    using foundation::ErrorCode;
    constexpr std::size_t max_bytes = 256 * 1024;
    if (!is_voice_id(id)) return foundation::Err<nlohmann::json>(ErrorCode::InvalidArgument, "voice ID is invalid");
    std::ifstream input(directory / (std::string(id) + ".json"), std::ios::binary);
    if (!input) return foundation::Err<nlohmann::json>(ErrorCode::NotFound, "stored voice was not found");
    std::string text(max_bytes + 1, '\0');
    input.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<std::size_t>(input.gcount()));
    nlohmann::json voice = text.size() > max_bytes ? nlohmann::json() : nlohmann::json::parse(text, nullptr, false);
    const bool valid = voice.is_object() && voice.contains("id") && voice["id"] == std::string(id) &&
                       voice.contains("name") && voice["name"].is_string() &&
                       voice.contains("created_at") && voice["created_at"].is_number_integer() &&
                       voice.contains("row") && voice["row"].is_array() && voice["row"].size() == kVoiceRowSize &&
                       std::all_of(voice["row"].begin(), voice["row"].end(), [](const nlohmann::json& value)
                       {
                           return value.is_number() && std::isfinite(value.get<float>());
                       });
    if (!valid) return foundation::Err<nlohmann::json>(ErrorCode::InvalidArgument, "stored voice file is damaged");
    return foundation::Ok(std::move(voice));
}

/// <summary>The speaker row of a stored voice.</summary>
inline foundation::Result<std::vector<float>> read_voice_row(const std::filesystem::path& directory,
                                                             std::string_view id)
{
    const foundation::Result<nlohmann::json> voice = read_voice_file(directory, id);
    if (!voice) return foundation::Err<std::vector<float>>(voice.error().code, voice.error().message);
    return foundation::Ok((*voice).at("row").get<std::vector<float>>());
}

}
