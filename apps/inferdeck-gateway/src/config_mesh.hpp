#pragma once

#include <algorithm>
#include <cctype>
#include <string>

#include <yaml-cpp/yaml.h>

#include "foundation/result.hpp"
#include "gateway/mesh.hpp"
#include "gateway/mesh_tls.hpp"

namespace inferdeck::gateway {

/// <summary>Reads the optional `mesh` block. Without it the result has no secret, and the mesh is off.</summary>
inline MeshConfig decode_mesh_config(const YAML::Node& mesh) {
    MeshConfig config;
    if (!mesh || mesh.IsNull()) return config;
    config.name = mesh["name"] ? mesh["name"].as<std::string>() : "inferdeck";
    if (mesh["secret"]) config.secret = mesh["secret"].as<std::string>();
    std::ranges::transform(config.secret, config.secret.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (mesh["listen"] && !mesh["listen"].IsNull()) config.listen = mesh["listen"].as<std::string>();
    if (mesh["peers"]) {
        for (const YAML::Node& peer : mesh["peers"]) config.peers.push_back(peer.as<std::string>());
    }
    return config;
}

/// <summary>Checks the `mesh` block. A short secret is refused, because an attacker can test it offline.</summary>
inline foundation::Result<void> validate_mesh_config(const YAML::Node& mesh, int public_port) {
    const auto invalid = [](const std::string& message) {
        return foundation::Err<void>(foundation::ErrorCode::InvalidArgument, message);
    };
    if (!mesh || mesh.IsNull()) return foundation::Ok();
    if (!mesh.IsMap()) return invalid("mesh must be a mapping");
    if (mesh["peers"] && !mesh["peers"].IsNull() && !mesh["peers"].IsSequence()) {
        return invalid("mesh.peers must be a sequence");
    }
    const MeshConfig config = decode_mesh_config(mesh);
    if (config.name.empty() || config.name.size() > 64) return invalid("mesh.name must have 1 to 64 characters");
    if (config.secret.size() != 64 ||
        !std::ranges::all_of(config.secret, [](unsigned char c) { return std::isxdigit(c) != 0; })) {
        return invalid("mesh.secret must be exactly 64 hexadecimal characters");
    }
    if (config.listen.empty() && config.peers.empty()) return invalid("mesh needs listen, peers or both");
    if (!config.listen.empty()) {
        const auto address = parse_mesh_address(config.listen);
        if (!address) return invalid("mesh.listen must be an address and a port, such as 0.0.0.0:11437");
        if (address->second == public_port) return invalid("mesh.listen must not use server.port");
    }
    if (config.peers.size() > 32) return invalid("mesh.peers can hold at most 32 machines");
    for (const std::string& peer : config.peers) {
        if (!parse_mesh_address(peer)) {
            return invalid("mesh.peers entries must be an address and a port, such as 192.0.2.20:11437");
        }
    }
    return foundation::Ok();
}

}
