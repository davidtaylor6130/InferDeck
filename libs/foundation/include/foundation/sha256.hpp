#pragma once

#include <array>
#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "foundation/result.hpp"

namespace inferdeck::foundation {

using Sha256Digest = std::array<unsigned char, 32>;

/// <summary>Incremental SHA-256; finish returns lower case hex and fails if any step failed.
/// platform_windows.cpp and platform_posix.cpp implement all members except finish.</summary>
class Sha256 {
public:
    Sha256();
    ~Sha256();
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;
    void update(const void* data, std::size_t size);
    Result<Sha256Digest> digest();
    Result<std::string> finish();

private:
    void* algorithm_{nullptr};
    void* hash_{nullptr};
    std::vector<unsigned char> object_;
    bool ok_{false};
};

/// SHA-256 of a short value held in memory.
Result<Sha256Digest> sha256(std::string_view value);

Result<std::string> sha256_file(const std::filesystem::path& path,
                                const std::shared_ptr<std::atomic<bool>>& cancelled = {});

}
