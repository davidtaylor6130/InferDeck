#pragma once

#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <httplib.h>

namespace inferdeck::gateway {

/// <summary>Splits "host:port" and "[ipv6]:port".</summary>
std::optional<std::pair<std::string, int>> parse_mesh_address(const std::string& address);

/// <summary>Creates a server that accepts only machines that know the secret. The secret must outlive it.</summary>
std::unique_ptr<httplib::Server> make_mesh_server(const std::string& secret);

/// <summary>Creates a client that connects only to a machine that knows the secret. The secret must outlive it.</summary>
std::unique_ptr<httplib::SSLClient> make_mesh_client(const std::string& address, const std::string& secret);

}
