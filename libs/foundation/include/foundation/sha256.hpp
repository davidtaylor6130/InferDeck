#pragma once

#include <atomic>
#include <filesystem>
#include <memory>
#include <string>

#include "foundation/result.hpp"

namespace inferdeck::foundation {

Result<std::string> sha256_file(const std::filesystem::path& path,
                                const std::shared_ptr<std::atomic<bool>>& cancelled = {});

}
