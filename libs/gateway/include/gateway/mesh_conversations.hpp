#pragma once

#include <chrono>
#include <cstddef>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace inferdeck::gateway {

/// <summary>The beginning of a conversation: a hash of everything up to one message and its size in tokens.</summary>
struct MeshPrefix {
    std::string hash;
    double tokens{0.0};
};

/// <summary>Returns one entry per message of a chat or Responses request, shortest first.</summary>
std::vector<MeshPrefix> conversation_prefixes(const std::string& model, const nlohmann::json& body);

/// <summary>Estimates the tokens of all text in a request. Embedded files count as a fixed size.</summary>
double estimate_tokens(const nlohmann::json& value);

/// <summary>Remembers which machine last ran a conversation, because its prompt cache is there.</summary>
class MeshConversations {
public:
    using clock = std::chrono::steady_clock;

    struct Match {
        std::string instance;
        double tokens{0.0};
    };

    void remember(const std::string& hash, const std::string& instance, clock::time_point now);
    /// <summary>Finds the machine that ran the longest known beginning; the instance is empty when none did.</summary>
    Match find(const std::vector<MeshPrefix>& prefixes, clock::time_point now);

private:
    struct Entry {
        std::string instance;
        clock::time_point used{};
    };
    std::mutex mutex_;
    std::map<std::string, Entry> entries_;
};

}
