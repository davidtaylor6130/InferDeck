#include <atomic>
#include <filesystem>
#include <fstream>
#include <thread>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "foundation/sha256.hpp"
#include "radiance_wrapper/radiance_model.hpp"
#include "radiance_wrapper/radiance_request.hpp"

using namespace inferdeck;
using nlohmann::json;

namespace {

model::ModelInfo info()
{
    model::ModelInfo value;
    value.name = "qwen4";
    value.runtime = "radiance";
    value.n_slots = 2;
    value.context_size = 100000;
    value.mtp_enabled = true;
    value.mtp_draft_tokens = 3;
    value.artifacts = {{"model", "stub.rad"}, {"engine", RADIANCE_STUB_DIR}, {"kv_cache_dtype", "i8"},
                       {"options", "--ngram-placement disk  --prefix-cache-mib 2048"}};
    value.reasoning.supported = true;
    value.reasoning.efforts = {"low", "high", "xhigh"};
    value.reasoning.default_effort = "high";
    value.reasoning.none_disables = true;
    value.reasoning.aliases = {{"medium", "high"}};
    return value;
}

model::InferenceRequest ask(const std::string& text)
{
    model::InferenceRequest request;
    request.messages.emplace_back("user", text);
    return request;
}

json wire_body(const model::InferenceRequest& request)
{
    const auto wire = radiance_wrapper::to_wire(info(), request);
    REQUIRE(wire);
    return json::parse(wire->body);
}

}

TEST_CASE("engine options carry the typed settings and the free-form ones")
{
    const auto options = radiance_wrapper::engine_options(info());
    REQUIRE(options);
    CHECK(*options == std::vector<std::string>{"--model", "stub.rad", "--max-num-seqs", "2", "--max-model-len", "100000",
                                               "--num-speculative-tokens", "3", "--kv-cache-dtype", "i8",
                                               "--ngram-placement", "disk", "--prefix-cache-mib", "2048"});
    auto bare = info();
    bare.artifacts.erase("model");
    CHECK_FALSE(radiance_wrapper::engine_options(bare));
}

TEST_CASE("reasoning settings follow the model's configuration")
{
    auto request = ask("hi");
    CHECK(wire_body(request)["chat_template_kwargs"]["reasoning_effort"] == "high");
    request.reasoning_effort = "medium";
    CHECK(wire_body(request)["chat_template_kwargs"]["reasoning_effort"] == "high");
    request.reasoning_effort = "none";
    CHECK(wire_body(request)["chat_template_kwargs"] == json{{"enable_thinking", false}});
    request.reasoning_effort.reset();
    request.enable_reasoning = false;
    CHECK(wire_body(request)["chat_template_kwargs"] == json{{"enable_thinking", false}});
    request.enable_reasoning.reset();
    request.reasoning_effort = "extreme";
    CHECK_FALSE(radiance_wrapper::to_wire(info(), request));
}

TEST_CASE("messages, images and tools reach the wire")
{
    auto request = ask("look");
    request.messages[0].content.emplace_back(inference::ImageContent{{std::byte{'M'}, std::byte{'a'}}, "image/png", ""});
    inference::Message call;
    call.role = inference::MessageRole::Assistant;
    call.reasoning = "hm";
    call.tool_calls.push_back({"c1", "look", "{}"});
    request.messages.push_back(call);
    inference::Message result("tool", "done");
    result.tool_call_id = "c1";
    request.messages.push_back(result);
    request.tools.push_back({"look", "looks", R"({"type":"object"})"});
    request.tool_choice = {inference::ToolChoiceKind::Function, "look"};
    const json body = wire_body(request);
    CHECK(body["messages"][0]["content"][1]["image_url"]["url"] == "data:image/png;base64,TWE=");
    CHECK(body["messages"][1]["content"].is_null());
    CHECK(body["messages"][1]["reasoning_content"] == "hm");
    CHECK(body["messages"][1]["tool_calls"][0]["function"]["name"] == "look");
    CHECK(body["messages"][2]["tool_call_id"] == "c1");
    CHECK(body["tool_choice"]["function"]["name"] == "look");
    request.tools[0].parameters_schema = "{";
    CHECK_FALSE(radiance_wrapper::to_wire(info(), request));
}

TEST_CASE("a missing temporary folder is an error instead of an engine exit")
{
    const std::string temp = std::filesystem::temp_directory_path().string();
    const std::string missing = temp + "inferdeck-missing-temp";
    _putenv_s("TEMP", missing.c_str());
    _putenv_s("TMP", missing.c_str());
    radiance_wrapper::RadianceModel model(info());
    const auto refused = model.load();
    _putenv_s("TEMP", temp.c_str());
    _putenv_s("TMP", temp.c_str());
    REQUIRE_FALSE(refused);
    CHECK(refused.error().message.find("TEMP") != std::string::npos);
    CHECK(model.load());
}

TEST_CASE("a model loads, streams, calls tools, fails cleanly, cancels and reloads")
{
    radiance_wrapper::RadianceModel model(info());
    CHECK_FALSE(model.acquire_slot());
    for (int round = 0; round < 2; ++round)
    {
        REQUIRE(model.load());
        const auto slot = model.acquire_slot();
        REQUIRE(slot);
        CHECK(model.n_free_slots() == 1);

        std::string streamed;
        auto request = ask("hi");
        request.progress = std::make_shared<inference::RequestProgress>();
        auto result = model.predict_stream(*slot, request, [&](const model::InferenceDelta& delta)
        {
            streamed += delta.content;
            return true;
        }, nullptr);
        REQUIRE(result);
        CHECK(streamed == "Hello there");
        CHECK(result->text == streamed);
        CHECK(result->reasoning_text == "think");
        CHECK(result->finish_reason == "stop");
        CHECK(result->prompt_tokens == 9);
        CHECK(result->cached_prompt_tokens == 4);
        CHECK(result->completion_tokens == 5);
        CHECK(result->mtp_accepted_tokens == 3);
        CHECK(request.progress->cached_tokens.load() == 4);

        request = ask("use a tool");
        request.tools.push_back({"look", "", "{}"});
        result = model.predict(*slot, request);
        REQUIRE(result);
        REQUIRE(result->tool_calls.size() == 1);
        CHECK(result->tool_calls[0].id == "c1");
        CHECK(result->tool_calls[0].function_arguments == R"({"a":1})");
        CHECK(result->finish_reason == "tool_calls");

        result = model.predict(*slot, ask("this is too long"));
        REQUIRE_FALSE(result);
        CHECK(result.error().code == foundation::ErrorCode::ContextLengthExceeded);
        result = model.predict(*slot, ask("break the engine"));
        REQUIRE_FALSE(result);
        CHECK(result.error().message == "device fault");

        result = model.predict_stream(*slot, ask("hi"), [](const model::InferenceDelta&) { return false; }, nullptr);
        REQUIRE_FALSE(result);
        CHECK(result.error().code == foundation::ErrorCode::Cancelled);

        std::atomic<bool> cancel{false};
        std::jthread stopper([&] { std::this_thread::sleep_for(std::chrono::milliseconds(50)); cancel.store(true); });
        result = model.predict_cancellable(*slot, ask("wait forever"), &cancel);
        REQUIRE_FALSE(result);
        CHECK(result.error().code == foundation::ErrorCode::Cancelled);

        REQUIRE(model.release_slot(*slot));
        CHECK_FALSE(model.release_slot(*slot));
        REQUIRE(model.unload());
        CHECK_FALSE(model.is_loaded());
    }
}

TEST_CASE("the engine home defaults to the engine folder")
{
    radiance_wrapper::RadianceModel model(info());
    REQUIRE(model.load());
    const auto slot = model.acquire_slot();
    const auto result = model.predict(*slot, ask("echo the request"));
    REQUIRE(result);
    const json echoed = json::parse(result->text);
    CHECK(echoed["path"] == "/v1/chat/completions");
    const auto options = echoed["options"].get<std::vector<std::string>>();
    CHECK(options[options.size() - 2] == "--radiance-home");
    REQUIRE(model.release_slot(*slot));
}

TEST_CASE("a calibrated model resizes by reopening the engine")
{
    radiance_wrapper::RadianceModel fixed(info());
    CHECK_FALSE(fixed.can_resize_slots());

    auto elastic = info();
    elastic.n_slots = 8;
    elastic.min_slots = 1;
    elastic.vram_fixed_mb = 20600;
    elastic.vram_per_slot_mb = 760;
    radiance_wrapper::RadianceModel model(elastic);
    REQUIRE(model.load());
    CHECK(model.vram_usage_mb() == 26680);
    auto slot = model.acquire_slot();
    REQUIRE(slot);
    CHECK_FALSE(model.resize_slots(1));
    REQUIRE(model.release_slot(*slot));
    CHECK_FALSE(model.resize_slots(0));
    CHECK_FALSE(model.resize_slots(9));
    REQUIRE(model.resize_slots(1));
    CHECK(model.is_loaded());
    CHECK(model.n_slots() == 1);
    CHECK(model.vram_usage_mb() == 21360);
    CHECK_FALSE(model.can_resize_slots());
    slot = model.acquire_slot();
    const auto echoed = model.predict(*slot, ask("echo the request"));
    REQUIRE(echoed);
    const auto options = json::parse(echoed->text)["options"].get<std::vector<std::string>>();
    CHECK(options[3] == "1");
    REQUIRE(model.release_slot(*slot));
    REQUIRE(model.resize_slots(8));
    CHECK(model.n_free_slots() == 8);
    REQUIRE(model.unload());
    REQUIRE(model.resize_slots(2));
    CHECK_FALSE(model.is_loaded());
}

TEST_CASE("a model that cannot load says why")
{
    auto missing = info();
    missing.artifacts["model"] = "missing.rad";
    radiance_wrapper::RadianceModel model(missing);
    const auto loaded = model.load();
    REQUIRE_FALSE(loaded);
    CHECK(loaded.error().message.find("no such container") != std::string::npos);
}

TEST_CASE("an engine is named relative to the engines folder beside the provider")
{
    std::wstring self(32768, L'\0');
    self.resize(GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size())));
    const std::filesystem::path engines = std::filesystem::path(self).parent_path() / "engines";
    auto named = info();
    named.artifacts["engine"] = std::filesystem::relative(RADIANCE_STUB_DIR, engines).string();
    radiance_wrapper::RadianceModel model(named);
    REQUIRE(model.load());
    REQUIRE(model.unload());

    auto unnamed = info();
    unnamed.artifacts.erase("engine");
    radiance_wrapper::RadianceModel missing(unnamed);
    const auto refused = missing.load();
    REQUIRE_FALSE(refused);
    CHECK(refused.error().message.find("needs artifacts.engine") != std::string::npos);
}

TEST_CASE("an engine folder whose files do not match its engine.json is refused")
{
    const std::filesystem::path stub = RADIANCE_STUB_DIR;
    const std::filesystem::path copy = std::filesystem::temp_directory_path() / "inferdeck-radiance-manifest-test";
    std::filesystem::remove_all(copy);
    std::filesystem::create_directories(copy / "bin");
    std::filesystem::copy_file(stub / "bin" / "radiance_embed.dll", copy / "bin" / "radiance_embed.dll");
    const auto digest = foundation::sha256_file(copy / "bin" / "radiance_embed.dll");
    REQUIRE(digest);
    const auto load_with = [&](const json& manifest)
    {
        std::ofstream(copy / "engine.json") << manifest.dump();
        auto value = info();
        value.artifacts["engine"] = copy.string();
        radiance_wrapper::RadianceModel model(value);
        const auto loaded = model.load();
        REQUIRE_FALSE(loaded);
        return loaded.error().message;
    };
    const json files = {{"bin/radiance_embed.dll", *digest}};
    CHECK(load_with({{"embed_abi", 1}, {"files", {{"bin/radiance_embed.dll", std::string(64, '0')}}}}).find("does not match") != std::string::npos);
    CHECK(load_with({{"embed_abi", 99}, {"files", files}}).find("embed ABI 99") != std::string::npos);
    CHECK(load_with({{"embed_abi", 1}, {"files", {{"bin/radiance_embed.dll", *digest}, {"../escape.dll", *digest}}}}).find("invalid entry") != std::string::npos);
    CHECK(load_with({{"embed_abi", 1}, {"files", {{"bin/other.dll", *digest}}}}).find("bin/radiance_embed.dll") != std::string::npos);
    CHECK(load_with({{"embed_abi", "1"}, {"files", files}}).find("embed ABI \"1\"") != std::string::npos);
    CHECK(load_with(json::parse("[1]")).find("not a valid engine manifest") != std::string::npos);
    std::ofstream(copy / "bin" / "extra.dll") << "x";
    CHECK(load_with({{"embed_abi", 1}, {"files", files}, {"version", 2}}).find("is not listed in") != std::string::npos);
    std::filesystem::remove_all(copy);
}
