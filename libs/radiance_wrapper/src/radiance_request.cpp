#include "radiance_wrapper/radiance_request.hpp"

#include <algorithm>
#include <cstddef>
#include <sstream>

#include <nlohmann/json.hpp>

namespace inferdeck::radiance_wrapper {

namespace {

using foundation::Err;
using foundation::ErrorCode;
using nlohmann::json;

std::string base64(const std::vector<std::byte>& bytes)
{
    static constexpr char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < bytes.size(); i += 3)
    {
        const std::size_t left = bytes.size() - i;
        const auto at = [&](std::size_t k) { return k < left ? std::to_integer<unsigned>(bytes[i + k]) : 0u; };
        const unsigned word = at(0) << 16 | at(1) << 8 | at(2);
        out += digits[word >> 18];
        out += digits[word >> 12 & 63];
        out += left > 1 ? digits[word >> 6 & 63] : '=';
        out += left > 2 ? digits[word & 63] : '=';
    }
    return out;
}

const char* role_name(inference::MessageRole role)
{
    switch (role)
    {
        case inference::MessageRole::Developer:
        case inference::MessageRole::System: return "system";
        case inference::MessageRole::Assistant: return "assistant";
        case inference::MessageRole::Tool:
        case inference::MessageRole::Function: return "tool";
        case inference::MessageRole::User: break;
    }
    return "user";
}

foundation::Result<json> message_json(const inference::Message& message)
{
    json out{{"role", role_name(message.role)}};
    json parts = json::array();
    std::string text;
    bool media = false;
    for (const inference::Content& content : message.content)
    {
        if (const auto* value = std::get_if<inference::TextContent>(&content))
        {
            text += value->text;
            parts.push_back({{"type", "text"}, {"text", value->text}});
        }
        else if (const auto* image = std::get_if<inference::ImageContent>(&content))
        {
            media = true;
            parts.push_back({{"type", "image_url"},
                             {"image_url", {{"url", "data:" + (image->media_type.empty() ? "image/png" : image->media_type) +
                                                        ";base64," + base64(image->bytes)}}}});
        }
        else
        {
            return Err<json>(ErrorCode::InvalidArgument, "radiance: audio input is not supported");
        }
    }
    if (media) out["content"] = std::move(parts);
    else if (text.empty() && !message.tool_calls.empty()) out["content"] = nullptr;
    else out["content"] = std::move(text);
    if (!message.reasoning.empty()) out["reasoning_content"] = message.reasoning;
    if (!message.tool_call_id.empty()) out["tool_call_id"] = message.tool_call_id;
    if (!message.name.empty()) out["name"] = message.name;
    for (const inference::FunctionCall& call : message.tool_calls)
    {
        out["tool_calls"].push_back({{"id", call.id}, {"type", "function"},
                                     {"function", {{"name", call.name}, {"arguments", call.arguments}}}});
    }
    return out;
}

foundation::Result<void> add_reasoning(json& body, const model::ModelInfo& info, const model::InferenceRequest& request)
{
    const model::ReasoningConfig& config = info.reasoning;
    std::string effort = request.reasoning_effort.value_or(config.supported ? config.default_effort : std::string{});
    if (request.reasoning_effort && !config.supported)
    {
        return Err<void>(ErrorCode::InvalidArgument, "model does not support reasoning effort: " + info.name);
    }
    if (const auto alias = config.aliases.find(effort); alias != config.aliases.end()) effort = alias->second;
    if (request.enable_reasoning == false || effort == "none")
    {
        if (effort == "none" && !config.none_disables)
        {
            return Err<void>(ErrorCode::InvalidArgument,
                             "reasoning effort 'none' is not supported by model: " + info.name);
        }
        body["chat_template_kwargs"] = {{"enable_thinking", false}};
        return foundation::Ok();
    }
    if (request.enable_reasoning) body["chat_template_kwargs"]["enable_thinking"] = true;
    if (effort.empty()) return foundation::Ok();
    if (std::find(config.efforts.begin(), config.efforts.end(), effort) == config.efforts.end())
    {
        return Err<void>(ErrorCode::InvalidArgument,
                         "unsupported reasoning effort '" + effort + "' for model: " + info.name);
    }
    body["chat_template_kwargs"]["reasoning_effort"] = effort;
    return foundation::Ok();
}

std::string text_of(const json& object, const char* key)
{
    const auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

template <class T>
T number_of(const json& object, const char* key)
{
    const auto it = object.find(key);
    return it != object.end() && it->is_number() ? it->get<T>() : T{};
}

json object_of(const json& object, const char* key)
{
    const auto it = object.find(key);
    return it != object.end() && it->is_object() ? *it : json::object();
}

}

foundation::Result<std::vector<std::string>> engine_options(const model::ModelInfo& info)
{
    const auto model = info.artifacts.find("model");
    if (model == info.artifacts.end() || model->second.empty())
    {
        return Err<std::vector<std::string>>(ErrorCode::InvalidArgument, "radiance: artifact 'model' (a .rad file) is required");
    }
    const bool drafts = info.mtp_enabled || !info.speculative_type.empty();
    std::vector<std::string> out{"--model", model->second,
                                 "--max-num-seqs", std::to_string(info.n_slots),
                                 "--max-model-len", std::to_string(info.context_size),
                                 "--num-speculative-tokens", std::to_string(drafts ? info.mtp_draft_tokens : 0)};
    if (const auto dtype = info.artifacts.find("kv_cache_dtype"); dtype != info.artifacts.end())
    {
        out.insert(out.end(), {"--kv-cache-dtype", dtype->second});
    }
    if (const auto options = info.artifacts.find("options"); options != info.artifacts.end())
    {
        std::istringstream words(options->second);
        for (std::string word; words >> word;) out.push_back(word);
    }
    return out;
}

foundation::Result<WireRequest> to_wire(const model::ModelInfo& info, const model::InferenceRequest& request)
{
    json body{{"stream", true}, {"stream_options", {{"include_usage", true}}}, {"return_progress", true}};

    const inference::Sampling& asked = request.sampling;
    const model::SamplingConfig& defaults = info.sampling;
    body["temperature"] = asked.temperature.value_or(defaults.temperature);
    body["top_p"] = asked.top_p.value_or(defaults.top_p);
    body["top_k"] = asked.top_k.value_or(defaults.top_k);
    body["min_p"] = asked.min_p.value_or(defaults.min_p);
    body["repeat_penalty"] = asked.repeat_penalty.value_or(defaults.repeat_penalty);
    body["repeat_last_n"] = asked.repeat_last_n.value_or(defaults.repeat_last_n);
    if (asked.frequency_penalty) body["frequency_penalty"] = *asked.frequency_penalty;
    if (asked.presence_penalty) body["presence_penalty"] = *asked.presence_penalty;
    if (asked.seed >= 0) body["seed"] = asked.seed;
    if (!asked.logit_bias.empty() || asked.mirostat.value_or(0) != 0 || asked.tfs_z.value_or(1.0f) != 1.0f)
    {
        return Err<WireRequest>(ErrorCode::InvalidArgument,
                                "radiance does not support logit_bias, mirostat or tfs_z");
    }
    if (!request.stop.empty()) body["stop"] = request.stop;
    if (request.max_output_tokens > 0) body["max_tokens"] = request.max_output_tokens;

    if (request.messages.empty())
    {
        body["prompt"] = request.prompt;
        if (request.logprobs) body["logprobs"] = request.top_logprobs;
        return WireRequest{"/v1/completions", body.dump()};
    }

    body["messages"] = json::array();
    for (const inference::Message& message : request.messages)
    {
        auto converted = message_json(message);
        if (!converted) return std::unexpected(converted.error());
        body["messages"].push_back(std::move(*converted));
    }
    if (!request.add_generation_prompt) body["add_generation_prompt"] = false;
    if (request.logprobs)
    {
        body["logprobs"] = true;
        body["top_logprobs"] = request.top_logprobs;
    }
    if (!request.tools.empty())
    {
        for (const inference::FunctionTool& tool : request.tools)
        {
            json parameters = json::parse(tool.parameters_schema, nullptr, false);
            if (parameters.is_discarded())
            {
                return Err<WireRequest>(ErrorCode::InvalidArgument, "tool '" + tool.name + "' has an invalid parameters schema");
            }
            body["tools"].push_back({{"type", "function"},
                                     {"function", {{"name", tool.name}, {"description", tool.description},
                                                   {"parameters", std::move(parameters)}}}});
        }
        switch (request.tool_choice.kind)
        {
            case inference::ToolChoiceKind::Auto: body["tool_choice"] = "auto"; break;
            case inference::ToolChoiceKind::None: body["tool_choice"] = "none"; break;
            case inference::ToolChoiceKind::Required: body["tool_choice"] = "required"; break;
            case inference::ToolChoiceKind::Function:
                body["tool_choice"] = {{"type", "function"}, {"function", {{"name", request.tool_choice.function_name}}}};
                break;
        }
        body["parallel_tool_calls"] = request.parallel_tool_calls;
    }
    switch (request.output.kind)
    {
        case inference::StructuredOutputKind::Text: break;
        case inference::StructuredOutputKind::JsonObject:
            body["response_format"] = {{"type", "json_object"}};
            break;
        case inference::StructuredOutputKind::JsonSchema:
        {
            json schema = json::parse(request.output.schema, nullptr, false);
            if (schema.is_discarded()) return Err<WireRequest>(ErrorCode::InvalidArgument, "invalid JSON schema");
            body["response_format"] = {{"type", "json_schema"},
                                       {"json_schema", {{"name", request.output.name.empty() ? "response" : request.output.name},
                                                        {"strict", request.output.strict}, {"schema", std::move(schema)}}}};
            break;
        }
        case inference::StructuredOutputKind::Grammar: body["grammar"] = request.output.schema; break;
    }
    if (auto reasoning = add_reasoning(body, info, request); !reasoning)
    {
        return std::unexpected(reasoning.error());
    }
    return WireRequest{"/v1/chat/completions", body.dump(-1, ' ', false, json::error_handler_t::replace)};
}

bool StreamReader::feed(std::string_view bytes, const model::IModel::TokenCallback& callback,
                        inference::RequestProgress* progress)
{
    if (!streamed_ && raw_.size() < 65536) raw_.append(bytes);
    pending_.append(bytes);
    std::size_t start = 0;
    bool keep = true;
    for (std::size_t end; keep && (end = pending_.find('\n', start)) != std::string::npos; start = end + 1)
    {
        std::string_view line(pending_.data() + start, end - start);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (!line.starts_with("data:")) continue;
        line.remove_prefix(5);
        if (line.starts_with(' ')) line.remove_prefix(1);
        streamed_ = true;
        if (line == "[DONE]") done_ = true;
        else keep = event(line, callback, progress);
    }
    pending_.erase(0, start);
    return keep;
}

bool StreamReader::event(std::string_view data, const model::IModel::TokenCallback& callback,
                         inference::RequestProgress* progress)
{
    const json chunk = json::parse(data, nullptr, false);
    if (!chunk.is_object())
    {
        error_ = "radiance sent a malformed stream event";
        return true;
    }
    if (const auto it = chunk.find("error"); it != chunk.end())
    {
        error_ = it->is_object() ? text_of(*it, "message") : it->dump();
        error_code_ = it->is_object() ? text_of(*it, "code") : std::string{};
        return true;
    }
    if (const json read = object_of(chunk, "prompt_progress"); progress && !read.empty())
    {
        progress->phase.store(2);
        progress->prompt_tokens.store(number_of<int>(read, "total"));
        progress->processed_tokens.store(number_of<int>(read, "processed"));
        progress->cached_tokens.store(number_of<int>(read, "cache"));
    }
    if (const json usage = object_of(chunk, "usage"); !usage.empty())
    {
        result_.prompt_tokens = number_of<int>(usage, "prompt_tokens");
        result_.completion_tokens = number_of<int>(usage, "completion_tokens");
        result_.cached_prompt_tokens = number_of<int>(object_of(usage, "prompt_tokens_details"), "cached_tokens");
        result_.reasoning_tokens = number_of<int>(object_of(usage, "completion_tokens_details"), "reasoning_tokens");
    }
    if (const json timings = object_of(chunk, "timings"); !timings.empty())
    {
        result_.prompt_duration_ms = number_of<float>(timings, "prompt_ms");
        result_.generation_duration_ms = number_of<float>(timings, "predicted_ms");
        result_.tokens_per_second = number_of<float>(timings, "predicted_per_second");
        result_.mtp_drafted_tokens = number_of<int>(timings, "draft_n");
        result_.mtp_accepted_tokens = number_of<int>(timings, "draft_n_accepted");
    }
    const auto choices = chunk.find("choices");
    if (choices == chunk.end() || !choices->is_array() || choices->empty() || !choices->front().is_object()) return true;
    const json& choice = choices->front();
    if (const std::string reason = text_of(choice, "finish_reason"); !reason.empty()) result_.finish_reason = reason;

    const json message = object_of(choice, "delta");
    model::InferenceDelta delta;
    delta.content = text_of(message, "content") + text_of(choice, "text");
    delta.reasoning_text = text_of(message, "reasoning_content");
    if (const auto calls = message.find("tool_calls"); calls != message.end() && calls->is_array())
    {
        for (const json& call : *calls)
        {
            const json function = object_of(call, "function");
            model::ToolCallDelta tool;
            tool.index = number_of<std::size_t>(call, "index");
            tool.id = text_of(call, "id");
            tool.type = text_of(call, "type");
            tool.function_name = text_of(function, "name");
            tool.function_arguments = text_of(function, "arguments");
            model::ToolCall& whole = calls_[tool.index];
            if (!tool.id.empty()) whole.id = tool.id;
            if (!tool.type.empty()) whole.type = tool.type;
            whole.function_name += tool.function_name;
            whole.function_arguments += tool.function_arguments;
            delta.tool_calls.push_back(std::move(tool));
        }
    }
    if (const json logprobs = object_of(choice, "logprobs"); logprobs.contains("content") && logprobs["content"].is_array())
    {
        const auto bytes = [](const json& item)
        {
            const auto it = item.find("bytes");
            return it != item.end() && it->is_array() ? it->get<std::vector<std::uint8_t>>() : std::vector<std::uint8_t>{};
        };
        for (const json& item : logprobs["content"])
        {
            inference::TokenLogprob token{text_of(item, "token"), number_of<float>(item, "logprob"), bytes(item), {}};
            for (const json& top : item.value("top_logprobs", json::array()))
            {
                token.top_logprobs.push_back({text_of(top, "token"), number_of<float>(top, "logprob"), bytes(top)});
            }
            delta.logprobs.push_back(std::move(token));
        }
    }
    if (delta.content.empty() && delta.reasoning_text.empty() && delta.tool_calls.empty() && delta.logprobs.empty())
    {
        return true;
    }
    if (progress) progress->phase.store(3);
    result_.text += delta.content;
    result_.reasoning_text += delta.reasoning_text;
    result_.logprobs.insert(result_.logprobs.end(), delta.logprobs.begin(), delta.logprobs.end());
    return callback(delta);
}

foundation::Result<model::InferenceResult> StreamReader::finish(int status)
{
    if (!streamed_ && status != 200)
    {
        const json body = json::parse(raw_, nullptr, false);
        const json error = body.is_object() ? object_of(body, "error") : json::object();
        error_ = text_of(error, "message");
        error_code_ = text_of(error, "code");
        if (error_.empty()) error_ = "radiance answered with status " + std::to_string(status);
    }
    if (!error_.empty())
    {
        ErrorCode code = ErrorCode::Unavailable;
        if (error_code_ == "context_length_exceeded") code = ErrorCode::ContextLengthExceeded;
        else if (status >= 400 && status < 500 && status != 429) code = ErrorCode::InvalidArgument;
        return Err<model::InferenceResult>(code, error_);
    }
    if (!done_) return Err<model::InferenceResult>(ErrorCode::Unavailable, "radiance ended the stream early");
    for (auto& [index, call] : calls_) result_.tool_calls.push_back(std::move(call));
    return std::move(result_);
}

}
