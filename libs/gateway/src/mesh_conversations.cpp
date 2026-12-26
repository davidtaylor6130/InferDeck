#include "gateway/mesh_conversations.hpp"

#include <algorithm>

#include "foundation/sha256.hpp"

namespace inferdeck::gateway {
namespace {

constexpr std::size_t max_entries = 4096;
constexpr std::chrono::minutes entry_lifetime{30};
constexpr double bytes_per_token = 4.0;
constexpr double embedded_file_tokens = 1000.0;

std::string extend_hash(const std::string& previous, const std::string& text) {
    const foundation::Result<foundation::Sha256Digest> digest = foundation::sha256(previous + text);
    return digest ? std::string(digest->begin(), digest->end()) : std::string{};
}

}

double estimate_tokens(const nlohmann::json& value) {
    if (value.is_string()) {
        const std::string& text = value.get_ref<const std::string&>();
        return text.starts_with("data:") ? embedded_file_tokens : static_cast<double>(text.size()) / bytes_per_token;
    }
    double tokens = 0.0;
    if (value.is_structured()) {
        for (const nlohmann::json& item : value) tokens += estimate_tokens(item);
    }
    return tokens;
}

std::vector<MeshPrefix> conversation_prefixes(const std::string& model, const nlohmann::json& body) {
    std::vector<MeshPrefix> prefixes;
    const char* list = body.contains("messages") ? "messages" : "input";
    if (!body.contains(list) || !body[list].is_array()) return prefixes;
    std::string hash = extend_hash({}, model);
    double tokens = 0.0;
    for (const char* key : {"instructions", "tools", "functions"}) {
        if (!body.contains(key)) continue;
        hash = extend_hash(hash, body[key].dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
        tokens += estimate_tokens(body[key]);
    }
    for (const nlohmann::json& message : body[list]) {
        hash = extend_hash(hash, message.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
        tokens += estimate_tokens(message);
        prefixes.push_back({hash, tokens});
    }
    return prefixes;
}

void MeshConversations::remember(const std::string& hash, const std::string& instance, clock::time_point now) {
    const std::lock_guard<std::mutex> lock(mutex_);
    entries_[hash] = {instance, now};
    if (entries_.size() <= max_entries) return;
    std::erase_if(entries_, [now](const auto& entry) { return now - entry.second.used > entry_lifetime; });
    if (entries_.size() <= max_entries) return;
    entries_.erase(std::ranges::min_element(entries_, {}, [](const auto& entry) { return entry.second.used; }));
}

MeshConversations::Match MeshConversations::find(const std::vector<MeshPrefix>& prefixes, clock::time_point now) {
    const std::lock_guard<std::mutex> lock(mutex_);
    for (auto prefix = prefixes.rbegin(); prefix != prefixes.rend(); ++prefix) {
        const auto entry = entries_.find(prefix->hash);
        if (entry != entries_.end() && now - entry->second.used <= entry_lifetime) {
            return {entry->second.instance, prefix->tokens};
        }
    }
    return {};
}

}
