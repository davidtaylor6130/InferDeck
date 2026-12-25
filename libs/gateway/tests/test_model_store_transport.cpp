#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#include <httplib.h>

#include "gateway/model_store.hpp"

using namespace inferdeck;

namespace {

struct TestServer {
    httplib::Server server;
    int port{0};
    std::thread thread;

    void start() {
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
    std::string url(const std::string& path) const {
        return "http://127.0.0.1:" + std::to_string(port) + path;
    }
    ~TestServer() {
        server.stop();
        if (thread.joinable()) thread.join();
    }
};

std::string read_all(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}

}

TEST_CASE("Model store transport keeps the token on the first host and resumes downloads",
          "[model-store][transport]") {
    TestServer storage;
    std::atomic<bool> token_leaked{false};
    storage.server.Get("/blob", [&](const httplib::Request& request, httplib::Response& response) {
        if (request.has_header("Authorization")) token_leaked = true;
        response.set_content("0123456789", "application/octet-stream");
    });
    storage.start();
    TestServer source;
    std::atomic<bool> token_received{false};
    source.server.Get("/model", [&](const httplib::Request& request, httplib::Response& response) {
        token_received = request.get_header_value("Authorization") == "Bearer secret";
        response.set_redirect(storage.url("/blob?signature=a%2Fb"));
    });
    source.server.Get("/api", [](const httplib::Request&, httplib::Response& response) {
        response.set_content(R"({"ok":true})", "application/json");
    });
    source.server.Get("/loop", [](const httplib::Request&, httplib::Response& response) {
        response.set_redirect("/loop");
    });
    source.start();

    const auto transport = gateway::make_native_model_store_transport();
    const auto path = std::filesystem::temp_directory_path() / ("inferdeck-transport-" + std::to_string(getpid()));

    std::ofstream(path, std::ios::binary) << "0123";
    std::uint64_t reported = 0;
    REQUIRE(transport->download(source.url("/model"), "secret", path, 4,
                                [&](std::uint64_t bytes) { reported = bytes; return true; }));
    CHECK(read_all(path) == "0123456789");
    CHECK(reported == 10);
    CHECK(token_received);
    CHECK_FALSE(token_leaked);

    const auto cancelled = transport->download(source.url("/model"), "", path, 0,
                                               [](std::uint64_t) { return false; });
    REQUIRE_FALSE(cancelled);
    CHECK(cancelled.error().code == foundation::ErrorCode::Cancelled);

    std::ofstream(path, std::ios::binary | std::ios::trunc) << "keep";
    const auto missing = transport->download(source.url("/absent"), "", path, 4,
                                             [](std::uint64_t) { return true; });
    REQUIRE_FALSE(missing);
    CHECK(missing.error().code == foundation::ErrorCode::NotFound);
    CHECK(read_all(path) == "keep");
    std::filesystem::remove(path);

    const auto body = transport->get_json(source.url("/api"), "");
    REQUIRE(body);
    CHECK((*body)["ok"] == true);
    CHECK_FALSE(transport->get_json(source.url("/loop"), ""));
    CHECK_FALSE(transport->get_json("not a url", ""));
}
