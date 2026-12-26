#include "gateway/mesh.hpp"

#include <algorithm>
#include <cmath>

#include "foundation/logging.hpp"
#include "gateway/mesh_exchange.hpp"
#include "gateway/mesh_tls.hpp"
#include "gateway/request_security.hpp"

namespace inferdeck::gateway {
namespace {

constexpr int max_asked_peers = 2;
constexpr double assumed_output_tokens = 400.0;

const InferenceRoute* find_route(const httplib::Request& req) {
    if (req.method != "POST") return nullptr;
    const std::vector<InferenceRoute>& routes = inference_routes();
    const auto route = std::ranges::find(routes, req.path, &InferenceRoute::path);
    return route == routes.end() ? nullptr : &*route;
}

double requested_output_tokens(const nlohmann::json& body) {
    double tokens = assumed_output_tokens;
    for (const char* key : {"max_completion_tokens", "max_tokens", "max_output_tokens"}) {
        const auto value = body.find(key);
        if (value != body.end() && value->is_number()) tokens = std::min(tokens, value->get<double>());
    }
    return std::max(0.0, tokens);
}

/// <summary>A cloned voice exists only on the machine that recorded it.</summary>
bool uses_stored_voice(const nlohmann::json& body) {
    const auto voice = body.find("voice");
    if (voice == body.end()) return false;
    return voice->is_object() || (voice->is_string() && voice->get_ref<const std::string&>().starts_with("voice_"));
}

/// <summary>Writes the parsed form fields and files back into one multipart body.</summary>
void rebuild_multipart(const httplib::Request& req, httplib::Request& relayed) {
    httplib::UploadFormDataItems items;
    for (const auto& [name, field] : req.form.fields) items.push_back({name, field.content, "", ""});
    for (const auto& [name, file] : req.form.files) {
        items.push_back({name, file.content, file.filename, file.content_type});
    }
    const std::string boundary = httplib::detail::make_multipart_data_boundary();
    relayed.body = httplib::detail::serialize_multipart_formdata(items, boundary);
    relayed.set_header("Content-Type", httplib::detail::serialize_multipart_formdata_get_content_type(boundary));
}

}

bool Mesh::stays_here(const httplib::Request& req, bool installed) const {
    if (installed && !request_client_key(req, deps_).empty()) return true;
    if (!deps_.api_keys) return false;
    const std::optional<AuthenticatedApiKey> key =
        deps_.api_keys->authenticate_bearer(header_value(req, "Authorization"));
    if (!key) return false;
    const std::int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const foundation::Result<std::optional<BackgroundLeaseRecord>> lease =
        deps_.api_keys->active_background_lease(now);
    return lease && *lease && (*lease)->owner_key_id == key->id;
}

/// <summary>Reads what the choice needs from the request. Nothing means that this machine handles it, which also
/// covers invalid requests.</summary>
std::optional<Mesh::Plan> Mesh::plan(const httplib::Request& req, const InferenceRoute& route) const {
    Plan plan;
    nlohmann::json body;
    std::string requested;
    if (req.is_multipart_form_data()) {
        requested = req.form.get_field("model");
    } else {
        if (json_too_deep(req.body)) return std::nullopt;
        body = nlohmann::json::parse(req.body, nullptr, false);
        if (!body.is_object() || !body.contains("model") || !body["model"].is_string()) return std::nullopt;
        requested = body["model"].get<std::string>();
    }
    if (requested.empty()) return std::nullopt;
    const foundation::Result<ResolvedModelName> resolved = resolve_model_name(deps_, requested);
    plan.request.model = resolved ? resolved->resolved : requested;
    plan.installed = deps_.coordinator.registry().has(plan.request.model);
    plan.request.capability = route.capability;
    plan.request.compatibility = route.derivative;
    plan.request.text = route.capability == "chat_completions" || route.capability == "responses";
    if (stays_here(req, plan.installed)) return std::nullopt;
    std::vector<MeshPrefix> prefixes;
    if (plan.request.text) {
        plan.request.prompt_tokens = estimate_tokens(body);
        plan.request.output_tokens = requested_output_tokens(body);
        prefixes = conversation_prefixes(plan.request.model, body);
        if (!prefixes.empty()) plan.conversation = prefixes.back().hash;
    } else if (route.capability == "audio_speech" && plan.installed && uses_stored_voice(body)) {
        return std::nullopt;
    }
    choose(plan, prefixes);
    return plan;
}

/// <summary>Compares this machine with every peer that may run the request.</summary>
void Mesh::choose(Plan& plan, const std::vector<MeshPrefix>& prefixes) const {
    const MeshStatus own = local_status(plan.request.model);
    const MeshModel* local = find_mesh_model(own, plan.request.model);
    plan.runs_here = local && local->usable;
    const clock::time_point now = clock::now();
    const MeshConversations::Match cached = conversations_.find(prefixes, now);
    const std::lock_guard<std::mutex> lock(mutex_);
    std::vector<MeshCandidate> candidates;
    for (std::size_t index = 0; index < peers_.size(); ++index) {
        const Peer& peer = peers_[index];
        if (!peer.status || peer.status->instance == instance_) continue;
        plan.known = plan.known || find_mesh_model(*peer.status, plan.request.model);
        if (!peer_fresh_locked(peer)) continue;
        const MeshModel* model = eligible_mesh_model(plan.request, *peer.status, host_.version, local);
        if (!model) continue;
        const bool holds_cache = model->loaded && cached.instance == peer.status->instance;
        candidates.push_back({index, model, peer.network_ms, holds_cache ? cached.tokens : 0.0});
    }
    const double local_cached = plan.runs_here && local->loaded && cached.instance == instance_ ? cached.tokens : 0.0;
    plan.choices = choose_mesh_peers(plan.request, plan.runs_here ? local : nullptr, local_cached, candidates);
}

httplib::Request Mesh::relayed_request(const httplib::Request& req, const httplib::Response& resp, const Plan& plan,
                                       const std::optional<double>& max_wait_ms) const {
    httplib::Request relayed;
    relayed.method = req.method;
    relayed.path = req.path;
    if (req.is_multipart_form_data()) {
        rebuild_multipart(req, relayed);
    } else {
        relayed.body = req.body;
        relayed.set_header("Content-Type", "application/json");
    }
    if (req.has_header("Accept")) relayed.set_header("Accept", header_value(req, "Accept"));
    relayed.set_header("X-Request-Id", resp.get_header_value("X-Request-Id"));
    relayed.set_header("X-InferDeck-Mesh-Model", httplib::encode_uri_component(plan.request.model));
    if (max_wait_ms) relayed.set_header("X-InferDeck-Mesh-Max-Wait", std::to_string(std::llround(*max_wait_ms)));
    const std::optional<AuthenticatedApiKey> key = deps_.api_keys
        ? deps_.api_keys->authenticate_bearer(header_value(req, "Authorization")) : std::nullopt;
    if (key) {
        relayed.set_header("X-InferDeck-Mesh-Key", httplib::encode_uri_component(key->name));
        relayed.set_header("X-InferDeck-Mesh-Priority", std::to_string(key->priority));
    } else if (deps_.public_data_plane_access) {
        relayed.set_header("X-InferDeck-Mesh-Priority", std::to_string(public_request_priority));
    }
    return relayed;
}

void Mesh::remember(const Plan& plan, const std::string& instance) {
    if (!plan.conversation.empty()) conversations_.remember(plan.conversation, instance, clock::now());
}

bool Mesh::relay(const httplib::Request& req, httplib::Response& resp) {
    const InferenceRoute* route = peers_.empty() ? nullptr : find_route(req);
    if (!route) return false;
    const std::optional<Plan> planned = plan(req, *route);
    if (!planned) return false;
    const std::string id = resp.get_header_value("X-Request-Id");
    int asked = 0;
    bool lost = false;
    for (std::size_t index = 0; index < planned->choices.size() && asked < max_asked_peers; ++index) {
        const MeshChoice& choice = planned->choices[index];
        const bool last = !planned->runs_here &&
            (index + 1 == planned->choices.size() || asked + 1 == max_asked_peers || lost);
        const std::string& address = config_.peers[choice.peer];
        std::unique_ptr<httplib::SSLClient> client = make_mesh_client(address, config_.secret);
        if (!client) continue;
        const auto exchange = std::make_shared<MeshExchange>(
            std::move(client),
            relayed_request(req, resp, *planned, last ? std::nullopt : choice.max_wait_ms),
            [this, peer = choice.peer] {
                const std::lock_guard<std::mutex> lock(mutex_);
                return peers_[peer].seen;
            });
        const MeshExchange::Outcome outcome =
            exchange->wait([this, &req] { return req.is_connection_closed() || host_.stopping(); });
        if (outcome == MeshExchange::Outcome::Answered) {
            MeshExchange::answer(exchange, resp);
            foundation::LOG_INFO("mesh_relayed", "request_id={} peer={} model={} status={} estimate_ms={}", id,
                                 address, planned->request.model, resp.status, std::llround(choice.finish_ms));
            std::string instance;
            {
                const std::lock_guard<std::mutex> lock(mutex_);
                instance = peers_[choice.peer].status->instance;
            }
            if (resp.status == 200) remember(*planned, instance);
            return true;
        }
        if (outcome == MeshExchange::Outcome::Abandoned) {
            write_error(resp, host_.stopping() ? 503 : 499, host_.stopping() ? "server_stopping" : "cancelled",
                        "the request ended before the peer answered");
            return true;
        }
        const bool refused = outcome == MeshExchange::Outcome::Refused;
        foundation::LOG_WARN("mesh_relay_failed", "request_id={} peer={} model={} reason={}", id, address,
                             planned->request.model,
                             refused ? "refused" : outcome == MeshExchange::Outcome::Lost ? "lost" : "not_started");
        if (outcome == MeshExchange::Outcome::NotStarted) {
            const std::lock_guard<std::mutex> lock(mutex_);
            peers_[choice.peer].unreachable = true;
        } else {
            ++asked;
        }
        if (outcome != MeshExchange::Outcome::Lost) continue;
        if (lost || planned->runs_here) {
            lost = true;
            break;
        }
        lost = true;
    }
    if (planned->runs_here || (planned->installed && !lost)) {
        remember(*planned, instance_);
        return false;
    }
    if (!planned->known) return false;
    resp.set_header("Retry-After", "5");
    if (lost) {
        write_error(resp, 503, "mesh_peer_lost", "the machine that ran this request stopped answering");
    } else {
        write_error(resp, 503, "mesh_peer_unavailable",
                    "no machine that has this model is available now: " + planned->request.model);
    }
    return true;
}

}
