#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <httplib.h>
#include <nlohmann/json.hpp>

#include "gateway/dashboard_routes.hpp"
#include "gateway/inference_routes.hpp"
#include "gateway/mesh_choice.hpp"
#include "gateway/mesh_conversations.hpp"
#include "gateway/routes.hpp"
#include "observability/gpu_telemetry.hpp"

namespace inferdeck::gateway {

/// A peer whose last status is older gets no new requests.
inline constexpr std::chrono::seconds mesh_status_lifetime{6};

struct MeshConfig {
    std::string name;
    std::string secret;
    std::string listen;
    std::vector<std::string> peers;
};

/// <summary>What the mesh needs from the running gateway.</summary>
struct MeshHost {
    std::string version;
    bool compatibility{false};
    /// The process ends: running relays stop.
    std::function<bool()> stopping;
    /// A restart or reload is pending: no new work from peers, running relays finish.
    std::function<bool()> draining;
    std::function<bool(const std::string&)> offloaded;
    std::function<observability::GpuStats()> gpu;
    /// Returns a token that keeps the gateway from reloading while a response is being sent.
    std::function<std::shared_ptr<void>()> track_response;
};

/// <summary>
/// Shares whole requests with other InferDeck machines (docs/adr/0003-mesh.md). It reports this machine's load to
/// peers, watches theirs, and relays a request when a peer finishes it clearly earlier.
/// </summary>
class Mesh {
public:
    Mesh(MeshConfig config, MeshHost host, const GatewayDeps& deps);
    ~Mesh();
    Mesh(const Mesh&) = delete;
    Mesh& operator=(const Mesh&) = delete;

    /// <summary>Starts the listener and the peer polling. `wrap` is the public routes' wrapper without the relay
    /// step, so a relayed request can never be relayed again.</summary>
    void start(const RouteWrapper& wrap);
    /// <summary>Stops the listener after its running requests have ended.</summary>
    void stop_listener();

    /// <summary>Sends the request to a peer when that is faster. False means that this machine must run it.</summary>
    bool relay(const httplib::Request& req, httplib::Response& resp);

    /// <summary>Models that only reachable peers have.</summary>
    [[nodiscard]] std::vector<std::string> peer_models() const;
    /// <summary>The peers and their state for the control plane.</summary>
    [[nodiscard]] nlohmann::json describe() const;
    /// <summary>What this machine reports to peers now; `only` limits it to one model.</summary>
    [[nodiscard]] MeshStatus local_status(const std::string& only = {}) const;
    [[nodiscard]] int listen_port() const noexcept { return listen_port_; }

private:
    using clock = std::chrono::steady_clock;

    struct Peer {
        std::string address;
        std::optional<MeshStatus> status;
        clock::time_point seen{};
        /// A connection failed since the last good poll.
        bool unreachable{false};
        double network_ms{0.0};
        std::string error;
        std::string logged_state;
    };
    /// Values that are slow to read: file identity from disk and speeds from the statistics database.
    struct ModelFacts {
        std::string file_id;
        double file_bytes{0.0};
        double request_ms{0.0};
        double output_ms_per_token{0.0};
    };
    struct Plan {
        MeshRequest request;
        bool installed{false};
        bool runs_here{false};
        bool known{false};
        /// Identifies the whole conversation of this request; empty for other requests.
        std::string conversation;
        std::vector<MeshChoice> choices;
    };

    void refresh_facts();
    void run_facts();
    void run_peer(std::size_t index);
    void poll_peer(std::size_t index);
    bool wait_or_stop(std::chrono::milliseconds duration);
    void start_listener(const RouteWrapper& wrap);
    void refuse(httplib::Response& resp) const;
    std::shared_ptr<void> count_arrival(const std::string& name);
    bool admit(const httplib::Request& req, httplib::Response& resp);
    std::string status_text();
    std::string peer_state_locked(const Peer& peer) const;
    bool peer_fresh_locked(const Peer& peer) const;

    std::optional<Plan> plan(const httplib::Request& req, const InferenceRoute& route) const;
    void choose(Plan& plan, const std::vector<MeshPrefix>& prefixes) const;
    bool stays_here(const httplib::Request& req, bool installed) const;
    httplib::Request relayed_request(const httplib::Request& req, const httplib::Response& resp, const Plan& plan,
                                     const std::optional<double>& max_wait_ms) const;
    void remember(const Plan& plan, const std::string& instance);

    const MeshConfig config_;
    const MeshHost host_;
    const GatewayDeps deps_;
    const std::string instance_;

    mutable std::mutex mutex_;
    std::condition_variable stopped_;
    bool stop_{false};
    std::vector<Peer> peers_;
    std::map<std::string, ModelFacts> facts_;
    mutable MeshConversations conversations_;

    /// Relayed requests per model that were accepted but did not ask for a slot yet.
    mutable std::mutex arriving_mutex_;
    std::map<std::string, int> arriving_;
    /// Shared with the responses, which can outlive the count's reader.
    std::shared_ptr<std::atomic<int>> relayed_count_{std::make_shared<std::atomic<int>>(0)};
    std::mutex status_mutex_;
    std::string status_text_;
    clock::time_point status_at_{};

    std::unique_ptr<httplib::Server> server_;
    int listen_port_{0};
    std::thread listener_;
    std::vector<std::thread> threads_;
};

}
