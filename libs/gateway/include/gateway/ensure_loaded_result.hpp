#pragma once

#include <string>

#include "foundation/result.hpp"

namespace inferdeck::gateway {

struct EnsureLoadedResult {
    bool ok{false};
    int status{503};
    std::string code{};
    std::string message{};
    foundation::ErrorCode error_code{foundation::ErrorCode::Unavailable};
};

}
