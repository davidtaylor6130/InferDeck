#include "gateway/mesh.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <tuple>

#include "foundation/logging.hpp"
#include "foundation/path_utils.hpp"
#include "foundation/sha256.hpp"
#include "gateway/mesh_tls.hpp"
#include "gateway/request_id.hpp"
#include "gateway/request_security.hpp"
#include "gateway/route_manifest.hpp"

namespace inferdeck::gateway {
namespace {

using foundation::LOG_ERROR;
using foundation::LOG_INFO;
using foundation::LOG_WARN;

constexpr std::chrono::seconds poll_interval{2};
constexpr std::chrono::seconds facts_interval{300};
constexpr std::chrono::seconds snapshot_lifetime{1};
constexpr std::size_t file_sample_bytes = 1024 * 1024;
constexpr double assumed_load_bytes_per_ms = 500.0 * 1000.0;
constexpr int max_relayed_requests = 48;
constexpr int listener_threads = 64;
constexpr const char* relayed_deps_key = "inferdeck.mesh.deps";
constexpr const char* relayed_count_key = "inferdeck.mesh.count";
constexpr const char* arrival_key = "inferdeck.mesh.arrival";
constexpr const char* response_key = "inferdeck.mesh.response";

std::string random_instance() {
    std::random_device random;
    std::string id;
    for (int index = 0; index < 4; ++index) id += std::to_string(random());
    return id;
}

std::optional<double> known(double value) {
    return value > 0.0 ? std::optional<double>(value) : std::nullopt;
}

/// <summary>Reads the part of a file that identifies it: its first and last megabyte.</summary>
bool hash_file_sample(const std::filesystem::path& path, std::uintmax_t size, foundation::Sha256& hash) {
    std::ifstream file(path, std::ios::binary);
    std::string buffer(static_cast<std::size_t>(std::min<std::uintmax_t>(size, file_sample_bytes)), '\0');
    if (!file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()))) return false;
    hash.update(buffer.data(), buffer.size());
    if (size <= file_sample_bytes) return true;
    file.seekg(-static_cast<std::streamoff>(buffer.size()), std::ios::end);
    if (!file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()))) return false;
    hash.update(buffer.data(), buffer.size());
    return true;
}

/// <summary>Identifies a model by runtime, total file size, a sample of each file and the settings that change its
/// answers. Empty when a file is missing, for example because it is on the NAS.</summary>
std::pair<std::string, double> identify_files(const model::ModelInfo& info) {
    std::set<std::string> files{info.gguf_path, info.mmproj_path};
    foundation::Sha256 hash;
    for (const auto& [name, value] : info.artifacts) {
        std::error_code error;
        const std::filesystem::path path = foundation::expand_user_path(std::filesystem::path(value));
        if (path.is_absolute() || std::filesystem::exists(path, error)) {
            files.insert(value);
        } else if (name != "provider" && name != "num_threads" && name != "backend") {
            const std::string setting = name + "=" + value + "\n";
            hash.update(setting.data(), setting.size());
        }
    }
    files.erase("");
    std::multimap<std::uintmax_t, std::filesystem::path> by_size;
    std::uintmax_t total = 0;
    for (const std::string& file : files) {
        const std::filesystem::path path = foundation::expand_user_path(std::filesystem::path(file));
        std::error_code error;
        if (std::filesystem::is_directory(path, error)) continue;
        const std::uintmax_t size = std::filesystem::file_size(path, error);
        if (error) return {};
        by_size.emplace(size, path);
        total += size;
    }
    std::vector<std::string> digests;
    for (const auto& [size, path] : by_size) {
        foundation::Sha256 sample;
        if (!hash_file_sample(path, size, sample)) return {};
        const foundation::Result<std::string> digest = sample.finish();
        if (!digest) return {};
        digests.push_back(*digest);
    }
    std::ranges::sort(digests);
    for (const std::string& digest : digests) hash.update(digest.data(), digest.size());
    const foundation::Result<std::string> combined = hash.finish();
    if (!combined) return {};
    return {info.runtime + "-" + std::to_string(total) + "-" + combined->substr(0, 16), static_cast<double>(total)};
}

}

Mesh::Mesh(MeshConfig config, MeshHost host, const GatewayDeps& deps)
    : config_(std::move(config)), host_(std::move(host)), deps_(deps), instance_(random_instance()) {
    for (const std::string& address : config_.peers) {
        Peer peer;
        peer.address = address;
        peers_.push_back(std::move(peer));
    }
}

Mesh::~Mesh() {
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    stopped_.notify_all();
    stop_listener();
    for (std::thread& thread : threads_) thread.join();
}

void Mesh::start(const RouteWrapper& wrap) {
    threads_.emplace_back([this] { run_facts(); });
    for (std::size_t index = 0; index < peers_.size(); ++index) {
        threads_.emplace_back([this, index] { run_peer(index); });
    }
    if (!config_.listen.empty()) start_listener(wrap);
}

void Mesh::stop_listener() {
    if (server_) server_->stop();
    if (listener_.joinable()) listener_.join();
}

/// <summary>Waits, and returns true when the mesh ends.</summary>
bool Mesh::wait_or_stop(std::chrono::milliseconds duration) {
    std::unique_lock<std::mutex> lock(mutex_);
    return stopped_.wait_for(lock, duration, [this] { return stop_; });
}

void Mesh::run_facts() {
    do {
        try {
            refresh_facts();
        } catch (const std::exception& error) {
            LOG_ERROR("mesh_facts_failed", "error={}", error.what());
        }
    } while (!wait_or_stop(facts_interval));
}

void Mesh::refresh_facts() {
    std::map<std::string, observability::ModelUsageRow> usage;
    if (deps_.stats_db) {
        for (observability::ModelUsageRow& row : deps_.stats_db->model_usage()) usage[row.model] = std::move(row);
    }
    for (const std::string& name : deps_.coordinator.registry().list()) {
        ModelFacts facts;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (stop_) return;
            facts = facts_[name];
        }
        const foundation::Result<model::ModelInfo> info = deps_.coordinator.registry().get_info_result(name);
        if (info && facts.file_id.empty()) std::tie(facts.file_id, facts.file_bytes) = identify_files(*info);
        const auto row = usage.find(name);
        if (row != usage.end()) {
            const observability::ModelUsageRow& used = row->second;
            if (used.requests > 0) facts.request_ms = used.total_duration_ms / static_cast<double>(used.requests);
            if (used.measured_completion_tokens > 0) {
                facts.output_ms_per_token =
                    used.total_generation_duration_ms / static_cast<double>(used.measured_completion_tokens);
            }
        }
        const std::lock_guard<std::mutex> lock(mutex_);
        facts_[name] = facts;
    }
}

MeshStatus Mesh::local_status(const std::string& only) const {
    MeshStatus status;
    status.version = host_.version;
    status.instance = instance_;
    status.name = config_.name;
    status.accepting = !host_.draining() && !host_.stopping();
    status.compatibility = host_.compatibility;
    const observability::GpuStats gpu = host_.gpu();
    for (const observability::GpuCard& card : gpu.cards) {
        MeshDevice device{card.name, static_cast<int>(card.vram_total_mb), std::nullopt};
        if (card.vram_usage_valid) device.vram_free_mb = static_cast<int>(card.vram_total_mb - card.vram_mb);
        status.devices.push_back(std::move(device));
    }
    const SwapSnapshot swap = deps_.swap_tracker ? deps_.swap_tracker->snapshot() : SwapSnapshot{};
    const bool loads_blocked = deps_.auto_load_blocked && deps_.auto_load_blocked();
    for (const model::ModelReport& report : deps_.coordinator.report(only)) {
        const foundation::Result<model::ModelInfo> info =
            deps_.coordinator.registry().get_info_result(report.name);
        if (!info) continue;
        ModelFacts facts;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            const auto found = facts_.find(report.name);
            if (found != facts_.end()) facts = found->second;
        }
        int arriving = 0;
        {
            const std::lock_guard<std::mutex> lock(arriving_mutex_);
            const auto found = arriving_.find(report.name);
            if (found != arriving_.end()) arriving = found->second;
        }
        MeshModel model;
        model.name = report.name;
        model.file_id = facts.file_id;
        model.context = info->context_size;
        model.capabilities = info->capabilities;
        model.vision = info->has_vision;
        model.loaded = report.loaded;
        const bool loadable = deps_.auto_swap && !(host_.offloaded && host_.offloaded(report.name)) &&
            !(loads_blocked && info->compute != model::ModelCompute::Cpu) &&
            !load_recently_failed(swap, report.name, clock::now());
        model.usable = (report.loaded ? report.healthy : loadable) && !maintenance_blocks_model(deps_, report.name);
        model.slots = std::max(1, report.slots);
        model.free_slots = std::max(0, report.free_slots - arriving);
        model.queued = report.queued;
        model.request_ms = known(report.request_ms > 0.0 ? report.request_ms : facts.request_ms);
        model.prompt_ms_per_token = known(report.prompt_ms_per_token);
        model.output_ms_per_token = known(facts.output_ms_per_token);
        model.load_ms = known(report.load_ms > 0.0 ? report.load_ms : facts.file_bytes / assumed_load_bytes_per_ms);
        const int ahead = report.queued + std::max(0, arriving - report.free_slots);
        if (report.loaded && model.free_slots > 0 && ahead == 0) {
            model.wait_ms = 0.0;
        } else if (report.loaded) {
            if (model.request_ms) model.wait_ms = *model.request_ms * (ahead + 1) / model.slots;
        } else if (report.make_room_ms) {
            const double queue_ms = model.request_ms.value_or(0.0) * (report.queued + arriving) / model.slots;
            model.wait_ms = *report.make_room_ms + queue_ms;
        }
        status.models.push_back(std::move(model));
    }
    return status;
}

/// <summary>Returns the report for peers, built at most once per second whatever the number of peers.</summary>
std::string Mesh::status_text() {
    const std::lock_guard<std::mutex> lock(status_mutex_);
    if (status_text_.empty() || clock::now() - status_at_ > snapshot_lifetime) {
        status_text_ = serialize_mesh_status(local_status());
        status_at_ = clock::now();
    }
    return status_text_;
}

void Mesh::run_peer(std::size_t index) {
    do {
        try {
            poll_peer(index);
        } catch (const std::exception& error) {
            LOG_ERROR("mesh_poll_failed", "peer={} error={}", config_.peers[index], error.what());
        }
    } while (!wait_or_stop(poll_interval));
}

void Mesh::poll_peer(std::size_t index) {
    const std::string address = config_.peers[index];
    std::optional<MeshStatus> status;
    std::string error;
    const clock::time_point started = clock::now();
    const std::unique_ptr<httplib::SSLClient> client = make_mesh_client(address, config_.secret);
    if (!client) {
        error = "TLS could not be prepared";
    } else {
        client->set_read_timeout(poll_interval);
        const httplib::Result result = client->Get(control_api_path("/mesh/status"));
        if (!result) {
            error = result.error() == httplib::Error::SSLConnection
                ? "the secret differs or this is not a mesh port" : httplib::to_string(result.error());
        } else if (result->status != 200) {
            error = "HTTP status " + std::to_string(result->status);
        } else {
            status = parse_mesh_status(result->body);
            if (!status) error = "the status cannot be read";
        }
    }
    const std::lock_guard<std::mutex> lock(mutex_);
    Peer& peer = peers_[index];
    peer.error = error;
    if (status) {
        peer.network_ms = std::chrono::duration<double, std::milli>(clock::now() - started).count();
        peer.status = std::move(status);
        peer.seen = clock::now();
        peer.unreachable = false;
    }
    const std::string state = error.empty() ? peer_state_locked(peer) : "offline";
    if (state == peer.logged_state) return;
    peer.logged_state = state;
    if (state == "offline") {
        LOG_ERROR("mesh_peer_offline", "peer={} error={}", address, error);
    } else {
        LOG_INFO("mesh_peer_" + state, "peer={} name={} version={}", address, peer.status->name,
                 peer.status->version);
    }
}

bool Mesh::peer_fresh_locked(const Peer& peer) const {
    return peer.status && !peer.unreachable && clock::now() - peer.seen <= mesh_status_lifetime;
}

std::string Mesh::peer_state_locked(const Peer& peer) const {
    if (!peer_fresh_locked(peer)) return "offline";
    if (peer.status->instance == instance_) return "self";
    if (peer.status->protocol != mesh_protocol || !mesh_versions_match(peer.status->version, host_.version)) {
        return "incompatible";
    }
    return peer.status->accepting ? "ready" : "draining";
}

std::vector<std::string> Mesh::peer_models() const {
    std::set<std::string> names;
    const std::lock_guard<std::mutex> lock(mutex_);
    for (const Peer& peer : peers_) {
        if (peer_state_locked(peer) != "ready") continue;
        for (const MeshModel& model : peer.status->models) {
            const model::ModelRegistry& registry = deps_.coordinator.registry();
            if (model.usable && !registry.has(model.name) && !registry.has_alias(model.name)) names.insert(model.name);
        }
    }
    return {names.begin(), names.end()};
}

nlohmann::json Mesh::describe() const {
    nlohmann::json peers = nlohmann::json::array();
    const std::lock_guard<std::mutex> lock(mutex_);
    for (const Peer& peer : peers_) {
        nlohmann::json entry = {{"address", peer.address}, {"state", peer_state_locked(peer)}, {"error", peer.error}};
        if (peer.status) {
            entry["name"] = peer.status->name;
            entry["version"] = peer.status->version;
            entry["networkMs"] = peer.network_ms;
            entry["lastSeenMs"] =
                std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - peer.seen).count();
            entry["status"] = nlohmann::json::parse(serialize_mesh_status(*peer.status));
        }
        peers.push_back(std::move(entry));
    }
    return {{"name", config_.name},
            {"listen", config_.listen},
            {"listening", listen_port_ > 0},
            {"peers", std::move(peers)}};
}

void Mesh::start_listener(const RouteWrapper& wrap) {
    const std::optional<std::pair<std::string, int>> address = parse_mesh_address(config_.listen);
    server_ = make_mesh_server(config_.secret);
    if (!address || !server_->is_valid()) {
        LOG_ERROR("mesh_listener_failed", "address={} error=TLS could not be prepared", config_.listen);
        return;
    }
    // Short, because a connection holds a thread before it has shown the secret.
    server_->set_read_timeout(std::chrono::seconds{10});
    server_->set_write_timeout(server_write_timeout);
    server_->set_payload_max_length(std::max(json_body_limit, deps_.transcription_max_body_bytes));
    server_->new_task_queue = [] { return new httplib::ThreadPool(listener_threads); };
    server_->set_expect_100_continue_handler([this](const httplib::Request& req, httplib::Response& resp) {
        return admit(req, resp) ? 100 : 503;
    });
    server_->set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& resp) {
        const std::string id = request_id(header_value(req, "X-Request-Id"));
        resp.set_header("X-Request-Id", id);
        if (req.method == "GET") return httplib::Server::HandlerResponse::Unhandled;
        const RequestValidationStatus validation = validate_request_headers(
            req, request_policy(req.method, req.path, false, deps_.transcription_max_body_bytes));
        if (validation != RequestValidationStatus::Allowed || header_value(req, "Expect") != "100-continue") {
            write_error(resp, 400, "invalid_request", "this port accepts requests from InferDeck machines only");
            return httplib::Server::HandlerResponse::Handled;
        }
        LOG_INFO("mesh_request_begin", "request_id={} path={}", id, req.path);
        resp.user_data.emplace(response_key, host_.track_response());
        return httplib::Server::HandlerResponse::Unhandled;
    });
    server_->Get(control_api_path("/mesh/status"), [this](const httplib::Request&, httplib::Response& resp) {
        resp.set_content(status_text(), "application/json");
    });
    for (const InferenceRoute& route : inference_routes()) {
        if (route.derivative && !host_.compatibility) continue;
        server_->Post("^" + route.path + "$",
                      wrap([this, route](const httplib::Request& req, httplib::Response& resp) {
            // The response owns the settings, because a stream can use them after the handler returns.
            const auto deps = std::make_shared<GatewayDeps>(deps_);
            deps->public_data_plane_access = false;
            if (route.derivative) deps->compatibility_profile = CompatibilityProfile::OpenAIDerivative;
            RelayedRequest relayed;
            relayed.model = httplib::decode_uri_component(header_value(req, "X-InferDeck-Mesh-Model"));
            relayed.key_name = httplib::decode_uri_component(header_value(req, "X-InferDeck-Mesh-Key"));
            if (req.has_header("X-InferDeck-Mesh-Priority")) {
                relayed.priority = std::atoi(header_value(req, "X-InferDeck-Mesh-Priority").c_str());
            }
            deps->relayed = std::move(relayed);
            // Every handler asks this right before it queues, and from then on the coordinator counts the request.
            deps->offload_gate = [this, &resp](const std::string& name) {
                resp.user_data.erase(arrival_key);
                return deps_.offload_gate ? deps_.offload_gate(name) : std::nullopt;
            };
            resp.user_data.emplace(relayed_deps_key, deps);
            route.handler(req, resp, *deps);
        }));
    }
    const int port = server_->bind_to_port(address->first, address->second) ? address->second : 0;
    if (port == 0) {
        LOG_ERROR("mesh_listener_failed", "address={} error=the port is not available", config_.listen);
        return;
    }
    listen_port_ = port;
    listener_ = std::thread([this] { server_->listen_after_bind(); });
    LOG_INFO("mesh_listening", "address={} name={}", config_.listen, config_.name);
}

/// <summary>Writes the marked refusal. cpp-httplib adds no length to an answer sent before the body, so it is set
/// here.</summary>
void Mesh::refuse(httplib::Response& resp) const {
    resp.set_header("X-InferDeck-Mesh", "refused");
    resp.set_header("Retry-After", "1");
    write_error(resp, 503, "mesh_refused", "this machine cannot start the request in time");
    resp.set_header("Content-Length", std::to_string(resp.body.size()));
}

/// <summary>Counts a request until the returned token is released, so a burst sees the ones before it.</summary>
std::shared_ptr<void> Mesh::count_arrival(const std::string& name) {
    const std::lock_guard<std::mutex> lock(arriving_mutex_);
    ++arriving_[name];
    return std::shared_ptr<void>(nullptr, [this, name](void*) {
        const std::lock_guard<std::mutex> release(arriving_mutex_);
        --arriving_[name];
    });
}

/// <summary>Decides from the headers alone, before the body is sent, whether a relayed request may start here.</summary>
bool Mesh::admit(const httplib::Request& req, httplib::Response& resp) {
    const std::string name = httplib::decode_uri_component(header_value(req, "X-InferDeck-Mesh-Model"));
    const MeshStatus status = local_status(name);
    const MeshModel* model = find_mesh_model(status, name);
    bool admitted = status.accepting && model && model->usable && relayed_count_->load() < max_relayed_requests;
    if (admitted && req.has_header("X-InferDeck-Mesh-Max-Wait")) {
        const double limit = std::strtod(header_value(req, "X-InferDeck-Mesh-Max-Wait").c_str(), nullptr);
        const double load_ms = model->loaded ? 0.0 : model->load_ms.value_or(0.0);
        admitted = model->wait_ms && *model->wait_ms + load_ms <= limit;
    }
    if (!admitted) {
        LOG_INFO("mesh_request_refused", "request_id={} model={}", header_value(req, "X-Request-Id"), name);
        refuse(resp);
        return false;
    }
    resp.user_data.emplace(arrival_key, count_arrival(name));
    relayed_count_->fetch_add(1);
    resp.user_data.emplace(relayed_count_key, std::shared_ptr<void>(nullptr, [count = relayed_count_](void*) {
        count->fetch_sub(1);
    }));
    return true;
}

}
