#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace inferdeck::gateway {

inline constexpr int mesh_protocol = 1;

/// <summary>One graphics card of a machine. Free memory is empty when the driver does not report it.</summary>
struct MeshDevice {
    std::string name;
    int vram_total_mb{0};
    std::optional<int> vram_free_mb;
};

/// <summary>What a machine reports about one model. Empty times are unknown.</summary>
struct MeshModel {
    std::string name;
    std::string file_id;
    int context{0};
    std::vector<std::string> capabilities;
    bool vision{false};
    bool usable{false};
    bool loaded{false};
    int slots{1};
    int free_slots{0};
    int queued{0};
    std::optional<double> wait_ms;
    std::optional<double> load_ms;
    std::optional<double> request_ms;
    std::optional<double> prompt_ms_per_token;
    std::optional<double> output_ms_per_token;
};

struct MeshStatus {
    int protocol{mesh_protocol};
    std::string version;
    std::string instance;
    std::string name;
    bool accepting{false};
    bool compatibility{false};
    std::vector<MeshDevice> devices;
    std::vector<MeshModel> models;
};

std::string serialize_mesh_status(const MeshStatus& status);
std::optional<MeshStatus> parse_mesh_status(const std::string& text);
const MeshModel* find_mesh_model(const MeshStatus& status, std::string_view name);

/// <summary>The parts of a request that decide where it runs.</summary>
struct MeshRequest {
    std::string model;
    std::string capability;
    bool compatibility{false};
    bool text{false};
    double prompt_tokens{0.0};
    double output_tokens{0.0};
};

/// <summary>A peer that may run the request. `peer` is the caller's index.</summary>
struct MeshCandidate {
    std::size_t peer{0};
    const MeshModel* model{nullptr};
    double network_ms{0.0};
    double cached_tokens{0.0};
};

/// <summary>A chosen peer. `max_wait_ms` is the longest wait and load that still makes it the best choice; empty
/// means that no other machine is left.</summary>
struct MeshChoice {
    std::size_t peer{0};
    double finish_ms{0.0};
    std::optional<double> max_wait_ms;
};

/// <summary>True when both versions have the same major and minor number.</summary>
bool mesh_versions_match(std::string_view left, std::string_view right);

/// <summary>Returns the peer's model when the peer may run the request, else null. `local` is this machine's model
/// of that name, or null when it is not installed here.</summary>
const MeshModel* eligible_mesh_model(const MeshRequest& request, const MeshStatus& peer,
                                     const std::string& own_version, const MeshModel* local);

/// <summary>Returns the peers that finish the request clearly earlier than this machine, best first. `local` is null
/// when this machine cannot run the request; then every candidate is returned.</summary>
std::vector<MeshChoice> choose_mesh_peers(const MeshRequest& request, const MeshModel* local,
                                          double local_cached_tokens, const std::vector<MeshCandidate>& candidates);

}
