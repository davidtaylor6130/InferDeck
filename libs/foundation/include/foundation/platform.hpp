#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "foundation/result.hpp"

/// Operating system services that the standard library lacks. platform_windows.cpp
/// and platform_posix.cpp implement them; other code should not call the OS for these.
namespace inferdeck::foundation {

struct SystemMemory {
    std::uint64_t total_bytes{};
    std::uint64_t available_bytes{};
    double used_percent{};
};

using Sha256Digest = std::array<unsigned char, 32>;

/// Display name of the operating system, for example "Windows" or "Linux".
std::string_view platform_name();

/// Folder that holds the running executable, or the current folder when it is unknown.
std::filesystem::path executable_dir();

/// Physical memory of the host, or nothing when the OS does not report it.
std::optional<SystemMemory> system_memory();

/// Cryptographically secure random bytes from the operating system.
Result<std::vector<unsigned char>> secure_random(std::size_t size);

/// SHA-256 of a short value held in memory. Use sha256_file for files.
Result<Sha256Digest> sha256(std::string_view value);

}
