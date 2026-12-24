#pragma once

#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "foundation/result.hpp"

namespace inferdeck::foundation {

/// <summary>Incremental SHA-256; finish returns lower case hex and fails if any step failed.</summary>
class Sha256 {
public:
    Sha256();
    ~Sha256();
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;
    void update(const void* data, std::size_t size);
    Result<std::string> finish();

private:
    void* algorithm_{nullptr};
    void* hash_{nullptr};
    std::vector<unsigned char> object_;
    bool ok_{false};
};

Result<std::string> sha256_file(const std::filesystem::path& path,
                                const std::shared_ptr<std::atomic<bool>>& cancelled = {});

}
