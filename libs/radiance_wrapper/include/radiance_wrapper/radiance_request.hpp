#pragma once

#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "model/imodel.hpp"

namespace inferdeck::radiance_wrapper {

/// <summary>Engine options for a model: typed settings first, then the free-form `options` artifact.</summary>
foundation::Result<std::vector<std::string>> engine_options(const model::ModelInfo& info);

struct WireRequest {
    std::string path;
    std::string body;
};

/// <summary>The streamed OpenAI-schema request the engine's own server layer reads.</summary>
foundation::Result<WireRequest> to_wire(const model::ModelInfo& info, const model::InferenceRequest& request);

/// <summary>Turns the engine's SSE stream into deltas and a final result.</summary>
class StreamReader {
public:
    /// <summary>Feeds bytes; calls `callback` for each delta. False once the callback declined one.</summary>
    bool feed(std::string_view bytes, const model::IModel::TokenCallback& callback,
              inference::RequestProgress* progress);
    /// <summary>The result, or the error body, once the engine has returned `status`.</summary>
    foundation::Result<model::InferenceResult> finish(int status);

private:
    bool event(std::string_view data, const model::IModel::TokenCallback& callback,
               inference::RequestProgress* progress);

    std::string pending_;
    std::string raw_;
    std::string error_;
    std::string error_code_;
    bool streamed_{false};
    bool done_{false};
    model::InferenceResult result_;
    std::map<std::size_t, model::ToolCall> calls_;
};

}
