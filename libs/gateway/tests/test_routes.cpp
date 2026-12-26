#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include "foundation/result.hpp"
#include "gateway/auth.hpp"
#include "gateway/cors.hpp"
#include "gateway/generation_session.hpp"
#include "gateway/health_json.hpp"
#include "gateway/openai_routes.hpp"
#include "gateway/media_routes.hpp"
#include "gateway/model_store.hpp"
#include "gateway/openai_adapter.hpp"
#include "gateway/openai_error.hpp"
#include "gateway/route_manifest.hpp"
#include "gateway/responses_adapter.hpp"
#include "gateway/routes.hpp"
#include "httplib.h"
#include "model/backend_coordinator.hpp"
#include "model/imodel.hpp"
#include "model/model_registry.hpp"
#include "observability/metrics.hpp"
#include "observability/stats_db.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <nlohmann/json.hpp>
#include <thread>
#include <tuple>
#include <type_traits>

using namespace inferdeck;
using namespace inferdeck::model;
using namespace inferdeck::gateway;

using inferdeck::foundation::ErrorCode;
using inferdeck::foundation::Ok;
using inferdeck::foundation::Result;

namespace {

const nlohmann::json& openai_schema_snapshots() {
    static const nlohmann::json snapshots = [] {
        const auto path = std::filesystem::path(INFERDECK_SOURCE_DIR) /
            "tests/fixtures/openai_schema_snapshots.json";
        std::ifstream input(path, std::ios::binary);
        if (!input.good()) throw std::runtime_error("cannot read OpenAI schema snapshots");
        return nlohmann::json::parse(input);
    }();
    return snapshots;
}

nlohmann::json object_keys(const nlohmann::json& value) {
    nlohmann::json keys = nlohmann::json::array();
    for (const auto& item : value.items()) keys.push_back(item.key());
    return keys;
}

void check_schema(const nlohmann::json& value, const char* snapshot) {
    REQUIRE(value.is_object());
    CHECK(object_keys(value) == openai_schema_snapshots().at(snapshot));
}

}

TEST_CASE("OpenAI error mapping is centralized and typed",
          "[routes][errors]") {
    const auto context = map_openai_error(
        ErrorCode::ContextLengthExceeded, "messages");
    CHECK(context.status == 400);
    CHECK(context.type == "invalid_request_error");
    CHECK(context.code == "context_length_exceeded");
    CHECK(context.parameter == "messages");
    CHECK(map_openai_error(ErrorCode::NotFound).status == 404);
    CHECK(map_openai_error(ErrorCode::Unavailable).status == 503);
    CHECK(map_openai_error(ErrorCode::Timeout).status == 504);
}

TEST_CASE("OpenAI adapter produces canonical multimodal and tool inputs",
          "[routes][adapter]") {
    const nlohmann::json body = {
        {"model", "adapter-model"},
        {"messages", nlohmann::json::array({
            {{"role", "developer"}, {"content", "policy"}},
            {{"role", "user"},
             {"content", nlohmann::json::array({
                 {{"type", "text"}, {"text", "describe"}},
                 {{"type", "image_url"},
                  {"image_url", {{"url", "data:image/png;base64,AQID"},
                                 {"detail", "high"}}}}
             })}}
        })},
        {"tools", nlohmann::json::array({
            {{"type", "function"},
             {"function", {{"name", "lookup"}, {"description", "find"}}}}
        })},
        {"frequency_penalty", 1.2},
        {"presence_penalty", -0.4}
    };

    const auto parsed = parse_openai_chat_request(body, false);
    REQUIRE(parsed);
    REQUIRE(parsed->messages.size() == 2);
    CHECK(parsed->messages[0].role == inference::MessageRole::Developer);
    REQUIRE(parsed->messages[1].content.size() == 2);
    const auto* text =
        std::get_if<inference::TextContent>(&parsed->messages[1].content[0]);
    REQUIRE(text != nullptr);
    CHECK(text->text == "describe");
    const auto* image =
        std::get_if<inference::ImageContent>(&parsed->messages[1].content[1]);
    REQUIRE(image != nullptr);
    CHECK(image->media_type == "image/png");
    CHECK(image->detail == "high");
    REQUIRE(image->bytes.size() == 3);
    CHECK(std::to_integer<unsigned char>(image->bytes[0]) == 1);
    CHECK(std::to_integer<unsigned char>(image->bytes[1]) == 2);
    CHECK(std::to_integer<unsigned char>(image->bytes[2]) == 3);
    REQUIRE(parsed->tools.size() == 1);
    CHECK(parsed->tools[0].parameters_schema == "{}");
    REQUIRE(parsed->sampling.frequency_penalty.has_value());
    CHECK(*parsed->sampling.frequency_penalty == 1.2f);
    REQUIRE(parsed->sampling.presence_penalty.has_value());
    CHECK(*parsed->sampling.presence_penalty == -0.4f);
}

TEST_CASE("OpenAI adapter rejects malformed image base64",
          "[routes][adapter][validation]") {
    for (const std::string encoded : {"A===", "AA==junk", "AB==", "AAB="}) {
        const nlohmann::json body = {
            {"messages", nlohmann::json::array({
                {{"role", "user"},
                 {"content", nlohmann::json::array({
                     {{"type", "image_url"},
                      {"image_url", "data:image/png;base64," + encoded}}
                 })}}
            })}
        };
        INFO(encoded);
        CHECK_FALSE(parse_openai_chat_request(body, false));
    }
}

TEST_CASE("OpenAI adapter validates standard penalty ranges",
          "[routes][adapter][validation]") {
    const auto request_with = [](const char* field,
                                 const nlohmann::json& value) {
        nlohmann::json body{
            {"model", "adapter-model"},
            {"messages", nlohmann::json::array({
                {{"role", "user"}, {"content", "test"}}
            })}
        };
        body[field] = value;
        return body;
    };
    CHECK(parse_openai_chat_request(
        request_with("frequency_penalty", -2.0), false));
    CHECK(parse_openai_chat_request(
        request_with("frequency_penalty", 2.0), false));
    CHECK(parse_openai_chat_request(
        request_with("presence_penalty", -2.0), false));
    CHECK(parse_openai_chat_request(
        request_with("presence_penalty", 2.0), false));
    CHECK_FALSE(parse_openai_chat_request(
        request_with("frequency_penalty", -2.01), false));
    CHECK_FALSE(parse_openai_chat_request(
        request_with("frequency_penalty", 2.01), false));
    CHECK_FALSE(parse_openai_chat_request(
        request_with("presence_penalty", "high"), false));
}

TEST_CASE("OpenAI adapter validates assistant tool call type",
          "[routes][adapter][validation]") {
    const auto request_with = [](const nlohmann::json& tool_call) {
        return nlohmann::json{
            {"model", "adapter-model"},
            {"messages", nlohmann::json::array({
                {{"role", "assistant"},
                 {"content", nullptr},
                 {"tool_calls", nlohmann::json::array({tool_call})}}
            })}
        };
    };
    const nlohmann::json function = {
        {"id", "call_1"},
        {"function", {{"name", "lookup"}, {"arguments", "{}"}}}
    };
    CHECK_FALSE(parse_openai_chat_request(request_with(function), false));
    auto unsupported = function;
    unsupported["type"] = "custom";
    CHECK_FALSE(parse_openai_chat_request(request_with(unsupported), false));
    auto valid = function;
    valid["type"] = "function";
    CHECK(parse_openai_chat_request(request_with(valid), false));
}

TEST_CASE("Responses adapter builds canonical messages directly",
          "[routes][responses][adapter]") {
    const auto parsed = parse_openai_responses_request(nlohmann::json{
        {"model", "test-model"},
        {"instructions", "top-level policy"},
        {"input", nlohmann::json::array({
            {{"type", "message"}, {"role", "developer"},
             {"content", "item policy"}},
            {{"type", "function_call"}, {"call_id", "call_1"},
             {"name", "lookup"}, {"arguments", "{}"}},
            {{"type", "function_call_output"}, {"call_id", "call_1"},
             {"output", nlohmann::json::array({
                 {{"type", "input_text"}, {"text", "result"}},
             })}},
        })},
        {"store", false},
        {"background", false},
        {"conversation", nullptr},
        {"previous_response_id", nullptr},
        {"include", nlohmann::json::array()},
        {"truncation", "disabled"},
        {"service_tier", "default"},
        {"prompt_cache_key", nullptr},
    }, false);
    REQUIRE(parsed);
    CHECK(parsed->requested_model == "test-model");
    REQUIRE(parsed->generation.messages.size() == 4);
    CHECK(parsed->generation.messages[0].role ==
          inference::MessageRole::Developer);
    CHECK(parsed->generation.messages[1].role ==
          inference::MessageRole::Developer);
    CHECK(parsed->generation.messages[2].role ==
          inference::MessageRole::Assistant);
    REQUIRE(parsed->generation.messages[2].tool_calls.size() == 1);
    CHECK(parsed->generation.messages[2].tool_calls[0].id == "call_1");
    CHECK(parsed->generation.messages[3].role ==
          inference::MessageRole::Tool);
    CHECK(parsed->generation.messages[3].tool_call_id == "call_1");
    const auto* output = std::get_if<inference::TextContent>(
        &parsed->generation.messages[3].content[0]);
    REQUIRE(output);
    CHECK(output->text == "result");
}

TEST_CASE("Responses route contains no Chat translation shim",
          "[routes][responses][dependency]") {
    const auto path = std::filesystem::path(INFERDECK_SOURCE_DIR) /
        "libs/gateway/src/openai_routes.cpp";
    std::ifstream input(path, std::ios::binary);
    REQUIRE(input.good());
    const std::string source{
        std::istreambuf_iterator<char>{input},
        std::istreambuf_iterator<char>{}};
    CHECK(source.find("responses_to_chat") == std::string::npos);
    CHECK(source.find("chat_body") == std::string::npos);
    CHECK(source.find("parse_openai_chat_request") == std::string::npos);
}

TEST_CASE("Derivative OpenAI adapter preserves reasoning toggle",
          "[routes][adapter][reasoning]") {
    const nlohmann::json body = {
        {"model", "adapter-model"},
        {"messages", nlohmann::json::array({
            {{"role", "user"}, {"content", "answer"}}
        })},
        {"chat_template_kwargs", {{"enable_thinking", false}}}
    };
    const auto derivative = parse_openai_chat_request(body, true);
    REQUIRE(derivative);
    REQUIRE(derivative->enable_reasoning.has_value());
    CHECK_FALSE(*derivative->enable_reasoning);
    const auto strict = parse_openai_chat_request(body, false);
    REQUIRE(strict);
    CHECK_FALSE(strict->enable_reasoning.has_value());
}

TEST_CASE("OpenAI adapter matches the canonical golden fixture",
          "[routes][adapter][golden]") {
    const auto path = std::filesystem::path(INFERDECK_SOURCE_DIR) /
        "tests/fixtures/openai_adapter_golden.json";
    std::ifstream input(path, std::ios::binary);
    REQUIRE(input.good());
    const auto fixture = nlohmann::json::parse(input);
    const auto parsed = parse_openai_chat_request(fixture["chat_request"], false);
    REQUIRE(parsed);
    const auto role_name = [](inference::MessageRole role) {
        if (role == inference::MessageRole::Developer) return "developer";
        if (role == inference::MessageRole::System) return "system";
        if (role == inference::MessageRole::Assistant) return "assistant";
        if (role == inference::MessageRole::Tool) return "tool";
        return "user";
    };
    nlohmann::json actual;
    actual["roles"] = nlohmann::json::array();
    actual["texts"] = nlohmann::json::array();
    for (const auto& message : parsed->messages) {
        actual["roles"].push_back(role_name(message.role));
        const auto* text = std::get_if<inference::TextContent>(&message.content[0]);
        REQUIRE(text);
        actual["texts"].push_back(text->text);
    }
    actual["max_output_tokens"] = parsed->max_output_tokens;
    const auto snapshot_float = [](float value) {
        return std::round(static_cast<double>(value) * 1'000'000.0) /
               1'000'000.0;
    };
    actual["temperature"] = snapshot_float(*parsed->sampling.temperature);
    actual["top_p"] = snapshot_float(*parsed->sampling.top_p);
    actual["tool_name"] = parsed->tools[0].name;
    actual["tool_schema"] = parsed->tools[0].parameters_schema;
    actual["tool_choice"] = parsed->tool_choice.function_name;
    actual["output_kind"] = "json_schema";
    actual["output_name"] = parsed->output.name;
    actual["output_strict"] = parsed->output.strict;
    CHECK(actual == fixture["canonical"]);
}

namespace {

class IModelMock : public IModel, public IEmbeddingBackend, public IImageBackend,
                   public IAudioGenerationBackend, public IVideoBackend, public ISpeechBackend,
                   public ITranscriptionBackend, public IDecisionBackend {
public:
    DecisionRequest last_decision_request;

    // Gives the first option 0.7 and splits the rest evenly, so answers are predictable.
    Result<DecisionResult> decide(int, const DecisionRequest& request,
                                  const std::function<bool()>& = {}) override {
        last_decision_request = request;
        DecisionResult result;
        result.input_tokens = 42;
        for (const auto& question : request.questions) {
            const std::size_t count = question.kind == DecisionKind::Predicate ? 2 : question.options.size();
            std::vector<double> probabilities(count, 0.3 / static_cast<double>(count - 1));
            probabilities[0] = 0.7;
            result.answers.push_back({std::move(probabilities)});
        }
        return Ok(std::move(result));
    }

    ModelInfo model_info{};
    std::atomic<bool> loaded{false};
    std::atomic<int> vram_mb{4096};
    std::atomic<int> max_slots{2};
    std::atomic<int> load_delay_ms{0};
    std::atomic<bool> load_started{false};
    std::atomic<bool> load_should_fail{false};
    std::atomic<bool> block_until_cancel{false};
    std::atomic<bool> block_nonstream_until_cancel{false};
    std::atomic<int> nonstream_started{0};
    std::atomic<bool> nonstream_saw_cancel{false};
    std::atomic<bool> block_media_until_cancel{false};
    std::atomic<bool> video_should_fail{false};
    std::atomic<bool> video_output_too_large{false};
    std::atomic<bool> video_output_mp4{false};
    std::atomic<bool> split_utf8{false};
    std::atomic<bool> context_error{false};
    std::atomic<bool> length_stop{false};
    std::atomic<bool> empty_stream{false};
    std::atomic<bool> cancel_with_progress{false};
    std::atomic<bool> speech_fail_after_chunks{false};
    std::atomic<int> last_max_tokens{0};
    std::atomic<int> stream_delta_count{0};
    std::atomic<int> stream_deltas_emitted{0};
    std::atomic<int> speech_chunk_count{0};
    std::atomic<int> speech_chunks_emitted{0};
    std::atomic<bool> speech_should_fail{false};
    std::atomic<bool> speech_should_be_empty{false};
    std::atomic<bool> speech_should_cancel{false};
    std::atomic<bool> transcription_should_cancel{false};
    std::atomic<int> transcription_delay_ms{0};
    std::string transcription_text{"test transcript"};
    std::vector<int> busy_slots;
    mutable std::mutex mtx;
    InferenceRequest last_request;
    ChatTemplateMeta chat_meta_{};

    explicit IModelMock(ModelInfo info) : model_info(std::move(info)) {
        busy_slots.assign(max_slots.load(), 0);
    }

    const ModelInfo& info() const override { return model_info; }
    const ChatTemplateMeta& chat_template_meta() const override { return chat_meta_; }

    Result<void> load() override {
        load_started.store(true);
        const int delay = load_delay_ms.load();
        if (delay > 0) std::this_thread::sleep_for(std::chrono::milliseconds{delay});
        if (load_should_fail.load()) {
            return inferdeck::foundation::Err<void>(
                ErrorCode::Internal, "mock load failed");
        }
        loaded.store(true);
        return Ok();
    }
    Result<void> unload() override {
        loaded.store(false);
        std::lock_guard<std::mutex> lock(mtx);
        std::fill(busy_slots.begin(), busy_slots.end(), 0);
        return Ok();
    }
    bool is_loaded() const override { return loaded.load(); }
    int vram_usage_mb() const override { return vram_mb.load(); }
    int n_slots() const override { return max_slots.load(); }

    int n_free_slots() const override {
        std::lock_guard<std::mutex> lock(mtx);
        int busy = 0;
        for (int b : busy_slots) if (b) ++busy;
        return max_slots.load() - busy;
    }

    Result<int> acquire_slot() override {
        std::lock_guard<std::mutex> lock(mtx);
        for (int i = 0; i < static_cast<int>(busy_slots.size()); ++i) {
            if (busy_slots[i] == 0) {
                busy_slots[i] = 1;
                return Ok(i);
            }
        }
        return inferdeck::foundation::Err<int>(ErrorCode::Unavailable, "no free slots");
    }

    Result<void> release_slot(int slot_id) override {
        std::lock_guard<std::mutex> lock(mtx);
        if (slot_id < 0 || slot_id >= static_cast<int>(busy_slots.size())) {
            return inferdeck::foundation::Err<void>(ErrorCode::InvalidArgument, "bad slot");
        }
        busy_slots[slot_id] = 0;
        return Ok();
    }

    bool slot_busy(int slot_id) const override {
        std::lock_guard<std::mutex> lock(mtx);
        if (slot_id < 0 || slot_id >= static_cast<int>(busy_slots.size())) return false;
        return busy_slots[slot_id] != 0;
    }

    Result<InferenceResult> predict(int, const InferenceRequest& request) override {
        last_max_tokens.store(request.max_output_tokens);
        {
            std::lock_guard<std::mutex> lock(mtx);
            last_request = request;
        }
        if (context_error.load()) {
            return inferdeck::foundation::Err<InferenceResult>(
                ErrorCode::ContextLengthExceeded, "prompt is too long");
        }
        InferenceResult r;
        if (!request.tools.empty()) {
            r.reasoning_text = "need a tool";
            ToolCall call;
            call.id = "call_test";
            call.type = "function";
            call.function_name = "list_workspace";
            call.function_arguments = "{\"path\":\".\"}";
            r.tool_calls.push_back(std::move(call));
        } else {
            r.text = "Hello from model";
            if (request.logprobs) {
                inference::TokenLogprob token;
                token.token = "Hello";
                token.logprob = -0.125f;
                token.bytes = {72, 101, 108, 108, 111};
                token.top_logprobs.push_back(
                    {"Hi", -1.5f, {72, 105}});
                r.logprobs.push_back(std::move(token));
            }
        }
        r.prompt_tokens = 3;
        r.completion_tokens = 4;
        r.reasoning_tokens = 2;
        if (length_stop.load()) r.finish_reason = "length";
        return Ok(std::move(r));
    }

    Result<InferenceResult> predict_cancellable(
        int slot, const InferenceRequest& request,
        const std::atomic<bool>* cancel) override {
        if (block_nonstream_until_cancel.load() && request.max_output_tokens == 123) {
            nonstream_started.fetch_add(1);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
            while (std::chrono::steady_clock::now() < deadline) {
                if (cancel && cancel->load()) {
                    nonstream_saw_cancel.store(true);
                    InferenceResult partial;
                    partial.prompt_tokens = 20;
                    partial.cached_prompt_tokens = 10;
                    partial.completion_tokens = 2;
                    partial.prompt_duration_ms = 40;
                    partial.generation_duration_ms = 10;
                    partial.duration_ms = 50;
                    return Ok(std::move(partial));
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
        }
        return predict(slot, request);
    }

    Result<InferenceResult> predict_stream(
        int, const InferenceRequest& request, const TokenCallback& callback,
        const std::atomic<bool>* cancel = nullptr) override {
        {
            std::lock_guard<std::mutex> lock(mtx);
            last_request = request;
        }
        if (context_error.load()) {
            return inferdeck::foundation::Err<InferenceResult>(
                ErrorCode::ContextLengthExceeded, "prompt is too long");
        }
        if (empty_stream.load()) return Ok(InferenceResult{});
        if (cancel_with_progress.load()) {
            request.progress->processed_tokens.store(20);
            request.progress->cached_tokens.store(5);
            request.progress->output_tokens.store(6);
            stream_deltas_emitted.fetch_add(1);
            while (!(cancel && cancel->load())) {
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
            }
            return inferdeck::foundation::Err<InferenceResult>(
                ErrorCode::Cancelled, "cancelled");
        }
        const int deltas = stream_delta_count.load();
        if (deltas > 0) {
            InferenceDelta delta;
            delta.content.assign(64 * 1024, 'x');
            if (request.logprobs) {
                inference::TokenLogprob token;
                token.token = "x";
                token.logprob = -0.25f;
                token.bytes = {120};
                token.top_logprobs.push_back({"y", -1.0f, {121}});
                delta.logprobs.push_back(std::move(token));
            }
            for (int index = 0; index < deltas; ++index) {
                const bool accepted = callback(delta);
                stream_deltas_emitted.fetch_add(1);
                if (!accepted) return Ok(InferenceResult{});
            }
            return Ok(InferenceResult{});
        }
        if (block_until_cancel.load()) {
            // Simulate a long generation that only ends when cancelled.
            while (!(cancel && cancel->load())) {
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
            }
            return Ok(InferenceResult{});
        }
        if (split_utf8.load()) {
            InferenceDelta first;
            first.content = std::string("cost \xe2\x82", 7);
            first.reasoning_text = std::string("idea \xf0\x9f\x92", 8);
            ToolCallDelta first_call;
            first_call.index = 0;
            first_call.id = "call_utf8";
            first_call.type = "function";
            first_call.function_name = "lookup";
            first_call.function_arguments = std::string("{\"city\":\"M") +
                std::string("\xc3", 1);
            first.tool_calls.push_back(std::move(first_call));
            if (!callback(first)) return Ok(InferenceResult{});

            InferenceDelta second;
            second.content = std::string("\xac", 1) + "5";
            second.reasoning_text = std::string("\xa1", 1);
            ToolCallDelta second_call;
            second_call.index = 0;
            second_call.function_arguments = std::string("\xbc", 1) + "nchen\"}";
            second.tool_calls.push_back(std::move(second_call));
            if (!callback(second)) return Ok(InferenceResult{});

            InferenceDelta trailing;
            trailing.content = std::string("\xe2", 1);
            if (!callback(trailing)) return Ok(InferenceResult{});

            InferenceResult result;
            result.prompt_tokens = 5;
            result.completion_tokens = 7;
            ToolCall call;
            call.id = "call_utf8";
            call.function_name = "lookup";
            call.function_arguments = std::string("{\"city\":\"M\xc3\xbcnchen\"}", 19);
            result.tool_calls.push_back(std::move(call));
            return Ok(std::move(result));
        }
        InferenceDelta reasoning;
        reasoning.reasoning_text = "need a tool";
        if (!callback(reasoning)) return Ok(InferenceResult{});

        InferenceDelta header;
        ToolCallDelta tc_header;
        tc_header.index = 0;
        tc_header.id = "call_test";
        tc_header.type = "function";
        tc_header.function_name = "list_workspace";
        header.tool_calls.push_back(std::move(tc_header));
        if (!callback(header)) return Ok(InferenceResult{});

        InferenceDelta args;
        ToolCallDelta tc_args;
        tc_args.index = 0;
        tc_args.function_arguments = "{\"path\":\".\"}";
        args.tool_calls.push_back(std::move(tc_args));
        if (!callback(args)) return Ok(InferenceResult{});

        InferenceResult r;
        r.prompt_tokens = 8;
        r.completion_tokens = 12;
        r.reasoning_tokens = 2;
        if (length_stop.load()) r.finish_reason = "length";
        ToolCall call;
        call.id = "call_test";
        call.type = "function";
        call.function_name = "list_workspace";
        call.function_arguments = "{\"path\":\".\"}";
        r.tool_calls.push_back(std::move(call));
        return Ok(std::move(r));
    }

    Result<EmbeddingResult> embed(
        int, const EmbeddingRequest& request,
        const std::function<bool()>& cancelled = {}) override {
        if (cancelled && cancelled()) {
            return inferdeck::foundation::Err<EmbeddingResult>(ErrorCode::Cancelled, "cancelled");
        }
        EmbeddingResult result;
        const int dimensions = request.dimensions.value_or(3);
        for (std::size_t i = 0; i < request.inputs.size(); ++i) {
            result.embeddings.emplace_back(static_cast<std::size_t>(dimensions),
                                           static_cast<float>(i + 1));
            result.prompt_tokens += static_cast<int>(std::visit(
                [](const auto& input) -> std::size_t {
                    using T = std::decay_t<decltype(input)>;
                    if constexpr (std::is_same_v<T, EmbeddingTextInput>) {
                        return input.text.size();
                    } else {
                        return input.tokens.size();
                    }
                }, request.inputs[i]));
        }
        result.duration_ms = 2.0f;
        return Ok(std::move(result));
    }

    ImageGenerationRequest last_image_request;

    Result<ImageGenerationResult> generate_images(
        int, const ImageGenerationRequest& request,
        const std::function<bool(int)>& progress = {}) override {
        last_image_request = request;
        if (block_media_until_cancel.load()) {
            while (!progress || progress(50)) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            return inferdeck::foundation::Err<ImageGenerationResult>(ErrorCode::Cancelled, "cancelled");
        }
        if (progress && !progress(50)) return inferdeck::foundation::Err<ImageGenerationResult>(ErrorCode::Cancelled, "cancelled");
        ImageGenerationResult result;
        result.duration_ms = 12;
        for (int index = 0; index < request.count; ++index) {
            result.png_images.push_back({std::byte{0x89}, std::byte{0x50}, std::byte{0x4e}, std::byte{0x47}});
        }
        return Ok(std::move(result));
    }

    Result<AudioResult> synthesize(
        int, const SpeechRequest& request,
        const std::function<bool(const std::byte*, std::size_t)>& stream = {}) override {
        if (speech_should_fail.load()) {
            return inferdeck::foundation::Err<AudioResult>(
                ErrorCode::InvalidArgument, "mock speech failure");
        }
        if (speech_should_cancel.load()) {
            return inferdeck::foundation::Err<AudioResult>(
                ErrorCode::Cancelled, "cancelled");
        }
        if (speech_should_be_empty.load()) return Ok(AudioResult{});
        AudioResult result;
        result.bytes = {std::byte{0x52}, std::byte{0x49}, std::byte{0x46}, std::byte{0x46}};
        result.content_type = request.format == "wav" ? "audio/wav" : "audio/mpeg";
        result.duration_ms = 8;
        result.output_audio_seconds = 1.25;
        const int chunks = speech_chunk_count.load();
        if (stream && chunks > 0) {
            std::vector<std::byte> chunk(128 * 1024, std::byte{0x41});
            for (int index = 0; index < chunks; ++index) {
                const bool accepted = stream(chunk.data(), chunk.size());
                speech_chunks_emitted.fetch_add(1);
                if (!accepted) {
                    return inferdeck::foundation::Err<AudioResult>(
                        ErrorCode::Cancelled, "cancelled");
                }
            }
            if (speech_fail_after_chunks.load()) {
                return inferdeck::foundation::Err<AudioResult>(
                    ErrorCode::Internal, "mock speech failure");
            }
            result.bytes.clear();
            return Ok(std::move(result));
        }
        if (stream && !stream(result.bytes.data(), result.bytes.size())) {
            return inferdeck::foundation::Err<AudioResult>(ErrorCode::Cancelled, "cancelled");
        }
        return Ok(std::move(result));
    }

    Result<AudioGenerationResult> generate_audio(
        int, const AudioGenerationRequest& request,
        const std::function<bool(int)>& progress = {}) override {
        if (block_media_until_cancel.load()) {
            while (!progress || progress(25)) {
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
            }
            return inferdeck::foundation::Err<AudioGenerationResult>(
                ErrorCode::Cancelled, "cancelled");
        }
        if (progress && !progress(50)) {
            return inferdeck::foundation::Err<AudioGenerationResult>(
                ErrorCode::Cancelled, "cancelled");
        }
        AudioGenerationResult result;
        result.wav_bytes = {
            std::byte{0x52}, std::byte{0x49},
            std::byte{0x46}, std::byte{0x46},
        };
        result.seed = request.seed < 0 ? 42 : request.seed;
        result.duration_ms = 18.0f;
        result.output_audio_seconds = request.duration_seconds;
        return Ok(std::move(result));
    }

    Result<VideoGenerationResult> generate_video(
        int, const VideoGenerationRequest& request,
        const std::function<bool(int)>& progress = {}) override {
        if (video_should_fail.load()) {
            return inferdeck::foundation::Err<VideoGenerationResult>(
                ErrorCode::Internal, "mock video failure");
        }
        if (block_media_until_cancel.load()) {
            while (!progress || progress(25)) {
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
            }
            return inferdeck::foundation::Err<VideoGenerationResult>(
                ErrorCode::Cancelled, "cancelled");
        }
        if (progress && !progress(50)) {
            return inferdeck::foundation::Err<VideoGenerationResult>(
                ErrorCode::Cancelled, "cancelled");
        }
        VideoGenerationResult result;
        result.video_bytes = {
            std::byte{0x52}, std::byte{0x49}, std::byte{0x46},
            std::byte{0x46}, std::byte{0x41}, std::byte{0x56},
            std::byte{0x49}, std::byte{0x20},
        };
        if (video_output_too_large.load()) {
            result.video_bytes.resize(25u * 1024u * 1024u + 1u);
        }
        result.content_type = request.prompt == "mp4" ? "video/mp4" : "video/x-msvideo";
        result.duration_ms = 22.0f;
        result.output_video_seconds =
            static_cast<double>(request.frames) / request.fps;
        return Ok(std::move(result));
    }
    Result<void> validate_speech_request(
        const SpeechRequest& request) override {
        if (request.voice == "not-a-voice" || request.voice == "999") {
            return inferdeck::foundation::Err<void>(
                ErrorCode::InvalidArgument, "voice is not available");
        }
        return Ok();
    }

    Result<TranscriptionResult> transcribe(
        int, const TranscriptionRequest& request,
        const std::function<bool(int)>& progress = {}) override {
        if (transcription_should_cancel.load()) {
            return inferdeck::foundation::Err<TranscriptionResult>(
                ErrorCode::Cancelled, "cancelled");
        }
        if (const int delay = transcription_delay_ms.load(); delay > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds{delay});
        }
        if (progress && !progress(75)) return inferdeck::foundation::Err<TranscriptionResult>(ErrorCode::Cancelled, "cancelled");
        TranscriptionResult result;
        result.text = transcription_text;
        result.language = request.language.empty() ? "en" : request.language;
        result.duration_seconds = static_cast<float>(request.pcm.size()) / request.sample_rate;
        result.inference_ms = 7;
        TranscriptionSegment segment;
        segment.id = 0;
        segment.start_seconds = 0.0f;
        segment.end_seconds = 0.5f;
        segment.text = " " + transcription_text;
        segment.tokens = {50364, 1234, 50389};
        segment.avg_logprob = -0.25f;
        segment.no_speech_probability = 0.01f;
        result.segments.push_back(std::move(segment));
        return Ok(std::move(result));
    }
};

ModelInfo make_info(const std::string& name) {
    ModelInfo m;
    m.name = name;
    m.family = "qwen3.6";
    m.gguf_path = "C:/fake/" + name + ".gguf";
    m.n_slots = 2;
    m.vram_required_mb = 8192;
    m.context_size = 65536;
    return m;
}

std::string test_wav() {
    std::string wav(44 + 320, '\0');
    auto put16 = [&wav](std::size_t at, std::uint16_t value) {
        wav[at] = static_cast<char>(value & 0xff);
        wav[at + 1] = static_cast<char>((value >> 8) & 0xff);
    };
    auto put32 = [&wav](std::size_t at, std::uint32_t value) {
        for (int byte = 0; byte < 4; ++byte) wav[at + byte] = static_cast<char>((value >> (8 * byte)) & 0xff);
    };
    std::memcpy(wav.data(), "RIFF", 4);
    put32(4, static_cast<std::uint32_t>(wav.size() - 8));
    std::memcpy(wav.data() + 8, "WAVEfmt ", 8);
    put32(16, 16);
    put16(20, 1);
    put16(22, 1);
    put32(24, 16000);
    put32(28, 32000);
    put16(32, 2);
    put16(34, 16);
    std::memcpy(wav.data() + 36, "data", 4);
    put32(40, 320);
    put16(44, 1024);
    return wav;
}

std::string test_float_wav(float sample) {
    std::string wav(48, '\0');
    auto put16 = [&wav](std::size_t at, std::uint16_t value) {
        wav[at] = static_cast<char>(value & 0xff);
        wav[at + 1] = static_cast<char>((value >> 8) & 0xff);
    };
    auto put32 = [&wav](std::size_t at, std::uint32_t value) {
        for (int byte = 0; byte < 4; ++byte) {
            wav[at + byte] =
                static_cast<char>((value >> (8 * byte)) & 0xff);
        }
    };
    std::memcpy(wav.data(), "RIFF", 4);
    put32(4, 40);
    std::memcpy(wav.data() + 8, "WAVEfmt ", 8);
    put32(16, 16);
    put16(20, 3);
    put16(22, 1);
    put32(24, 16000);
    put32(28, 64000);
    put16(32, 4);
    put16(34, 32);
    std::memcpy(wav.data() + 36, "data", 4);
    put32(40, 4);
    std::memcpy(wav.data() + 44, &sample, sizeof(sample));
    return wav;
}

struct TestServer {
    ModelRegistry registry;
    BackendCoordinator coordinator;
    observability::Metrics metrics;
    observability::StatsDb stats_db{":memory:"};
    SwapTracker swap_tracker;
    httplib::Server server;
    std::thread th;
    int port{0};
    std::string voice_default_model;
    std::map<std::string, std::string> media_default_models;
    int voice_session_grace_ms{15000};
    CompatibilityProfile compatibility_profile{
        CompatibilityProfile::StrictOpenAI};

    TestServer() : coordinator(registry) {
        registry.set_factory([](const ModelInfo& info) {
            return std::make_unique<IModelMock>(info);
        });
        for (const std::string runtime : {"stable_diffusion_cpp", "ltx_video_cpp", "ace_step_cpp", "sherpa_onnx", "whisper_cpp", "zonos3"}) {
            registry.register_factory(runtime, [](const ModelInfo& info) {
                return std::make_unique<IModelMock>(info);
            });
        }

        server.Get("/v1/models", [this](const httplib::Request& req, httplib::Response& resp) {
            handle_models(req, resp, make_deps());
        });
        server.Post("/api/inferdeck/v1/swap/to/:name",
                    [this](const httplib::Request& req, httplib::Response& resp) {
                        handle_swap_to(req, resp, make_deps(), req.path_params.at("name"));
                    });
        server.Get("/api/inferdeck/v1/swap/status", [this](const httplib::Request& req, httplib::Response& resp) {
            handle_swap_status(req, resp, make_deps());
        });
        server.Post("/v1/chat/completions",
                    [this](const httplib::Request& req, httplib::Response& resp) {
                        handle_chat_completions(req, resp, make_deps());
                    });
        server.Post("/v1/decisions",
                    [this](const httplib::Request& req, httplib::Response& resp) {
                        handle_decisions(req, resp, make_deps());
                    });
        server.Post("/v1/embeddings",
                    [this](const httplib::Request& req, httplib::Response& resp) {
                        handle_embeddings(req, resp, make_deps());
                    });
        server.Post("/v1/responses",
                    [this](const httplib::Request& req, httplib::Response& resp) {
                        handle_responses(req, resp, make_deps());
                    });
        server.Post("/v1/images/generations",
                    [this](const httplib::Request& req, httplib::Response& resp) {
                        handle_image_generations(req, resp, make_deps());
                    });
        server.Post("/v1/images/edits",
                    [this](const httplib::Request& req, httplib::Response& resp) {
                        handle_image_edits(req, resp, make_deps());
                    });
        server.Post("/api/inferdeck/v1/media/images/edits",
                    [this](const httplib::Request& req, httplib::Response& resp) {
                        handle_image_edits(req, resp, make_deps());
                    });
        server.Post("/v1/audio/speech",
                    [this](const httplib::Request& req, httplib::Response& resp) {
                        handle_audio_speech(req, resp, make_deps());
                    });
        server.Post("/v1/audio/transcriptions",
                    [this](const httplib::Request& req, httplib::Response& resp) {
                        handle_audio_transcriptions(req, resp, make_deps());
                    });
        server.Post("/api/inferdeck/v1/audio/generations",
                    [this](const httplib::Request& req,
                           httplib::Response& resp) {
                        handle_audio_generations(req, resp, make_deps());
                    });
        server.Post("/api/inferdeck/v1/video/generations",
                    [this](const httplib::Request& req,
                           httplib::Response& resp) {
                        handle_video_generations(req, resp, make_deps());
                    });
    }

    GatewayDeps make_deps() {
        GatewayDeps deps{coordinator, "10"};
        deps.auto_swap = false;
        deps.metrics = &metrics;
        deps.stats_db = &stats_db;
        deps.swap_tracker = &swap_tracker;
        deps.default_model = voice_default_model;
        deps.media_default_models = media_default_models;
        deps.voice_session_grace_ms = voice_session_grace_ms;
        deps.compatibility_profile = compatibility_profile;
        return deps;
    }

    bool start() {
        int p = server.bind_to_any_port("127.0.0.1");
        if (p <= 0) return false;
        port = p;
        th = std::thread([this]() { server.listen_after_bind(); });
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
        return true;
    }

    void stop() {
        server.stop();
        if (th.joinable()) th.join();
    }
};

bool wait_for_count(const std::atomic<int>& count, int minimum) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds{2};
    while (std::chrono::steady_clock::now() < deadline) {
        if (count.load() >= minimum) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    return count.load() >= minimum;
}

struct DrainedStream {
    std::string body;
    bool done{false};
    bool succeeded{true};

    std::vector<nlohmann::json> events() const {
        std::vector<nlohmann::json> parsed;
        std::size_t position = 0;
        while ((position = body.find("data: ", position)) != std::string::npos) {
            const auto end = body.find('\n', position);
            const auto data = body.substr(position + 6, end - position - 6);
            position = end;
            if (data != "[DONE]") parsed.push_back(nlohmann::json::parse(data));
        }
        return parsed;
    }
};

DrainedStream drain_stream(httplib::Response& response) {
    REQUIRE(response.content_provider_);
    DrainedStream drained;
    httplib::DataSink sink;
    sink.write = [&drained](const char* data, std::size_t size) {
        drained.body.append(data, size);
        return true;
    };
    sink.is_writable = [] { return true; };
    sink.done = [&drained] { drained.done = true; };
    for (int attempt = 0; attempt < 1000 && !drained.done && drained.succeeded;
         ++attempt) {
        drained.succeeded = response.content_provider_(0, 0, sink);
    }
    return drained;
}

httplib::Request json_request(std::string body) {
    httplib::Request request;
    request.is_connection_closed = [] { return false; };
    request.body = std::move(body);
    return request;
}

IModelMock* mock_backend(TestServer& server, const std::string& name) {
    return const_cast<IModelMock*>(dynamic_cast<const IModelMock*>(
        server.coordinator.get_backend(name)));
}

} // namespace

TEST_CASE("Chat stream sends the assistant role once before any output",
          "[routes][chat][stream][role]") {
    for (const bool empty : {false, true}) {
        INFO("empty=" << empty);
        TestServer ts;
        ts.registry.register_model(make_info("role-model"));
        REQUIRE(ts.coordinator.load("role-model"));
        mock_backend(ts, "role-model")->empty_stream.store(empty);
        const auto request = json_request(
            R"({"model":"role-model","stream":true,"stream_options":{"include_usage":true},"messages":[{"role":"user","content":"test"}]})");
        httplib::Response response;
        handle_chat_completions(request, response, ts.make_deps());
        const auto stream = drain_stream(response);
        CHECK(stream.done);
        const auto events = stream.events();
        REQUIRE(events.size() >= 3);
        CHECK(events[0]["choices"][0]["delta"] ==
              nlohmann::json{{"role", "assistant"}});
        int roles = 0;
        for (const auto& event : events) {
            if (!event["choices"].empty() &&
                event["choices"][0]["delta"].contains("role")) ++roles;
        }
        CHECK(roles == 1);
        CHECK(events.back()["usage"].is_object());
    }
}

TEST_CASE("Output token limit is reported over completed tool calls",
          "[routes][chat][responses][length]") {
    TestServer ts;
    ts.registry.register_model(make_info("length-model"));
    REQUIRE(ts.coordinator.load("length-model"));
    mock_backend(ts, "length-model")->length_stop.store(true);
    for (const bool stream : {false, true}) {
        INFO("stream=" << stream);
        auto chat = nlohmann::json::parse(
            R"({"model":"length-model","messages":[{"role":"user","content":"test"}],"tools":[{"type":"function","function":{"name":"list_workspace"}}]})");
        chat["stream"] = stream;
        httplib::Response chat_response;
        handle_chat_completions(json_request(chat.dump()), chat_response,
                                ts.make_deps());
        const auto choice = stream
            ? drain_stream(chat_response).events().back()["choices"][0]
            : nlohmann::json::parse(chat_response.body)["choices"][0];
        CHECK(choice["finish_reason"] == "length");

        auto responses = nlohmann::json::parse(
            R"({"model":"length-model","input":"test","tools":[{"type":"function","name":"list_workspace"}]})");
        responses["stream"] = stream;
        httplib::Response response;
        handle_responses(json_request(responses.dump()), response,
                         ts.make_deps());
        nlohmann::json body;
        if (stream) {
            const auto last = drain_stream(response).events().back();
            CHECK(last["type"] == "response.incomplete");
            body = last["response"];
        } else {
            body = nlohmann::json::parse(response.body);
        }
        CHECK(body["status"] == "incomplete");
        CHECK(body["incomplete_details"]["reason"] == "max_output_tokens");
        CHECK_FALSE(body.contains("completed_at"));
        CHECK(body["output"].back()["status"] == "incomplete");
        CHECK(body["output"].front()["status"] == "completed");
        CHECK(body["usage"]["output_tokens_details"]["reasoning_tokens"] == 2);
    }
}

TEST_CASE("Nullable request fields behave as if they were absent",
          "[routes][chat][responses][null]") {
    TestServer ts;
    ts.registry.register_model(make_info("null-model"));
    REQUIRE(ts.coordinator.load("null-model"));

    httplib::Response chat;
    handle_chat_completions(json_request(
        R"({"model":"null-model","messages":[{"role":"user","content":"test"}],"max_tokens":null,"max_completion_tokens":16,"reasoning_effort":null,"logprobs":null,"tools":[{"type":"function","function":{"name":"list_workspace","strict":null}}]})"),
        chat, ts.make_deps());
    CHECK(chat.status == 200);
    CHECK(mock_backend(ts, "null-model")->last_max_tokens.load() == 16);

    for (const bool stream : {false, true}) {
        INFO("stream=" << stream);
        auto body = nlohmann::json::parse(
            R"({"model":"null-model","input":"test","temperature":null,"top_p":null,"parallel_tool_calls":null,"metadata":null,"text":null,"tools":[{"type":"function","name":"list_workspace","description":null,"parameters":null,"strict":null}]})");
        body["stream"] = stream;
        httplib::Response response;
        handle_responses(json_request(body.dump()), response, ts.make_deps());
        CHECK(response.status == 200);
        const auto result = stream
            ? drain_stream(response).events().back()["response"]
            : nlohmann::json::parse(response.body);
        CHECK(result["status"] == "completed");
        CHECK(result["temperature"] == 1.0);
        CHECK(result["top_p"] == 1.0);
        CHECK(result["parallel_tool_calls"] == true);
        CHECK(result["text"]["format"]["type"] == "text");
    }
}

TEST_CASE("Responses adapter replays reasoning items as assistant reasoning",
          "[routes][responses][adapter][reasoning]") {
    const auto parse = [](const char* input) {
        return parse_openai_responses_request(nlohmann::json{
            {"model", "chat-model"}, {"input", nlohmann::json::parse(input)},
        }, false);
    };
    const auto parsed = parse(R"([
        {"type":"reasoning","id":"rs_1","summary":[],"status":"completed",
         "content":[{"type":"reasoning_text","text":"need a tool"}]},
        {"type":"function_call","call_id":"call_1","name":"lookup","arguments":"{}"},
        {"type":"function_call_output","call_id":"call_1","output":"ok"},
        {"type":"reasoning","id":"rs_2","summary":[{"type":"summary_text","text":"short"}],
         "encrypted_content":null},
        {"role":"assistant","content":"answer"},
        {"type":"reasoning","id":"rs_3","summary":[{"type":"summary_text","text":"dropped"}]},
        {"role":"user","content":"next"}])");
    REQUIRE(parsed);
    CHECK_FALSE(parsed->capability_field);
    const auto& messages = parsed->generation.messages;
    REQUIRE(messages.size() == 4);
    CHECK(messages[0].reasoning == "need a tool");
    CHECK(messages[1].reasoning.empty());
    CHECK(messages[2].reasoning == "short");
    CHECK(messages[3].reasoning.empty());

    const auto encrypted = parse(
        R"([{"type":"reasoning","id":"rs_1","summary":[],"encrypted_content":"opaque"}])");
    REQUIRE(encrypted);
    CHECK(encrypted->capability_field == "input");
    CHECK_FALSE(parse(
        R"([{"type":"reasoning","id":"rs_1","summary":[{"type":"summary_text","text":5}]}])"));
}

TEST_CASE("Deprecated functions requests receive function_call output",
          "[routes][chat][functions]") {
    TestServer ts;
    ts.registry.register_model(make_info("legacy-model"));
    REQUIRE(ts.coordinator.load("legacy-model"));
    for (const bool stream : {false, true}) {
        INFO("stream=" << stream);
        auto body = nlohmann::json::parse(
            R"({"model":"legacy-model","messages":[{"role":"user","content":"test"}],"functions":[{"name":"list_workspace"}]})");
        body["stream"] = stream;
        httplib::Response response;
        handle_chat_completions(json_request(body.dump()), response,
                                ts.make_deps());
        nlohmann::json call = nlohmann::json::object();
        std::string finish;
        if (stream) {
            std::string name;
            std::string arguments;
            for (const auto& event : drain_stream(response).events()) {
                const auto& choice = event["choices"][0];
                CHECK_FALSE(choice["delta"].contains("tool_calls"));
                const auto delta = choice["delta"].value(
                    "function_call", nlohmann::json::object());
                name += delta.value("name", "");
                arguments += delta.value("arguments", "");
                if (choice["finish_reason"].is_string()) {
                    finish = choice["finish_reason"].get<std::string>();
                }
            }
            call = {{"name", name}, {"arguments", arguments}};
        } else {
            const auto choice =
                nlohmann::json::parse(response.body)["choices"][0];
            CHECK_FALSE(choice["message"].contains("tool_calls"));
            call = choice["message"]["function_call"];
            finish = choice["finish_reason"].get<std::string>();
        }
        CHECK(call["name"] == "list_workspace");
        CHECK(call["arguments"] == "{\"path\":\".\"}");
        CHECK(finish == "function_call");
        CHECK_FALSE(mock_backend(ts, "legacy-model")
                        ->last_request.parallel_tool_calls);
    }
}

TEST_CASE("Voice session key wins over the prompt cache key",
          "[routes][chat][voice][priority]") {
    TestServer ts;
    ts.registry.register_model(make_info("voice-chat"));
    REQUIRE(ts.coordinator.load("voice-chat"));
    auto request = json_request(
        R"({"model":"voice-chat","prompt_cache_key":"cache","messages":[{"role":"user","content":"test"}]})");
    request.set_header("Content-Type", "application/json");
    request.set_header("Authorization", "Bearer voice-principal");
    request.set_header("X-InferDeck-Voice-Session", "voice-session-0001");
    const auto key = request_client_key(request);
    REQUIRE(ts.coordinator.reserve_priority_session(
        key, "voice-chat", std::chrono::milliseconds{1000}) != 0);
    httplib::Response response;
    handle_chat_completions(request, response, ts.make_deps());
    CHECK(response.status == 200);
    std::this_thread::sleep_for(std::chrono::milliseconds{1100});
    CHECK(ts.coordinator.priority_session_matches(key, "voice-chat"));
}

TEST_CASE("Failed automatic load keeps its own error code on Chat",
          "[routes][chat][swap][errors]") {
    TestServer ts;
    ts.registry.set_factory([](const ModelInfo& info) {
        auto backend = std::make_unique<IModelMock>(info);
        backend->load_should_fail.store(true);
        return backend;
    });
    ts.registry.register_model(make_info("broken-model"));
    auto deps = ts.make_deps();
    deps.auto_swap = true;
    httplib::Response response;
    handle_chat_completions(json_request(
        R"({"model":"broken-model","messages":[{"role":"user","content":"test"}]})"),
        response, deps);
    CHECK(response.status == 503);
    CHECK(nlohmann::json::parse(response.body)["error"]["code"] ==
          "swap_failed");
    const auto rows = ts.stats_db.recent_requests(1);
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].error_code == "swap_failed");
}

TEST_CASE("Speech failures are never reported as complete audio",
          "[routes][speech][stream][errors]") {
    TestServer ts;
    auto info = make_info("speech-failure");
    info.runtime = "sherpa_onnx";
    info.modality = "audio";
    info.capabilities = {"audio_speech"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load(info.name));
    auto* backend = mock_backend(ts, info.name);
    const auto request = json_request(
        R"({"model":"speech-failure","input":"test","voice":"default","response_format":"pcm"})");

    backend->speech_should_fail.store(true);
    httplib::Response early;
    handle_audio_speech(request, early, ts.make_deps());
    CHECK(early.status == 400);
    CHECK_FALSE(early.content_provider_);
    CHECK(nlohmann::json::parse(early.body)["error"]["code"] ==
          "speech_generation_failed");

    backend->speech_should_fail.store(false);
    backend->speech_chunk_count.store(1);
    backend->speech_fail_after_chunks.store(true);
    httplib::Response late;
    handle_audio_speech(request, late, ts.make_deps());
    const auto stream = drain_stream(late);
    CHECK(stream.body.size() == 128 * 1024);
    CHECK_FALSE(stream.done);
    CHECK_FALSE(stream.succeeded);

    const auto rows = ts.stats_db.recent_requests(2);
    REQUIRE(rows.size() == 2);
    CHECK(std::min(rows[0].status_code, rows[1].status_code) == 400);
    CHECK(std::max(rows[0].status_code, rows[1].status_code) == 500);
    CHECK_FALSE(rows[0].error_code.empty());
    CHECK_FALSE(rows[1].error_code.empty());
    CHECK(ts.coordinator.active_request_count() == 0);
}

TEST_CASE("Deeply nested JSON is rejected before parsing",
          "[routes][validation][nesting]") {
    TestServer ts;
    ts.registry.register_model(make_info("nested-model"));
    REQUIRE(ts.coordinator.load("nested-model"));
    const std::string open(200000, '[');
    const std::string close(200000, ']');
    httplib::Response chat;
    handle_chat_completions(json_request(
        R"({"model":"nested-model","messages":)" + open + close + "}"),
        chat, ts.make_deps());
    CHECK(chat.status == 400);
    httplib::Response responses;
    handle_responses(json_request(
        R"({"model":"nested-model","input":)" + open + close + "}"),
        responses, ts.make_deps());
    CHECK(responses.status == 400);
    CHECK(nlohmann::json::parse(responses.body)["error"]["code"] ==
          "invalid_request_error");

    httplib::Response text;
    handle_chat_completions(json_request(nlohmann::json{
        {"model", "nested-model"},
        {"messages", nlohmann::json::array({
            {{"role", "user"}, {"content", "\"" + open}},
        })},
    }.dump()), text, ts.make_deps());
    CHECK(text.status == 200);
}

TEST_CASE("Cancelled stream records its error code and tokens so far",
          "[routes][chat][stream][cancel][observability]") {
    TestServer ts;
    ts.registry.register_model(make_info("partial-model"));
    REQUIRE(ts.coordinator.load("partial-model"));
    auto* backend = mock_backend(ts, "partial-model");
    backend->cancel_with_progress.store(true);
    httplib::Response response;
    handle_chat_completions(json_request(
        R"({"model":"partial-model","stream":true,"messages":[{"role":"user","content":"test"}]})"),
        response, ts.make_deps());
    REQUIRE(wait_for_count(backend->stream_deltas_emitted, 1));
    REQUIRE(response.content_provider_resource_releaser_);
    response.content_provider_resource_releaser_(false);
    const auto rows = ts.stats_db.recent_requests(1);
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].status_code == 499);
    CHECK(rows[0].error_code == "cancelled");
    CHECK(rows[0].finish_code.empty());
    CHECK(rows[0].prompt_tokens == 20);
    CHECK(rows[0].cached_prompt_tokens == 5);
    CHECK(rows[0].completion_tokens == 6);
    CHECK(rows[0].duration_ms > 0.0);
}

TEST_CASE("Generation session counts logprobs toward pending bytes",
          "[routes][stream][backpressure][logprobs]") {
    TestServer ts;
    ts.registry.register_model(make_info("bytes-model"));
    REQUIRE(ts.coordinator.load("bytes-model"));
    auto* backend = mock_backend(ts, "bytes-model");
    backend->stream_delta_count.store(2);
    const auto slot = ts.coordinator.acquire_slot("bytes-model");
    REQUIRE(slot);
    GenerationSession session(ts.coordinator, nullptr, nullptr, nullptr, *slot,
                              "bytes-model", "bytes-model", "", 0, 0, {});
    InferenceRequest request;
    request.logprobs = true;
    session.start(request);
    REQUIRE(wait_for_count(backend->stream_deltas_emitted, 2));
    {
        std::lock_guard lock(session.mtx);
        CHECK(session.pending_bytes == std::size_t{2 * (64 * 1024 + 4)});
    }
    session.finish_once(false, 200, "completed");
}

TEST_CASE("Disconnected generation requests are recorded as cancellations",
          "[routes][cancel][disconnect]") {
    for (const bool responses : {false, true}) {
        for (const bool after_admission : {false, true}) {
            INFO("responses=" << responses << " after_admission=" << after_admission);
            TestServer server;
            server.registry.register_model(make_info("disconnect-model"));
            REQUIRE(server.coordinator.load("disconnect-model"));
            const IModelMock* backend = dynamic_cast<const IModelMock*>(
                server.coordinator.get_backend("disconnect-model"));
            REQUIRE(backend);
            httplib::Request request;
            request.set_header("Content-Type", "application/json");
            request.is_connection_closed = [backend, after_admission] {
                return !after_admission || backend->last_max_tokens.load() != 0;
            };
            request.body = responses
                ? R"({"model":"disconnect-model","input":"test","max_output_tokens":16})"
                : R"({"model":"disconnect-model","messages":[{"role":"user","content":"test"}],"max_completion_tokens":16})";
            httplib::Response response;
            if (responses) handle_responses(request, response, server.make_deps());
            else handle_chat_completions(request, response, server.make_deps());
            CHECK(response.status == 499);
            CHECK(server.coordinator.active_request_count() == 0);
            CHECK(backend->n_free_slots() == backend->n_slots());
            const auto history = server.stats_db.recent_requests(1);
            REQUIRE(history.size() == 1);
            CHECK(history.front().status_code == 499);
        }
    }
}

TEST_CASE("Non-stream disconnect cancels execution and preserves peer capacity",
          "[routes][cancel][disconnect]") {
    for (const bool responses : {false, true}) {
        INFO("responses=" << responses);
        TestServer server;
        server.registry.register_model(make_info("cancel-running"));
        REQUIRE(server.coordinator.load("cancel-running"));
        IModelMock* backend = const_cast<IModelMock*>(dynamic_cast<const IModelMock*>(
            server.coordinator.get_backend("cancel-running")));
        REQUIRE(backend);
        backend->block_nonstream_until_cancel.store(true);
        auto deps = server.make_deps();
        deps.api_keys = std::make_shared<ApiKeyStore>(":memory:");
        const auto key = deps.api_keys->create("CLI owner", 5);
        REQUIRE(key);
        std::atomic<bool> disconnected{false};
        httplib::Request request;
        request.is_connection_closed = [] { return false; };
        request.set_header("Content-Type", "application/json");
        request.set_header("Authorization", "Bearer " + key->key);
        request.is_connection_closed = [&] { return disconnected.load(); };
        request.body = responses
            ? R"({"model":"cancel-running","input":"test","max_output_tokens":123})"
            : R"({"model":"cancel-running","messages":[{"role":"user","content":"test"}],"max_completion_tokens":123})";
        httplib::Response response;
        std::jthread worker([&] {
            if (responses) handle_responses(request, response, deps);
            else handle_chat_completions(request, response, deps);
        });
        const bool started = wait_for_count(backend->nonstream_started, 1);
        const auto live = server.metrics.live_requests();
        const bool live_owner = live.size() == 1 && live[0]->api_key_name == "CLI owner" && live[0]->api_key_id == key->record.id;
        disconnected.store(true);
        worker.join();
        REQUIRE(started);
        CHECK(live_owner);
        CHECK(server.metrics.live_requests().empty());
        CHECK(backend->nonstream_saw_cancel.load());
        CHECK(response.status == 499);
        CHECK(server.coordinator.active_request_count() == 0);
        const auto history = server.stats_db.recent_requests(1);
        REQUIRE(history.size() == 1);
        CHECK(history.front().status_code == 499);
        CHECK(history.front().api_key_name == "CLI owner");
        CHECK(history.front().api_key_id == key->record.id);
        CHECK(history.front().api_key_name != key->key);
        CHECK(history.front().completion_tokens == 2);
        CHECK(history.front().prompt_duration_ms == 40);
        const auto first = server.coordinator.acquire_slot("cancel-running");
        const auto peer = server.coordinator.acquire_slot("cancel-running");
        REQUIRE(first);
        REQUIRE(peer);
        const auto result = server.coordinator.predict("cancel-running", *peer, {});
        REQUIRE(result);
        CHECK(result->text == "Hello from model");
        CHECK(server.coordinator.release_slot("cancel-running", *first));
        CHECK(server.coordinator.release_slot("cancel-running", *peer));
    }
}

TEST_CASE("Configured model queue timeout reaches Chat and Responses admission",
          "[routes][admission][queue-timeout]") {
    for (const bool responses : {false, true}) {
        INFO("responses=" << responses);
        TestServer server;
        auto info = make_info("queue-timeout-model");
        info.n_slots = 1;
        info.min_slots = 1;
        info.request_queue_timeout_seconds = 1;
        server.registry.register_model(info);
        REQUIRE(server.coordinator.load("queue-timeout-model"));
        const auto held = server.coordinator.acquire_slot("queue-timeout-model");
        REQUIRE(held);

        httplib::Request request;
        request.is_connection_closed = [] { return false; };
        request.set_header("Content-Type", "application/json");
        request.body = responses
            ? R"({"model":"queue-timeout-model","input":"test","max_output_tokens":16})"
            : R"({"model":"queue-timeout-model","messages":[{"role":"user","content":"test"}],"max_completion_tokens":16})";
        httplib::Response response;
        const auto started = std::chrono::steady_clock::now();
        if (responses) handle_responses(request, response, server.make_deps());
        else handle_chat_completions(request, response, server.make_deps());
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started);

        CHECK(response.status == 503);
        CHECK(nlohmann::json::parse(response.body).at("error").at("code") ==
              "slot_timeout");
        CHECK(elapsed.count() >= 800);
        CHECK(elapsed.count() < 3000);
        CHECK(server.coordinator.release_slot("queue-timeout-model", *held));
    }
}
TEST_CASE("Route manifest matches the pinned strict OpenAI snapshot",
          "[routes][manifest]") {
    const auto fixture_path = std::filesystem::path(INFERDECK_SOURCE_DIR) /
        "tests/fixtures/openai_route_manifest.json";
    std::ifstream fixture_stream(fixture_path, std::ios::binary);
    REQUIRE(fixture_stream.good());
    const auto fixture = nlohmann::json::parse(fixture_stream);
    REQUIRE(fixture["baseline"].get<std::string>() ==
            std::string(kOpenAICompatibilityBaseline));
    REQUIRE(fixture["profile"].get<std::string>() ==
            std::string(kDefaultCompatibilityProfile));
    REQUIRE(fixture["sdk"]["python"].get<std::string>() ==
            std::string(kOpenAIPythonSdkVersion));
    REQUIRE(fixture["sdk"]["javascript"].get<std::string>() ==
            std::string(kOpenAIJavaScriptSdkVersion));
    REQUIRE(fixture["routes"].size() == kStrictOpenAIRoutes.size());
    for (std::size_t index = 0; index < kStrictOpenAIRoutes.size(); ++index) {
        CHECK(fixture["routes"][index]["method"].get<std::string>() ==
              std::string(kStrictOpenAIRoutes[index].method));
        CHECK(fixture["routes"][index]["path"].get<std::string>() ==
              std::string(kStrictOpenAIRoutes[index].path));
        CHECK(is_strict_openai_route(kStrictOpenAIRoutes[index].method,
                                     kStrictOpenAIRoutes[index].path));
    }
    REQUIRE(fixture["derivative_routes"].size() ==
            kOpenAIDerivativeRoutes.size());
    for (std::size_t index = 0; index < kOpenAIDerivativeRoutes.size(); ++index) {
        CHECK(fixture["derivative_routes"][index]["method"].get<std::string>() ==
              std::string(kOpenAIDerivativeRoutes[index].method));
        CHECK(fixture["derivative_routes"][index]["path"].get<std::string>() ==
              std::string(kOpenAIDerivativeRoutes[index].path));
    }

    REQUIRE(kInferDeckRoutes.size() == 2);
    CHECK(inferdeck_route(InferDeckRoute::VideoGenerations).method == "POST");
    CHECK(inferdeck_route(InferDeckRoute::VideoGenerations).path ==
          "/api/inferdeck/v1/video/generations");
    CHECK(is_strict_openai_route("POST",
          "/api/inferdeck/v1/video/generations") == false);
    CHECK(inferdeck_route(InferDeckRoute::MediaVideoGenerations).method == "POST");
    CHECK(inferdeck_route(InferDeckRoute::MediaVideoGenerations).path ==
          "/api/inferdeck/v1/media/video/generations");
    CHECK(is_strict_openai_route("POST",
          "/api/inferdeck/v1/media/video/generations") == false);

    const auto main_path = std::filesystem::path(INFERDECK_SOURCE_DIR) /
        "apps/inferdeck-gateway/src/main.cpp";
    std::ifstream main_stream(main_path, std::ios::binary);
    REQUIRE(main_stream.good());
    const std::string main_source(std::istreambuf_iterator<char>{main_stream}, {});
    CHECK(main_source.find("/v1/") == std::string::npos);
}

TEST_CASE("Strict JSON endpoints reject wrong media types before admission",
          "[routes][media-type][strict]") {
    TestServer server;
    REQUIRE(server.start());
    httplib::Client client("127.0.0.1", server.port);
    for (const std::string path : {
             "/v1/chat/completions", "/v1/responses", "/v1/embeddings",
             "/v1/images/generations", "/v1/audio/speech"}) {
        INFO(path);
        auto response = client.Post(path, "{}", "text/plain");
        REQUIRE(response);
        CHECK(response->status == 415);
        const auto error = nlohmann::json::parse(response->body)["error"];
        CHECK(error["code"] == "unsupported_media_type");
    }
    CHECK(server.metrics.total_requests() == 0);
    CHECK(server.coordinator.active_request_count() == 0);
    server.stop();
}

TEST_CASE("Malformed strict requests cannot mutate admission or residency state",
          "[routes][strict][mutation]") {
    TestServer server;
    REQUIRE(server.start());
    httplib::Client client("127.0.0.1", server.port);
    const auto initial_jobs = media_jobs().size();
    const auto initial_loaded = server.coordinator.get_loaded_models();

    const std::vector<std::tuple<std::string, nlohmann::json, std::string>>
        malformed_json{
        {"/v1/chat/completions",
         {{"model", "missing"}, {"messages", 42}}, "messages"},
        {"/v1/responses",
         {{"model", "missing"}, {"input", 42}}, "input"},
        {"/v1/embeddings",
         {{"model", "missing"}, {"input", nlohmann::json::object()}}, "input"},
        {"/v1/images/generations",
         {{"model", "missing"}, {"prompt", 42}}, "prompt"},
        {"/v1/audio/speech",
         {{"model", "missing"}, {"input", 42}, {"voice", "default"},
          {"response_format", "wav"}}, "input"},
    };
    for (const auto& [path, body, parameter] : malformed_json) {
        INFO(path);
        const auto response =
            client.Post(path, body.dump(), "application/json");
        REQUIRE(response);
        CHECK(response->status == 400);
        CHECK(nlohmann::json::parse(response->body)["error"]["param"] ==
              parameter);
    }

    const auto transcription = client.Post(
        "/v1/audio/transcriptions", httplib::UploadFormDataItems{
            {"file", test_wav(), "test.wav", "audio/wav"},
            {"model", "missing", "", ""},
            {"response_format", "future", "", ""},
        });
    REQUIRE(transcription);
    CHECK(transcription->status == 400);
    CHECK(nlohmann::json::parse(transcription->body)["error"]["param"] ==
          "response_format");

    CHECK(server.metrics.total_requests() == 0);
    CHECK(server.coordinator.active_request_count() == 0);
    CHECK(server.coordinator.queued_request_count() == 0);
    CHECK(server.coordinator.get_loaded_models() == initial_loaded);
    CHECK(media_jobs().size() == initial_jobs);
    CHECK(server.stats_db.recent_requests(1).empty());
    server.stop();
}

TEST_CASE("Strict Chat rejects derivative fields before admission",
          "[routes][chat][profile]") {
    TestServer ts;
    ts.registry.register_model(make_info("profile-model"));
    REQUIRE(ts.coordinator.load("profile-model"));
    auto strict_deps = ts.make_deps();
    const std::vector<std::pair<std::string, nlohmann::json>> extensions{
        {"priority", 1},
        {"chat_template_kwargs", nlohmann::json::object()},
        {"reasoning_content", "private"},
        {"reasoning_format", "none"},
        {"add_generation_prompt", false},
        {"grammar", "root ::= 'ok'"},
        {"json_schema", nlohmann::json::object()},
        {"future_extension", true},
    };
    for (const auto& [field, value] : extensions) {
        httplib::Request request;
        request.is_connection_closed = [] { return false; };
        nlohmann::json body{{"model", "profile-model"},
                            {"messages", nlohmann::json::array()}};
        body[field] = value;
        request.body = body.dump();
        httplib::Response response;
        handle_chat_completions(request, response, strict_deps);
        REQUIRE(response.status == 400);
        CHECK(nlohmann::json::parse(response.body)["error"]["code"] ==
              "unsupported_parameter");
        CHECK(ts.coordinator.active_request_count() == 0);
    }

    httplib::Request request;
    request.is_connection_closed = [] { return false; };
    request.body =
        R"({"model":"profile-model","messages":[{"role":"user","content":"test"}],"top_k":20})";
    auto derivative_deps = ts.make_deps();
    derivative_deps.compatibility_profile =
        CompatibilityProfile::OpenAIDerivative;
    httplib::Response derivative_response;
    handle_chat_completions(request, derivative_response, derivative_deps);
    REQUIRE(derivative_response.status == 200);
}

TEST_CASE("Strict Chat accepts every supported Open WebUI field",
          "[routes][chat][openwebui][validation]") {
    TestServer ts;
    ts.registry.register_model(make_info("openwebui-model"));
    REQUIRE(ts.coordinator.load("openwebui-model"));
    const auto initial_loaded = ts.coordinator.get_loaded_models();
    const std::vector<std::pair<std::string, nlohmann::json>> fields{
        {"top_k", 20},
        {"min_p", 0.1},
        {"repeat_penalty", 1.1},
        {"repeat_last_n", 64},
        {"mirostat", 2},
        {"mirostat_eta", 0.1},
        {"mirostat_tau", 5.0},
        {"tfs_z", 1.0},
        {"num_ctx", 32768},
        {"num_predict", 64},
        {"num_keep", 256},
        {"num_batch", 512},
        {"num_thread", 8},
        {"num_gpu", 99},
        {"use_mmap", true},
        {"use_mlock", false},
        {"think", false},
        {"format", "json"},
        {"keep_alive", "5m"},
    };
    for (const auto& [field, value] : fields) {
        INFO(field);
        httplib::Request request;
        request.is_connection_closed = [] { return false; };
        nlohmann::json body{
            {"model", "openwebui-model"},
            {"messages", nlohmann::json::array({
                {{"role", "user"}, {"content", "test"}}
            })},
        };
        body[field] = value;
        request.body = body.dump();
        httplib::Response response;
        handle_chat_completions(request, response, ts.make_deps());
        REQUIRE(response.status == 200);
        CHECK(ts.coordinator.active_request_count() == 0);
        CHECK(ts.coordinator.queued_request_count() == 0);
        CHECK(ts.coordinator.get_loaded_models() == initial_loaded);
    }
}

TEST_CASE("Derivative Chat maps the complete Open WebUI advanced payload",
          "[routes][chat][openwebui][profile]") {
    TestServer ts;
    auto info = make_info("openwebui-model");
    info.context_size = 65536;
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load("openwebui-model"));
    httplib::Request request;
    request.is_connection_closed = [] { return false; };
    request.body = nlohmann::json{
        {"model", "openwebui-model"},
        {"messages", nlohmann::json::array({
            {{"role", "user"}, {"content", "test"}}
        })},
        {"frequency_penalty", 1.2},
        {"num_ctx", 32768},
        {"num_predict", 64},
        {"top_k", 20},
        {"min_p", 0.1},
        {"repeat_penalty", 1.1},
        {"repeat_last_n", 64},
        {"mirostat", 2},
        {"mirostat_eta", 0.1},
        {"mirostat_tau", 5.0},
        {"tfs_z", 1.0},
        {"num_keep", 256},
        {"num_batch", 512},
        {"num_thread", 8},
        {"num_gpu", 99},
        {"use_mmap", true},
        {"use_mlock", false},
        {"keep_alive", "5m"},
        {"think", false},
        {"format", "json"}
    }.dump();
    auto derivative_deps = ts.make_deps();
    derivative_deps.compatibility_profile =
        CompatibilityProfile::OpenAIDerivative;
    httplib::Response response;
    handle_chat_completions(request, response, derivative_deps);
    REQUIRE(response.status == 200);
    const auto* backend = dynamic_cast<const IModelMock*>(
        ts.coordinator.get_backend("openwebui-model"));
    REQUIRE(backend != nullptr);
    CHECK(backend->last_request.context_window == 32768);
    CHECK(backend->last_request.prompt_keep_tokens == 256);
    CHECK(backend->last_request.max_output_tokens == 64);
    CHECK(backend->last_request.sampling.top_k == 20);
    CHECK(backend->last_request.sampling.min_p == 0.1f);
    CHECK(backend->last_request.sampling.repeat_penalty == 1.1f);
    CHECK(backend->last_request.sampling.repeat_last_n == 64);
    CHECK(backend->last_request.sampling.mirostat == 2);
    CHECK(backend->last_request.sampling.mirostat_eta == 0.1f);
    CHECK(backend->last_request.sampling.mirostat_tau == 5.0f);
    CHECK(backend->last_request.sampling.tfs_z == 1.0f);
    CHECK(backend->last_request.enable_reasoning == false);
    CHECK(backend->last_request.output.kind ==
          inference::StructuredOutputKind::JsonObject);

    auto too_large = nlohmann::json::parse(request.body);
    too_large["num_ctx"] = 65537;
    request.body = too_large.dump();
    handle_chat_completions(request, response, derivative_deps);
    REQUIRE(response.status == 400);
    const auto error = nlohmann::json::parse(response.body)["error"];
    CHECK(error["param"] == "num_ctx");
    CHECK(ts.coordinator.active_request_count() == 0);
}

TEST_CASE("Routes: GET /v1/models lists registered models", "[routes][models]") {
    TestServer ts;
    auto reasoning_model = make_info("qwen3.6-27b");
    reasoning_model.reasoning.supported = true;
    reasoning_model.reasoning.efforts = {"low", "medium", "high"};
    reasoning_model.reasoning.default_effort = "medium";
    reasoning_model.reasoning.none_disables = true;
    ts.registry.register_model(reasoning_model);
    ts.registry.register_model(make_info("qwen3-coder-next"));
    REQUIRE(ts.start());

    httplib::Client cli("127.0.0.1", ts.port);
    auto res = cli.Get("/v1/models");
    REQUIRE(res);
    REQUIRE(res->status == 200);

    auto body = nlohmann::json::parse(res->body);
    check_schema(body, "models");
    REQUIRE(body["object"] == "list");
    REQUIRE(body["data"].is_array());
    REQUIRE(body["data"].size() == 2);
    REQUIRE(body["data"][0]["object"] == "model");
    check_schema(body["data"][0], "model");
    REQUIRE(body["data"][0].size() == 4);
    const auto reasoning_entry = std::find_if(
        body["data"].begin(), body["data"].end(), [](const auto& entry) {
            return entry.value("id", "") == "qwen3.6-27b";
        });
    REQUIRE(reasoning_entry != body["data"].end());
    REQUIRE(reasoning_entry->size() == 4);
    std::this_thread::sleep_for(std::chrono::milliseconds{1100});
    const auto later = cli.Get("/v1/models");
    REQUIRE(later);
    CHECK(nlohmann::json::parse(later->body) == body);
    ts.stop();
}

TEST_CASE("Strict Chat preserves native sampling and logprobs end to end",
          "[routes][chat][sampling]") {
    TestServer ts;
    ts.registry.register_model(make_info("penalty-model"));
    REQUIRE(ts.coordinator.load("penalty-model"));
    httplib::Request request;
    request.is_connection_closed = [] { return false; };
    request.body = nlohmann::json{
        {"model", "penalty-model"},
        {"messages", nlohmann::json::array({
            {{"role", "user"}, {"content", "test"}}
        })},
        {"frequency_penalty", 1.2},
        {"presence_penalty", -0.4},
        {"logit_bias", {{"42", 6.5}}},
        {"logprobs", true},
        {"top_logprobs", 1},
        {"service_tier", "default"}
    }.dump();
    httplib::Response response;
    handle_chat_completions(request, response, ts.make_deps());
    REQUIRE(response.status == 200);
    const auto* backend = dynamic_cast<const IModelMock*>(
        ts.coordinator.get_backend("penalty-model"));
    REQUIRE(backend != nullptr);
    REQUIRE(backend->last_request.sampling.frequency_penalty.has_value());
    CHECK(*backend->last_request.sampling.frequency_penalty == 1.2f);
    REQUIRE(backend->last_request.sampling.presence_penalty.has_value());
    CHECK(*backend->last_request.sampling.presence_penalty == -0.4f);
    REQUIRE(backend->last_request.sampling.logit_bias.size() == 1);
    CHECK(backend->last_request.sampling.logit_bias[0].first == 42);
    CHECK(backend->last_request.sampling.logit_bias[0].second == 6.5f);
    CHECK(backend->last_request.logprobs);
    CHECK(backend->last_request.top_logprobs == 1);
    const auto body = nlohmann::json::parse(response.body);
    CHECK(body["service_tier"] == "default");
    const auto& logprobs = body["choices"][0]["logprobs"];
    REQUIRE(logprobs["content"].size() == 1);
    CHECK(logprobs["content"][0]["token"] == "Hello");
    CHECK(logprobs["content"][0]["logprob"] == Catch::Approx(-0.125));
    CHECK(logprobs["content"][0]["bytes"] ==
          nlohmann::json::array({72, 101, 108, 108, 111}));
}

TEST_CASE("Routes: GET /v1/models does not expose residency", "[routes][models]") {
    TestServer ts;
    ts.registry.register_model(make_info("qwen3.6-27b"));
    auto r = ts.coordinator.load("qwen3.6-27b");
    REQUIRE(r);
    REQUIRE(ts.start());

    httplib::Client cli("127.0.0.1", ts.port);
    auto res = cli.Get("/v1/models");
    REQUIRE(res);
    auto body = nlohmann::json::parse(res->body);
    REQUIRE(body["data"].size() == 1);
    REQUIRE_FALSE(body["data"][0].contains("loaded"));
    REQUIRE_FALSE(body["data"][0].contains("inferdeck"));
    ts.stop();
}

TEST_CASE("Routes: stable aliases resolve while preserving request attribution",
          "[routes][models][aliases]") {
    TestServer ts;
    auto concrete = make_info("qwen-concrete");
    concrete.capabilities = {"chat_completions", "responses"};
    ts.registry.register_model(concrete);
    REQUIRE(ts.registry.set_alias({"assistant-stable", "qwen-concrete", 65536,
                                   {"chat_completions"}}));
    REQUIRE(ts.coordinator.load("qwen-concrete"));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    const auto models_response = client.Get("/v1/models");
    REQUIRE(models_response);
    REQUIRE(models_response->status == 200);
    const auto models = nlohmann::json::parse(models_response->body)["data"];
    const auto alias = std::find_if(models.begin(), models.end(), [](const auto& entry) {
        return entry.value("id", "") == "assistant-stable";
    });
    REQUIRE(alias != models.end());
    CHECK(alias->size() == 4);

    const auto chat_response = client.Post(
        "/v1/chat/completions",
        R"({"model":"assistant-stable","messages":[{"role":"user","content":"hi"}]})",
        "application/json");
    REQUIRE(chat_response);
    REQUIRE(chat_response->status == 200);
    const auto chat = nlohmann::json::parse(chat_response->body);
    CHECK(chat["model"] == "assistant-stable");
    check_schema(chat, "chat_completion");
    check_schema(chat["choices"][0], "chat_choice");
    check_schema(chat["choices"][0]["message"], "chat_message");
    check_schema(chat["usage"], "chat_usage");

    const auto stream_response = client.Post(
        "/v1/chat/completions",
        R"({"model":"assistant-stable","stream":true,"stream_options":{"include_obfuscation":false},"messages":[{"role":"user","content":"hi again"}]})",
        "application/json");
    REQUIRE(stream_response);
    REQUIRE(stream_response->status == 200);
    REQUIRE(stream_response->get_header_value_count("Content-Type") == 1);
    CHECK(stream_response->get_header_value("Content-Type") == "text/event-stream");
    std::size_t position = 0;
    while (position < stream_response->body.size()) {
        auto newline = stream_response->body.find('\n', position);
        if (newline == std::string::npos) newline = stream_response->body.size();
        const auto line = stream_response->body.substr(position, newline - position);
        position = newline + 1;
        if (!line.starts_with("data: ") || line == "data: [DONE]") continue;
        const auto chunk = nlohmann::json::parse(line.substr(6));
        check_schema(chunk, chunk.contains("usage")
                                ? "chat_stream_chunk"
                                : "chat_stream_chunk_without_usage");
        if (chunk.contains("model")) {
            CHECK(chunk["model"] == "assistant-stable");
        }
    }
    const auto rows = ts.stats_db.recent_requests(1);
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].model == "assistant-stable");
    CHECK(rows[0].resolved_model == "qwen-concrete");
    ts.stop();
}

TEST_CASE("Strict Chat forwards assistant reasoning in both directions",
          "[routes][chat][profile][reasoning]") {
    TestServer ts;
    ts.registry.register_model(make_info("strict-reasoning"));
    REQUIRE(ts.coordinator.load("strict-reasoning"));
    REQUIRE(ts.start());
    httplib::Client client("127.0.0.1", ts.port);
    const std::string tools = R"(
      "tools":[{"type":"function","function":{"name":"list_workspace","parameters":{"type":"object"}}}]
    )";

    const auto nonstream = client.Post(
        "/v1/chat/completions",
        "{\"model\":\"strict-reasoning\",\"messages\":[{\"role\":\"assistant\",\"content\":\"prior reply\",\"reasoning_content\":\"prior thought\"},{\"role\":\"user\",\"content\":\"list files\"}]," +
            tools + "}",
        "application/json");
    REQUIRE(nonstream);
    REQUIRE(nonstream->status == 200);
    CHECK(nlohmann::json::parse(nonstream->body)["choices"][0]["message"]
                  ["reasoning_content"] == "need a tool");
    const auto* model = dynamic_cast<const IModelMock*>(
        ts.coordinator.get_model("strict-reasoning"));
    REQUIRE(model);
    REQUIRE(model->last_request.messages.size() == 2);
    CHECK(model->last_request.messages[0].reasoning == "prior thought");

    const auto stream = client.Post(
        "/v1/chat/completions",
        "{\"model\":\"strict-reasoning\",\"stream\":true,\"messages\":[{\"role\":\"user\",\"content\":\"list files\"}]," +
            tools + "}",
        "application/json");
    REQUIRE(stream);
    REQUIRE(stream->status == 200);
    CHECK(stream->body.find("\"reasoning_content\":\"need a tool\"") !=
          std::string::npos);
    CHECK(stream->body.ends_with("data: [DONE]\n\n"));
    ts.stop();
}

TEST_CASE("Routes: POST control swap to missing returns 404", "[routes][swap]") {
    TestServer ts;
    REQUIRE(ts.start());
    httplib::Client cli("127.0.0.1", ts.port);
    auto res = cli.Post("/api/inferdeck/v1/swap/to/missing", "", "application/json");
    REQUIRE(res);
    REQUIRE(res->status == 404);
    const auto error = nlohmann::json::parse(res->body)["error"];
    REQUIRE(error["message"] == "model not registered: missing");
    REQUIRE(error["type"] == "invalid_request_error");
    REQUIRE(error["param"].is_null());
    REQUIRE(error["code"] == "model_not_found");
    ts.stop();
}

TEST_CASE("Routes: POST control swap to loaded returns 200", "[routes][swap]") {
    TestServer ts;
    ts.registry.register_model(make_info("qwen3.6-27b"));
    REQUIRE(ts.coordinator.load("qwen3.6-27b"));
    REQUIRE(ts.start());
    httplib::Client cli("127.0.0.1", ts.port);
    auto res = cli.Post("/api/inferdeck/v1/swap/to/qwen3.6-27b", "", "application/json");
    REQUIRE(res);
    REQUIRE(res->status == 200);
    auto body = nlohmann::json::parse(res->body);
    REQUIRE(body["status"] == "ready");
    ts.stop();
}

TEST_CASE("Routes: GET control swap status returns model info", "[routes][swap]") {
    TestServer ts;
    ts.registry.register_model(make_info("qwen3.6-27b"));
    REQUIRE(ts.coordinator.load("qwen3.6-27b"));
    REQUIRE(ts.start());
    httplib::Client cli("127.0.0.1", ts.port);
    auto res = cli.Get("/api/inferdeck/v1/swap/status");
    REQUIRE(res);
    REQUIRE(res->status == 200);
    auto body = nlohmann::json::parse(res->body);
    REQUIRE(body["loaded_model"] == "qwen3.6-27b");
    REQUIRE(body["loaded_models"] == nlohmann::json::array({"qwen3.6-27b"}));
    REQUIRE(body["identities"]["selected"] == "qwen3.6-27b");
    REQUIRE(body["identities"]["resident"] == nlohmann::json::array({"qwen3.6-27b"}));
    REQUIRE(body["identities"]["executing"] == nlohmann::json::array());
    REQUIRE(body["residency"].size() == 1);
    REQUIRE(body["residency"][0]["runtime"] == "llama_cpp");
    REQUIRE(body["active_requests"] == 0);
    ts.stop();
}

TEST_CASE("Routes: voice sessions require opaque principal-scoped identity",
          "[routes][voice][security]") {
    httplib::Request first;
    first.remote_addr = "192.0.2.10";
    first.headers.emplace("Authorization", "Bearer principal-a");
    first.headers.emplace("X-InferDeck-Voice-Session", "session-0001");
    httplib::Request second = first;
    second.headers.erase("Authorization");
    second.headers.emplace("Authorization", "Bearer principal-b");
    httplib::Request same_principal = first;
    same_principal.headers.erase("X-InferDeck-Voice-Session");
    same_principal.headers.emplace("X-InferDeck-Voice-Session", "session-0002");

    const auto first_key = request_client_key(first);
    REQUIRE_FALSE(first_key.empty());
    REQUIRE(request_client_key(second) != first_key);
    REQUIRE(request_client_key(same_principal) != first_key);

    httplib::Request missing_session = first;
    missing_session.headers.erase("X-InferDeck-Voice-Session");
    REQUIRE(request_client_key(missing_session).empty());
    httplib::Request missing_principal = first;
    missing_principal.headers.erase("Authorization");
    REQUIRE(request_client_key(missing_principal).empty());
    httplib::Request invalid_session = first;
    invalid_session.headers.erase("X-InferDeck-Voice-Session");
    invalid_session.headers.emplace("X-InferDeck-Voice-Session", "bad session");
    REQUIRE(request_client_key(invalid_session).empty());
}

TEST_CASE("Routes: POST /v1/chat/completions missing model returns 400", "[routes][chat]") {
    TestServer ts;
    REQUIRE(ts.start());
    httplib::Client cli("127.0.0.1", ts.port);
    auto res = cli.Post("/v1/chat/completions",
                        R"({"messages":[{"role":"user","content":"hi"}]})",
                        "application/json");
    REQUIRE(res);
    REQUIRE(res->status == 400);
    const auto error = nlohmann::json::parse(res->body)["error"];
    REQUIRE(error["message"] == "request body must include 'model'");
    REQUIRE(error["type"] == "invalid_request_error");
    REQUIRE(error["param"] == "model");
    REQUIRE(error["code"] == "missing_model");
    ts.stop();
}

TEST_CASE("Routes: malformed chat parameters fail before slot admission",
          "[routes][chat][validation]") {
    TestServer ts;
    ts.registry.register_model(make_info("validation-model"));
    REQUIRE(ts.coordinator.load("validation-model"));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    auto response = client.Post(
        "/v1/chat/completions",
        R"({"model":"validation-model","stream":"yes","messages":[]})",
        "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 400);
    REQUIRE(nlohmann::json::parse(response->body)["error"]["code"] ==
            "invalid_request_error");
    REQUIRE(ts.coordinator.active_request_count() == 0);

    response = client.Post(
        "/v1/chat/completions",
        R"({"model":"validation-model","temperature":"hot","messages":[]})",
        "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 400);
    REQUIRE(nlohmann::json::parse(response->body)["error"]["code"] ==
            "invalid_request_error");
    REQUIRE(ts.coordinator.active_request_count() == 0);

    response = client.Post(
        "/v1/chat/completions",
        R"({"model":"validation-model","stream":true,"stream_options":{"include_usage":"yes"},"messages":[]})",
        "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 400);
    REQUIRE(nlohmann::json::parse(response->body)["error"]["code"] ==
            "invalid_request_error");
    REQUIRE(ts.coordinator.active_request_count() == 0);

    response = client.Post(
        "/v1/chat/completions",
        R"({"model":"validation-model","stream":true,"stream_options":"usage","messages":[]})",
        "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 400);
    REQUIRE(nlohmann::json::parse(response->body)["error"]["code"] ==
            "invalid_request_error");
    REQUIRE(ts.coordinator.active_request_count() == 0);

    response = client.Post(
        "/v1/chat/completions",
        R"({"model":"validation-model","stream_options":null,"messages":[]})",
        "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 400);
    REQUIRE(nlohmann::json::parse(response->body)["error"]["code"] ==
            "invalid_request_error");
    REQUIRE(ts.coordinator.active_request_count() == 0);
    ts.stop();
}

TEST_CASE("Routes: complete Chat shape validates before model resolution",
          "[routes][chat][validation]") {
    TestServer ts;
    const auto base = [] {
        return nlohmann::json{
            {"model", "missing-model"},
            {"messages", nlohmann::json::array({
                {{"role", "user"}, {"content", "hello"}},
            })},
        };
    };
    std::vector<nlohmann::json> invalid;
    auto add = [&invalid, &base](const std::string& field,
                                 nlohmann::json value) {
        auto body = base();
        body[field] = std::move(value);
        invalid.push_back(std::move(body));
    };
    add("messages", nlohmann::json::array());
    add("temperature", 2.1);
    add("top_p", -0.1);
    add("max_completion_tokens", 0);
    add("seed", 1.5);
    add("parallel_tool_calls", "yes");
    add("stop", nlohmann::json::array({"a", "b", "c", "d", "e"}));
    add("stream_options", {{"include_usage", true}, {"unknown", true}});
    add("tools", nlohmann::json::array({
        {{"type", "function"},
         {"function", {{"name", "lookup"},
                        {"parameters", nlohmann::json::array()}}}},
    }));
    add("tool_choice", {{"type", "function"},
                        {"function", {{"name", ""}}}});
    add("tools", nlohmann::json::parse(R"([{"type":5}])"));
    add("tool_choice", nlohmann::json::parse(R"({"type":1})"));
    add("prediction", nlohmann::json::parse(R"({"type":1,"content":"x"})"));
    auto null_logprobs = base();
    null_logprobs["logprobs"] = nullptr;
    null_logprobs["top_logprobs"] = 2;
    invalid.push_back(std::move(null_logprobs));
    add("response_format",
        {{"type", "json_schema"},
         {"json_schema", {{"schema", {{"type", "object"}}}}}});
    auto both_limits = base();
    both_limits["max_tokens"] = 8;
    both_limits["max_completion_tokens"] = 8;
    invalid.push_back(std::move(both_limits));
    auto unknown_message = base();
    unknown_message["messages"][0]["reasoning_content"] = "private";
    invalid.push_back(std::move(unknown_message));
    auto invalid_reasoning = base();
    invalid_reasoning["messages"][0] = {
        {"role", "assistant"}, {"content", "reply"},
        {"reasoning_content", nlohmann::json::array({"wrong type"})},
    };
    invalid.push_back(std::move(invalid_reasoning));
    auto missing_content = base();
    missing_content["messages"][0].erase("content");
    invalid.push_back(std::move(missing_content));
    auto responses_text = base();
    responses_text["messages"][0]["content"] = nlohmann::json::array({
        {{"type", "input_text"}, {"text", "wrong protocol"}},
    });
    invalid.push_back(std::move(responses_text));
    auto unknown_content_field = base();
    unknown_content_field["messages"][0]["content"] = nlohmann::json::array({
        {{"type", "text"}, {"text", "hello"}, {"ignored", true}},
    });
    invalid.push_back(std::move(unknown_content_field));
    auto malformed_tool_call = base();
    malformed_tool_call["messages"] = nlohmann::json::array({
        {{"role", "assistant"},
         {"content", nullptr},
         {"tool_calls", nlohmann::json::array({
             {{"id", "call_1"},
              {"type", "function"},
              {"function", {{"name", "lookup"},
                            {"arguments", nlohmann::json::object()}}}},
         })}},
    });
    invalid.push_back(std::move(malformed_tool_call));
    auto missing_tool_call_id = base();
    missing_tool_call_id["messages"][0] = {
        {"role", "tool"}, {"content", "result"},
    };
    invalid.push_back(std::move(missing_tool_call_id));
    add("response_format",
        {{"type", "text"}, {"json_schema", nlohmann::json::object()}});

    for (const auto& body : invalid) {
        httplib::Request request;
        request.body = body.dump();
        httplib::Response response;
        handle_chat_completions(request, response, ts.make_deps());
        INFO(body.dump());
        CHECK(response.status == 400);
        CHECK(ts.coordinator.active_request_count() == 0);
        CHECK(ts.metrics.total_requests() == 0);
    }
}

TEST_CASE("Routes: Chat stream serializers preserve exact OpenAI event ordering",
          "[routes][chat][stream][golden]") {
    REQUIRE(serialize_chat_stream_delta(
        "chatcmpl-test", "model", 123, {{"content", "Hi"}}, true,
        "", false) ==
        "data: {\"choices\":[{\"delta\":{\"content\":\"Hi\"},\"finish_reason\":null,\"index\":0}],\"created\":123,\"id\":\"chatcmpl-test\",\"model\":\"model\",\"object\":\"chat.completion.chunk\",\"usage\":null}\n\n");
    REQUIRE(serialize_chat_stream_delta(
        "chatcmpl-test", "model", 123,
        {{"reasoning_content", "thinking"}}, true, "", false) ==
        "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"thinking\"},\"finish_reason\":null,\"index\":0}],\"created\":123,\"id\":\"chatcmpl-test\",\"model\":\"model\",\"object\":\"chat.completion.chunk\",\"usage\":null}\n\n");
    REQUIRE(serialize_chat_stream_delta(
        "chatcmpl-test", "model", 123,
        {{"tool_calls", nlohmann::json::array({{
            {"index", 0}, {"id", "call_1"}, {"type", "function"},
            {"function", {{"name", "f"}, {"arguments", "{}"}}},
        }})}}, true, "", false) ==
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"function\":{\"arguments\":\"{}\",\"name\":\"f\"},\"id\":\"call_1\",\"index\":0,\"type\":\"function\"}]},\"finish_reason\":null,\"index\":0}],\"created\":123,\"id\":\"chatcmpl-test\",\"model\":\"model\",\"object\":\"chat.completion.chunk\",\"usage\":null}\n\n");

    InferenceResult result;
    result.prompt_tokens = 8;
    result.cached_prompt_tokens = 3;
    result.completion_tokens = 12;
    REQUIRE(serialize_chat_stream_terminal(
        "chatcmpl-test", "model", 123, "tool_calls", &result, true,
        "", false) ==
        "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"tool_calls\",\"index\":0}],\"created\":123,\"id\":\"chatcmpl-test\",\"model\":\"model\",\"object\":\"chat.completion.chunk\",\"usage\":null}\n\ndata: {\"choices\":[],\"created\":123,\"id\":\"chatcmpl-test\",\"model\":\"model\",\"object\":\"chat.completion.chunk\",\"usage\":{\"completion_tokens\":12,\"prompt_tokens\":8,\"prompt_tokens_details\":{\"cached_tokens\":3},\"total_tokens\":20}}\n\ndata: [DONE]\n\n");
    REQUIRE(serialize_chat_stream_terminal(
        "chatcmpl-test", "model", 123, "stop", &result, false,
        "", false) ==
        "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\",\"index\":0}],\"created\":123,\"id\":\"chatcmpl-test\",\"model\":\"model\",\"object\":\"chat.completion.chunk\"}\n\ndata: [DONE]\n\n");

    std::string actual;
    actual += serialize_chat_stream_delta(
        "chatcmpl-contract", "contract-model", 1787171200,
        {{"content", "Hi"}}, true, "", false);
    actual += serialize_chat_stream_delta(
        "chatcmpl-contract", "contract-model", 1787171200,
        {{"tool_calls", nlohmann::json::array({{
            {"index", 0}, {"id", "call_1"}, {"type", "function"},
            {"function", {{"name", "lookup"}, {"arguments", ""}}},
        }})}}, true, "", false);
    actual += serialize_chat_stream_delta(
        "chatcmpl-contract", "contract-model", 1787171200,
        {{"tool_calls", nlohmann::json::array({{
            {"index", 0}, {"function", {{"arguments", "{}"}}},
        }})}}, true, "", false);
    actual += serialize_chat_stream_terminal(
        "chatcmpl-contract", "contract-model", 1787171200,
        "tool_calls", &result, true, "", false);

    const auto fixture_path = std::filesystem::path(INFERDECK_SOURCE_DIR) /
        "tests/fixtures/oai_chat_stream_contract.sse";
    std::ifstream fixture_stream(fixture_path, std::ios::binary);
    REQUIRE(fixture_stream.good());
    const std::string fixture(std::istreambuf_iterator<char>{fixture_stream}, {});
    REQUIRE(actual == fixture + "\n");
}

TEST_CASE("Routes: POST /v1/chat/completions unknown model returns 404", "[routes][chat]") {
    TestServer ts;
    REQUIRE(ts.start());
    httplib::Client cli("127.0.0.1", ts.port);
    auto res = cli.Post("/v1/chat/completions",
                        R"({"model":"missing","messages":[{"role":"user","content":"hi"}]})",
                        "application/json");
    REQUIRE(res);
    REQUIRE(res->status == 404);
    ts.stop();
}

TEST_CASE("Routes: POST /v1/chat/completions unloaded model returns 503+Retry-After",
          "[routes][chat][503]") {
    TestServer ts;
    ts.registry.register_model(make_info("qwen3.6-27b"));
    REQUIRE(ts.start());
    httplib::Client cli("127.0.0.1", ts.port);
    auto res = cli.Post("/v1/chat/completions",
                        R"({"model":"qwen3.6-27b","messages":[{"role":"user","content":"hi"}]})",
                        "application/json");
    REQUIRE(res);
    REQUIRE(res->status == 503);
    REQUIRE(res->get_header_value("Retry-After") == "10");
    auto body = nlohmann::json::parse(res->body);
    REQUIRE(body["error"]["code"] == "model_not_loaded");
    ts.stop();
}

TEST_CASE("Routes: POST /v1/chat/completions loaded model returns 200 with content",
          "[routes][chat]") {
    TestServer ts;
    ts.registry.register_model(make_info("qwen3.6-27b"));
    REQUIRE(ts.coordinator.load("qwen3.6-27b"));
    REQUIRE(ts.start());
    httplib::Client cli("127.0.0.1", ts.port);
    auto res = cli.Post("/v1/chat/completions",
                        R"({"model":"qwen3.6-27b","messages":[{"role":"user","content":"hi"}],"stream":false})",
                        "application/json");
    REQUIRE(res);
    REQUIRE(res->status == 200);
    auto body = nlohmann::json::parse(res->body);
    REQUIRE(body["choices"][0]["message"]["content"] == "Hello from model");
    REQUIRE(body["usage"]["completion_tokens"] == 4);
    REQUIRE(ts.metrics.total_requests() == 1);
    REQUIRE(ts.metrics.total_prompt_tokens() == 3);
    REQUIRE(ts.metrics.total_completion_tokens() == 4);
    auto usage = ts.stats_db.model_usage();
    REQUIRE(usage.size() == 1);
    REQUIRE(usage[0].model == "qwen3.6-27b");
    REQUIRE(usage[0].prompt_tokens == 3);
    REQUIRE(usage[0].completion_tokens == 4);
    const auto* backend = dynamic_cast<const IModelMock*>(
        ts.coordinator.get_backend("qwen3.6-27b"));
    REQUIRE(backend);
    REQUIRE(backend->last_max_tokens.load() == k_max_tokens_use_context_budget);
    ts.stop();
}

TEST_CASE("Routes: typed context errors map without message matching",
          "[routes][chat][stream][errors]") {
    TestServer ts;
    ts.registry.register_model(make_info("context-model"));
    REQUIRE(ts.coordinator.load("context-model"));
    const auto* backend = dynamic_cast<const IModelMock*>(
        ts.coordinator.get_backend("context-model"));
    REQUIRE(backend);
    const_cast<IModelMock*>(backend)->context_error.store(true);
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    auto response = client.Post(
        "/v1/chat/completions",
        R"({"model":"context-model","stream":false,"messages":[{"role":"user","content":"test"}]})",
        "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 400);
    REQUIRE(nlohmann::json::parse(response->body)["error"]["code"] ==
            "context_length_exceeded");

    response = client.Post(
        "/v1/chat/completions",
        R"({"model":"context-model","stream":true,"messages":[{"role":"user","content":"test"}]})",
        "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto error_line_start = response->body.find("data: ");
    REQUIRE(error_line_start != std::string::npos);
    const auto error_line_end = response->body.find('\n', error_line_start);
    const auto error = nlohmann::json::parse(response->body.substr(
        error_line_start + 6, error_line_end - error_line_start - 6))["error"];
    REQUIRE(error["message"] == "prompt is too long");
    REQUIRE(error["type"] == "invalid_request_error");
    REQUIRE(error["param"].is_null());
    REQUIRE(error["code"] == "context_length_exceeded");
    REQUIRE(response->body ==
        "data: {\"error\":{\"code\":\"context_length_exceeded\",\"message\":\"prompt is too long\",\"param\":null,\"type\":\"invalid_request_error\"}}\n\ndata: [DONE]\n\n");
    ts.stop();
}

TEST_CASE("Routes: POST /v1/chat/completions rejects non-canonical latest alias",
          "[routes][chat][strict]") {
    TestServer ts;
    ts.registry.register_model(make_info("qwen3.6-27b"));
    REQUIRE(ts.coordinator.load("qwen3.6-27b"));
    REQUIRE(ts.start());
    httplib::Client cli("127.0.0.1", ts.port);
    auto res = cli.Post("/v1/chat/completions",
                        R"({"model":"qwen3.6-27b:latest","messages":[{"role":"user","content":"hi"}],"stream":false})",
                        "application/json");
    REQUIRE(res);
    REQUIRE(res->status == 404);
    REQUIRE(nlohmann::json::parse(res->body)["error"]["code"] ==
            "model_not_found");
    CHECK(ts.metrics.total_requests() == 0);
    ts.stop();
}

TEST_CASE("Routes: POST /v1/embeddings returns ordered float vectors", "[routes][embeddings]") {
    TestServer ts;
    auto info = make_info("embed-model");
    info.modality = "embedding";
    info.capabilities = {"embeddings"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load(info.name));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    auto response = client.Post("/v1/embeddings", nlohmann::json{
        {"model", info.name},
        {"input", nlohmann::json::array({"one", "two"})},
        {"dimensions", 2},
    }.dump(), "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto body = nlohmann::json::parse(response->body);
    check_schema(body, "embeddings");
    REQUIRE(body["object"] == "list");
    REQUIRE(body["model"] == info.name);
    REQUIRE(body["data"].size() == 2);
    REQUIRE(body["data"][0]["index"] == 0);
    check_schema(body["data"][0], "embedding");
    check_schema(body["usage"], "embedding_usage");
    REQUIRE(body["data"][0]["embedding"] == nlohmann::json::array({1.0, 1.0}));
    REQUIRE(body["data"][1]["embedding"] == nlohmann::json::array({2.0, 2.0}));
    REQUIRE(body["usage"]["prompt_tokens"] == 6);
    REQUIRE(body["usage"]["total_tokens"] == 6);
    ts.stop();
}

TEST_CASE("Routes: POST /v1/embeddings supports base64 encoding", "[routes][embeddings]") {
    TestServer ts;
    auto info = make_info("embed-model");
    info.modality = "embedding";
    info.capabilities = {"embeddings"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load(info.name));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    auto response = client.Post("/v1/embeddings", nlohmann::json{
        {"model", info.name}, {"input", "one"}, {"encoding_format", "base64"},
    }.dump(), "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto embedding = nlohmann::json::parse(response->body)["data"][0]["embedding"];
    REQUIRE(embedding.is_string());
    REQUIRE(embedding.get<std::string>() == "AACAPwAAgD8AAIA/");
    ts.stop();
}

TEST_CASE("Routes: POST /v1/embeddings preserves token input shapes and order",
          "[routes][embeddings]") {
    TestServer ts;
    auto info = make_info("embed-model");
    info.modality = "embedding";
    info.capabilities = {"embeddings"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load(info.name));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    auto vector_response = client.Post("/v1/embeddings", nlohmann::json{
        {"model", info.name}, {"input", nlohmann::json::array({10, 20, 30})},
    }.dump(), "application/json");
    REQUIRE(vector_response);
    REQUIRE(vector_response->status == 200);
    const auto vector_body = nlohmann::json::parse(vector_response->body);
    REQUIRE(vector_body["data"].size() == 1);
    REQUIRE(vector_body["data"][0]["index"] == 0);
    REQUIRE(vector_body["usage"]["prompt_tokens"] == 3);

    auto matrix_response = client.Post("/v1/embeddings", nlohmann::json{
        {"model", info.name},
        {"input", nlohmann::json::array({
            nlohmann::json::array({1, 2}),
            nlohmann::json::array({3, 4, 5}),
        })},
    }.dump(), "application/json");
    REQUIRE(matrix_response);
    REQUIRE(matrix_response->status == 200);
    const auto matrix_body = nlohmann::json::parse(matrix_response->body);
    REQUIRE(matrix_body["data"].size() == 2);
    REQUIRE(matrix_body["data"][0]["index"] == 0);
    REQUIRE(matrix_body["data"][0]["embedding"] ==
            nlohmann::json::array({1.0, 1.0, 1.0}));
    REQUIRE(matrix_body["data"][1]["index"] == 1);
    REQUIRE(matrix_body["data"][1]["embedding"] ==
            nlohmann::json::array({2.0, 2.0, 2.0}));
    REQUIRE(matrix_body["usage"]["prompt_tokens"] == 5);
    ts.stop();
}

TEST_CASE("Routes: embeddings validate strict fields before acquisition",
          "[routes][embeddings][validation]") {
    TestServer server;
    auto info = make_info("embed-model");
    info.modality = "embedding";
    info.capabilities = {"embeddings"};
    server.registry.register_model(info);
    const std::vector<nlohmann::json> invalid{
        {{"model", info.name}, {"input", "one"}, {"priority", 1}},
        {{"model", info.name}, {"input", "one"}, {"unknown", true}},
        {{"model", info.name}, {"input", "one"}, {"dimensions", 0}},
        {{"model", info.name}, {"input", "one"}, {"dimensions", 65537}},
        {{"model", info.name}, {"input", "one"}, {"user", 42}},
        {{"model", info.name}, {"input", "one"},
         {"encoding_format", "hex"}},
        {{"model", info.name}, {"input", "one"},
         {"encoding_format", nullptr}},
        {{"model", info.name}, {"input", nlohmann::json::array()}},
        {{"model", info.name},
         {"input", nlohmann::json::array({"one", 2})}},
        {{"model", info.name},
         {"input", nlohmann::json::array({1, "two"})}},
        {{"model", info.name},
         {"input", nlohmann::json::array({
             nlohmann::json::array({1}), 2})}},
        {{"model", info.name},
         {"input", nlohmann::json::array({-1, 2})}},
        {{"model", info.name},
         {"input", nlohmann::json::array({1.5, 2})}},
        {{"model", info.name},
         {"input", nlohmann::json::array({
             nlohmann::json::array(), nlohmann::json::array({1})})}},
    };
    for (const auto& body : invalid) {
        httplib::Request request;
        request.body = body.dump();
        httplib::Response response;
        handle_embeddings(request, response, server.make_deps());
        INFO(body.dump());
        CHECK(response.status == 400);
    }
    CHECK(server.metrics.total_requests() == 0);
    CHECK(server.coordinator.active_request_count() == 0);
}

TEST_CASE("Routes: embeddings validate input before model resolution",
          "[routes][embeddings][validation]") {
    TestServer server;
    httplib::Request request;
    request.body = nlohmann::json{
        {"model", "missing-model"},
        {"input", nlohmann::json::array({1, "mixed"})},
    }.dump();
    httplib::Response response;
    handle_embeddings(request, response, server.make_deps());
    REQUIRE(response.status == 400);
    REQUIRE(nlohmann::json::parse(response.body)["error"]["code"] ==
            "invalid_input");
    CHECK(server.metrics.total_requests() == 0);
    CHECK(server.coordinator.active_request_count() == 0);
}

TEST_CASE("Routes: POST /v1/embeddings rejects non-embedding model", "[routes][embeddings]") {
    TestServer ts;
    ts.registry.register_model(make_info("chat-model"));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    auto response = client.Post("/v1/embeddings", nlohmann::json{
        {"model", "chat-model"}, {"input", "one"},
    }.dump(), "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 400);
    REQUIRE(nlohmann::json::parse(response->body)["error"]["code"] == "unsupported_capability");
    ts.stop();
}

TEST_CASE("Routes: POST /v1/responses translates string input and output", "[routes][responses]") {
    TestServer ts;
    ts.registry.register_model(make_info("chat-model"));
    REQUIRE(ts.coordinator.load("chat-model"));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    auto response = client.Post("/v1/responses", nlohmann::json{
        {"model", "chat-model"}, {"instructions", "Be concise"}, {"input", "Hello"},
    }.dump(), "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto body = nlohmann::json::parse(response->body);
    check_schema(body, "responses_completed");
    REQUIRE(body["object"] == "response");
    REQUIRE(body["status"] == "completed");
    REQUIRE(body["model"] == "chat-model");
    REQUIRE(body["created_at"].is_number_integer());
    CHECK(body["background"] == false);
    CHECK(body["conversation"].is_null());
    CHECK(body["previous_response_id"].is_null());
    CHECK(body["service_tier"] == "default");
    CHECK(body["store"] == false);
    CHECK(body["truncation"] == "disabled");
    REQUIRE(body["output"].size() == 1);
    REQUIRE(body["output"][0]["type"] == "message");
    check_schema(body["output"][0], "response_message");
    check_schema(body["output"][0]["content"][0], "response_output_text");
    check_schema(body["usage"], "response_usage");
    REQUIRE(body["output"][0]["content"][0]["type"] == "output_text");
    REQUIRE(body["output"][0]["content"][0]["text"] == "Hello from model");
    REQUIRE(body["output_text"] == "Hello from model");
    REQUIRE(body["completed_at"].is_number_integer());
    CHECK(body["completed_at"].get<std::int64_t>() >=
          body["created_at"].get<std::int64_t>());
    REQUIRE(body["usage"]["input_tokens"] == 3);
    REQUIRE(body["usage"]["output_tokens"] == 4);
    ts.stop();
}

TEST_CASE("Routes: reasoning effort precedence and defaults reach inference",
          "[routes][chat][reasoning]") {
    TestServer ts;
    ts.compatibility_profile = CompatibilityProfile::OpenAIDerivative;
    auto info = make_info("reasoning-model");
    info.reasoning.supported = true;
    info.reasoning.efforts = {"low", "medium", "xhigh"};
    info.reasoning.default_effort = "xhigh";
    info.reasoning.none_disables = true;
    info.reasoning.aliases = {{"high", "xhigh"}};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load(info.name));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    auto response = client.Post("/v1/chat/completions", nlohmann::json{
        {"model", info.name},
        {"messages", nlohmann::json::array({{{"role", "user"}, {"content", "Hello"}}})},
        {"reasoning_effort", "medium"},
        {"chat_template_kwargs", {{"reasoning_effort", "low"}}},
    }.dump(), "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    auto* model = dynamic_cast<const IModelMock*>(ts.coordinator.get_model(info.name));
    REQUIRE(model != nullptr);
    CHECK(model->last_request.reasoning_effort == "low");

    response = client.Post("/v1/chat/completions", nlohmann::json{
        {"model", info.name},
        {"messages", nlohmann::json::array({{{"role", "user"}, {"content", "Hello"}}})},
    }.dump(), "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    CHECK(model->last_request.reasoning_effort == "xhigh");

    response = client.Post("/v1/chat/completions", nlohmann::json{
        {"model", info.name},
        {"messages", nlohmann::json::array({{{"role", "user"}, {"content", "Hello"}}})},
        {"think", "medium"},
    }.dump(), "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    CHECK(model->last_request.reasoning_effort == "medium");
    ts.stop();
}

TEST_CASE("Routes: reasoning effort validation occurs before acquisition",
          "[routes][chat][reasoning][validation]") {
    TestServer ts;
    auto info = make_info("reasoning-model");
    info.reasoning.supported = true;
    info.reasoning.efforts = {"low", "medium", "xhigh"};
    info.reasoning.default_effort = "xhigh";
    ts.registry.register_model(info);
    ts.registry.register_model(make_info("plain-model"));

    for (const auto& body : std::vector<nlohmann::json>{
             {{"model", info.name}, {"messages", nlohmann::json::array()},
              {"reasoning_effort", "maximum"}},
             {{"model", info.name}, {"messages", nlohmann::json::array()},
              {"reasoning_effort", "none"}},
             {{"model", "plain-model"}, {"messages", nlohmann::json::array()},
              {"reasoning_effort", "medium"}},
         }) {
        httplib::Request request;
        request.body = body.dump();
        httplib::Response response;
        handle_chat_completions(request, response, ts.make_deps());
        CHECK(response.status == 400);
    }
    CHECK(ts.metrics.total_requests() == 0);
}

TEST_CASE("Routes: Responses reasoning effort translates for streaming and non-streaming",
          "[routes][responses][reasoning]") {
    TestServer ts;
    auto info = make_info("reasoning-model");
    info.reasoning.supported = true;
    info.reasoning.efforts = {"low", "medium", "xhigh"};
    info.reasoning.default_effort = "xhigh";
    info.reasoning.none_disables = true;
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load(info.name));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    auto response = client.Post("/v1/responses", nlohmann::json{
        {"model", info.name}, {"input", "Hello"},
        {"reasoning", {{"effort", "medium"}}},
    }.dump(), "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    auto* model = dynamic_cast<const IModelMock*>(ts.coordinator.get_model(info.name));
    REQUIRE(model != nullptr);
    CHECK(model->last_request.reasoning_effort == "medium");

    response = client.Post("/v1/responses", nlohmann::json{
        {"model", info.name}, {"input", "Hello"}, {"stream", true},
        {"reasoning", {{"effort", "none"}}},
    }.dump(), "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    CHECK(model->last_request.reasoning_effort == "none");
    ts.stop();
}

TEST_CASE("Routes: POST /v1/responses translates function tools and reasoning", "[routes][responses]") {
    TestServer ts;
    ts.registry.register_model(make_info("chat-model"));
    REQUIRE(ts.coordinator.load("chat-model"));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    auto response = client.Post("/v1/responses", nlohmann::json{
        {"model", "chat-model"}, {"input", "List files"},
        {"tools", nlohmann::json::array({{{"type", "function"},
            {"name", "list_workspace"}, {"parameters", nlohmann::json::object()}}})},
    }.dump(), "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto output = nlohmann::json::parse(response->body)["output"];
    REQUIRE(output.size() == 2);
    REQUIRE(output[0]["type"] == "reasoning");
    REQUIRE(output[0]["content"][0]["text"] == "need a tool");
    REQUIRE(output[1]["type"] == "function_call");
    REQUIRE(output[1]["call_id"] == "call_test");
    REQUIRE(output[1]["name"] == "list_workspace");
    REQUIRE(output[1]["arguments"] == "{\"path\":\".\"}");
    ts.stop();
}

TEST_CASE("Routes: POST /v1/responses maps structured output format", "[routes][responses]") {
    TestServer ts;
    ts.registry.register_model(make_info("chat-model"));
    REQUIRE(ts.coordinator.load("chat-model"));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    auto response = client.Post("/v1/responses", nlohmann::json{
        {"model", "chat-model"}, {"input", "Return JSON"},
        {"text", {{"format", {{"type", "json_schema"}, {"name", "answer"},
            {"schema", {{"type", "object"}}}, {"strict", true}}}}},
    }.dump(), "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    auto* model = dynamic_cast<const IModelMock*>(ts.coordinator.get_model("chat-model"));
    REQUIRE(model != nullptr);
    REQUIRE(model->last_request.output.kind ==
            inference::StructuredOutputKind::JsonSchema);
    REQUIRE(model->last_request.output.name == "answer");
    ts.stop();
}

TEST_CASE("Routes: POST /v1/responses recognizes unavailable stateful fields",
          "[routes][responses]") {
    TestServer ts;
    ts.registry.register_model(make_info("chat-model"));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    auto response = client.Post("/v1/responses", nlohmann::json{
        {"model", "chat-model"}, {"input", "Hello"}, {"store", true},
    }.dump(), "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 400);
    const auto error = nlohmann::json::parse(response->body)["error"];
    REQUIRE(error["code"] == "unsupported_capability");
    REQUIRE(error["param"] == "store");
    ts.stop();
}

TEST_CASE("Routes: Responses top_logprobs reach inference and exact output",
          "[routes][responses][logprobs]") {
    TestServer ts;
    ts.registry.register_model(make_info("chat-model"));
    REQUIRE(ts.coordinator.load("chat-model"));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    auto response = client.Post("/v1/responses", nlohmann::json{
        {"model", "chat-model"}, {"input", "Hello"},
        {"top_logprobs", 1},
        {"include", nlohmann::json::array({"message.output_text.logprobs"})},
    }.dump(), "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto body = nlohmann::json::parse(response->body);
    const auto& values = body["output"][0]["content"][0]["logprobs"];
    REQUIRE(values.size() == 1);
    CHECK(values[0]["token"] == "Hello");
    CHECK(values[0]["logprob"] == Catch::Approx(-0.125));
    CHECK(values[0]["bytes"] == nlohmann::json::array({72, 101, 108, 108, 111}));
    REQUIRE(values[0]["top_logprobs"].size() == 1);
    CHECK(values[0]["top_logprobs"][0]["token"] == "Hi");
    auto* model = dynamic_cast<const IModelMock*>(
        ts.coordinator.get_model("chat-model"));
    REQUIRE(model != nullptr);
    CHECK(model->last_request.logprobs);
    CHECK(model->last_request.top_logprobs == 1);
    ts.stop();
}

TEST_CASE("Routes: Responses include alone requests output logprobs",
          "[routes][responses][logprobs]") {
    TestServer ts;
    ts.registry.register_model(make_info("chat-model"));
    REQUIRE(ts.coordinator.load("chat-model"));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    auto response = client.Post("/v1/responses", nlohmann::json{
        {"model", "chat-model"}, {"input", "Hello"},
        {"include", nlohmann::json::array({"message.output_text.logprobs"})},
    }.dump(), "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto body = nlohmann::json::parse(response->body);
    REQUIRE(body["output"][0]["content"][0]["logprobs"].size() == 1);
    auto* model = dynamic_cast<const IModelMock*>(
        ts.coordinator.get_model("chat-model"));
    REQUIRE(model != nullptr);
    CHECK(model->last_request.logprobs);
    CHECK(model->last_request.top_logprobs == 0);
    ts.stop();
}

TEST_CASE("Responses adapter accepts pinned nested history fields",
          "[routes][responses][adapter]") {
    const auto parsed = parse_openai_responses_request(nlohmann::json{
        {"model", "test-model"},
        {"input", nlohmann::json::array({
            {{"type", "message"}, {"role", "assistant"},
             {"phase", "final_answer"}, {"status", "completed"},
             {"content", nlohmann::json::array({
                 {{"type", "output_text"}, {"text", "prior"},
                  {"annotations", nlohmann::json::array()},
                  {"logprobs", nlohmann::json::array()}},
             })}},
        })},
        {"stream", nullptr}, {"stream_options", nullptr},
        {"max_output_tokens", nullptr}, {"temperature", nullptr},
        {"top_p", nullptr}, {"parallel_tool_calls", nullptr},
        {"metadata", nullptr}, {"reasoning", nullptr}, {"text", nullptr},
    }, false);
    REQUIRE(parsed);
    REQUIRE(parsed->generation.messages.size() == 1);
    const auto* text = std::get_if<inference::TextContent>(
        &parsed->generation.messages[0].content[0]);
    REQUIRE(text != nullptr);
    CHECK(text->text == "prior");
}

TEST_CASE("Routes: POST /v1/responses validates contract before acquisition",
          "[routes][responses][validation]") {
    TestServer ts;
    ts.registry.register_model(make_info("chat-model"));

    const std::vector<nlohmann::json> invalid = {
        {{"model", "chat-model"}, {"input", "Hello"}, {"stream", "yes"}},
        {{"model", "chat-model"}, {"input", "Hello"}, {"max_output_tokens", 0}},
        {{"model", "chat-model"}, {"input", "Hello"}, {"temperature", 2.1}},
        {{"model", "chat-model"}, {"input", "Hello"}, {"top_p", -0.1}},
        {{"model", "chat-model"}, {"input", "Hello"}, {"priority", 101}},
        {{"model", "chat-model"}, {"input", "Hello"},
         {"parallel_tool_calls", "yes"}},
        {{"model", "chat-model"}, {"input", "Hello"},
         {"metadata", nlohmann::json::array()}},
        {{"model", "chat-model"},
         {"input", nlohmann::json::array({
             {{"type", "message"}, {"role", "invalid"}, {"content", "Hello"}},
         })}},
        {{"model", "chat-model"},
         {"input", nlohmann::json::array({
             {{"type", "message"}, {"role", "user"},
              {"content", nlohmann::json::array({
                  {{"type", "input_text"}, {"text", 42}},
              })}},
         })}},
        {{"model", "chat-model"},
         {"input", nlohmann::json::array({
             {{"type", "function_call"}, {"call_id", "c1"}, {"name", "run"},
              {"arguments", nlohmann::json::object()}},
         })}},
        {{"model", "chat-model"},
         {"input", nlohmann::json::array({
             {{"type", "function_call_output"}, {"call_id", "c1"},
              {"output", nlohmann::json::object()}},
         })}},
        {{"model", "chat-model"}, {"input", "Hello"},
         {"tools", nlohmann::json::array({
             {{"type", "function"}, {"name", "run"},
              {"parameters", nlohmann::json::array()}},
         })}},
        {{"model", "chat-model"}, {"input", "Hello"},
         {"tool_choice", "sometimes"}},
        {{"model", "chat-model"}, {"input", "Hello"},
         {"text", {{"format", {{"type", "json_schema"},
                                {"schema", nlohmann::json::object()}}}}}},
    };

    for (const auto& body : invalid) {
        httplib::Request request;
        request.body = body.dump();
        httplib::Response response;
        handle_responses(request, response, ts.make_deps());
        CHECK(response.status == 400);
    }
    CHECK(ts.metrics.total_requests() == 0);
}

TEST_CASE("Routes: POST /v1/responses streams typed reasoning and tool events", "[routes][responses]") {
    TestServer ts;
    ts.registry.register_model(make_info("chat-model"));
    REQUIRE(ts.coordinator.load("chat-model"));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    client.set_read_timeout(std::chrono::seconds(5));
    auto response = client.Post("/v1/responses", nlohmann::json{
        {"model", "chat-model"}, {"input", "List files"}, {"stream", true},
        {"tools", nlohmann::json::array({{{"type", "function"},
            {"name", "list_workspace"}, {"parameters", nlohmann::json::object()}}})},
    }.dump(), "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    REQUIRE(response->get_header_value_count("Content-Type") == 1);
    CHECK(response->get_header_value("Content-Type") == "text/event-stream");
    REQUIRE(response->body.find("event: response.created") != std::string::npos);
    REQUIRE(response->body.find("event: response.reasoning_text.delta") != std::string::npos);
    REQUIRE(response->body.find("event: response.function_call_arguments.delta") != std::string::npos);
    REQUIRE(response->body.find("event: response.function_call_arguments.done") != std::string::npos);
    REQUIRE(response->body.find("event: response.completed") != std::string::npos);
    REQUIRE(response->body.find("data: [DONE]") == std::string::npos);
    const auto fixture_path = std::filesystem::path(INFERDECK_SOURCE_DIR) /
        "tests/fixtures/openai_adapter_golden.json";
    std::ifstream fixture_input(fixture_path, std::ios::binary);
    REQUIRE(fixture_input.good());
    const auto fixture = nlohmann::json::parse(fixture_input);
    nlohmann::json event_types = nlohmann::json::array();
    std::size_t offset = 0;
    while ((offset = response->body.find("event: ", offset)) != std::string::npos) {
        const auto end = response->body.find('\n', offset);
        REQUIRE(end != std::string::npos);
        event_types.push_back(response->body.substr(offset + 7, end - offset - 7));
        offset = end + 1;
    }
    CHECK(event_types == fixture["responses_event_types"]);
    std::optional<std::int64_t> created_at;
    offset = 0;
    while ((offset = response->body.find("data: ", offset)) !=
           std::string::npos) {
        const auto end = response->body.find('\n', offset);
        REQUIRE(end != std::string::npos);
        const auto data = response->body.substr(
            offset + 6, end - offset - 6);
        offset = end + 1;
        const auto event = nlohmann::json::parse(data);
        if (!event.contains("response")) continue;
        check_schema(event["response"],
                     event["type"] == "response.completed"
                         ? "responses_completed"
                         : "responses_in_progress");
        CHECK(event["response"]["model"] == "chat-model");
        const auto event_created =
            event["response"]["created_at"].get<std::int64_t>();
        if (!created_at) created_at = event_created;
        CHECK(event_created == *created_at);
        CHECK(event["response"]["store"] == false);
        CHECK(event["response"]["truncation"] == "disabled");
        if (event["type"] == "response.completed") {
            CHECK(event["response"]["output_text"].is_string());
            CHECK(event["response"]["completed_at"].is_number_integer());
        } else {
            CHECK_FALSE(event["response"].contains("completed_at"));
        }
    }
    REQUIRE(created_at.has_value());
    ts.stop();
}

TEST_CASE("Routes: POST /v1/images/generations returns base64 images", "[routes][images]") {
    TestServer ts;
    auto info = make_info("image-model");
    info.runtime = "stable_diffusion_cpp";
    info.modality = "image";
    info.capabilities = {"image_generation"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load("image-model"));
    REQUIRE(ts.start());
    httplib::Client client("127.0.0.1", ts.port);
    auto response = client.Post("/v1/images/generations",
        nlohmann::json{{"model", "image-model"}, {"prompt", "a lighthouse"},
                       {"size", "512x512"}, {"n", 2}}.dump(),
        "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    CHECK_FALSE(response->has_header("X-InferDeck-Job-Id"));
    const auto body = nlohmann::json::parse(response->body);
    check_schema(body, "images");
    REQUIRE(body["data"].size() == 2);
    CHECK(body["output_format"] == "png");
    CHECK(body["data"][0]["b64_json"] == "iVBORw==");
    check_schema(body["data"][0], "image");
    const auto rows = ts.stats_db.recent_requests(1);
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].endpoint == "/v1/images/generations");
    CHECK(rows[0].protocol_profile == "strict_openai");
    CHECK(rows[0].modality == "image_generation");
    CHECK(rows[0].output_image_count == 2);
    CHECK(rows[0].generation_duration_ms == Catch::Approx(12.0));
    CHECK_FALSE(rows[0].request_id.empty());
    ts.stop();
}

TEST_CASE("Routes: POST /v1/decisions answers typed questions in the OpenAI shape",
          "[routes][decisions]") {
    TestServer ts;
    auto info = make_info("decision-model");
    info.runtime = "jev_style";
    info.modality = "decision";
    info.capabilities = {"decisions"};
    ts.registry.register_factory("jev_style", [](const ModelInfo& model) {
        return std::make_unique<IModelMock>(model);
    });
    ts.registry.register_model(info);
    ts.registry.register_model(make_info("chat-only"));
    REQUIRE(ts.coordinator.load("decision-model"));
    REQUIRE(ts.coordinator.load("chat-only"));
    REQUIRE(ts.start());
    httplib::Client client("127.0.0.1", ts.port);
    const auto post = [&](const nlohmann::json& body) {
        auto response = client.Post("/v1/decisions", body.dump(), "application/json");
        REQUIRE(response);
        return *response;
    };
    const nlohmann::json questions = nlohmann::json::array({
        {{"type", "predicate"}, {"name", "damaged"}, {"instructions", "Is the item damaged?"}},
        {{"type", "choice"}, {"name", "team"}, {"instructions", "Which team?"},
         {"choices", {{{"value", "billing"}, {"description", "payments"}}, {{"value", true}}, {{"value", "other"}}}}},
        {{"type", "score"}, {"instructions", "How severe?"},
         {"levels", {{{"label", "Cosmetic"}}, {{"label", "Blocking"}, {"description", "cannot work"}}}}},
    });
    const auto ok = post({{"model", "decision-model"},
                          {"input", {{{"role", "user"}, {"content", "The screen arrived cracked."}}}},
                          {"questions", questions}, {"prompt_cache_key", "k"}});
    REQUIRE(ok.status == 200);
    const auto body = nlohmann::json::parse(ok.body);
    CHECK(body["model"] == "decision-model");
    REQUIRE(body["answers"].size() == 3);
    CHECK(body["answers"][0] == nlohmann::json{{"type", "predicate"}, {"name", "damaged"},
                                               {"probability", 0.3}});
    const auto& choice = body["answers"][1];
    CHECK(choice["choice"] == "billing");
    CHECK(choice["confidence"].get<double>() == Catch::Approx(0.55));
    CHECK(choice["probabilities"][1] == nlohmann::json{{"value", true}, {"probability", 0.15}});
    const auto& score = body["answers"][2];
    CHECK(score["name"].is_null());
    CHECK(score["score"].get<double>() == Catch::Approx(0.3));
    CHECK(score["probabilities"][1]["label"] == "Blocking");
    CHECK(score["probabilities"][1]["value"] == 1);
    CHECK(body["usage"]["input_tokens"] == 42);
    CHECK(body["usage"]["output_tokens"] == 0);
    CHECK(body["usage"]["total_tokens"] == 42);
    const auto* backend = dynamic_cast<const IModelMock*>(ts.coordinator.get_backend("decision-model"));
    REQUIRE(backend != nullptr);
    CHECK(backend->last_decision_request.input == "user: The screen arrived cracked.");
    CHECK(backend->last_decision_request.questions[1].options[1].label == "true");
    CHECK(backend->last_decision_request.questions[2].options[1].description == "cannot work");

    const auto single = nlohmann::json::array({questions[0]});
    CHECK(post({{"model", "chat-only"}, {"input", "x"}, {"questions", single}}).status == 400);
    CHECK(post({{"model", "missing"}, {"input", "x"}, {"questions", single}}).status == 404);
    CHECK(post({{"model", "decision-model"}, {"input", "x"}, {"questions", nlohmann::json::array()}}).status == 400);
    CHECK(post({{"model", "decision-model"}, {"input", "x"}, {"questions", single}, {"stream", true}}).status == 400);
    CHECK(post({{"model", "decision-model"}, {"input", "x"},
                {"questions", {{{"type", "choice"}, {"instructions", "?"},
                                {"choices", {{{"value", "a"}}, {{"value", "a"}}}}}}}}).status == 400);
    CHECK(post({{"model", "decision-model"},
                {"input", {{{"role", "user"}, {"content", {{{"type", "input_image"}, {"image_url", "data:,"}}}}}}},
                {"questions", single}}).status == 400);
    CHECK(ts.coordinator.active_request_count() == 0);
    ts.stop();
}

TEST_CASE("Image editing accepts reference images only on InferDeck routes for capable models",
          "[routes][images][edit]") {
    TestServer ts;
    auto editor = make_info("edit-model");
    editor.runtime = "stable_diffusion_cpp";
    editor.modality = "image";
    editor.capabilities = {"image_generation", "image_editing"};
    ts.registry.register_model(editor);
    auto generator = editor;
    generator.name = "generate-only";
    generator.capabilities = {"image_generation"};
    ts.registry.register_model(generator);
    REQUIRE(ts.coordinator.load("edit-model"));
    REQUIRE(ts.coordinator.load("generate-only"));

    const auto post = [&](const std::string& path, const std::string& model,
                          nlohmann::json references) {
        httplib::Request request;
        request.is_connection_closed = [] { return false; };
        request.path = path;
        request.body = nlohmann::json{{"model", model}, {"prompt", "make the sign red"},
                                      {"size", "512x512"},
                                      {"reference_images", std::move(references)}}.dump();
        httplib::Response response;
        handle_image_generations(request, response, ts.make_deps());
        return response;
    };
    const std::string control = "/api/inferdeck/v1/media/images/generations";
    const nlohmann::json one = nlohmann::json::array({"data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAEAAAABAAAAAAAAAAAA="});

    const auto edited = post(control, "edit-model", one);
    REQUIRE(edited.status == 200);
    const auto* backend = dynamic_cast<const IModelMock*>(ts.coordinator.get_backend("edit-model"));
    REQUIRE(backend != nullptr);
    REQUIRE(backend->last_image_request.reference_images.size() == 1);
    CHECK(backend->last_image_request.reference_images[0] ==
          std::vector<std::byte>{std::byte{0x89}, std::byte{0x50}, std::byte{0x4e}, std::byte{0x47}, std::byte{0x0d}, std::byte{0x0a}, std::byte{0x1a}, std::byte{0x0a}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x0d}, std::byte{0x49}, std::byte{0x48}, std::byte{0x44}, std::byte{0x52}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x40}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x40}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}});

    const auto strict = post("/v1/images/generations", "edit-model", one);
    CHECK(strict.status == 400);
    CHECK(nlohmann::json::parse(strict.body)["error"]["code"] == "unsupported_parameter");

    const auto incapable = post(control, "generate-only", one);
    CHECK(incapable.status == 400);
    CHECK(nlohmann::json::parse(incapable.body)["error"]["message"] ==
          "model does not support image editing");

    CHECK(post(control, "edit-model", nlohmann::json::array({"not-a-data-url"})).status == 400);
    CHECK(post(control, "edit-model", nlohmann::json::array({"data:image/png;base64,AQID"})).status == 400);
    CHECK(post(control, "edit-model", nlohmann::json::array({"data:image/png;base64,iVBORw0KGgoAAAANSUhEUgABhqAAAYagAAAAAAAAAAA="})).status == 400);
    CHECK(post(control, "edit-model", nlohmann::json::array({one[0], one[0], one[0], one[0], one[0]})).status == 400);
    CHECK(ts.coordinator.active_request_count() == 0);
}

TEST_CASE("Image edits route accepts multipart uploads over HTTP",
          "[routes][images][edit]") {
    TestServer ts;
    auto editor = make_info("edit-model");
    editor.runtime = "stable_diffusion_cpp";
    editor.modality = "image";
    editor.capabilities = {"image_generation", "image_editing"};
    ts.registry.register_model(editor);
    auto generator = editor;
    generator.name = "generate-only";
    generator.capabilities = {"image_generation"};
    ts.registry.register_model(generator);
    REQUIRE(ts.coordinator.load("edit-model"));
    REQUIRE(ts.coordinator.load("generate-only"));
    REQUIRE(ts.start());
    httplib::Client client("127.0.0.1", ts.port);

    const auto png = [](std::uint32_t width, std::uint32_t height) {
        std::string bytes("\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR", 16);
        for (const std::uint32_t value : {width, height}) {
            for (int shift = 24; shift >= 0; shift -= 8) {
                bytes.push_back(static_cast<char>((value >> shift) & 0xFF));
            }
        }
        bytes.append(8, '\0');
        return bytes;
    };
    const std::string image = png(64, 64);
    using Items = httplib::UploadFormDataItems;
    const auto fields = [] {
        return Items{{"model", "edit-model", "", ""}, {"prompt", "make it red", "", ""},
                     {"size", "512x512", "", ""}};
    };
    const auto post = [&](Items items, const std::string& path = "/v1/images/edits") {
        return client.Post(path, items);
    };
    const auto code = [](const httplib::Result& response) {
        return nlohmann::json::parse(response->body)["error"]["code"].get<std::string>();
    };

    auto items = fields();
    items.push_back({"image[]", image, "a.png", "image/png"});
    items.push_back({"image[]", image, "b.bin", "application/octet-stream"});
    auto ok = post(items);
    REQUIRE(ok);
    REQUIRE(ok->status == 200);
    const auto parsed = nlohmann::json::parse(ok->body);
    CHECK(parsed["output_format"] == "png");
    CHECK(parsed["data"].size() == 1);
    CHECK(parsed["data"][0].contains("b64_json"));
    const auto* backend = dynamic_cast<const IModelMock*>(ts.coordinator.get_backend("edit-model"));
    REQUIRE(backend != nullptr);
    REQUIRE(backend->last_image_request.reference_images.size() == 2);
    CHECK(backend->last_image_request.reference_images[0].size() == image.size());

    items = fields();
    items.push_back({"image", image, "a.jpg", "image/jpeg"});
    CHECK(post(items)->status == 200);
    CHECK(post(items, "/api/inferdeck/v1/media/images/edits")->status == 200);

    CHECK(post(fields())->status == 400);
    items = fields();
    items.push_back({"image", "not an image", "a.png", "image/png"});
    CHECK(post(items)->status == 400);
    items = fields();
    items.push_back({"image", png(100000, 100000), "a.png", "image/png"});
    CHECK(post(items)->status == 400);
    items = fields();
    items.push_back({"image", png(8192, 8192), "a.png", "image/png"});
    CHECK(post(items)->status == 400);
    items = fields();
    for (int index = 0; index < 5; ++index) items.push_back({"image", image, "a.png", "image/png"});
    CHECK(post(items)->status == 400);
    items = fields();
    items.push_back({"photo", image, "a.png", "image/png"});
    CHECK(code(post(items)) == "unsupported_parameter");
    items = fields();
    items.push_back({"mask", image, "m.png", "image/png"});
    items.push_back({"image", image, "a.png", "image/png"});
    CHECK(code(post(items)) == "unsupported_capability");
    items = fields();
    items.push_back({"mask", "x", "", ""});
    items.push_back({"image", image, "a.png", "image/png"});
    CHECK(code(post(items)) == "unsupported_capability");
    items = fields();
    items.push_back({"image", "text", "", ""});
    CHECK(post(items)->status == 400);
    items = fields();
    items.push_back({"model", "edit-model", "", ""});
    items.push_back({"image", image, "a.png", "image/png"});
    CHECK(post(items)->status == 400);
    items = fields();
    items.push_back({"n", "two", "", ""});
    items.push_back({"image", image, "a.png", "image/png"});
    CHECK(post(items)->status == 400);
    items = fields();
    items.push_back({"stream", "true", "", ""});
    items.push_back({"image", image, "a.png", "image/png"});
    CHECK(post(items)->status == 400);
    items = fields();
    items.push_back({"reference_images", "x", "", ""});
    items.push_back({"image", image, "a.png", "image/png"});
    CHECK(code(post(items)) == "unsupported_parameter");
    items = fields();
    items.push_back({"input_fidelity", "high", "", ""});
    items.push_back({"image", image, "a.png", "image/png"});
    CHECK(code(post(items)) == "unsupported_capability");
    items = fields();
    items.push_back({"input_fidelity", "low", "", ""});
    items.push_back({"image", image, "a.png", "image/png"});
    CHECK(post(items)->status == 200);

    items = {{"model", "generate-only", "", ""}, {"prompt", "x", "", ""},
             {"image", image, "a.png", "image/png"}};
    CHECK(post(items)->status == 400);

    items = fields();
    items.push_back({"image", std::string(13U * 1024U * 1024U, 'x'), "a.png", "image/png"});
    CHECK(post(items)->status == 400);
    items = fields();
    for (int index = 0; index < 2; ++index) {
        std::string large = png(64, 64);
        large.resize(11U * 1024U * 1024U, '\0');
        items.push_back({"image", large, "a.png", "image/png"});
    }
    const auto too_large = post(items);
    REQUIRE(too_large);
    CHECK(too_large->status == 413);
    CHECK(code(too_large) == "request_too_large");

    const auto json_body = client.Post("/v1/images/edits", "{}", "application/json");
    REQUIRE(json_body);
    CHECK(json_body->status == 400);
    CHECK(ts.coordinator.active_request_count() == 0);
    ts.stop();
}

TEST_CASE("Media routes select personal defaults and preserve explicit model selection",
          "[routes][media-defaults]") {
    for (const std::string modality : {"image", "music", "video"}) {
        CAPTURE(modality);
        TestServer ts;
        const std::string runtime = modality == "image" ? "stable_diffusion_cpp" :
            modality == "music" ? "ace_step_cpp" : "ltx_video_cpp";
        const std::string capability = modality == "image" ? "image_generation" :
            modality == "music" ? "audio_generation" : "video_generation";
        const std::string path = modality == "image" ? "/v1/images/generations" :
            modality == "music" ? "/api/inferdeck/v1/audio/generations" :
            "/api/inferdeck/v1/video/generations";
        auto info = make_info("preferred-media");
        info.runtime = runtime;
        info.modality = capability;
        info.capabilities = {capability};
        ts.registry.register_model(info);
        ts.media_default_models[modality] = info.name;
        ts.voice_default_model = "chat-default";
        REQUIRE(ts.coordinator.load(info.name));
        REQUIRE(ts.start());
        httplib::Client client("127.0.0.1", ts.port);
        const auto response = client.Post(path,
            nlohmann::json{{"prompt", "a quiet forest"}}.dump(), "application/json");
        REQUIRE(response);
        REQUIRE(response->status == 200);
        const auto rows = ts.stats_db.recent_requests(1);
        REQUIRE(rows.size() == 1);
        CHECK(rows[0].model == info.name);
        const auto explicit_model = client.Post(path,
            nlohmann::json{{"model", "missing-explicit-model"},
                           {"prompt", "a quiet forest"}}.dump(), "application/json");
        REQUIRE(explicit_model);
        CHECK(explicit_model->status == 404);
        ts.stop();
    }
}

TEST_CASE("Media history persists generated outputs and useful attempt details",
          "[routes][media-history]") {
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() /
        ("inferdeck-media-history-" +
         std::to_string(
             std::chrono::steady_clock::now()
                 .time_since_epoch()
                 .count()));
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    REQUIRE(configure_media_history(root));

    TestServer ts;
    auto info = make_info("history-image-model");
    info.runtime = "stable_diffusion_cpp";
    info.modality = "image";
    info.capabilities = {"image_generation"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load(info.name));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    const auto response = client.Post(
        "/v1/images/generations",
        nlohmann::json{
            {"model", info.name},
            {"prompt", "a persistent lighthouse"},
            {"size", "512x512"},
            {"n", 2},
        }.dump(),
        "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    ts.stop();

    nlohmann::json jobs = media_jobs();
    REQUIRE(jobs.size() == 1);
    const std::uint64_t id = jobs[0]["id"];
    CHECK(jobs[0]["model"] == info.name);
    CHECK(jobs[0]["prompt"] == "a persistent lighthouse");
    CHECK(jobs[0]["parameters"]["size"] == "512x512");
    CHECK(jobs[0]["parameters"]["count"] == 2);
    CHECK(jobs[0]["state"] == "completed");
    CHECK(jobs[0]["progress"] == 100);
    CHECK(jobs[0]["created_at_unix_ms"].get<std::int64_t>() > 0);
    CHECK(jobs[0]["finished_at_unix_ms"].get<std::int64_t>() >=
          jobs[0]["created_at_unix_ms"].get<std::int64_t>());
    REQUIRE(jobs[0]["outputs"].size() == 2);
    CHECK(jobs[0]["outputs"][0]["content_type"] == "image/png");
    CHECK(jobs[0]["outputs"][0]["url"] ==
          "/api/inferdeck/v1/media/jobs/" + std::to_string(id) +
              "/outputs/0");

    auto output = media_job_output(id, 0);
    REQUIRE(output);
    CHECK(output->content_type == "image/png");
    CHECK_FALSE(output->body.empty());

    REQUIRE(configure_media_history(root));
    jobs = media_jobs();
    REQUIRE(jobs.size() == 1);
    CHECK(jobs[0]["id"] == id);
    output = media_job_output(id, 0);
    REQUIRE(output);
    CHECK_FALSE(output->body.empty());

    REQUIRE(configure_media_history({}));
    std::filesystem::remove_all(root, ignored);
}

TEST_CASE("Concurrent media history writes retain all terminal job states",
          "[routes][media-history]") {
    const auto root = std::filesystem::temp_directory_path() /
        ("inferdeck-media-concurrent-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    struct HistoryReset {
        std::filesystem::path root;
        ~HistoryReset() {
            (void)configure_media_history({});
            std::error_code ignored;
            std::filesystem::remove_all(root, ignored);
        }
    } cleanup{root};
    REQUIRE(configure_media_history(root));
    TestServer ts;
    auto info = make_info("concurrent-history-image");
    info.runtime = "stable_diffusion_cpp";
    info.modality = "image";
    info.capabilities = {"image_generation"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load(info.name));
    REQUIRE(ts.start());
    constexpr std::size_t request_count = 8;
    std::array<int, request_count> statuses{};
    std::vector<std::jthread> clients;
    for (std::size_t index = 0; index < request_count; ++index) {
        clients.emplace_back([&ts, &info, &statuses, index] {
            httplib::Client client("127.0.0.1", ts.port);
            client.set_read_timeout(10, 0);
            const auto response = client.Post("/v1/images/generations",
                nlohmann::json{{"model", info.name},
                               {"prompt", "history " + std::to_string(index)},
                               {"size", "512x512"}}.dump(), "application/json");
            statuses[index] = response ? response->status : 0;
        });
    }
    clients.clear();
    ts.stop();
    for (const int status : statuses) CHECK(status == 200);
    const auto current = media_jobs();
    REQUIRE(current.size() == request_count);
    std::ifstream input(root / "history.json");
    const auto persisted = nlohmann::json::parse(input);
    REQUIRE(persisted["jobs"].size() == request_count);
    for (const auto& job : persisted["jobs"]) {
        CHECK(job["state"] == "completed");
        CHECK(job["progress"] == 100);
        CHECK(job["outputs"].size() == 1);
    }
    REQUIRE(configure_media_history(root));
    const auto restored = media_jobs();
    REQUIRE(restored.size() == current.size());
    CHECK(restored == current);
}

TEST_CASE("Strict Images separates unknown fields from model capabilities",
          "[routes][images][profile]") {
    TestServer ts;
    auto info = make_info("image-profile-model");
    info.runtime = "stable_diffusion_cpp";
    info.modality = "image";
    info.capabilities = {"image_generation"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load("image-profile-model"));
    auto strict_deps = ts.make_deps();
    const std::vector<std::pair<std::string, nlohmann::json>> extensions{
        {"negative_prompt", "fog"},
        {"seed", 42},
        {"steps", 10},
        {"guidance_scale", 5.0},
        {"future_extension", true},
        {"background", "transparent"},
        {"moderation", "low"},
        {"output_compression", 90},
        {"output_format", "jpeg"},
        {"partial_images", 1},
        {"quality", "high"},
        {"response_format", "url"},
        {"stream", true},
        {"style", "natural"},
    };
    for (const auto& [field, value] : extensions) {
        httplib::Request request;
        request.is_connection_closed = [] { return false; };
        nlohmann::json body{{"model", "image-profile-model"},
                            {"prompt", "a lighthouse"},
                            {"size", "512x512"}};
        body[field] = value;
        request.body = body.dump();
        httplib::Response response;
        handle_image_generations(request, response, strict_deps);
        REQUIRE(response.status == 400);
        const bool standard_field = field == "background" ||
            field == "moderation" || field == "output_compression" ||
            field == "output_format" || field == "partial_images" ||
            field == "quality" || field == "response_format" ||
            field == "stream" || field == "style";
        CHECK(nlohmann::json::parse(response.body)["error"]["code"] ==
              (standard_field ? "unsupported_capability"
                              : "unsupported_parameter"));
        CHECK(ts.coordinator.active_request_count() == 0);
    }

    httplib::Request compatible_request;
    compatible_request.is_connection_closed = [] { return false; };
    compatible_request.body = nlohmann::json{
        {"model", "image-profile-model"},
        {"prompt", "a lighthouse"},
        {"size", "512x512"},
        {"background", "auto"},
        {"moderation", "auto"},
        {"output_format", "png"},
        {"partial_images", 0},
        {"quality", "auto"},
        {"response_format", "b64_json"},
        {"stream", false},
        {"user", "local-user"},
    }.dump();
    httplib::Response compatible_response;
    handle_image_generations(compatible_request, compatible_response,
                             strict_deps);
    REQUIRE(compatible_response.status == 200);
    CHECK(nlohmann::json::parse(compatible_response.body)["output_format"] ==
          "png");
    CHECK(ts.coordinator.active_request_count() == 0);

    const std::vector<nlohmann::json> malformed{
        nlohmann::json::array(),
        {{"model", "missing"}, {"prompt", 42}},
        {{"model", "missing"}, {"prompt", "valid"}, {"n", "two"}},
        {{"model", "missing"}, {"prompt", "valid"}, {"size", 512}},
        {{"model", "missing"}, {"prompt", "valid"}, {"stream", "false"}},
        {{"model", "missing"}, {"prompt", "valid"}, {"user", 42}},
    };
    for (const auto& body : malformed) {
        httplib::Request invalid_request;
        invalid_request.body = body.dump();
        httplib::Response invalid_response;
        handle_image_generations(invalid_request, invalid_response,
                                 strict_deps);
        INFO(body.dump());
        CHECK(invalid_response.status == 400);
        CHECK(ts.coordinator.active_request_count() == 0);
    }

    auto derivative_deps = ts.make_deps();
    derivative_deps.compatibility_profile =
        CompatibilityProfile::OpenAIDerivative;
    httplib::Request request;
    request.is_connection_closed = [] { return false; };
    request.body = nlohmann::json{
        {"model", "image-profile-model"},
        {"prompt", "a lighthouse"},
        {"size", "512x512"},
        {"negative_prompt", "fog"},
        {"seed", 42},
        {"steps", 10},
        {"guidance_scale", 5.0},
    }.dump();
    httplib::Response response;
    handle_image_generations(request, response, derivative_deps);
    REQUIRE(response.status == 200);
    CHECK(response.has_header("X-InferDeck-Job-Id"));
    CHECK(ts.coordinator.active_request_count() == 0);
}

TEST_CASE("Image capability rejection precedes model loading on both API surfaces",
          "[routes][images][image-capability-preflight]")
{
    for (const std::string path : {"/v1/images/generations",
                                  "/api/inferdeck/v1/media/images/generations"})
    {
        INFO(path);
        TestServer server;
        std::atomic<int> creations{0};
        server.registry.set_factory([&](const ModelInfo& info)
        {
            ++creations;
            return std::make_unique<IModelMock>(info);
        });
        server.registry.register_model(make_info("resident-peer"));
        server.registry.register_model(make_info("unloaded-text"));
        REQUIRE(server.coordinator.load("resident-peer"));
        const IBackend* peer = server.coordinator.get_backend("resident-peer");
        const nlohmann::json initial_jobs = media_jobs();
        GatewayDeps deps = server.make_deps();
        deps.auto_swap = true;
        httplib::Request request;
        request.method = "POST";
        request.path = path;
        request.set_header("Content-Type", "application/json");
        request.is_connection_closed = [] { return false; };
        request.body = nlohmann::json{
            {"model", "unloaded-text"}, {"prompt", "a lighthouse"},
            {"size", "512x512"}}.dump();
        httplib::Response response;
        handle_image_generations(request, response, deps);

        CHECK(response.status == 400);
        CHECK(nlohmann::json::parse(response.body)["error"]["code"] ==
              "unsupported_image_model");
        CHECK(creations.load() == 1);
        CHECK_FALSE(server.coordinator.is_loaded("unloaded-text"));
        CHECK(server.coordinator.is_ready("resident-peer"));
        CHECK(server.coordinator.get_backend("resident-peer") == peer);
        CHECK(server.coordinator.get_loaded_model() == "resident-peer");
        CHECK(server.swap_tracker.snapshot().target.empty());
        CHECK(server.coordinator.active_request_count() == 0);
        CHECK(server.coordinator.queued_request_count() == 0);
        CHECK(media_jobs() == initial_jobs);
        CHECK(server.stats_db.recent_requests(1).empty());
    }
}

TEST_CASE("Image jobs can be cancelled through the shared tracker", "[routes][images][cancel]") {
    TestServer ts;
    auto info = make_info("cancel-image");
    info.runtime = "stable_diffusion_cpp";
    info.modality = "image";
    info.capabilities = {"image_generation"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load("cancel-image"));
    const auto* backend = dynamic_cast<const IModelMock*>(ts.coordinator.get_backend("cancel-image"));
    REQUIRE(backend);
    const_cast<IModelMock*>(backend)->block_media_until_cancel.store(true);
    REQUIRE(ts.start());
    std::atomic<int> status{0};
    std::thread request([&] {
        httplib::Client client("127.0.0.1", ts.port);
        auto response = client.Post("/v1/images/generations",
            nlohmann::json{{"model", "cancel-image"}, {"prompt", "cancel me"},
                           {"size", "512x512"}}.dump(), "application/json");
        status.store(response ? response->status : -1);
    });
    std::uint64_t job_id = 0;
    for (int attempt = 0; attempt < 100 && job_id == 0; ++attempt) {
        for (const auto& job : media_jobs()) {
            if (job["model"] == "cancel-image" && job["state"] == "running") job_id = job["id"];
        }
        if (job_id == 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(job_id > 0);
    REQUIRE(cancel_media_job(job_id));
    request.join();
    CHECK(status.load() == 408);
    const auto rows = ts.stats_db.recent_requests(1);
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].status_code == 499);
    ts.stop();
}

TEST_CASE("InferDeck video generation returns AVI and restores its saved output",
          "[routes][video-generation][media-history]") {
    const auto root = std::filesystem::temp_directory_path() /
        ("inferdeck-video-history-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()));
    struct Cleanup {
        std::filesystem::path root;
        ~Cleanup() {
            (void)configure_media_history({});
            std::error_code ignored;
            std::filesystem::remove_all(root, ignored);
        }
    } cleanup{root};
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    REQUIRE(configure_media_history(root));

    TestServer ts;
    ModelInfo info = make_info("ltx-video");
    info.runtime = "ltx_video_cpp";
    info.modality = "video";
    info.capabilities = {"video_generation"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load(info.name));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    const auto response = client.Post(
        "/api/inferdeck/v1/video/generations",
        nlohmann::json{
            {"model", info.name},
            {"prompt", "a lighthouse in rain"},
            {"negative_prompt", "text"},
            {"width", 512},
            {"height", 320},
            {"frames", 33},
            {"fps", 24},
            {"steps", 20},
            {"seed", -1},
            {"guidance_scale", 6.0},
        }.dump(), "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    CHECK(response->get_header_value("Content-Type") == "video/x-msvideo");
    CHECK(response->body.substr(0, 4) == "RIFF");
    CHECK_FALSE(response->get_header_value("X-InferDeck-Job-Id").empty());
    CHECK(response->get_header_value("X-InferDeck-Video-Duration-Seconds") ==
          "1.375000");
    const auto mp4_response = client.Post("/api/inferdeck/v1/video/generations", nlohmann::json{{"model", info.name}, {"prompt", "mp4"}, {"negative_prompt", "text"}, {"width", 512}, {"height", 320}, {"frames", 33}, {"fps", 24}, {"steps", 20}, {"seed", -1}, {"guidance_scale", 6.0}}.dump(), "application/json");
    REQUIRE(mp4_response);
    CHECK(mp4_response->status == 200);
    CHECK(mp4_response->get_header_value("Content-Type") == "video/mp4");
    CHECK(mp4_response->body == response->body);
    ts.stop();

    const auto jobs = media_jobs();
    REQUIRE(jobs.size() == 2);
    const std::uint64_t id = jobs[1]["id"];
    CHECK(jobs[1]["modality"] == "video_generation");
    CHECK(jobs[1]["parameters"]["width"] == 512);
    CHECK(jobs[1]["parameters"]["height"] == 320);
    CHECK(jobs[1]["parameters"]["frames"] == 33);
    CHECK(jobs[1]["parameters"]["fps"] == 24);
    CHECK(jobs[1]["parameters"]["steps"] == 20);
    CHECK(jobs[1]["state"] == "completed");
    REQUIRE(jobs[1]["outputs"].size() == 1);
    CHECK(jobs[1]["outputs"][0]["content_type"] == "video/x-msvideo");
    CHECK(std::string(jobs[1]["outputs"][0]["filename"]).ends_with(".avi"));

    auto output = media_job_output(id, 0);
    REQUIRE(output);
    CHECK(output->content_type == "video/x-msvideo");
    CHECK(output->body == response->body);

    REQUIRE(configure_media_history(root));
    output = media_job_output(id, 0);
    REQUIRE(output);
    CHECK(output->content_type == "video/x-msvideo");
    CHECK(output->body == response->body);
    const std::uint64_t mp4_id = jobs[0]["id"];
    REQUIRE(jobs[0]["outputs"].size() == 1);
    CHECK(jobs[0]["outputs"][0]["content_type"] == "video/mp4");
    CHECK(std::string(jobs[0]["outputs"][0]["filename"]).ends_with(".mp4"));
    auto mp4_output = media_job_output(mp4_id, 0);
    REQUIRE(mp4_output);
    CHECK(mp4_output->content_type == "video/mp4");
    CHECK(mp4_output->body == mp4_response->body);
    REQUIRE(configure_media_history(root));
    mp4_output = media_job_output(mp4_id, 0);
    REQUIRE(mp4_output);
    CHECK(mp4_output->content_type == "video/mp4");
    CHECK(mp4_output->body == mp4_response->body);
}

TEST_CASE("Video validation and backend failures happen before or after admission",
          "[routes][video-generation][validation]") {
    (void)configure_media_history({});
    TestServer ts;
    ModelInfo info = make_info("video-validation");
    info.runtime = "ltx_video_cpp";
    info.modality = "video";
    info.capabilities = {"video_generation"};
    ts.registry.register_model(info);
    REQUIRE(ts.start());

    const auto initial_jobs = media_jobs().size();
    httplib::Client client("127.0.0.1", ts.port);
    const std::vector<nlohmann::json> invalid{
        {{"model", info.name}, {"prompt", "bad"}, {"width", 513}},
        {{"model", info.name}, {"prompt", "bad"}, {"frames", 122}},
        {{"model", info.name}, {"prompt", "bad"}, {"steps", 51}},
        {{"model", info.name}, {"prompt", "bad"}, {"future", true}},
        {{"model", info.name}, {"prompt", "bad"}, {"width", std::numeric_limits<std::uint64_t>::max()}},
        {{"model", info.name}, {"prompt", "bad"}, {"seed", std::numeric_limits<std::uint64_t>::max()}},
    };
    for (const auto& body : invalid) {
        const auto response = client.Post(
            "/api/inferdeck/v1/video/generations", body.dump(),
            "application/json");
        REQUIRE(response);
        CHECK(response->status == 400);
    }
    CHECK_FALSE(ts.coordinator.is_loaded(info.name));
    const auto unknown = client.Post(
        "/api/inferdeck/v1/video/generations",
        nlohmann::json{{"model", "missing-video"}, {"prompt", "unknown"}}.dump(),
        "application/json");
    REQUIRE(unknown);
    CHECK(unknown->status == 404);
    CHECK(media_jobs().size() == initial_jobs);
    CHECK(ts.swap_tracker.snapshot().target.empty());

    REQUIRE(ts.coordinator.load(info.name));
    const auto* backend = dynamic_cast<const IModelMock*>(
        ts.coordinator.get_backend(info.name));
    REQUIRE(backend);
    const_cast<IModelMock*>(backend)->video_should_fail.store(true);
    const auto failed = client.Post(
        "/api/inferdeck/v1/video/generations",
        nlohmann::json{{"model", info.name}, {"prompt", "backend error"}}.dump(),
        "application/json");
    REQUIRE(failed);
    CHECK(failed->status == 500);
    CHECK(nlohmann::json::parse(failed->body)["error"]["code"] ==
          "video_generation_failed");
    const auto jobs = media_jobs();
    REQUIRE(jobs.size() == initial_jobs + 1);
    CHECK(jobs[0]["state"] == "failed");
    CHECK(jobs[0]["outputs"].empty());

    const_cast<IModelMock*>(backend)->video_should_fail.store(false);
    const_cast<IModelMock*>(backend)->video_output_too_large.store(true);
    const auto capped = client.Post(
        "/api/inferdeck/v1/video/generations",
        nlohmann::json{{"model", info.name}, {"prompt", "too large"}}.dump(),
        "application/json");
    REQUIRE(capped);
    CHECK(capped->status == 413);
    CHECK(capped->body.find("25 MiB") != std::string::npos);
    const auto capped_jobs = media_jobs();
    REQUIRE(capped_jobs.size() == initial_jobs + 2);
    CHECK(capped_jobs[0]["state"] == "failed");
    CHECK(capped_jobs[0]["outputs"].empty());
    ts.stop();
}

TEST_CASE("Video generation jobs can be cancelled through the shared tracker",
          "[routes][video-generation][cancel]") {
    TestServer ts;
    ModelInfo info = make_info("cancel-video");
    info.runtime = "ltx_video_cpp";
    info.modality = "video";
    info.capabilities = {"video_generation"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load(info.name));
    const IModelMock* backend = dynamic_cast<const IModelMock*>(
        ts.coordinator.get_backend(info.name));
    REQUIRE(backend);
    const_cast<IModelMock*>(backend)->block_media_until_cancel.store(true);
    REQUIRE(ts.start());

    std::atomic<int> status{0};
    std::thread request_thread([&] {
        httplib::Client client("127.0.0.1", ts.port);
        const httplib::Result response = client.Post(
            "/api/inferdeck/v1/video/generations",
            nlohmann::json{{"model", info.name}, {"prompt", "cancel me"}}.dump(),
            "application/json");
        status.store(response ? response->status : -1);
    });

    std::uint64_t job_id = 0;
    for (int attempt = 0; attempt < 100 && job_id == 0; ++attempt) {
        for (const auto& job : media_jobs()) {
            if (job["model"] == info.name &&
                job["modality"] == "video_generation" &&
                job["state"] == "running") {
                job_id = job["id"];
            }
        }
        if (job_id == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
    }
    REQUIRE(job_id > 0);
    REQUIRE(cancel_media_job(job_id));
    request_thread.join();
    CHECK(status.load() == 408);
    const std::vector<observability::RequestRow> rows =
        ts.stats_db.recent_requests(1);
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].status_code == 499);
    CHECK(rows[0].modality == "video_generation");
    CHECK(ts.coordinator.active_request_count() == 0);
    ts.stop();
}

TEST_CASE("InferDeck audio generation returns a WAV with job metadata",
          "[routes][audio-generation]") {
    TestServer ts;
    ModelInfo info = make_info("music-model");
    info.runtime = "ace_step_cpp";
    info.modality = "audio_generation";
    info.capabilities = {"audio_generation"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load(info.name));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    const httplib::Result response = client.Post(
        "/api/inferdeck/v1/audio/generations",
        nlohmann::json{
            {"model", info.name},
            {"prompt", "ambient pulse"},
            {"duration", 12},
            {"seed", 99},
            {"steps", 8},
        }.dump(),
        "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    CHECK(response->get_header_value("Content-Type") == "audio/wav");
    REQUIRE(response->body.size() == 4);
    CHECK(response->body == "RIFF");
    CHECK(response->get_header_value("X-InferDeck-Seed") == "99");
    CHECK_FALSE(
        response->get_header_value("X-InferDeck-Job-Id").empty());

    const std::vector<observability::RequestRow> rows =
        ts.stats_db.recent_requests(1);
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].endpoint ==
          "/api/inferdeck/v1/audio/generations");
    CHECK(rows[0].protocol_profile == "inferdeck");
    CHECK(rows[0].modality == "audio_generation");
    CHECK(rows[0].input_characters == 13);
    CHECK(rows[0].output_audio_seconds == Catch::Approx(12.0));
    CHECK(rows[0].generation_duration_ms == Catch::Approx(18.0));
    CHECK(rows[0].status_code == 200);

    const nlohmann::json jobs = media_jobs();
    bool found = false;
    for (const auto& job : jobs) {
        if (job["model"] == info.name &&
            job["modality"] == "audio_generation") {
            found = true;
            CHECK(job["state"] == "completed");
            CHECK(job["progress"] == 100);
        }
    }
    CHECK(found);
    ts.stop();
}

TEST_CASE("Invalid audio generation requests do not load models or create jobs",
          "[routes][audio-generation][validation]") {
    TestServer ts;
    ModelInfo audio = make_info("validation-music");
    audio.runtime = "ace_step_cpp";
    audio.modality = "audio_generation";
    audio.capabilities = {"audio_generation"};
    ts.registry.register_model(audio);
    ModelInfo text = make_info("validation-text");
    ts.registry.register_model(text);
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    const std::size_t initial_jobs = media_jobs().size();
    const std::vector<nlohmann::json> invalid{
        nlohmann::json::array(),
        {{"prompt", "missing model"}},
        {{"model", audio.name}, {"prompt", 42}},
        {{"model", audio.name}, {"prompt", "short"}, {"duration", 9}},
        {{"model", audio.name}, {"prompt", "long"}, {"duration", 601}},
        {{"model", audio.name}, {"prompt", "seed"}, {"seed", 4294967296ULL}},
        {{"model", audio.name}, {"prompt", "steps"}, {"steps", 101}},
        {{"model", audio.name}, {"prompt", "field"}, {"future", true}},
    };
    for (const nlohmann::json& body : invalid) {
        const httplib::Result response = client.Post(
            "/api/inferdeck/v1/audio/generations", body.dump(),
            "application/json");
        REQUIRE(response);
        INFO(body.dump());
        CHECK(response->status == 400);
    }
    const httplib::Result unsupported = client.Post(
        "/api/inferdeck/v1/audio/generations",
        nlohmann::json{
            {"model", text.name},
            {"prompt", "wrong capability"},
            {"duration", 30},
        }.dump(),
        "application/json");
    REQUIRE(unsupported);
    CHECK(unsupported->status == 400);
    CHECK(nlohmann::json::parse(unsupported->body)["error"]["code"] ==
          "unsupported_audio_model");

    CHECK_FALSE(ts.coordinator.is_loaded(audio.name));
    CHECK_FALSE(ts.coordinator.is_loaded(text.name));
    CHECK(ts.coordinator.active_request_count() == 0);
    CHECK(ts.coordinator.queued_request_count() == 0);
    CHECK(media_jobs().size() == initial_jobs);
    CHECK(ts.stats_db.recent_requests(1).empty());
    ts.stop();
}

TEST_CASE("Audio generation jobs can be cancelled through the shared tracker",
          "[routes][audio-generation][cancel]") {
    TestServer ts;
    ModelInfo info = make_info("cancel-music");
    info.runtime = "ace_step_cpp";
    info.modality = "audio_generation";
    info.capabilities = {"audio_generation"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load(info.name));
    const IModelMock* backend = dynamic_cast<const IModelMock*>(
        ts.coordinator.get_backend(info.name));
    REQUIRE(backend);
    const_cast<IModelMock*>(backend)->block_media_until_cancel.store(true);
    REQUIRE(ts.start());

    std::atomic<int> status{0};
    std::thread request_thread([&] {
        httplib::Client client("127.0.0.1", ts.port);
        const httplib::Result response = client.Post(
            "/api/inferdeck/v1/audio/generations",
            nlohmann::json{
                {"model", info.name},
                {"prompt", "cancel me"},
                {"duration", 30},
            }.dump(),
            "application/json");
        status.store(response ? response->status : -1);
    });

    std::uint64_t job_id = 0;
    for (int attempt = 0; attempt < 100 && job_id == 0; ++attempt) {
        for (const auto& job : media_jobs()) {
            if (job["model"] == info.name &&
                job["modality"] == "audio_generation" &&
                job["state"] == "running") {
                job_id = job["id"];
            }
        }
        if (job_id == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
    }
    REQUIRE(job_id > 0);
    REQUIRE(cancel_media_job(job_id));
    request_thread.join();
    CHECK(status.load() == 408);
    const std::vector<observability::RequestRow> rows =
        ts.stats_db.recent_requests(1);
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].status_code == 499);
    CHECK(rows[0].modality == "audio_generation");
    CHECK(ts.coordinator.active_request_count() == 0);
    ts.stop();
}

TEST_CASE("Routes: POST /v1/audio/speech returns runtime audio", "[routes][speech]") {
    TestServer ts;
    auto info = make_info("speech-model");
    info.runtime = "sherpa_onnx";
    info.modality = "audio_speech";
    info.capabilities = {"audio_speech"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load("speech-model"));
    REQUIRE(ts.start());
    httplib::Client client("127.0.0.1", ts.port);
    auto response = client.Post("/v1/audio/speech",
        nlohmann::json{{"model", "speech-model"}, {"input", "hello"},
                       {"voice", "default"}, {"response_format", "wav"},
                       {"speed", 1.0}}.dump(),
        "application/json");
    REQUIRE(response);
    CHECK(response->status == 200);
    CHECK(response->get_header_value("Content-Type") == "audio/wav");
    CHECK(response->body == "RIFF");

    auto* backend = const_cast<IModelMock*>(
        dynamic_cast<const IModelMock*>(
            ts.coordinator.get_backend("speech-model")));
    REQUIRE(backend);
    backend->speech_should_fail.store(true);
    response = client.Post("/v1/audio/speech",
        nlohmann::json{{"model", "speech-model"}, {"input", "hello"},
                       {"voice", "default"}, {"response_format", "wav"},
                       {"speed", 1.0}}.dump(),
        "application/json");
    REQUIRE(response);
    CHECK(response->status == 400);
    CHECK(nlohmann::json::parse(response->body)["error"]["code"] ==
          "speech_generation_failed");
    backend->speech_should_fail.store(false);

    response = client.Post("/v1/audio/speech",
        nlohmann::json{{"model", "speech-model"}, {"input", "hello"},
                       {"voice", "default"},
                       {"speed", 1.0}}.dump(), "application/json");
    REQUIRE(response);
    CHECK(response->status == 200);
    CHECK(response->get_header_value("Content-Type") == "audio/mpeg");
    const auto usage = ts.stats_db.model_usage();
    REQUIRE(usage.size() == 1);
    CHECK(usage[0].model == "speech-model");
    CHECK(usage[0].requests == 3);
    CHECK(usage[0].successful_requests == 2);
    CHECK(usage[0].input_characters == 10);
    CHECK(usage[0].input_audio_seconds == 0.0);
    const auto rows = ts.stats_db.recent_requests(10);
    const auto successful = std::find_if(rows.begin(), rows.end(),
        [](const auto& row) { return row.status_code == 200; });
    REQUIRE(successful != rows.end());
    CHECK(successful->endpoint == "/v1/audio/speech");
    CHECK(successful->modality == "audio_speech");
    CHECK(successful->input_characters == 5);
    CHECK(successful->output_audio_seconds == Catch::Approx(1.25));
    CHECK_FALSE(successful->request_id.empty());
    ts.stop();
}

TEST_CASE("Routes: streamed speech without audio is an error, not an empty 200",
          "[routes][speech]") {
    TestServer ts;
    auto info = make_info("speech-model");
    info.runtime = "zonos3";
    info.modality = "audio_speech";
    info.capabilities = {"audio_speech"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load("speech-model"));
    REQUIRE(ts.start());
    auto* backend = const_cast<IModelMock*>(
        dynamic_cast<const IModelMock*>(
            ts.coordinator.get_backend("speech-model")));
    REQUIRE(backend);
    httplib::Client client("127.0.0.1", ts.port);
    for (const std::string format : {"mp3", "pcm"}) {
        const auto post = [&] {
            return client.Post("/v1/audio/speech",
                nlohmann::json{{"model", "speech-model"}, {"input", "hello"},
                               {"voice", "default"}, {"response_format", format}}.dump(),
                "application/json");
        };
        const auto expect_error = [&](int status) {
            const auto response = post();
            REQUIRE(response);
            CHECK(response->status == status);
            CHECK(nlohmann::json::parse(response->body)["error"]["code"] ==
                  "speech_generation_failed");
        };
        backend->speech_should_fail.store(true);
        expect_error(400);
        backend->speech_should_fail.store(false);
        backend->speech_should_be_empty.store(true);
        expect_error(500);
        backend->speech_should_be_empty.store(false);
        const auto response = post();
        REQUIRE(response);
        CHECK(response->status == 200);
        CHECK(response->body == "RIFF");
    }
    ts.stop();
}

TEST_CASE("Routes: speech validates the OpenAI request contract before admission",
          "[routes][speech][validation]") {
    TestServer ts;
    auto info = make_info("speech-validation");
    info.runtime = "sherpa_onnx";
    info.modality = "audio_speech";
    info.capabilities = {"audio_speech"};
    auto chat_info = make_info("not-speech");
    auto cold_info = make_info("cold-speech-validation");
    cold_info.runtime = "sherpa_onnx";
    cold_info.capabilities = {"audio_speech"};
    ts.registry.register_model(info);
    ts.registry.register_model(chat_info);
    ts.registry.register_model(cold_info);
    REQUIRE(ts.coordinator.load(info.name));
    REQUIRE(ts.start());
    httplib::Client client("127.0.0.1", ts.port);
    const auto initial_jobs = media_jobs().size();

    const auto post = [&client](nlohmann::json body) {
        return client.Post("/v1/audio/speech", body.dump(), "application/json");
    };
    const auto expect_error = [&post](nlohmann::json body,
                                      const std::string& code) {
        auto response = post(std::move(body));
        REQUIRE(response);
        REQUIRE(response->status == 400);
        CHECK(nlohmann::json::parse(response->body)["error"]["code"] == code);
    };

    expect_error({{"input", "hello"}, {"voice", "default"}},
                 "invalid_speech_request");
    expect_error({{"model", info.name}, {"voice", "default"}},
                 "invalid_speech_request");
    expect_error({{"model", info.name}, {"input", "hello"}},
                 "invalid_speech_request");
    expect_error({{"model", info.name}, {"input", 7}, {"voice", "default"}},
                 "invalid_speech_request");
    expect_error({{"model", info.name}, {"input", "hello"}, {"voice", 7}},
                 "invalid_speech_request");
    expect_error({{"model", info.name}, {"input", "hello"}, {"voice", "default"},
                  {"speed", "fast"}}, "invalid_speech_request");
    expect_error({{"model", info.name}, {"input", "hello"}, {"voice", "default"},
                  {"speed", 4.01}}, "invalid_speech_request");
    expect_error({{"model", info.name}, {"input", "hello"}, {"voice", "default"},
                  {"instructions", 7}}, "invalid_speech_request");
    expect_error({{"model", info.name}, {"input", "hello"}, {"voice", "default"},
                  {"instructions", "Speak clearly"}}, "unsupported_capability");
    expect_error({{"model", info.name}, {"input", "hello"}, {"voice", "default"},
                  {"response_format", 7}}, "invalid_speech_request");
    expect_error({{"model", info.name}, {"input", "hello"}, {"voice", "default"},
                  {"response_format", "ogg"}}, "unsupported_response_format");
    expect_error({{"model", info.name}, {"input", "hello"}, {"voice", "default"},
                  {"stream_format", 7}}, "invalid_speech_request");
    expect_error({{"model", info.name}, {"input", "hello"}, {"voice", "default"},
                  {"stream_format", "events"}}, "unsupported_stream_format");
    expect_error({{"model", info.name}, {"input", "hello"}, {"voice", "default"},
                   {"stream_format", "sse"}}, "unsupported_capability");
    expect_error({{"model", info.name}, {"input", "hello"}, {"voice", "default"},
                  {"response_format", "wav"}, {"priority", 1}},
                 "unsupported_parameter");
    expect_error({{"model", info.name}, {"input", "hello"},
                  {"voice", {{"id", "voice_custom"}, {"ignored", true}}},
                  {"response_format", "wav"}}, "invalid_speech_request");
    expect_error({{"model", info.name}, {"input", "hello"},
                  {"voice", "not-a-voice"}, {"response_format", "wav"}},
                 "invalid_speech_request");
    expect_error({{"model", info.name}, {"input", "hello"},
                  {"voice", {{"id", "not-a-voice"}}},
                  {"response_format", "wav"}}, "invalid_speech_request");
    expect_error({{"model", cold_info.name}, {"input", "hello"},
                  {"voice", "not-a-voice"}, {"response_format", "wav"}},
                 "invalid_speech_request");
    expect_error({{"model", cold_info.name}, {"input", "hello"},
                  {"voice", "999"}, {"response_format", "wav"}},
                 "invalid_speech_request");
    CHECK_FALSE(ts.coordinator.is_loaded(cold_info.name));
    CHECK(ts.coordinator.active_request_count() == 0);
    CHECK(media_jobs().size() == initial_jobs);

    expect_error({{"model", chat_info.name}, {"input", "hello"},
                  {"voice", "default"}, {"response_format", "wav"}},
                 "unsupported_capability");
    CHECK(ts.coordinator.active_request_count() == 0);
    CHECK(media_jobs().size() == initial_jobs);

    const std::string emoji = "\xf0\x9f\x92\xa1";
    std::string maximum_input;
    for (int index = 0; index < 4096; ++index) maximum_input += emoji;
    auto accepted = post({{"model", info.name}, {"input", maximum_input},
                          {"voice", {{"id", "voice_custom"}}},
                          {"instructions", ""}, {"response_format", "wav"},
                          {"stream_format", "audio"}, {"speed", 0.25}});
    REQUIRE(accepted);
    REQUIRE(accepted->status == 200);

    maximum_input += emoji;
    expect_error({{"model", info.name}, {"input", maximum_input},
                  {"voice", "default"}, {"response_format", "wav"}},
                 "invalid_speech_request");
    CHECK(ts.coordinator.active_request_count() == 0);
    ts.stop();
}

TEST_CASE("Routes: POST /v1/audio/transcriptions accepts request-scoped WAV", "[routes][transcriptions]") {
    TestServer ts;
    auto info = make_info("whisper-model");
    info.runtime = "whisper_cpp";
    info.modality = "audio_transcription";
    info.capabilities = {"audio_transcription"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load("whisper-model"));
    REQUIRE(ts.start());
    httplib::Client client("127.0.0.1", ts.port);
    const auto transcribe = [&client](const std::string& format) {
        httplib::UploadFormDataItems items{
            {"file", test_wav(), "test.wav", "audio/wav"},
            {"model", "whisper-model", "", ""},
            {"language", "en", "", ""},
            {"response_format", format, "", ""},
        };
        if (format == "verbose_json") {
            items.push_back(
                {"timestamp_granularities[]", "segment", "", ""});
        }
        return client.Post("/v1/audio/transcriptions", items);
    };
    auto response = transcribe("json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    CHECK(nlohmann::json::parse(response->body)["text"] == "test transcript");
    check_schema(nlohmann::json::parse(response->body), "transcription");

    response = transcribe("text");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    CHECK(response->body == "test transcript");
    CHECK(response->get_header_value("Content-Type") == "text/plain; charset=utf-8");

    response = transcribe("verbose_json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto verbose = nlohmann::json::parse(response->body);
    check_schema(verbose, "verbose_transcription");
    CHECK(verbose["task"] == "transcribe");
    CHECK(verbose["language"] == "en");
    REQUIRE(verbose["segments"].size() == 1);
    check_schema(verbose["segments"][0], "transcription_segment");
    CHECK(verbose["segments"][0]["tokens"] == nlohmann::json::array({50364, 1234, 50389}));
    CHECK_FALSE(verbose["segments"][0].contains("compression_ratio"));

    response = transcribe("srt");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    CHECK(response->body == "1\n00:00:00,000 --> 00:00:00,500\ntest transcript\n\n");
    CHECK(response->get_header_value("Content-Type") == "application/x-subrip; charset=utf-8");

    response = transcribe("vtt");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    CHECK(response->body == "WEBVTT\n\n00:00:00.000 --> 00:00:00.500\ntest transcript\n\n");
    CHECK(response->get_header_value("Content-Type") == "text/vtt; charset=utf-8");
    const auto usage = ts.stats_db.model_usage();
    REQUIRE(usage.size() == 1);
    CHECK(usage[0].model == "whisper-model");
    CHECK(usage[0].requests == 5);
    CHECK(usage[0].successful_requests == 5);
    CHECK(usage[0].input_audio_seconds == Catch::Approx(0.05));
    CHECK(usage[0].input_characters == 0);
    const auto rows = ts.stats_db.recent_requests(1);
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].endpoint == "/v1/audio/transcriptions");
    CHECK(rows[0].modality == "audio_transcription");
    CHECK(rows[0].input_audio_seconds == Catch::Approx(0.01));
    CHECK_FALSE(rows[0].request_id.empty());
    ts.stop();
}

TEST_CASE("Transcription rejects silent audio and punctuation-only output",
          "[routes][transcriptions]") {
    TestServer ts;
    auto info = make_info("whisper-model");
    info.runtime = "whisper_cpp";
    info.modality = "audio_transcription";
    info.capabilities = {"audio_transcription"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load(info.name));
    auto* backend = const_cast<IModelMock*>(dynamic_cast<const IModelMock*>(
        ts.coordinator.get_backend(info.name)));
    REQUIRE(backend);
    REQUIRE(ts.start());
    httplib::Client client("127.0.0.1", ts.port);
    std::string silence = test_wav();
    silence[44] = '\0';
    silence[45] = '\0';
    const auto post = [&client](const std::string& audio) {
        return client.Post("/v1/audio/transcriptions", httplib::UploadFormDataItems{
            {"file", audio, "test.wav", "audio/wav"},
            {"model", "whisper-model", "", ""},
        });
    };
    auto response = post(silence);
    REQUIRE(response);
    CHECK(response->status == 422);
    CHECK(nlohmann::json::parse(response->body)["error"]["code"] ==
          "no_speech_detected");
    backend->transcription_text = " -  -  - ";
    response = post(test_wav());
    REQUIRE(response);
    CHECK(response->status == 422);
    CHECK(nlohmann::json::parse(response->body)["error"]["code"] ==
          "no_speech_detected");
    backend->transcription_text = "clear speech";
    response = post(test_wav());
    REQUIRE(response);
    CHECK(response->status == 200);
    CHECK(nlohmann::json::parse(response->body)["text"] == "clear speech");
    ts.stop();
}

TEST_CASE("Audio cancellation separates HTTP and internal outcomes",
          "[routes][audio][cancel]") {
    TestServer ts;
    auto speech_info = make_info("cancel-speech");
    speech_info.runtime = "sherpa_onnx";
    speech_info.capabilities = {"audio_speech"};
    auto transcription_info = make_info("cancel-transcription");
    transcription_info.runtime = "whisper_cpp";
    transcription_info.capabilities = {"audio_transcription"};
    ts.registry.register_model(speech_info);
    ts.registry.register_model(transcription_info);
    REQUIRE(ts.coordinator.load(speech_info.name));
    REQUIRE(ts.coordinator.load(transcription_info.name));
    auto* speech_backend = const_cast<IModelMock*>(dynamic_cast<const IModelMock*>(
        ts.coordinator.get_backend(speech_info.name)));
    auto* transcription_backend = const_cast<IModelMock*>(
        dynamic_cast<const IModelMock*>(
            ts.coordinator.get_backend(transcription_info.name)));
    REQUIRE(speech_backend);
    REQUIRE(transcription_backend);
    speech_backend->speech_should_cancel.store(true);
    transcription_backend->transcription_should_cancel.store(true);
    REQUIRE(ts.start());
    httplib::Client client("127.0.0.1", ts.port);

    const auto speech = client.Post(
        "/v1/audio/speech",
        nlohmann::json{{"model", speech_info.name}, {"input", "cancel"},
                       {"voice", "default"}, {"response_format", "wav"}}.dump(),
        "application/json");
    REQUIRE(speech);
    CHECK(speech->status == 408);
    CHECK(nlohmann::json::parse(speech->body)["error"]["code"] ==
          "speech_generation_failed");

    const auto transcription = client.Post(
        "/v1/audio/transcriptions", httplib::UploadFormDataItems{
            {"file", test_wav(), "test.wav", "audio/wav"},
            {"model", transcription_info.name, "", ""},
        });
    REQUIRE(transcription);
    CHECK(transcription->status == 408);
    CHECK(nlohmann::json::parse(transcription->body)["error"]["code"] ==
          "transcription_failed");
    const auto rows = ts.stats_db.recent_requests(2);
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].status_code == 499);
    CHECK(rows[1].status_code == 499);
    ts.stop();
}

TEST_CASE("Routes: Open WebUI voice reservation spans STT through TTS",
          "[routes][voice][priority]") {
    TestServer ts;
    ts.registry.register_model(make_info("gemma"));
    auto whisper = make_info("whisper-model");
    whisper.runtime = "whisper_cpp";
    whisper.modality = "audio_transcription";
    whisper.capabilities = {"audio_transcription"};
    whisper.vram_required_mb = 0;
    auto speech = make_info("speech-model");
    speech.runtime = "sherpa_onnx";
    speech.modality = "audio_speech";
    speech.capabilities = {"audio_speech"};
    speech.vram_required_mb = 0;
    ts.registry.register_model(whisper);
    ts.registry.register_model(speech);
    REQUIRE(ts.coordinator.load("whisper-model"));
    REQUIRE(ts.coordinator.load("speech-model"));
    auto* whisper_backend = const_cast<IModelMock*>(
        dynamic_cast<const IModelMock*>(
            ts.coordinator.get_backend("whisper-model")));
    REQUIRE(whisper_backend);
    whisper_backend->transcription_delay_ms.store(20);
    ts.voice_default_model = "gemma";
    ts.voice_session_grace_ms = 5;
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    const httplib::Headers voice_headers{
        {"Authorization", "Bearer voice-principal"},
        {"X-InferDeck-Voice-Session", "voice-session-0001"},
    };
    client.set_default_headers(voice_headers);
    httplib::Request identity_request;
    identity_request.headers = voice_headers;
    const std::string session_key = request_client_key(identity_request);
    const auto transcription = client.Post(
        "/v1/audio/transcriptions", httplib::UploadFormDataItems{
            {"file", test_wav(), "test.wav", "audio/wav"},
            {"model", "whisper-model", "", ""},
        });
    REQUIRE(transcription);
    REQUIRE(transcription->status == 200);
    CHECK(ts.coordinator.priority_session_matches(session_key, "gemma"));

    const auto synthesized = client.Post(
        "/v1/audio/speech",
        nlohmann::json{{"model", "speech-model"}, {"input", "hello"},
                       {"voice", "default"}, {"response_format", "wav"}}.dump(),
        "application/json");
    REQUIRE(synthesized);
    REQUIRE(synthesized->status == 200);
    CHECK_FALSE(ts.coordinator.priority_session_matches(session_key, "gemma"));
    ts.stop();
}

TEST_CASE("Routes: POST /v1/audio/transcriptions accepts Open WebUI MP3", "[routes][transcriptions]") {
    TestServer ts;
    auto info = make_info("whisper-model");
    info.runtime = "whisper_cpp";
    info.modality = "audio_transcription";
    info.capabilities = {"audio_transcription"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load("whisper-model"));
    REQUIRE(ts.start());

    const auto path = std::filesystem::path(INFERDECK_SOURCE_DIR) /
        "libs/third_party/llama.cpp/tools/mtmd/test-2.mp3";
    std::ifstream input(path, std::ios::binary);
    REQUIRE(input.good());
    const std::string audio(std::istreambuf_iterator<char>{input}, {});
    REQUIRE_FALSE(audio.empty());

    httplib::Client client("127.0.0.1", ts.port);
    const auto response = client.Post(
        "/v1/audio/transcriptions", httplib::UploadFormDataItems{
            {"file", audio, "voice-mode.mp3", "audio/mpeg"},
            {"model", "whisper-model", "", ""},
            {"language", "en", "", ""},
        });
    REQUIRE(response);
    REQUIRE(response->status == 200);
    CHECK(nlohmann::json::parse(response->body)["text"] == "test transcript");
    ts.stop();
}

TEST_CASE("Media routes reject unsupported request shapes", "[routes][media]") {
    TestServer ts;
    auto transcription_info = make_info("transcription-validation");
    transcription_info.runtime = "whisper_cpp";
    transcription_info.modality = "audio_transcription";
    transcription_info.capabilities = {"audio_transcription"};
    transcription_info.vram_required_mb = 0;
    ts.registry.register_model(transcription_info);
    REQUIRE(ts.coordinator.load("transcription-validation"));
    REQUIRE(ts.start());
    httplib::Client client("127.0.0.1", ts.port);
    auto image = client.Post("/v1/images/generations",
        nlohmann::json{{"model", "x"}, {"prompt", "x"}, {"size", "513x512"}}.dump(),
        "application/json");
    REQUIRE(image);
    CHECK(image->status == 400);
    auto speech = client.Post("/v1/audio/speech",
        nlohmann::json{{"model", "x"}, {"input", "x"}, {"voice", "v"}, {"speed", 8}}.dump(),
        "application/json");
    REQUIRE(speech);
    CHECK(speech->status == 400);
    auto transcription = client.Post("/v1/audio/transcriptions", httplib::UploadFormDataItems{
        {"file", test_wav(), "test.wav", "audio/wav"},
        {"model", "", "", ""},
    });
    REQUIRE(transcription);
    CHECK(transcription->status == 400);
    transcription = client.Post("/v1/audio/transcriptions", httplib::UploadFormDataItems{
        {"file", test_wav(), "test.wav", "audio/wav"},
        {"model", "x", "", ""},
        {"response_format", "mp3", "", ""},
    });
    REQUIRE(transcription);
    CHECK(transcription->status == 400);
    transcription = client.Post("/v1/audio/transcriptions", httplib::UploadFormDataItems{
        {"file", test_wav(), "test.wav", "audio/wav"},
        {"model", "transcription-validation", "", ""},
        {"temperature", "nan", "", ""},
    });
    REQUIRE(transcription);
    CHECK(transcription->status == 400);
    CHECK(nlohmann::json::parse(transcription->body)["error"]["code"] ==
          "invalid_transcription_request");
    const auto unsupported_transcription = [&client](
        const std::string& name, const std::string& value,
        const std::string& format = "json") {
        return client.Post("/v1/audio/transcriptions", httplib::UploadFormDataItems{
            {"file", test_wav(), "test.wav", "audio/wav"},
            {"model", "transcription-validation", "", ""},
            {"response_format", format, "", ""},
            {name, value, "", ""},
        });
    };
    for (const auto& [name, value, format] :
         std::vector<std::tuple<std::string, std::string, std::string>>{
             {"stream", "true", "json"},
             {"include[]", "logprobs", "json"},
             {"chunking_strategy", "auto", "json"},
             {"keywords[]", "InferDeck", "json"},
             {"timestamp_granularities[]", "word", "verbose_json"},
             {"timestamp_granularities[]", "segment", "json"},
             {"future_field", "ignored", "json"},
         }) {
        auto invalid = unsupported_transcription(name, value, format);
        INFO(name);
        REQUIRE(invalid);
        CHECK(invalid->status == 400);
        CHECK(ts.coordinator.active_request_count() == 0);
    }
    auto harmless_stream = unsupported_transcription("stream", "false");
    REQUIRE(harmless_stream);
    CHECK(harmless_stream->status == 200);
    transcription = client.Post("/v1/audio/transcriptions", httplib::UploadFormDataItems{
        {"file", test_float_wav(std::numeric_limits<float>::quiet_NaN()),
         "test.wav", "audio/wav"},
        {"model", "transcription-validation", "", ""},
    });
    REQUIRE(transcription);
    CHECK(transcription->status == 400);
    CHECK(nlohmann::json::parse(transcription->body)["error"]["message"] ==
          "float32 WAVE samples must be finite");
    ts.stop();
}

TEST_CASE("Routes: streaming tool call emits llama-server shaped SSE",
          "[routes][chat][stream][tools]") {
    TestServer ts;
    ts.compatibility_profile = CompatibilityProfile::OpenAIDerivative;
    ts.registry.register_model(make_info("qwen3.6-27b"));
    REQUIRE(ts.coordinator.load("qwen3.6-27b"));
    REQUIRE(ts.start());
    httplib::Client cli("127.0.0.1", ts.port);
    auto res = cli.Post(
        "/v1/chat/completions",
        R"({
          "model":"qwen3.6-27b",
          "stream":true,
          "stream_options":{"include_usage":true},
          "messages":[{"role":"user","content":"review local files"}],
          "tools":[{
            "type":"function",
            "function":{
              "name":"list_workspace",
              "description":"list files",
              "parameters":{"type":"object","properties":{"path":{"type":"string"}}}
            }
          }]
        })",
        "application/json");
    REQUIRE(res);
    REQUIRE(res->status == 200);

    std::vector<nlohmann::json> chunks;
    std::size_t pos = 0;
    while (pos < res->body.size()) {
        auto nl = res->body.find('\n', pos);
        if (nl == std::string::npos) nl = res->body.size();
        std::string line = res->body.substr(pos, nl - pos);
        pos = nl + 1;
        if (line.rfind("data: ", 0) != 0 || line.find("[DONE]") != std::string::npos) continue;
        chunks.push_back(nlohmann::json::parse(line.substr(6)));
    }

    bool saw_reasoning = false;
    bool saw_tool_header = false;
    bool saw_tool_args = false;
    bool saw_tool_finish = false;
    bool saw_usage = false;
    std::int64_t created = 0;
    for (std::size_t index = 0; index < chunks.size(); ++index) {
        const auto& chunk = chunks[index];
        if (created == 0) created = chunk["created"].get<std::int64_t>();
        REQUIRE(chunk["created"] == created);
        REQUIRE(chunk.contains("usage"));
        if (chunk["choices"].empty()) {
            REQUIRE(index + 1 == chunks.size());
            REQUIRE(chunk["usage"]["prompt_tokens"] == 8);
            REQUIRE(chunk["usage"]["completion_tokens"] == 12);
            REQUIRE(chunk["usage"]["total_tokens"] == 20);
            saw_usage = true;
            continue;
        }
        REQUIRE(chunk["usage"].is_null());
        const auto& choice = chunk["choices"][0];
        const auto& delta = choice["delta"];
        if (delta.contains("reasoning_content")) {
            saw_reasoning = true;
        }
        if (delta.contains("tool_calls")) {
            const auto& tc = delta["tool_calls"][0];
            REQUIRE(tc["index"].is_number_unsigned());
            if (tc.contains("id")) {
                REQUIRE(tc["id"].is_string());
                REQUIRE(tc["id"] == "call_test");
                REQUIRE(tc["type"] == "function");
                REQUIRE(tc["function"]["name"] == "list_workspace");
                saw_tool_header = true;
            }
            if (tc.contains("function") && tc["function"].contains("arguments")) {
                REQUIRE_FALSE(tc.contains("id"));
                REQUIRE(tc["function"]["arguments"].is_string());
                saw_tool_args = true;
            }
        }
        if (choice.contains("finish_reason") && choice["finish_reason"] == "tool_calls") {
            saw_tool_finish = true;
        }
    }
    REQUIRE(saw_reasoning);
    REQUIRE(saw_tool_header);
    REQUIRE(saw_tool_args);
    REQUIRE(saw_tool_finish);
    REQUIRE(saw_usage);
    REQUIRE(res->body.ends_with("data: [DONE]\n\n"));
    REQUIRE(ts.metrics.total_requests() == 1);
    auto usage = ts.stats_db.model_usage();
    REQUIRE(usage.size() == 1);
    REQUIRE(usage[0].model == "qwen3.6-27b");
    REQUIRE(usage[0].prompt_tokens == 8);
    REQUIRE(usage[0].completion_tokens == 12);
    ts.stop();
}

TEST_CASE("Routes: streaming holds split UTF-8 and replaces malformed trailing bytes",
          "[routes][chat][stream][utf8]") {
    TestServer ts;
    ts.compatibility_profile = CompatibilityProfile::OpenAIDerivative;
    ts.registry.register_model(make_info("utf8-model"));
    REQUIRE(ts.coordinator.load("utf8-model"));
    const auto* backend = dynamic_cast<const IModelMock*>(ts.coordinator.get_backend("utf8-model"));
    REQUIRE(backend);
    const_cast<IModelMock*>(backend)->split_utf8.store(true);
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    auto response = client.Post(
        "/v1/chat/completions",
        R"({"model":"utf8-model","stream":true,"messages":[{"role":"user","content":"test"}]})",
        "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);

    std::string content;
    std::string reasoning;
    std::string arguments;
    std::size_t position = 0;
    while (position < response->body.size()) {
        auto newline = response->body.find('\n', position);
        if (newline == std::string::npos) newline = response->body.size();
        const std::string line = response->body.substr(position, newline - position);
        position = newline + 1;
        if (line.rfind("data: ", 0) != 0 || line == "data: [DONE]") continue;
        const auto chunk = nlohmann::json::parse(line.substr(6));
        const auto& delta = chunk["choices"][0]["delta"];
        content += delta.value("content", "");
        reasoning += delta.value("reasoning_content", "");
        if (delta.contains("tool_calls")) {
            const auto& function = delta["tool_calls"][0].value("function", nlohmann::json::object());
            arguments += function.value("arguments", "");
        }
    }

    REQUIRE(content == std::string("cost \xe2\x82\xac", 8) + "5\xef\xbf\xbd");
    REQUIRE(reasoning == std::string("idea \xf0\x9f\x92\xa1", 9));
    REQUIRE(arguments == std::string("{\"city\":\"M\xc3\xbcnchen\"}", 19));
    ts.stop();
}

TEST_CASE("Routes: text models reject image input before inference",
          "[routes][vision]") {
    TestServer ts;
    ts.registry.register_model(make_info("text-only"));
    REQUIRE(ts.coordinator.load("text-only"));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    auto chat = client.Post(
        "/v1/chat/completions",
        R"({"model":"text-only","messages":[{"role":"user","content":[{"type":"text","text":"describe"},{"type":"image_url","image_url":{"url":"data:image/png;base64,AA=="}}]}]})",
        "application/json");
    REQUIRE(chat);
    REQUIRE(chat->status == 400);
    CHECK(nlohmann::json::parse(chat->body)["error"]["code"] ==
          "unsupported_capability");

    auto responses = client.Post(
        "/v1/responses",
        R"({"model":"text-only","input":[{"type":"message","role":"user","content":[{"type":"input_text","text":"describe"},{"type":"input_image","image_url":"data:image/png;base64,AA=="}]}]})",
        "application/json");
    REQUIRE(responses);
    REQUIRE(responses->status == 400);
    CHECK(nlohmann::json::parse(responses->body)["error"]["code"] ==
          "unsupported_capability");

    CHECK(ts.metrics.total_requests() == 0);
    ts.stop();
}

TEST_CASE("Routes: vision models admit image input and preserve the payload",
          "[routes][vision]") {
    TestServer ts;
    auto info = make_info("vision-model");
    info.has_vision = true;
    info.mmproj_path = "mmproj.gguf";
    ts.registry.register_model(std::move(info));
    REQUIRE(ts.coordinator.load("vision-model"));
    REQUIRE(ts.start());

    httplib::Client client("127.0.0.1", ts.port);
    auto response = client.Post(
        "/v1/chat/completions",
        R"({"model":"vision-model","messages":[{"role":"user","content":[{"type":"text","text":"describe"},{"type":"image_url","image_url":{"url":"data:image/png;base64,AA=="}}]}]})",
        "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);

    const auto* model = dynamic_cast<const IModelMock*>(
        ts.coordinator.get_backend("vision-model"));
    REQUIRE(model);
    REQUIRE(model->last_request.messages.size() == 1);
    REQUIRE(model->last_request.messages[0].content.size() == 2);
    const auto* image = std::get_if<inference::ImageContent>(
        &model->last_request.messages[0].content[1]);
    REQUIRE(image);
    CHECK(image->bytes == std::vector<std::byte>{std::byte{0}});
    CHECK(ts.metrics.total_requests() == 1);
    ts.stop();
}

TEST_CASE("Routes: finite chunked providers report successful completion",
          "[routes][stream][regression]") {
    const auto drain = [](httplib::Response& response) {
        REQUIRE(response.content_provider_);
        bool done = false;
        bool provider_succeeded = true;
        std::string body;
        httplib::DataSink sink;
        sink.write = [&body](const char* data, std::size_t size) {
            body.append(data, size);
            return true;
        };
        sink.is_writable = [] { return true; };
        sink.done = [&done] { done = true; };

        for (int attempt = 0; attempt < 1000 && !done; ++attempt) {
            provider_succeeded = response.content_provider_(0, 0, sink);
            if (!provider_succeeded) break;
        }

        REQUIRE(done);
        CHECK(provider_succeeded);
        return body;
    };

    SECTION("Chat Completions") {
        TestServer ts;
        ts.registry.register_model(make_info("chat-completion"));
        REQUIRE(ts.coordinator.load("chat-completion"));
        httplib::Request request;
        request.is_connection_closed = [] { return false; };
        request.body =
            R"({"model":"chat-completion","stream":true,"stream_options":{"include_obfuscation":false},"messages":[{"role":"user","content":"test"}]})";
        httplib::Response response;
        handle_chat_completions(request, response, ts.make_deps());
        CHECK(drain(response).ends_with("data: [DONE]\n\n"));
        CHECK(ts.coordinator.active_request_count() == 0);
    }

    SECTION("Responses") {
        TestServer ts;
        ts.registry.register_model(make_info("responses-completion"));
        REQUIRE(ts.coordinator.load("responses-completion"));
        httplib::Request request;
        request.is_connection_closed = [] { return false; };
        request.body =
            R"({"model":"responses-completion","stream":true,"input":"test"})";
        httplib::Response response;
        handle_responses(request, response, ts.make_deps());
        CHECK(drain(response).find("event: response.completed") !=
              std::string::npos);
        CHECK(ts.coordinator.active_request_count() == 0);
    }

    SECTION("Speech") {
        TestServer ts;
        auto info = make_info("speech-completion");
        info.runtime = "sherpa_onnx";
        info.modality = "audio";
        info.capabilities = {"audio_speech"};
        ts.registry.register_model(std::move(info));
        REQUIRE(ts.coordinator.load("speech-completion"));
        httplib::Request request;
        request.is_connection_closed = [] { return false; };
        request.body =
            R"({"model":"speech-completion","input":"test","voice":"default","response_format":"pcm"})";
        httplib::Response response;
        handle_audio_speech(request, response, ts.make_deps());
        CHECK(drain(response) == "RIFF");
        CHECK(ts.coordinator.active_request_count() == 0);
    }
}

TEST_CASE("Routes: chat stream applies producer backpressure until disconnect",
          "[routes][chat][stream][backpressure]") {
    TestServer ts;
    ts.registry.register_model(make_info("chat-pressure"));
    REQUIRE(ts.coordinator.load("chat-pressure"));
    auto* backend = const_cast<IModelMock*>(
        dynamic_cast<const IModelMock*>(
            ts.coordinator.get_backend("chat-pressure")));
    REQUIRE(backend);
    backend->stream_delta_count.store(1000);

    httplib::Request request;
    request.is_connection_closed = [] { return false; };
    request.body =
        R"({"model":"chat-pressure","stream":true,"stream_options":{"include_obfuscation":false},"messages":[{"role":"user","content":"test"}]})";
    httplib::Response response;
    handle_chat_completions(request, response, ts.make_deps());
    REQUIRE(response.content_provider_);
    REQUIRE(wait_for_count(backend->stream_deltas_emitted, 8));
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    CHECK(backend->stream_deltas_emitted.load() < 1000);

    std::vector<std::string> frames;
    httplib::DataSink sink;
    sink.write = [&frames](const char* data, std::size_t size) {
        frames.emplace_back(data, size);
        return frames.size() < 2;
    };
    sink.is_writable = [] { return true; };
    sink.done = [] {};
    REQUIRE_FALSE(response.content_provider_(0, 0, sink));
    REQUIRE(frames.size() == 2);
    CHECK(nlohmann::json::parse(frames[0].substr(6))["choices"][0]["delta"] ==
          nlohmann::json{{"role", "assistant"}});
    const std::string& emitted = frames[1];
    const auto frame_end = emitted.find("\n\n");
    REQUIRE(frame_end + 2 == emitted.size());
    const auto chunk = nlohmann::json::parse(
        emitted.substr(6, frame_end - 6));
    REQUIRE(emitted == serialize_chat_stream_delta(
        chunk["id"].get<std::string>(), chunk["model"].get<std::string>(),
        chunk["created"].get<std::int64_t>(),
        {{"content", std::string(64 * 1024, 'x')}}, false,
        "", false));
    CHECK(emitted.find("finish_reason\":\"stop") == std::string::npos);
    CHECK(emitted.find("\"usage\"") == std::string::npos);
    CHECK(emitted.find("[DONE]") == std::string::npos);
    REQUIRE(response.content_provider_resource_releaser_);
    response.content_provider_resource_releaser_(false);
    CHECK(backend->stream_deltas_emitted.load() < 1000);
    CHECK(ts.coordinator.active_request_count() == 0);
}

TEST_CASE("Routes: speech stream applies byte backpressure until disconnect",
          "[routes][speech][stream][backpressure]") {
    TestServer ts;
    auto info = make_info("speech-pressure");
    info.runtime = "sherpa_onnx";
    info.modality = "audio";
    info.capabilities = {"audio_speech"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load("speech-pressure"));
    auto* backend = const_cast<IModelMock*>(
        dynamic_cast<const IModelMock*>(
            ts.coordinator.get_backend("speech-pressure")));
    REQUIRE(backend);
    backend->speech_chunk_count.store(1000);

    httplib::Request request;
    request.is_connection_closed = [] { return false; };
    request.body =
        R"({"model":"speech-pressure","input":"test","voice":"default","response_format":"pcm"})";
    httplib::Response response;
    handle_audio_speech(request, response, ts.make_deps());
    REQUIRE(response.content_provider_);
    REQUIRE(wait_for_count(backend->speech_chunks_emitted, 8));
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    CHECK(backend->speech_chunks_emitted.load() < 1000);

    REQUIRE(response.content_provider_resource_releaser_);
    response.content_provider_resource_releaser_(false);
    CHECK(backend->speech_chunks_emitted.load() < 1000);
    CHECK(ts.coordinator.active_request_count() == 0);
}

TEST_CASE("ensure_model_loaded: already-loaded model returns ok immediately", "[routes][swap]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        return std::make_unique<IModelMock>(info);
    });
    registry.register_model(make_info("a"));
    BackendCoordinator coordinator(registry);
    REQUIRE(coordinator.load("a"));
    SwapTracker tracker;
    GatewayDeps deps{coordinator, "10"};
    deps.auto_swap = true;
    deps.swap_tracker = &tracker;

    auto r = ensure_model_loaded(deps, "a");
    REQUIRE(r.ok);
    REQUIRE(r.status == 200);
}

TEST_CASE("ensure_model_loaded: auto_swap disabled yields 503 for a cold model", "[routes][swap]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        return std::make_unique<IModelMock>(info);
    });
    registry.register_model(make_info("a"));
    BackendCoordinator coordinator(registry);
    SwapTracker tracker;
    GatewayDeps deps{coordinator, "10"};
    deps.auto_swap = false;
    deps.swap_tracker = &tracker;

    auto r = ensure_model_loaded(deps, "a");
    REQUIRE_FALSE(r.ok);
    REQUIRE(r.status == 503);
    REQUIRE(r.code == "model_not_loaded");
}

TEST_CASE("ensure_model_loaded: missing swap executor fails before starting work",
          "[routes][swap]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        return std::make_unique<IModelMock>(info);
    });
    registry.register_model(make_info("a"));
    BackendCoordinator coordinator(registry);
    GatewayDeps deps{coordinator, "10"};
    deps.auto_swap = true;

    const auto result = ensure_model_loaded(deps, "a");

    REQUIRE_FALSE(result.ok);
    REQUIRE(result.status == 503);
    REQUIRE(result.code == "swap_executor_unavailable");
    REQUIRE_FALSE(coordinator.swap_in_progress());
}

TEST_CASE("ensure_model_loaded: unavailable runtime is returned without waiting",
          "[routes][swap]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        return std::make_unique<IModelMock>(info);
    });
    auto info = make_info("speech");
    info.runtime = "missing_runtime";
    registry.register_model(std::move(info));
    BackendCoordinator coordinator(registry);
    SwapTracker tracker;
    GatewayDeps deps{coordinator, "10"};
    deps.auto_swap = true;
    deps.swap_tracker = &tracker;
    const auto started = std::chrono::steady_clock::now();

    const auto result = ensure_model_loaded(deps, "speech");
    const auto elapsed = std::chrono::steady_clock::now() - started;

    REQUIRE_FALSE(result.ok);
    REQUIRE(result.status == 503);
    REQUIRE(result.code == "runtime_unavailable");
    REQUIRE(elapsed < std::chrono::milliseconds{250});
}

TEST_CASE("ensure_model_loaded: cancellation has a distinct outcome",
          "[routes][swap]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        return std::make_unique<IModelMock>(info);
    });
    registry.register_model(make_info("a"));
    BackendCoordinator coordinator(registry);
    SwapTracker tracker;
    GatewayDeps deps{coordinator, "10"};
    deps.auto_swap = true;
    deps.swap_tracker = &tracker;
    coordinator.request_swap_cancel();

    const auto result = ensure_model_loaded(deps, "a");

    REQUIRE_FALSE(result.ok);
    REQUIRE(result.status == 503);
    REQUIRE(result.code == "swap_cancelled");
    REQUIRE_FALSE(coordinator.is_loaded("a"));
    REQUIRE(tracker.snapshot().last_cancelled);
}

TEST_CASE("ensure_model_loaded: load failure is returned after completion",
          "[routes][swap]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        auto model = std::make_unique<IModelMock>(info);
        model->load_should_fail.store(true);
        return model;
    });
    registry.register_model(make_info("a"));
    BackendCoordinator coordinator(registry);
    SwapTracker tracker;
    GatewayDeps deps{coordinator, "10"};
    deps.auto_swap = true;
    deps.swap_tracker = &tracker;

    const auto result = ensure_model_loaded(deps, "a");

    REQUIRE_FALSE(result.ok);
    REQUIRE(result.status == 503);
    REQUIRE(result.code == "swap_failed");
    REQUIRE(result.message == "model load failed: mock load failed");
}

TEST_CASE("ensure_model_loaded: a failed load is not repeated straight away",
          "[routes][swap]") {
    ModelRegistry registry;
    IModelMock* backend = nullptr;
    registry.set_factory([&backend](const ModelInfo& info) {
        auto model = std::make_unique<IModelMock>(info);
        model->load_should_fail.store(true);
        backend = model.get();
        return model;
    });
    registry.register_model(make_info("a"));
    BackendCoordinator coordinator(registry);
    SwapTracker tracker;
    GatewayDeps deps{coordinator, "10"};
    deps.auto_swap = true;
    deps.swap_tracker = &tracker;

    REQUIRE_FALSE(ensure_model_loaded(deps, "a").ok);
    REQUIRE(backend != nullptr);
    backend->load_should_fail.store(false);

    const auto repeated = ensure_model_loaded(deps, "a");
    CHECK_FALSE(repeated.ok);
    CHECK(repeated.status == 503);
    CHECK(repeated.code == "swap_failed");
    CHECK_FALSE(coordinator.is_loaded("a"));

    const auto snapshot = tracker.snapshot();
    CHECK(load_recently_failed(snapshot, "a", snapshot.ended_at));
    CHECK_FALSE(load_recently_failed(snapshot, "b", snapshot.ended_at));
    auto timed_out = snapshot;
    timed_out.last_error_code = inferdeck::foundation::ErrorCode::Timeout;
    CHECK_FALSE(load_recently_failed(timed_out, "a", timed_out.ended_at));
    CHECK_FALSE(load_recently_failed(snapshot, "a", snapshot.ended_at + failed_load_cooldown));

    CHECK(start_swap_async(deps, "a").status == 202);
    CHECK(tracker.wait_until_idle(std::chrono::steady_clock::now() + std::chrono::seconds{5}));
    CHECK(coordinator.is_loaded("a"));
}

TEST_CASE("ensure_model_loaded: active GPU capacity is reported as transient",
          "[routes][swap][residency]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        auto model = std::make_unique<IModelMock>(info);
        model->vram_mb.store(info.vram_required_mb);
        return model;
    });
    auto active = make_info("gemma");
    active.vram_required_mb = 5000;
    auto waiting = make_info("qwen");
    waiting.vram_required_mb = 5000;
    registry.register_model(active);
    registry.register_model(waiting);
    BackendCoordinator coordinator(registry);
    coordinator.set_vram_budget(9000, 0);
    REQUIRE(coordinator.load("gemma"));
    auto slot = coordinator.acquire_slot("gemma");
    REQUIRE(slot);
    SwapTracker tracker;
    observability::Metrics metrics;
    foundation::EventBus events;
    auto subscription = events.subscribe();
    GatewayDeps deps{coordinator, "10"};
    deps.auto_swap = true;
    deps.swap_tracker = &tracker;
    deps.metrics = &metrics;
    deps.events = &events;

    const auto result = ensure_model_loaded(deps, "qwen");

    REQUIRE_FALSE(result.ok);
    REQUIRE(result.status == 503);
    REQUIRE(result.code == "capacity_busy");
    REQUIRE(result.error_code == ErrorCode::ResourceBusy);
    CHECK(tracker.snapshot().last_deferred);
    CHECK(metrics.total_swaps() == 0);
    const auto swapping = subscription->wait_for(std::chrono::milliseconds{100});
    const auto waiting_event = subscription->wait_for(std::chrono::milliseconds{100});
    REQUIRE(swapping);
    REQUIRE(waiting_event);
    CHECK(nlohmann::json::parse(swapping->data)["state"] == "swapping");
    CHECK(nlohmann::json::parse(waiting_event->data)["state"] == "waiting");
    REQUIRE(coordinator.release_slot("gemma", *slot));
}

TEST_CASE("ensure_model_loaded: caller deadline bounds a slow swap wait",
          "[routes][swap][deadline]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        auto model = std::make_unique<IModelMock>(info);
        model->load_delay_ms.store(500);
        return model;
    });
    registry.register_model(make_info("a"));
    BackendCoordinator coordinator(registry);
    SwapTracker tracker;
    GatewayDeps deps{coordinator, "10"};
    deps.auto_swap = true;
    deps.swap_tracker = &tracker;
    const auto started = std::chrono::steady_clock::now();

    const auto result = ensure_model_loaded(
        deps, "a", started + std::chrono::milliseconds{40}, {});
    const auto elapsed = std::chrono::steady_clock::now() - started;

    REQUIRE_FALSE(result.ok);
    CHECK(result.error_code == ErrorCode::Timeout);
    CHECK(elapsed < std::chrono::milliseconds{200});
    tracker.join();
}

TEST_CASE("request observation uses one canonical record for every sink",
          "[routes][observability][canonical]") {
    observability::Metrics metrics;
    observability::StatsDb stats(":memory:");
    foundation::EventBus events;
    auto subscription = events.subscribe();
    model::InferenceResult result;
    result.prompt_tokens = 100;
    result.cached_prompt_tokens = 60;
    result.completion_tokens = 20;
    result.reasoning_tokens = 7;
    result.prompt_duration_ms = 20.0f;
    result.prompt_decode_duration_ms = 8.0;
    result.prompt_decode_tokens = 40;
    result.generation_duration_ms = 10.0f;
    result.duration_ms = 35.0f;
    result.tokens_per_second = 1.0f;
    result.finish_reason = "stop";
    RequestObservation observation;
    observation.request_id = "req-sink-agreement";
    observation.principal_class = "openai_data_plane";
    observation.endpoint = "/v1/chat/completions";
    observation.protocol_profile = "strict_openai";
    observation.modality = "text";
    observation.stream = true;
    observation.queue_duration_ms = 3.0;
    observation.swap_load_duration_ms = 4.0;
    observation.first_token_duration_ms = 5.0;
    observation.output_audio_seconds = 1.5;
    observation.input_image_count = 2;
    observation.output_image_count = 1;

    record_request(&metrics, &stats, &events, "alias", result, 200, 2,
                   0.0, 0, "real", observation);

    const auto rows = stats.recent_requests(1);
    REQUIRE(rows.size() == 1);
    const auto event = subscription->wait_for(std::chrono::milliseconds{100});
    REQUIRE(event);
    const auto payload = nlohmann::json::parse(event->data);
    const auto snapshot = metrics.snapshot_for("alias");
    CHECK(rows[0].request_id == "req-sink-agreement");
    CHECK(payload["requestId"] == rows[0].request_id);
    CHECK(payload["endpoint"] == rows[0].endpoint);
    CHECK(payload["protocolProfile"] == rows[0].protocol_profile);
    CHECK(payload["cacheWriteTokens"] == rows[0].cache_write_tokens);
    CHECK(payload["promptDecodeTokens"] == rows[0].prompt_decode_tokens);
    CHECK(payload["promptDecodeDurationMs"] == rows[0].prompt_decode_duration_ms);
    CHECK(payload["reasoningTokens"] == rows[0].reasoning_tokens);
    CHECK(payload["queueDurationMs"] == rows[0].queue_duration_ms);
    CHECK(payload["swapLoadDurationMs"] == rows[0].swap_load_duration_ms);
    CHECK(payload["firstTokenDurationMs"] == rows[0].first_token_duration_ms);
    CHECK(payload["outputAudioSeconds"] == rows[0].output_audio_seconds);
    CHECK(payload["inputImageCount"] == rows[0].input_image_count);
    CHECK(payload["outputImageCount"] == rows[0].output_image_count);
    CHECK(rows[0].cache_write_tokens == 40);
    CHECK(rows[0].prompt_decode_tokens == 40);
    CHECK(rows[0].prompt_decode_duration_ms == Catch::Approx(8.0));
    CHECK(rows[0].tokens_per_second == Catch::Approx(2000.0));
    CHECK(payload["tokensPerSecond"].get<double>() ==
          Catch::Approx(rows[0].tokens_per_second));
    CHECK(snapshot.last_tokens_per_second ==
          Catch::Approx(rows[0].tokens_per_second));
}

TEST_CASE("ensure_model_loaded: caller cancellation interrupts a slow swap wait",
          "[routes][swap][deadline]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        auto model = std::make_unique<IModelMock>(info);
        model->load_delay_ms.store(500);
        return model;
    });
    registry.register_model(make_info("a"));
    BackendCoordinator coordinator(registry);
    SwapTracker tracker;
    GatewayDeps deps{coordinator, "10"};
    deps.auto_swap = true;
    deps.swap_tracker = &tracker;
    std::atomic<bool> cancelled{false};
    std::chrono::steady_clock::time_point cancelled_at{};
    std::jthread cancel([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        cancelled_at = std::chrono::steady_clock::now();
        cancelled.store(true);
    });
    const auto started = std::chrono::steady_clock::now();

    const auto result = ensure_model_loaded(
        deps, "a", started + std::chrono::seconds{1},
        [&] { return cancelled.load(); });
    const auto returned = std::chrono::steady_clock::now();
    const bool still_loading = tracker.snapshot().swapping;

    REQUIRE_FALSE(result.ok);
    CHECK(result.error_code == ErrorCode::Cancelled);
    CHECK(returned - cancelled_at < std::chrono::milliseconds{180});
    CHECK(still_loading);
    tracker.join();
}

TEST_CASE("ensure_model_loaded: cold voice sidecar bypasses an active GPU swap",
          "[routes][swap][voice]") {
    ModelRegistry registry;
    const auto factory = [](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto model = std::make_unique<IModelMock>(info);
        if (info.name == "qwen") model->load_delay_ms.store(300);
        return model;
    };
    registry.set_factory(factory);
    registry.register_factory("sherpa_onnx", factory);
    auto qwen = make_info("qwen");
    auto voice = make_info("voice");
    voice.runtime = "sherpa_onnx";
    voice.modality = "audio_speech";
    voice.vram_required_mb = 0;
    registry.register_model(qwen);
    registry.register_model(voice);
    BackendCoordinator coordinator(registry);
    SwapTracker tracker;
    GatewayDeps deps{coordinator, "10"};
    deps.auto_swap = true;
    deps.swap_tracker = &tracker;
    REQUIRE(start_swap_async(deps, "qwen").status == 202);
    IModelMock* qwen_backend = nullptr;
    for (int attempt = 0; attempt < 500; ++attempt) {
        qwen_backend = const_cast<IModelMock*>(
            dynamic_cast<const IModelMock*>(coordinator.get_backend("qwen")));
        if (qwen_backend && qwen_backend->load_started.load() &&
            !qwen_backend->loaded.load()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    REQUIRE(qwen_backend);
    REQUIRE(qwen_backend->load_started.load());
    REQUIRE_FALSE(qwen_backend->loaded.load());
    const auto started = std::chrono::steady_clock::now();

    const auto result = ensure_model_loaded(
        deps, "voice", started + std::chrono::milliseconds{100}, {});
    const auto elapsed = std::chrono::steady_clock::now() - started;

    REQUIRE(result.ok);
    CHECK(elapsed < std::chrono::milliseconds{100});
    CHECK(coordinator.is_loaded("voice"));
    tracker.join();
    CHECK(coordinator.is_loaded("qwen"));
}

TEST_CASE("auto swap preserves request attribution in event and history", "[routes][swap][observability]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        return std::make_unique<IModelMock>(info);
    });
    registry.register_model(make_info("target"));
    auto alias = ModelAlias{"target-alias", "target"};
    REQUIRE(registry.set_alias(alias));
    BackendCoordinator coordinator(registry);
    SwapTracker tracker;
    observability::Metrics metrics;
    observability::StatsDb stats(":memory:");
    foundation::EventBus events;
    auto subscription = events.subscribe();
    GatewayDeps deps{coordinator, "10"};
    deps.swap_tracker = &tracker;
    deps.metrics = &metrics;
    deps.stats_db = &stats;
    deps.events = &events;

    const SwapAttribution attribution{"target-alias", "req-auto-swap", "key-id", "CLI owner"};
    REQUIRE(start_swap_async(deps, "target-alias", false, attribution).status == 202);
    tracker.join();

    const auto swaps = stats.recent_swaps(10);
    REQUIRE(swaps.size() == 1);
    CHECK(swaps[0].to_model == "target");
    CHECK(swaps[0].requested_model == "target-alias");
    CHECK(swaps[0].request_id == "req-auto-swap");
    CHECK(swaps[0].api_key_id == "key-id");
    CHECK(swaps[0].api_key_name == "CLI owner");

    auto swapping = subscription->wait_for(std::chrono::milliseconds{100});
    auto ready = subscription->wait_for(std::chrono::milliseconds{100});
    REQUIRE(swapping);
    REQUIRE(ready);
    const auto ready_payload = nlohmann::json::parse(ready->data);
    CHECK(ready_payload["state"] == "ready");
    CHECK(ready_payload["requestedModel"] == "target-alias");
    CHECK(ready_payload["requestId"] == "req-auto-swap");
    CHECK(ready_payload["apiKeyId"] == "key-id");
    CHECK(ready_payload["apiKeyName"] == "CLI owner");
}
TEST_CASE("failed auto swap preserves request attribution", "[routes][swap][observability]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        auto backend = std::make_unique<IModelMock>(info);
        backend->load_should_fail.store(true);
        return backend;
    });
    registry.register_model(make_info("failed-target"));
    BackendCoordinator coordinator(registry);
    SwapTracker tracker;
    observability::StatsDb stats(":memory:");
    foundation::EventBus events;
    auto subscription = events.subscribe();
    GatewayDeps deps{coordinator, "10"};
    deps.swap_tracker = &tracker;
    deps.stats_db = &stats;
    deps.events = &events;

    const SwapAttribution attribution{"failed-alias", "req-failed-swap", "key-fail", "Failed owner"};
    REQUIRE(start_swap_async(deps, "failed-target", false, attribution).status == 202);
    tracker.join();

    const auto swaps = stats.recent_swaps(10);
    REQUIRE(swaps.size() == 1);
    CHECK_FALSE(swaps[0].success);
    CHECK(swaps[0].requested_model == "failed-alias");
    CHECK(swaps[0].request_id == "req-failed-swap");
    CHECK(swaps[0].api_key_id == "key-fail");
    CHECK(swaps[0].api_key_name == "Failed owner");

    auto swapping = subscription->wait_for(std::chrono::milliseconds{100});
    auto failed = subscription->wait_for(std::chrono::milliseconds{100});
    REQUIRE(swapping);
    REQUIRE(failed);
    const auto failed_payload = nlohmann::json::parse(failed->data);
    CHECK(failed_payload["state"] == "failed");
    CHECK(failed_payload["requestId"] == "req-failed-swap");
    CHECK(failed_payload["apiKeyId"] == "key-fail");
}
TEST_CASE("SwapTracker owns the worker and joins it at destruction",
          "[routes][swap]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        auto model = std::make_unique<IModelMock>(info);
        model->load_delay_ms.store(80);
        return model;
    });
    registry.register_model(make_info("a"));
    BackendCoordinator coordinator(registry);

    {
        SwapTracker tracker;
        GatewayDeps deps{coordinator, "10"};
        deps.swap_tracker = &tracker;
        const auto result = start_swap_async(deps, "a");
        REQUIRE(result.status == 202);
    }

    REQUIRE(coordinator.is_loaded("a"));
    REQUIRE_FALSE(coordinator.swap_in_progress());
}

TEST_CASE("Async swap uses the gateway model-load deadline",
          "[routes][swap][deadline]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        auto model = std::make_unique<IModelMock>(info);
        model->load_delay_ms.store(80);
        return model;
    });
    registry.register_model(make_info("a"));
    BackendCoordinator coordinator(registry);
    SwapTracker tracker;
    GatewayDeps deps{coordinator, "10"};
    CHECK(deps.swap_timeout == std::chrono::minutes{5});
    deps.swap_timeout = std::chrono::milliseconds{20};
    deps.swap_tracker = &tracker;

    REQUIRE(start_swap_async(deps, "a").status == 202);
    tracker.join();

    CHECK_FALSE(coordinator.is_loaded("a"));
    CHECK(tracker.snapshot().last_error_code == ErrorCode::Timeout);
}

TEST_CASE("SwapTracker completion wait is bounded", "[routes][swap]") {
    SwapTracker tracker;
    std::atomic<bool> release{false};
    std::string error;
    const auto started = tracker.start(
        "", "a", 1,
        [&] {
            while (!release.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
            tracker.end(true, "");
        },
        error);
    REQUIRE(started == SwapTracker::StartResult::Started);

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds{30};
    REQUIRE_FALSE(tracker.wait_until_idle(deadline));
    release.store(true);
    tracker.join();
    REQUIRE_FALSE(tracker.snapshot().swapping);
}

// Regression for issue #19: two requests racing on a cold model (e.g. OpenCode's
// title + main calls) must both succeed; the second waits out the in-progress
// swap instead of getting 503 swap_in_progress.
TEST_CASE("ensure_model_loaded: concurrent callers wait out the swap, no 503", "[routes][swap]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        auto m = std::make_unique<IModelMock>(info);
        m->load_delay_ms.store(300);  // make the swap slow enough to overlap
        return m;
    });
    registry.register_model(make_info("a"));
    BackendCoordinator coordinator(registry);
    SwapTracker tracker;
    GatewayDeps deps{coordinator, "10"};
    deps.auto_swap = true;
    deps.swap_tracker = &tracker;

    REQUIRE_FALSE(coordinator.is_loaded("a"));

    EnsureLoadedResult r0, r1;
    std::thread t0([&]() { r0 = ensure_model_loaded(deps, "a"); });
    std::thread t1([&]() { r1 = ensure_model_loaded(deps, "a"); });
    t0.join();
    t1.join();

    REQUIRE(r0.ok);
    REQUIRE(r1.ok);
    REQUIRE(r0.status == 200);
    REQUIRE(r1.status == 200);
    REQUIRE(coordinator.is_loaded("a"));
}

// Regression for issue #28: an in-flight predict_stream must stop promptly when
// the cancel flag is set (forwarded coordinator -> model), so an aborted turn
// releases its slot instead of hanging.
TEST_CASE("predict_stream honors the cancel flag and returns promptly", "[routes][cancel]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        auto m = std::make_unique<IModelMock>(info);
        m->block_until_cancel.store(true);  // hang until cancelled
        return m;
    });
    registry.register_model(make_info("a"));
    BackendCoordinator coordinator(registry);
    REQUIRE(coordinator.load("a"));
    auto slot = coordinator.acquire_slot("a");
    REQUIRE(slot);

    std::atomic<bool> cancel{false};
    std::atomic<bool> done{false};
    InferenceRequest req;
    std::thread worker([&]() {
        (void)coordinator.predict_stream(
            "a", *slot, req,
            [](const InferenceDelta&) { return true; }, &cancel);
        done.store(true);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds{60});
    REQUIRE_FALSE(done.load());  // still running without a cancel

    cancel.store(true);
    worker.join();
    REQUIRE(done.load());
    REQUIRE(coordinator.release_slot("a", *slot));
}

#include "../src/transcription_chunking.hpp"

TEST_CASE("long transcription is chunked in order with offsets and cancellation",
          "[gateway][transcription]") {
    using namespace inferdeck;
    model::TranscriptionRequest request;
    request.sample_rate = 100;
    request.pcm.assign(100 * 700, 0.5f);
    request.prompt = "base";
    request.language = "auto";
    std::vector<std::size_t> sizes;
    std::vector<std::string> prompts;
    std::vector<std::string> languages;
    int calls = 0;
    auto run = [&](const model::TranscriptionRequest& chunk, const std::function<bool(int)>& progress) {
        sizes.push_back(chunk.pcm.size());
        prompts.push_back(chunk.prompt);
        languages.push_back(chunk.language);
        progress(100);
        model::TranscriptionResult part;
        part.text = "part" + std::to_string(calls);
        part.language = "en";
        part.segments.push_back({0, 0.0f, 1.0f, part.text, {}, 0.0f, 0.0f});
        ++calls;
        return foundation::Ok(std::move(part));
    };
    auto merged = gateway::transcribe_in_chunks(request, 300, nullptr, run);
    REQUIRE(merged.has_value());
    CHECK(calls == 3);
    CHECK(merged->text == "part0 part1 part2");
    REQUIRE(merged->segments.size() == 3);
    CHECK(merged->segments[2].id == 2);
    CHECK(merged->segments[1].start_seconds > 250.0f);
    CHECK(merged->segments[2].start_seconds > merged->segments[1].start_seconds);
    CHECK(merged->duration_seconds == 700.0f);
    std::size_t total = 0;
    for (auto size : sizes) { CHECK(size <= 100 * 310); total += size; }
    CHECK(total == request.pcm.size());
    CHECK(prompts[0] == "base");
    CHECK(prompts[1] == "base part0");
    CHECK(languages[0] == "auto");
    CHECK(languages[1] == "en");

    calls = 0;
    auto cancelled = gateway::transcribe_in_chunks(request, 300,
        [&](int) { return calls < 1; }, run);
    REQUIRE_FALSE(cancelled.has_value());
    CHECK(cancelled.error().code == foundation::ErrorCode::Cancelled);
    CHECK(calls == 1);
}

TEST_CASE("chunking splits at the quietest window and skips silent chunks",
          "[gateway][transcription]") {
    using namespace inferdeck;
    model::TranscriptionRequest request;
    request.sample_rate = 100;
    request.pcm.assign(100 * 400, 0.5f);
    for (std::size_t i = 100 * 295; i < 100 * 297; ++i) request.pcm[i] = 0.0f;
    std::vector<std::size_t> sizes;
    auto run = [&](const model::TranscriptionRequest& chunk, const std::function<bool(int)>&) {
        sizes.push_back(chunk.pcm.size());
        model::TranscriptionResult part;
        part.text = "x";
        return foundation::Ok(std::move(part));
    };
    REQUIRE(gateway::transcribe_in_chunks(request, 300, nullptr, run).has_value());
    REQUIRE(sizes.size() == 2);
    CHECK(sizes[0] >= 100 * 294);
    CHECK(sizes[0] <= 100 * 298);

    model::TranscriptionRequest silent_tail;
    silent_tail.sample_rate = 100;
    silent_tail.pcm.assign(100 * 700, 0.0f);
    std::fill(silent_tail.pcm.begin(), silent_tail.pcm.begin() + 100 * 100, 0.5f);
    sizes.clear();
    REQUIRE(gateway::transcribe_in_chunks(silent_tail, 300, nullptr, run).has_value());
    CHECK(sizes.size() == 1);
}

TEST_CASE("decoded audio budget admits one oversized job and bounds the rest",
          "[gateway][transcription]") {
    CHECK(inferdeck::gateway::transcription_budget_admits(0, 500, 100));
    CHECK_FALSE(inferdeck::gateway::transcription_budget_admits(60, 50, 100));
    CHECK(inferdeck::gateway::transcription_budget_admits(40, 50, 100));
}

TEST_CASE("Routes: POST /v1/audio/transcriptions accepts audio above 25 MB in chunks",
          "[routes][transcriptions]") {
    TestServer ts;
    auto info = make_info("whisper-model");
    info.runtime = "whisper_cpp";
    info.modality = "audio_transcription";
    info.capabilities = {"audio_transcription"};
    ts.registry.register_model(info);
    REQUIRE(ts.coordinator.load("whisper-model"));
    REQUIRE(ts.start());
    constexpr std::size_t data_bytes = 30ULL * 1024ULL * 1024ULL;
    std::string wav = test_wav().substr(0, 44);
    wav.resize(44 + data_bytes);
    for (std::size_t i = 44; i + 1 < wav.size(); i += 2) {
        wav[i] = 0;
        wav[i + 1] = 4;
    }
    for (int byte = 0; byte < 4; ++byte) {
        wav[4 + byte] = static_cast<char>(((wav.size() - 8) >> (8 * byte)) & 0xff);
        wav[40 + byte] = static_cast<char>((data_bytes >> (8 * byte)) & 0xff);
    }
    httplib::Client client("127.0.0.1", ts.port);
    client.set_read_timeout(120, 0);
    auto response = client.Post("/v1/audio/transcriptions", httplib::UploadFormDataItems{
        {"file", wav, "long.wav", "audio/wav"},
        {"model", "whisper-model", "", ""},
        {"language", "en", "", ""},
    });
    REQUIRE(response);
    CHECK(response->status == 200);
    CHECK(nlohmann::json::parse(response->body)["text"].get<std::string>().starts_with("test transcript"));
    ts.stop();
}

#include "gateway/default_model_preload.hpp"

TEST_CASE("default model preload waits, then yields to aborts and resident models",
          "[gateway][preload]") {
    using inferdeck::gateway::wait_for_default_preload;
    const auto never = [] { return false; };
    const auto started = std::chrono::steady_clock::now();
    CHECK(wait_for_default_preload(std::chrono::milliseconds{120}, never, never));
    CHECK(std::chrono::steady_clock::now() - started >= std::chrono::milliseconds{100});
    CHECK_FALSE(wait_for_default_preload(std::chrono::milliseconds{10}, [] { return true; }, never));
    CHECK_FALSE(wait_for_default_preload(std::chrono::milliseconds{10}, never, [] { return true; }));
    const auto early = std::chrono::steady_clock::now();
    CHECK_FALSE(wait_for_default_preload(std::chrono::seconds{30}, [] { return true; }, never));
    CHECK(std::chrono::steady_clock::now() - early < std::chrono::seconds{1});
}

TEST_CASE("ensure_model_loaded: GPU-lost backoff pauses automatic GPU loads", "[gateway][backoff]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        return std::make_unique<IModelMock>(info);
    });
    registry.register_model(make_info("a"));
    BackendCoordinator coordinator(registry);
    SwapTracker tracker;
    GatewayDeps deps{coordinator, "10"};
    deps.auto_swap = true;
    deps.swap_tracker = &tracker;
    deps.auto_load_blocked = [] { return true; };

    const auto result = ensure_model_loaded(deps, "a");

    REQUIRE_FALSE(result.ok);
    REQUIRE(result.code == "gpu_lost_backoff");
    REQUIRE_FALSE(coordinator.is_loaded("a"));
}

TEST_CASE("gpu_backoff_until needs two recent restarts and ignores bad stamps", "[gateway][backoff]") {
    using inferdeck::gateway::gpu_backoff_until;
    const long long now = 100000;
    CHECK_FALSE(gpu_backoff_until({now - 60}, now));
    CHECK(gpu_backoff_until({now - 500, now - 60}, now) == now - 60 + 1800);
    CHECK_FALSE(gpu_backoff_until({now - 5000, now - 4000}, now));
    CHECK_FALSE(gpu_backoff_until({now - 60, now + 5000}, now));
    CHECK(gpu_backoff_until({now - 500, now - 60, now + 5000}, now) == now - 60 + 1800);
}

TEST_CASE("health body keeps ok true for CPU fallback and ranks reasons", "[health]") {
  using inferdeck::gateway::health_body;
  auto healthy = health_body({}, {}, false, true);
  CHECK(healthy["ok"] == true);
  CHECK(healthy["status"] == "ok");
  CHECK_FALSE(healthy.contains("reason"));
  auto degraded = health_body({}, {"m"}, false, true);
  CHECK(degraded["ok"] == true);
  CHECK(degraded["status"] == "degraded");
  CHECK(degraded["reason"] == "gpu_unavailable");
  CHECK(degraded["compute_degraded"] == true);
  CHECK(degraded["degraded_models"] == nlohmann::json::array({"m"}));
  auto unhealthy = health_body({"u"}, {"m"}, false, true);
  CHECK(unhealthy["ok"] == false);
  CHECK(unhealthy["reason"] == "execution_unhealthy");
  auto backoff = health_body({"u"}, {"m"}, true, true);
  CHECK(backoff["ok"] == false);
  CHECK(backoff["reason"] == "gpu_lost_backoff");
}

namespace {

std::filesystem::path offloaded_route_model(TestServer& ts, ModelStore& store,
                                            const std::filesystem::path& root, const std::string& name) {
    ModelInfo info = make_info(name);
    info.gguf_path = (root / (name + ".gguf")).string();
    std::ofstream(info.gguf_path, std::ios::binary) << "weights";
    ts.registry.register_model(info);
    const auto id = store.offload({name});
    REQUIRE(id);
    for (int attempt = 0; attempt < 500 && !store.is_offloaded(name); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    REQUIRE(store.is_offloaded(name));
    return info.gguf_path;
}

std::filesystem::path offload_route_root() {
    const auto root = std::filesystem::temp_directory_path() /
        ("inferdeck-offload-route-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(root / "nas");
    return root;
}

}

TEST_CASE("A request for an offloaded model starts one restore and keeps the resident model",
          "[routes][offload]") {
    const auto root = offload_route_root();
    {
        TestServer ts;
        ModelStore store(root / "store", "", ts.coordinator);
        store.set_offload_root(root / "nas");
        offloaded_route_model(ts, store, root, "cold");
        ts.registry.register_model(make_info("resident"));
        REQUIRE(ts.coordinator.load("resident"));
        ModelInfo second = make_info("second");
        second.gguf_path = (root / "second.gguf").string();
        std::ofstream(second.gguf_path, std::ios::binary) << "weights";
        ts.registry.register_model(second);

        auto deps = ts.make_deps();
        deps.auto_swap = false;
        deps.offload_gate = offload_load_gate(store, false);
        const auto refused = ensure_model_loaded(deps, "cold");
        CHECK(refused.code == "model_offloaded");
        CHECK(store.transfers().size() == 1);

        deps.auto_swap = true;
        deps.offload_gate = offload_load_gate(store, true);
        // A running offload held at its commit keeps the restore queued.
        const Result<void> held = ts.coordinator.run_while_unloaded({}, [&]() -> Result<void> {
            REQUIRE(store.offload({"second"}));
            for (int request = 0; request < 3; ++request) {
                const auto answer = ensure_model_loaded(deps, "cold");
                CHECK(answer.status == 503);
                CHECK(answer.code == "model_restoring");
            }
            CHECK(store.transfers().size() == 3);
            httplib::Response response;
            handle_chat_completions(json_request(
                R"({"model":"cold","messages":[{"role":"user","content":"test"}]})"), response, deps);
            CHECK(response.status == 503);
            CHECK(response.get_header_value("Retry-After") == "10");
            CHECK(nlohmann::json::parse(response.body)["error"]["code"] == "model_restoring");
            return Ok();
        });
        REQUIRE(held);
        CHECK(ts.coordinator.is_loaded("resident"));
    }
    std::filesystem::remove_all(root);
}

TEST_CASE("A model loaded during the copy is unloaded before its files go", "[routes][offload]") {
    const auto root = offload_route_root();
    {
        TestServer ts;
        ModelStore store(root / "store", "", ts.coordinator);
        store.set_offload_root(root / "nas");
        ModelInfo info = make_info("warm");
        info.gguf_path = (root / "warm.gguf").string();
        std::ofstream(info.gguf_path, std::ios::binary) << "weights";
        ts.registry.register_model(info);
        const Result<void> held = ts.coordinator.run_while_unloaded({}, [&]() -> Result<void> {
            REQUIRE(store.offload({"warm"}));
            return ts.coordinator.load("warm");
        });
        REQUIRE(held);
        for (int attempt = 0; attempt < 500 && store.transfers().front().state != "completed"; ++attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        CHECK(store.transfers().front().state == "completed");
        CHECK_FALSE(ts.coordinator.is_loaded("warm"));
        CHECK_FALSE(std::filesystem::exists(info.gguf_path));
    }
    std::filesystem::remove_all(root);
}
