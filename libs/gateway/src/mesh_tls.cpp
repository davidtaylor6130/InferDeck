#include "gateway/mesh_tls.hpp"

#include <charconv>
#include <chrono>
#include <cstring>

#include <openssl/ssl.h>

namespace inferdeck::gateway {
namespace {

constexpr const char* mesh_cipher = "ECDHE-PSK-CHACHA20-POLY1305";
constexpr const char* mesh_identity = "inferdeck-mesh";

int secret_index() {
    static const int index = SSL_CTX_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    return index;
}

/// <summary>Copies the secret of the connection's context into OpenSSL's buffer. Zero refuses the connection.</summary>
unsigned copy_secret(SSL* ssl, unsigned char* key, unsigned capacity) {
    const auto* secret = static_cast<const std::string*>(SSL_CTX_get_ex_data(SSL_get_SSL_CTX(ssl), secret_index()));
    if (!secret || secret->empty() || secret->size() > capacity) return 0;
    std::memcpy(key, secret->data(), secret->size());
    return static_cast<unsigned>(secret->size());
}

unsigned server_key(SSL* ssl, const char*, unsigned char* key, unsigned capacity) {
    return copy_secret(ssl, key, capacity);
}

unsigned client_key(SSL* ssl, const char*, char* identity, unsigned identity_capacity, unsigned char* key,
                    unsigned capacity) {
    if (std::strlen(mesh_identity) >= identity_capacity) return 0;
    std::memcpy(identity, mesh_identity, std::strlen(mesh_identity) + 1);
    return copy_secret(ssl, key, capacity);
}

/// <summary>Allows only the shared secret cipher, so a certificate can never replace the secret.</summary>
bool pin_context(SSL_CTX* context, const std::string& secret) {
    SSL_CTX_set_options(context, SSL_OP_NO_TICKET);
    SSL_CTX_set_session_cache_mode(context, SSL_SESS_CACHE_OFF);
    return SSL_CTX_set_min_proto_version(context, TLS1_2_VERSION) == 1 &&
        SSL_CTX_set_max_proto_version(context, TLS1_2_VERSION) == 1 &&
        SSL_CTX_set_cipher_list(context, mesh_cipher) == 1 &&
        SSL_CTX_set_ex_data(context, secret_index(), const_cast<std::string*>(&secret)) == 1;
}

}

std::optional<std::pair<std::string, int>> parse_mesh_address(const std::string& address) {
    const std::size_t colon = address.rfind(':');
    if (colon == std::string::npos || colon == 0) return std::nullopt;
    std::string host = address.substr(0, colon);
    if (host.front() == '[') {
        if (host.size() < 3 || host.back() != ']') return std::nullopt;
        host = host.substr(1, host.size() - 2);
    } else if (host.find(':') != std::string::npos) {
        return std::nullopt;
    }
    int port = 0;
    const char* end = address.data() + address.size();
    const std::from_chars_result parsed = std::from_chars(address.data() + colon + 1, end, port);
    if (parsed.ec != std::errc{} || parsed.ptr != end || port < 1 || port > 65535) return std::nullopt;
    return std::pair{host, port};
}

std::unique_ptr<httplib::Server> make_mesh_server(const std::string& secret) {
    return std::make_unique<httplib::SSLServer>([&secret](httplib::tls::ctx_t context) {
        SSL_CTX* ssl_context = static_cast<SSL_CTX*>(context);
        SSL_CTX_set_psk_server_callback(ssl_context, server_key);
        return pin_context(ssl_context, secret);
    });
}

std::unique_ptr<httplib::SSLClient> make_mesh_client(const std::string& address, const std::string& secret) {
    const std::optional<std::pair<std::string, int>> target = parse_mesh_address(address);
    if (!target) return nullptr;
    auto client = std::make_unique<httplib::SSLClient>(target->first, target->second);
    SSL_CTX* context = static_cast<SSL_CTX*>(client->tls_context());
    if (!context || !pin_context(context, secret)) return nullptr;
    SSL_CTX_set_psk_client_callback(context, client_key);
    client->enable_server_certificate_verification(false);
    client->set_follow_location(false);
    client->set_connection_timeout(std::chrono::seconds{2});
    client->set_write_timeout(std::chrono::seconds{30});
    return client;
}

}
