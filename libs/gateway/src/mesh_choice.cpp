#include "gateway/mesh_choice.hpp"

#include <algorithm>
#include <limits>

#include <nlohmann/json.hpp>

namespace inferdeck::gateway {
namespace {

constexpr double min_gain_ms = 1000.0;
constexpr double min_gain_share = 0.2;
constexpr double unknown_wait_ms = 10000.0;

nlohmann::json optional_json(const std::optional<double>& value) {
    return value ? nlohmann::json(*value) : nlohmann::json(nullptr);
}

std::optional<double> optional_number(const nlohmann::json& object, const char* key) {
    const auto value = object.find(key);
    if (value == object.end() || !value->is_number()) return std::nullopt;
    return value->get<double>();
}

struct Finish {
    double fixed_ms{0.0};
    double wait_ms{0.0};
    double total() const { return fixed_ms + wait_ms; }
};

/// <summary>Estimates when a machine finishes the request. A speed this machine did not measure is taken from the
/// other one, so it does not favour either.</summary>
Finish estimate_finish(const MeshRequest& request, const MeshModel& model, const MeshModel* other,
                       double network_ms, double cached_tokens) {
    const auto measured = [&model, other](std::optional<double> MeshModel::* field) {
        return model.*field ? *(model.*field) : other && other->*field ? *(other->*field) : 0.0;
    };
    Finish finish;
    finish.fixed_ms = network_ms;
    if (request.text) {
        finish.fixed_ms += std::max(0.0, request.prompt_tokens - cached_tokens) *
                measured(&MeshModel::prompt_ms_per_token) +
            request.output_tokens * measured(&MeshModel::output_ms_per_token);
    } else {
        finish.fixed_ms += measured(&MeshModel::request_ms);
    }
    const double request_ms = measured(&MeshModel::request_ms);
    finish.wait_ms = model.wait_ms.value_or(request_ms > 0.0 ? request_ms : unknown_wait_ms);
    if (!model.loaded) finish.wait_ms += measured(&MeshModel::load_ms);
    return finish;
}

}

std::string serialize_mesh_status(const MeshStatus& status) {
    nlohmann::json devices = nlohmann::json::array();
    for (const MeshDevice& device : status.devices) {
        devices.push_back({{"name", device.name},
                           {"vram_total_mb", device.vram_total_mb},
                           {"vram_free_mb", device.vram_free_mb ? nlohmann::json(*device.vram_free_mb)
                                                                : nlohmann::json(nullptr)}});
    }
    nlohmann::json models = nlohmann::json::array();
    for (const MeshModel& model : status.models) {
        models.push_back({{"name", model.name},
                          {"file_id", model.file_id},
                          {"context", model.context},
                          {"capabilities", model.capabilities},
                          {"vision", model.vision},
                          {"usable", model.usable},
                          {"loaded", model.loaded},
                          {"slots", model.slots},
                          {"free_slots", model.free_slots},
                          {"queued", model.queued},
                          {"wait_ms", optional_json(model.wait_ms)},
                          {"load_ms", optional_json(model.load_ms)},
                          {"request_ms", optional_json(model.request_ms)},
                          {"prompt_ms_per_token", optional_json(model.prompt_ms_per_token)},
                          {"output_ms_per_token", optional_json(model.output_ms_per_token)}});
    }
    const nlohmann::json body = {{"protocol", status.protocol},
                                 {"version", status.version},
                                 {"instance", status.instance},
                                 {"name", status.name},
                                 {"accepting", status.accepting},
                                 {"compatibility", status.compatibility},
                                 {"devices", std::move(devices)},
                                 {"models", std::move(models)}};
    return body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::optional<MeshStatus> parse_mesh_status(const std::string& text) {
    try {
        const nlohmann::json body = nlohmann::json::parse(text);
        MeshStatus status;
        status.protocol = body.at("protocol").get<int>();
        status.version = body.at("version").get<std::string>();
        status.instance = body.at("instance").get<std::string>();
        status.name = body.at("name").get<std::string>();
        if (status.protocol != mesh_protocol) return status;
        status.accepting = body.at("accepting").get<bool>();
        status.compatibility = body.at("compatibility").get<bool>();
        for (const nlohmann::json& item : body.at("devices")) {
            MeshDevice device;
            device.name = item.at("name").get<std::string>();
            device.vram_total_mb = item.at("vram_total_mb").get<int>();
            if (item.at("vram_free_mb").is_number()) device.vram_free_mb = item["vram_free_mb"].get<int>();
            status.devices.push_back(std::move(device));
        }
        for (const nlohmann::json& item : body.at("models")) {
            MeshModel model;
            model.name = item.at("name").get<std::string>();
            model.file_id = item.at("file_id").get<std::string>();
            model.context = item.at("context").get<int>();
            model.capabilities = item.at("capabilities").get<std::vector<std::string>>();
            model.vision = item.at("vision").get<bool>();
            model.usable = item.at("usable").get<bool>();
            model.loaded = item.at("loaded").get<bool>();
            model.slots = item.at("slots").get<int>();
            model.free_slots = item.at("free_slots").get<int>();
            model.queued = item.at("queued").get<int>();
            model.wait_ms = optional_number(item, "wait_ms");
            model.load_ms = optional_number(item, "load_ms");
            model.request_ms = optional_number(item, "request_ms");
            model.prompt_ms_per_token = optional_number(item, "prompt_ms_per_token");
            model.output_ms_per_token = optional_number(item, "output_ms_per_token");
            status.models.push_back(std::move(model));
        }
        return status;
    } catch (const nlohmann::json::exception&) {
        return std::nullopt;
    }
}

const MeshModel* find_mesh_model(const MeshStatus& status, std::string_view name) {
    const auto found = std::ranges::find(status.models, name, &MeshModel::name);
    return found == status.models.end() ? nullptr : &*found;
}

bool mesh_versions_match(std::string_view left, std::string_view right) {
    const auto minor_end = [](std::string_view version) {
        const std::size_t dot = version.find('.');
        return dot == std::string_view::npos ? version.size() : std::min(version.size(), version.find('.', dot + 1));
    };
    return left.substr(0, minor_end(left)) == right.substr(0, minor_end(right));
}

const MeshModel* eligible_mesh_model(const MeshRequest& request, const MeshStatus& peer,
                                     const std::string& own_version, const MeshModel* local) {
    if (peer.protocol != mesh_protocol || !mesh_versions_match(peer.version, own_version) || !peer.accepting ||
        (request.compatibility && !peer.compatibility)) {
        return nullptr;
    }
    const MeshModel* model = find_mesh_model(peer, request.model);
    if (!model || !model->usable) return nullptr;
    if (!local) return model;
    const auto covers = [model](const std::string& capability) {
        return std::ranges::find(model->capabilities, capability) != model->capabilities.end();
    };
    if (local->file_id.empty() || model->file_id != local->file_id || model->context < local->context ||
        (local->vision && !model->vision) || !std::ranges::all_of(local->capabilities, covers) ||
        !covers(request.capability)) {
        return nullptr;
    }
    return model;
}

std::vector<MeshChoice> choose_mesh_peers(const MeshRequest& request, const MeshModel* local,
                                          double local_cached_tokens,
                                          const std::vector<MeshCandidate>& candidates) {
    struct Ranked {
        std::size_t peer{0};
        Finish finish;
    };
    const bool local_idle = local && local->loaded && local->free_slots > 0 && local->wait_ms == 0.0;
    std::vector<Ranked> ranked;
    double best_local_limit = std::numeric_limits<double>::infinity();
    for (const MeshCandidate& candidate : candidates) {
        if (local && !candidate.model->wait_ms) continue;
        if (local_idle && candidate.cached_tokens <= local_cached_tokens) continue;
        const Finish finish = estimate_finish(request, *candidate.model, local, candidate.network_ms,
                                              candidate.cached_tokens);
        if (local) {
            const double here = estimate_finish(request, *local, candidate.model, 0.0, local_cached_tokens).total();
            const double limit = here - std::max(min_gain_ms, here * min_gain_share);
            if (finish.total() >= limit) continue;
            best_local_limit = std::min(best_local_limit, limit);
        }
        ranked.push_back({candidate.peer, finish});
    }
    std::ranges::stable_sort(ranked, {}, [](const Ranked& entry) { return entry.finish.total(); });
    std::vector<MeshChoice> choices;
    for (std::size_t index = 0; index < ranked.size(); ++index) {
        double limit = best_local_limit;
        if (index + 1 < ranked.size()) limit = std::min(limit, ranked[index + 1].finish.total() + min_gain_ms);
        MeshChoice choice{ranked[index].peer, ranked[index].finish.total(), std::nullopt};
        if (limit < std::numeric_limits<double>::infinity()) {
            choice.max_wait_ms = std::max(0.0, limit - ranked[index].finish.fixed_ms);
        }
        choices.push_back(choice);
    }
    return choices;
}

}
