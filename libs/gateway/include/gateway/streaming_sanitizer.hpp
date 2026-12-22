#pragma once

#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/imodel.hpp"

namespace inferdeck::gateway {

class Utf8StreamBuffer {
public:
    std::string on_chunk(std::string_view chunk);
    std::string finish();

    [[nodiscard]] bool empty() const noexcept { return pending_.empty(); }

private:
    std::string pending_;
};

class InferenceDeltaUtf8Buffer {
public:
    model::InferenceDelta on_delta(const model::InferenceDelta& input);
    model::InferenceDelta finish();

private:
    struct ToolCallBuffers {
        Utf8StreamBuffer id;
        Utf8StreamBuffer type;
        Utf8StreamBuffer function_name;
        Utf8StreamBuffer function_arguments;
    };

    Utf8StreamBuffer content_;
    Utf8StreamBuffer reasoning_;
    std::map<std::size_t, ToolCallBuffers> tool_calls_;
    std::vector<inference::TokenLogprob> logprobs_;
};

} // namespace inferdeck::gateway
