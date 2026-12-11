#include "radiance_embed.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

struct radiance_embed {
    nlohmann::json options;
};

static std::atomic<int> g_open{0};

extern "C" {

unsigned radiance_embed_abi(void) { return RADIANCE_EMBED_ABI; }

radiance_embed* radiance_embed_open(int argc, const char* const* argv, char* err, size_t err_size)
{
    if (argc > 1 && std::strcmp(argv[1], "missing.rad") == 0)
    {
        std::snprintf(err, err_size, "no such container");
        return nullptr;
    }
    ++g_open;
    auto* engine = new radiance_embed;
    for (int i = 0; i < argc; ++i) engine->options.push_back(argv[i]);
    return engine;
}

int radiance_embed_request(radiance_embed* engine, const char*, const char* path, const char* body, size_t size,
                           radiance_embed_write write, void* user)
{
    using nlohmann::json;
    const json request = json::parse(body, body + size);
    const std::string text = request.dump();
    const auto whole = [&](const std::string& s) { return write(s.data(), s.size(), user) != 0; };
    const auto event = [&](const json& value) { return whole("data: " + value.dump() + "\n\n"); };
    const auto delta = [&](const json& value) { return event({{"choices", {{{"index", 0}, {"delta", value}, {"finish_reason", nullptr}}}}}); };
    if (text.find("too long") != std::string::npos)
    {
        whole(R"({"error":{"message":"prompt is too long","code":"context_length_exceeded"}})");
        return 400;
    }
    if (text.find("wait forever") != std::string::npos)
    {
        while (write("", 0, user)) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return -1;
    }
    if (text.find("break the engine") != std::string::npos)
    {
        if (!delta({{"content", "par"}})) return -1;
        event({{"error", {{"message", "device fault"}}}});
        return 200;
    }
    if (text.find("echo the request") != std::string::npos)
    {
        if (!delta({{"content", json{{"path", path}, {"request", request}, {"options", engine->options}}.dump()}})) return -1;
    }
    else
    {
        event({{"choices", {{{"index", 0}, {"delta", {{"role", "assistant"}}}}}}, {"prompt_progress", {{"total", 9}, {"cache", 4}, {"processed", 9}}}});
        if (!delta({{"reasoning_content", "think"}})) return -1;
        // One event cut in two, as a transport may deliver it.
        if (!whole("data: {\"choices\":[{\"index\":0,\"del") || !whole("ta\":{\"content\":\"Hello\"}}]}\n\n")) return -1;
        if (!request.contains("tools")) { if (!delta({{"content", " there"}})) return -1; }
        else
        {
            if (!delta({{"tool_calls", {{{"index", 0}, {"id", "c1"}, {"type", "function"}, {"function", {{"name", "look"}, {"arguments", "{\"a\""}}}}}}})) return -1;
            if (!delta({{"tool_calls", {{{"index", 0}, {"function", {{"arguments", ":1}"}}}}}}})) return -1;
        }
    }
    event({{"choices", {{{"index", 0}, {"delta", json::object()}, {"finish_reason", request.contains("tools") ? "tool_calls" : "stop"}}}}});
    event({{"choices", json::array()},
           {"usage", {{"prompt_tokens", 9}, {"completion_tokens", 5}, {"prompt_tokens_details", {{"cached_tokens", 4}}},
                      {"completion_tokens_details", {{"reasoning_tokens", 1}}}}},
           {"timings", {{"prompt_ms", 10.0}, {"predicted_ms", 50.0}, {"predicted_per_second", 100.0}, {"draft_n", 6}, {"draft_n_accepted", 3}}}});
    return whole("data: [DONE]\n\n") ? 200 : -1;
}

int radiance_embed_serving(const radiance_embed* engine) { return engine ? 1 : 0; }

void radiance_embed_close(radiance_embed* engine, int)
{
    delete engine;
    --g_open;
}

}
