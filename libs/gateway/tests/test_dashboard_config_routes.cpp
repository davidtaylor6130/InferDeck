#include <catch2/catch_test_macros.hpp>

#include "foundation/event_bus.hpp"
#include "foundation/result.hpp"
#include "gateway/dashboard_routes.hpp"
#include "gateway/config_repository.hpp"
#include "gateway/media_routes.hpp"
#include "gateway/model_store.hpp"
#include "observability/metrics.hpp"
#include "observability/stats_db.hpp"
#include "gateway/profile_benchmark_scheduler.hpp"
#include "httplib.h"
#include "model/backend_coordinator.hpp"
#include "model/provider.hpp"
#include "foundation/voice_file.hpp"
#include "model/model_registry.hpp"
#include "observability/gpu_telemetry.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <span>
#include <vector>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <thread>
#include <yaml-cpp/yaml.h>

namespace {

namespace fs = std::filesystem;
using inferdeck::foundation::ErrorCode;
using inferdeck::foundation::Ok;
using inferdeck::gateway::ApiKeyStore;
using inferdeck::gateway::DashboardDeps;
using inferdeck::gateway::ComputeResource;
using inferdeck::gateway::ConfigRepository;
using inferdeck::gateway::GatewayDeps;
using inferdeck::gateway::ProfileBenchmarkManager;
using inferdeck::gateway::ProfileBenchmarkConcurrencyMetrics;
using inferdeck::gateway::ProfileBenchmarkPrompt;
using inferdeck::gateway::ProfileBenchmarkProgress;
using inferdeck::gateway::ProfileBenchmarkTrialMetrics;
using inferdeck::gateway::ProfileBenchmarkTrialRunner;
using inferdeck::gateway::RouteWrapper;
using inferdeck::model::BackendCoordinator;
using inferdeck::model::ModelRegistry;

struct TempConfig {
    fs::path root = fs::temp_directory_path() /
        ("inferdeck-config-routes-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::path base = root / "gateway.yml";
    fs::path active = root / "gateway.active.yml";

    TempConfig() {
        fs::create_directories(root);
        write(base, "gateway:\n  host: 127.0.0.1\n  port: 11434\n");
    }

    ~TempConfig() {
        std::error_code error;
        fs::remove_all(root, error);
    }

    static void write(const fs::path& path, const std::string& text) {
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output << text;
    }

    static std::string read(const fs::path& path) {
        std::ifstream input(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }
};

struct ConfigRouteServer {
    ModelRegistry registry;
    BackendCoordinator coordinator{registry};
    inferdeck::observability::GpuTelemetry gpu;
    inferdeck::gateway::SwapTracker swap_tracker;
    inferdeck::observability::Metrics metrics;
    inferdeck::observability::StatsDb stats_db{":memory:"};
    std::atomic<ComputeResource> maintenance_resource{ComputeResource::None};
    inferdeck::foundation::EventBus events;
    std::atomic<int> benchmark_delay_ms{0};
    ProfileBenchmarkTrialRunner benchmark_runner =
        [this](const inferdeck::model::ModelInfo& info,
               const inferdeck::optimize::ProfileCandidate& candidate,
               const std::vector<ProfileBenchmarkPrompt>&,
               const std::vector<int>& concurrency_levels,
               const std::atomic<bool>& cancel,
               const ProfileBenchmarkProgress& progress) {
            progress("quality", "fake measured quality probe");
            const auto deadline = std::chrono::steady_clock::now() +
                std::chrono::milliseconds{benchmark_delay_ms.load()};
            while (std::chrono::steady_clock::now() < deadline) {
                if (cancel.load()) {
                    return inferdeck::foundation::Err<
                        ProfileBenchmarkTrialMetrics>(
                            ErrorCode::Cancelled, "fake trial cancelled");
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
            }
            ProfileBenchmarkTrialMetrics result;
            result.load_ms = 1250.0;
            result.prompt_tokens_per_second =
                candidate.cache_type_k == "q4_0" ? 820.0 : 760.0;
            result.average_tokens_per_second =
                candidate.cache_type_k == "q4_0" ? 48.0 : 42.0;
            result.parallel_tokens_per_second =
                static_cast<double>(candidate.slots) * 18.0;
            result.average_time_to_first_token_ms = 180.0;
            result.peak_vram_mb = 24000.0;
            result.quality_score =
                candidate.cache_type_k == "q8_0" ? 1.0 : 0.95;
            result.quality_passes = 3;
            result.quality_total = 3;
            result.prompt_tokens = 128;
            result.completion_tokens = 24;
            for (const int requests : concurrency_levels) {

                ProfileBenchmarkConcurrencyMetrics concurrency;
                concurrency.requests = requests;
                concurrency.aggregate_tokens_per_second =
                    static_cast<double>(requests) * 18.0;
                concurrency.average_request_tokens_per_second = 18.0;
                if (info.mtp_enabled &&
                    candidate.mtp_max_active_requests >= requests) {
                    concurrency.mtp_requests = requests;
                    concurrency.mtp_drafted_tokens = requests * 100;
                    concurrency.mtp_accepted_tokens = requests * 70;
                    concurrency.aggregate_tokens_per_second +=
                        static_cast<double>(requests) * 5.0;
                    concurrency.average_request_tokens_per_second += 5.0;
                }
                result.concurrency.push_back(std::move(concurrency));
            }
            result.output_samples = {"arithmetic: 714"};
            return inferdeck::foundation::Ok(std::move(result));
        };
    ProfileBenchmarkManager profile_benchmark{
        coordinator,
        &swap_tracker,
        maintenance_resource,
        [this](const inferdeck::model::ModelInfo& info,
               const inferdeck::optimize::ProfileCandidate& candidate,
               const std::vector<ProfileBenchmarkPrompt>& prompts,
               const std::vector<int>& concurrency_levels,
               const std::atomic<bool>& cancel,
               const ProfileBenchmarkProgress& progress) {
            return benchmark_runner(
                info, candidate, prompts, concurrency_levels, cancel, progress);
        }};
    httplib::Server server;
    std::thread thread;
    int port{0};
    std::atomic<int> reloads{0};
    std::shared_ptr<ApiKeyStore> api_keys{
        std::make_shared<ApiKeyStore>(":memory:")};
    std::function<inferdeck::foundation::Result<void>(const std::string&)> validate =
        [](const std::string&) { return Ok(); };
    std::shared_ptr<ConfigRepository> config_repository;

    explicit ConfigRouteServer(const TempConfig& config,
                               std::string pricing_file = {},
                               std::string log_file = {},
                               inferdeck::gateway::ModelStore* model_store = nullptr) {
        config_repository = std::make_shared<ConfigRepository>(
            config.base, config.active,
            [this](const std::string& text) { return validate(text); },
            [this] {
                reloads.fetch_add(1);
                return Ok();
            });
        GatewayDeps gateway_deps{
            coordinator, "15", true, {}, 15000, nullptr, nullptr, nullptr,
            &swap_tracker, &maintenance_resource};
        gateway_deps.metrics = &metrics;
        gateway_deps.stats_db = &stats_db;
        gateway_deps.api_keys = api_keys;
        gateway_deps.events = &events;
        DashboardDeps deps{
            gateway_deps,
            gpu,
            std::move(log_file),
            std::move(pricing_file),
            "running-before-save",
            false,
            {},
            [this] {
                reloads.fetch_add(1);
                return Ok();
            },
            model_store,
            [] { return std::int64_t{3600}; },
            &profile_benchmark,
            nullptr,
            config_repository,
        };
        RouteWrapper direct = [](httplib::Server::Handler handler) { return handler; };
        inferdeck::gateway::register_dashboard_routes(server, deps, direct);
        server.new_task_queue = [] { return new httplib::ThreadPool(32); };
        port = server.bind_to_any_port("127.0.0.1");
        REQUIRE(port > 0);
        thread = std::thread([this] { server.listen_after_bind(); });
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }

    ~ConfigRouteServer() {
        server.stop();
        if (thread.joinable()) thread.join();
    }

    httplib::Client client() const {
        return httplib::Client("127.0.0.1", port);
    }
};

}

TEST_CASE("Post-training routes report exact native capability boundaries",
          "[gateway][dashboard][post-training]") {
    TempConfig config;
    ConfigRouteServer routes(config);
    auto client = routes.client();

    const auto capabilities = client.Get(
        "/api/inferdeck/v1/post-training/capabilities");
    REQUIRE(capabilities);
    REQUIRE(capabilities->status == 200);
    const auto body = nlohmann::json::parse(capabilities->body);
    CHECK(body["inProcess"] == true);
    CHECK(body["quantization"]["available"] == true);
    CHECK(body["quantization"]["requantization"] == false);
    CHECK(body["quantization"]["cancellable"] == false);
    CHECK(body["quantization"]["computeResource"] == "cpu");
    CHECK(body["quantization"]["blocksNewBackgroundLeases"] == true);
    CHECK(body["quantization"]["types"] ==
          nlohmann::json::array({"Q4_K_M", "Q5_K_M", "Q6_K", "Q8_0"}));
    CHECK(body["fineTuning"]["available"] == false);

    const auto jobs = client.Get(
        "/api/inferdeck/v1/post-training/quantizations");
    REQUIRE(jobs);
    CHECK(jobs->status == 503);
    const auto start = client.Post(
        "/api/inferdeck/v1/post-training/quantizations",
        R"({"sourceModel":"source","outputModel":"output","quantization":"Q4_K_M"})",
        "application/json");
    REQUIRE(start);
    CHECK(start->status == 503);
}

TEST_CASE("API key control routes create, reprioritize, list, and revoke",
          "[gateway][dashboard][api-key]") {
    TempConfig config;
    ConfigRouteServer routes(config);
    auto client = routes.client();

    const auto created = client.Post(
        "/api/inferdeck/v1/api-keys",
        R"({"name":"background worker","priority":-60})",
        "application/json");
    REQUIRE(created);
    REQUIRE(created->status == 201);
    CHECK(created->get_header_value("Cache-Control") == "no-store");
    const auto created_body = nlohmann::json::parse(created->body);
    const std::string id = created_body["id"].get<std::string>();
    const std::string key = created_body["key"].get<std::string>();
    REQUIRE(routes.api_keys->authenticate_bearer("Bearer " + key));

    const auto updated = client.Patch(
        "/api/inferdeck/v1/api-keys/" + id,
        R"({"priority":45})", "application/json");
    REQUIRE(updated);
    REQUIRE(updated->status == 200);
    CHECK(nlohmann::json::parse(updated->body)["priority"] == 45);
    REQUIRE(routes.api_keys->authenticate_bearer("Bearer " + key));
    CHECK(routes.api_keys->authenticate_bearer("Bearer " + key)->priority == 45);

    const auto listed = client.Get("/api/inferdeck/v1/api-keys");
    REQUIRE(listed);
    REQUIRE(listed->status == 200);
    CHECK(listed->body.find(key) == std::string::npos);
    const auto listed_body = nlohmann::json::parse(listed->body);
    REQUIRE(listed_body["apiKeys"].size() == 1);
    CHECK_FALSE(listed_body["apiKeys"][0].contains("key"));

    const auto revoked = client.Delete("/api/inferdeck/v1/api-keys/" + id);
    REQUIRE(revoked);
    CHECK(revoked->status == 204);
    CHECK_FALSE(routes.api_keys->authenticate_bearer("Bearer " + key));
}

TEST_CASE("API settings safely persist public data-plane access",
          "[gateway][dashboard][api-settings]") {
    TempConfig config;
    TempConfig::write(config.base,
        "auth:\n"
        "  required: true\n"
        "  token: preserved-secret\n"
        "gateway:\n"
        "  auto_swap: true\n");
    ConfigRouteServer routes(config);
    auto client = routes.client();

    const auto initial = client.Get("/api/inferdeck/v1/api-settings");
    REQUIRE(initial);
    REQUIRE(initial->status == 200);
    const auto initial_body = nlohmann::json::parse(initial->body);
    CHECK(initial_body["allowPublicTraffic"] == false);
    CHECK(initial_body["runningAllowPublicTraffic"] == false);
    CHECK(initial_body["publicPriority"] == -999999);
    CHECK(initial->body.find("preserved-secret") == std::string::npos);

    const std::string revision =
        initial_body["activeRevision"].get<std::string>();
    const auto updated = client.Put(
        "/api/inferdeck/v1/api-settings",
        nlohmann::json{{"allowPublicTraffic", true},
                       {"revision", revision}}.dump(),
        "application/json");
    REQUIRE(updated);
    REQUIRE(updated->status == 200);
    const auto updated_body = nlohmann::json::parse(updated->body);
    CHECK(updated_body["allowPublicTraffic"] == true);
    CHECK(updated_body["publicPriority"] == -999999);
    CHECK(updated_body["applyScheduled"] == true);
    CHECK(routes.reloads.load() == 1);

    const auto active = YAML::Load(TempConfig::read(config.active));
    REQUIRE(active["auth"]);
    CHECK(active["auth"]["required"].as<bool>() == false);
    CHECK(active["auth"]["token"].as<std::string>() == "preserved-secret");
    CHECK(active["gateway"]["auto_swap"].as<bool>() == true);

    const auto stale = client.Put(
        "/api/inferdeck/v1/api-settings",
        nlohmann::json{{"allowPublicTraffic", false},
                       {"revision", revision}}.dump(),
        "application/json");
    REQUIRE(stale);
    CHECK(stale->status == 409);

    const auto invalid = client.Put(
        "/api/inferdeck/v1/api-settings",
        R"({"allowPublicTraffic":true,"revision":7})",
        "application/json");
    REQUIRE(invalid);
    CHECK(invalid->status == 400);
}

TEST_CASE("Background lease routes require managed keys and report conflicts",
          "[gateway][dashboard][background-lease]") {
    TempConfig config;
    ConfigRouteServer routes(config);
    auto client = routes.client();
    const auto first_key = routes.api_keys->create("first worker", -60);
    const auto second_key = routes.api_keys->create("second worker", -40);
    REQUIRE(first_key);
    REQUIRE(second_key);
    const httplib::Headers first_headers{
        {"Authorization", "Bearer " + first_key->key}};
    const httplib::Headers second_headers{
        {"Authorization", "Bearer " + second_key->key}};
    constexpr const char* availability_path =
        "/api/inferdeck/v1/background/availability";
    constexpr const char* lease_path =
        "/api/inferdeck/v1/background/lease";

    const auto unauthenticated = client.Get(availability_path);
    REQUIRE(unauthenticated);
    CHECK(unauthenticated->status == 401);

    const auto too_short = client.Post(
        lease_path, first_headers, R"({"durationSeconds":10})",
        "application/json");
    REQUIRE(too_short);
    CHECK(too_short->status == 400);
    const auto too_large = client.Post(
        lease_path, first_headers,
        R"({"durationSeconds":18446744073709551615})",
        "application/json");
    REQUIRE(too_large);
    CHECK(too_large->status == 400);
    const auto unknown_field = client.Post(
        lease_path, first_headers, R"({"durationSeconds":120,"owner":"x"})",
        "application/json");
    REQUIRE(unknown_field);
    CHECK(unknown_field->status == 400);

    const auto available = client.Get(availability_path, first_headers);
    REQUIRE(available);
    REQUIRE(available->status == 200);
    const auto available_body = nlohmann::json::parse(available->body);
    CHECK(available_body["available"] == true);
    CHECK(available_body["reason"] == "idle");

    const auto acquired = client.Post(
        lease_path, first_headers, R"({"durationSeconds":120})",
        "application/json");
    REQUIRE(acquired);
    REQUIRE(acquired->status == 201);
    CHECK(acquired->get_header_value("Cache-Control") == "no-store");
    const auto acquired_body = nlohmann::json::parse(acquired->body);
    CHECK(acquired_body["status"] == "acquired");
    const std::string lease_id =
        acquired_body["lease"]["id"].get<std::string>();
    const std::int64_t original_expiry =
        acquired_body["lease"]["expiresAtUnixMs"].get<std::int64_t>();

    const auto conflict = client.Post(
        lease_path, second_headers, R"({"durationSeconds":120})",
        "application/json");
    REQUIRE(conflict);
    REQUIRE(conflict->status == 409);
    CHECK_FALSE(conflict->get_header_value("Retry-After").empty());
    const auto conflict_body = nlohmann::json::parse(conflict->body);
    CHECK(conflict_body["reason"] == "lease_active");
    CHECK(conflict_body.contains("suggestedReportBackAtUnixMs"));
    CHECK(conflict_body.contains("expiresAtUnixMs"));
    CHECK(conflict->body.find(first_key->record.id) == std::string::npos);
    CHECK(conflict->body.find(first_key->record.name) == std::string::npos);
    CHECK(conflict->body.find(lease_id) == std::string::npos);

    const auto repeated = client.Post(
        lease_path, first_headers, R"({"durationSeconds":240})",
        "application/json");
    REQUIRE(repeated);
    REQUIRE(repeated->status == 200);
    const auto repeated_body = nlohmann::json::parse(repeated->body);
    CHECK(repeated_body["status"] == "existing");
    CHECK(repeated_body["lease"]["id"] == lease_id);
    CHECK(repeated_body["lease"]["expiresAtUnixMs"] == original_expiry);

    const auto renewed = client.Patch(
        std::string(lease_path) + "/" + lease_id, first_headers,
        R"({"durationSeconds":180})", "application/json");
    REQUIRE(renewed);
    REQUIRE(renewed->status == 200);
    const auto renewed_body = nlohmann::json::parse(renewed->body);
    CHECK(renewed_body["lease"]["id"] == lease_id);
    CHECK(renewed_body["lease"]["expiresAtUnixMs"].get<std::int64_t>() >
          original_expiry);

    const auto wrong_release = client.Delete(
        std::string(lease_path) + "/" + lease_id, second_headers);
    REQUIRE(wrong_release);
    CHECK(wrong_release->status == 204);
    const auto still_owned = client.Get(availability_path, first_headers);
    REQUIRE(still_owned);
    REQUIRE(still_owned->status == 200);
    const auto still_owned_body = nlohmann::json::parse(still_owned->body);
    CHECK(still_owned_body["reason"] == "lease_owned");
    CHECK(still_owned_body["lease"]["id"] == lease_id);

    const auto released = client.Delete(
        std::string(lease_path) + "/" + lease_id, first_headers);
    REQUIRE(released);
    CHECK(released->status == 204);
    const auto replacement = client.Post(
        lease_path, second_headers, R"({"durationSeconds":120})",
        "application/json");
    REQUIRE(replacement);
    CHECK(replacement->status == 201);
}

TEST_CASE("Background lease acquisition waits for the configured quiet period",
          "[gateway][dashboard][background-lease]") {
    TempConfig config;
    ConfigRouteServer routes(config);
    auto client = routes.client();
    const auto key = routes.api_keys->create("quiet worker", -60);
    REQUIRE(key);
    const httplib::Headers headers{
        {"Authorization", "Bearer " + key->key}};
    routes.maintenance_resource.store(ComputeResource::Cpu);
    const auto maintenance = client.Get(
        "/api/inferdeck/v1/background/availability", headers);
    REQUIRE(maintenance);
    REQUIRE(maintenance->status == 200);
    const auto maintenance_body = nlohmann::json::parse(maintenance->body);
    CHECK(maintenance_body["available"] == false);
    CHECK(maintenance_body["reason"] == "maintenance");
    CHECK(maintenance_body.contains("suggestedReportBackAtUnixMs"));
    const auto maintenance_lease = client.Post(
        "/api/inferdeck/v1/background/lease", headers,
        R"({"durationSeconds":120})", "application/json");
    REQUIRE(maintenance_lease);
    REQUIRE(maintenance_lease->status == 409);
    CHECK(nlohmann::json::parse(maintenance_lease->body)["reason"] ==
          "maintenance");
    routes.maintenance_resource.store(ComputeResource::None);

    const std::int64_t now = std::chrono::duration_cast<
        std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    routes.stats_db.record_request(
        {now, "interactive-model", 10, 5, 100.0, 50.0, 200, 0});

    const auto availability = client.Get(
        "/api/inferdeck/v1/background/availability", headers);
    REQUIRE(availability);
    REQUIRE(availability->status == 200);
    CHECK_FALSE(availability->get_header_value("Retry-After").empty());
    const auto availability_body =
        nlohmann::json::parse(availability->body);
    CHECK(availability_body["available"] == false);
    CHECK(availability_body["reason"] == "quiet_period");
    CHECK(availability_body["requiredIdleSeconds"] == 900);
    CHECK(availability_body["suggestedReportBackAtUnixMs"]
              .get<std::int64_t>() > now);

    const auto blocked = client.Post(
        "/api/inferdeck/v1/background/lease", headers,
        R"({"durationSeconds":120})", "application/json");
    REQUIRE(blocked);
    REQUIRE(blocked->status == 409);
    CHECK_FALSE(blocked->get_header_value("Retry-After").empty());
    const auto blocked_body = nlohmann::json::parse(blocked->body);
    CHECK(blocked_body["error"]["code"] == "background_not_idle");
    CHECK(blocked_body["reason"] == "quiet_period");
    CHECK(blocked_body.contains("suggestedReportBackAtUnixMs"));
}

TEST_CASE("Active configuration save schedules an automatic runtime reload",
          "[gateway][dashboard][config]") {
    TempConfig config;
    ConfigRouteServer routes(config);
    auto client = routes.client();

    const auto current_response = client.Get("/api/inferdeck/v1/config");
    REQUIRE(current_response);
    REQUIRE(current_response->status == 200);
    const auto current = nlohmann::json::parse(current_response->body);

    const std::string updated =
        "gateway:\n  host: 0.0.0.0\n  port: 11434\n";
    const nlohmann::json request{
        {"yaml", updated},
        {"revision", current["activeRevision"]},
    };
    const auto response =
        client.Put("/api/inferdeck/v1/config/active", request.dump(), "application/json");

    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto body = nlohmann::json::parse(response->body);
    CHECK(body["ok"] == true);
    CHECK(body["applyScheduled"] == true);
    CHECK(body["restartRequired"] == false);
    CHECK(routes.reloads.load() == 1);
    CHECK(TempConfig::read(config.active) == updated);

    const auto pending_response = client.Get("/api/inferdeck/v1/config");
    REQUIRE(pending_response);
    const auto pending = nlohmann::json::parse(pending_response->body);
    CHECK(pending["restartRequired"] == true);
    CHECK(pending["runningRevision"] == "running-before-save");
    CHECK(pending["activeRevision"] == body["activeRevision"]);
}

TEST_CASE("Configuration API masks and restores every credential",
          "[gateway][dashboard][config][security]") {
    TempConfig config;
    const std::string original =
        "auth:\n"
        "  required: true\n"
        "  token: data-secret\n"
        "control:\n"
        "  allow_remote: true\n"
        "  token: control-secret\n"
        "  origins: [https://admin.example]\n"
        "model_store:\n"
        "  hf_token: hf-secret\n";
    TempConfig::write(config.base, original);
    ConfigRouteServer routes(config);
    auto client = routes.client();

    const auto current_response = client.Get("/api/inferdeck/v1/config");
    REQUIRE(current_response);
    REQUIRE(current_response->status == 200);
    const auto current = nlohmann::json::parse(current_response->body);
    const auto masked = current["yaml"].get<std::string>();
    CHECK(masked.find("data-secret") == std::string::npos);
    CHECK(masked.find("control-secret") == std::string::npos);
    CHECK(masked.find("hf-secret") == std::string::npos);
    std::size_t sentinel_count = 0;
    std::size_t position = 0;
    while ((position = masked.find("__INFERDECK_SECRET__", position)) !=
           std::string::npos) {
        ++sentinel_count;
        position += std::string_view{"__INFERDECK_SECRET__"}.size();
    }
    CHECK(sentinel_count == 3);

    const nlohmann::json request{
        {"yaml", masked},
        {"revision", current["revision"]},
    };
    const auto response = client.Put(
        "/api/inferdeck/v1/config", request.dump(), "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    CHECK(TempConfig::read(config.base) == original);
}

TEST_CASE("Configuration API redacts noncanonical YAML secret forms",
          "[gateway][dashboard][config][security]") {
    TempConfig config;
    const std::string original =
        "auth: {required: true, token: flow-data-secret}\n"
        "\"control\":\n"
        "  allow_remote: false\n"
        "  \"token\": >-\n"
        "    block-control-secret\n"
        "model_store:\n"
        "  hf_token: 'quoted-hf-secret'\n";
    TempConfig::write(config.base, original);
    ConfigRouteServer routes(config);
    auto client = routes.client();

    const auto current_response = client.Get("/api/inferdeck/v1/config");
    REQUIRE(current_response);
    REQUIRE(current_response->status == 200);
    const auto current = nlohmann::json::parse(current_response->body);
    const auto masked = current["yaml"].get<std::string>();
    CHECK(masked.find("flow-data-secret") == std::string::npos);
    CHECK(masked.find("block-control-secret") == std::string::npos);
    CHECK(masked.find("quoted-hf-secret") == std::string::npos);
    const auto masked_yaml = YAML::Load(masked);
    CHECK(masked_yaml["auth"]["token"].as<std::string>() == "__INFERDECK_SECRET__");
    CHECK(masked_yaml["control"]["token"].as<std::string>() == "__INFERDECK_SECRET__");
    CHECK(masked_yaml["model_store"]["hf_token"].as<std::string>() ==
          "__INFERDECK_SECRET__");

    const nlohmann::json request{
        {"yaml", masked},
        {"revision", current["revision"]},
    };
    const auto response = client.Put(
        "/api/inferdeck/v1/config", request.dump(), "application/json");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto restored = YAML::Load(TempConfig::read(config.base));
    CHECK(restored["auth"]["token"].as<std::string>() == "flow-data-secret");
    CHECK(restored["control"]["token"].as<std::string>() == "block-control-secret");
    CHECK(restored["model_store"]["hf_token"].as<std::string>() ==
          "quoted-hf-secret");
}

TEST_CASE("Configuration API masks duplicate secret keys without disclosure",
          "[gateway][dashboard][config][security]") {
    TempConfig config;
    TempConfig::write(config.base,
        "control:\n  token: first-control-secret\n  token: second-control-secret\n");
    ConfigRouteServer routes(config);
    auto client = routes.client();

    const auto response = client.Get("/api/inferdeck/v1/config");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto masked = nlohmann::json::parse(response->body)["yaml"].get<std::string>();
    CHECK(masked.find("first-control-secret") == std::string::npos);
    CHECK(masked.find("second-control-secret") == std::string::npos);
}

TEST_CASE("Model alias API persists CRUD changes and compatibility contract",
          "[gateway][dashboard][aliases]") {
    TempConfig config;
    TempConfig::write(config.base,
        "# keep this operator note\ngateway:\n  host: 127.0.0.1\n  port: 11434\n");
    ConfigRouteServer routes(config);
    inferdeck::model::ModelInfo target;
    target.name = "concrete-model";
    target.gguf_path = "C:/fake/model.gguf";
    target.context_size = 32768;
    target.capabilities = {"chat_completions", "responses"};
    routes.registry.register_model(target);
    auto client = routes.client();

    const auto initial_aliases = client.Get("/api/inferdeck/v1/model-aliases");
    REQUIRE(initial_aliases);
    const auto initial_alias_document = nlohmann::json::parse(initial_aliases->body);
    const nlohmann::json create{
        {"target", "concrete-model"},
        {"requiredContextSize", 16384},
        {"requiredCapabilities", nlohmann::json::array({"chat_completions"})},
        {"revision", initial_alias_document["revision"]},
    };
    const auto created = client.Put(
        "/api/inferdeck/v1/model-aliases/stable-chat", create.dump(), "application/json");
    REQUIRE(created);
    REQUIRE(created->status == 201);
    const auto created_body = nlohmann::json::parse(created->body);
    CHECK(created_body["name"] == "stable-chat");
    CHECK(created_body["target"] == "concrete-model");
    CHECK(created_body["requiredContextSize"] == 16384);
    CHECK(routes.reloads.load() == 0);

    const auto listed = client.Get("/api/inferdeck/v1/model-aliases");
    REQUIRE(listed);
    REQUIRE(listed->status == 200);
    CHECK(nlohmann::json::parse(listed->body)["aliases"].size() == 1);
    const auto persisted = YAML::Load(TempConfig::read(config.active));
    CHECK(TempConfig::read(config.active).find("# keep this operator note") !=
          std::string::npos);
    REQUIRE(persisted["model_aliases"]);
    CHECK(persisted["model_aliases"][0]["name"].as<std::string>() == "stable-chat");

    httplib::Headers delete_headers{
        {"If-Match", nlohmann::json::parse(listed->body)["revision"].get<std::string>()}};
    const auto removed = client.Delete(
        "/api/inferdeck/v1/model-aliases/stable-chat", delete_headers);
    REQUIRE(removed);
    REQUIRE(removed->status == 200);
    CHECK(routes.registry.aliases().empty());
    const auto after_delete_response = client.Get("/api/inferdeck/v1/model-aliases");
    REQUIRE(after_delete_response);
    REQUIRE(after_delete_response->status == 200);
    CHECK(nlohmann::json::parse(after_delete_response->body)["aliases"].empty());
    CHECK(routes.reloads.load() == 0);
    const auto deleted_yaml = TempConfig::read(config.active);
    const auto after_delete = YAML::Load(deleted_yaml);
    CHECK(after_delete["model_aliases"].size() == 0);
    CHECK(routes.reloads.load() == 0);
}

TEST_CASE("Model alias API retargets an indentless YAML sequence at EOF",
          "[gateway][dashboard][aliases]") {
    TempConfig config;
    TempConfig::write(config.base,
        "gateway:\n  host: 127.0.0.1\n  port: 11434\n"
        "model_aliases:\n"
        "- name: deep\n  target: model-a\n"
        "  required_context_size: 32768\n"
        "  required_capabilities:\n  - chat_completions\n  - responses\n"
        "- name: everyday\n  target: model-a\n"
        "  required_context_size: 32768\n"
        "  required_capabilities:\n  - chat_completions\n  - responses\n");
    ConfigRouteServer routes(config);
    for (const std::string& name : {"model-a", "model-b"}) {
        inferdeck::model::ModelInfo target;
        target.name = name;
        target.gguf_path = "C:/fake/model.gguf";
        target.context_size = 32768;
        target.capabilities = {"chat_completions", "responses"};
        routes.registry.register_model(target);
    }
    for (const std::string& name : {"deep", "everyday"}) {
        inferdeck::model::ModelAlias alias;
        alias.name = name;
        alias.target = "model-a";
        alias.required_context_size = 32768;
        alias.required_capabilities = {"chat_completions", "responses"};
        REQUIRE(routes.registry.set_alias(alias));
    }
    routes.validate = [](const std::string& value) {
        YAML::Load(value);
        return Ok();
    };
    auto client = routes.client();
    const auto listed = client.Get("/api/inferdeck/v1/model-aliases");
    REQUIRE(listed);
    REQUIRE(listed->status == 200);
    const nlohmann::json change{
        {"target", "model-b"},
        {"revision", nlohmann::json::parse(listed->body)["revision"]},
    };
    const auto updated = client.Put(
        "/api/inferdeck/v1/model-aliases/deep", change.dump(), "application/json");
    REQUIRE(updated);
    REQUIRE(updated->status == 200);
    CHECK(routes.reloads.load() == 0);
    const auto after_update = client.Get("/api/inferdeck/v1/model-aliases");
    REQUIRE(after_update);
    REQUIRE(after_update->status == 200);
    const auto updated_aliases = nlohmann::json::parse(after_update->body)["aliases"];
    REQUIRE(updated_aliases.size() == 2);
    CHECK(updated_aliases[0]["target"] == "model-b");
    const auto persisted_text = TempConfig::read(config.active);
    const auto persisted = YAML::Load(persisted_text);
    REQUIRE(persisted["model_aliases"].size() == 2);
    CHECK(persisted["model_aliases"][0]["name"].as<std::string>() == "deep");
    CHECK(persisted["model_aliases"][0]["target"].as<std::string>() == "model-b");
    CHECK(persisted["model_aliases"][1]["name"].as<std::string>() == "everyday");
    CHECK(routes.reloads.load() == 0);

    routes.validate = [](const std::string&) {
        return inferdeck::foundation::Err<void>(
            ErrorCode::InvalidArgument, "expected validation failure");
    };
    const nlohmann::json failed_update_body{
        {"target", "model-a"},
        {"revision", nlohmann::json::parse(after_update->body)["revision"]},
    };
    const auto failed_update = client.Put(
        "/api/inferdeck/v1/model-aliases/deep", failed_update_body.dump(),
        "application/json");
    REQUIRE(failed_update);
    CHECK(failed_update->status == 400);
    REQUIRE(routes.registry.aliases().size() == 2);
    CHECK(routes.registry.aliases()[0].target == "model-b");
    CHECK(TempConfig::read(config.active) == persisted_text);
    CHECK(routes.reloads.load() == 0);
}

TEST_CASE("Pricing API exposes cached input rates for models and aliases",
          "[gateway][dashboard][pricing]") {
    TempConfig config;
    const auto pricing_path = config.root / "pricing.json";
    TempConfig::write(pricing_path, R"([
      {
        "model_name": "priced-model",
        "prompt_price_per_million": 0.45,
        "cached_prompt_price_per_million": 0.05,
        "completion_price_per_million": 3.2
      },
      {
        "model_name": "cached-only",
        "prompt_price_per_million": 1.0,
        "cached_prompt_price_per_million": 0.1,
        "completion_price_per_million": 2.0
      },
      {
        "model_name": "prompt-only",
        "prompt_price_per_million": 0.5,
        "cached_prompt_price_per_million": 0.05,
        "completion_price_per_million": 1.0
      },
      {
        "model_name": "completion-only",
        "prompt_price_per_million": 0.4,
        "cached_prompt_price_per_million": 0.04,
        "completion_price_per_million": 0.8
      }
    ])");
    ConfigRouteServer routes(config, pricing_path.string());
    inferdeck::model::ModelInfo model;
    model.name = "priced-model";
    model.prompt_price_per_million = 0.45;
    model.cached_prompt_price_per_million = 0.04;
    model.completion_price_per_million = 3.2;
    routes.registry.register_model(model);
    inferdeck::model::ModelInfo cached_only;
    cached_only.name = "cached-only";
    cached_only.cached_prompt_price_per_million = 0.02;
    routes.registry.register_model(cached_only);
    inferdeck::model::ModelInfo prompt_only;
    prompt_only.name = "prompt-only";
    prompt_only.prompt_price_per_million = 0.6;
    routes.registry.register_model(prompt_only);
    inferdeck::model::ModelInfo completion_only;
    completion_only.name = "completion-only";
    completion_only.completion_price_per_million = 0.9;
    routes.registry.register_model(completion_only);
    inferdeck::model::ModelInfo new_cached_only;
    new_cached_only.name = "new-cached-only";
    new_cached_only.cached_prompt_price_per_million = 0.03;
    routes.registry.register_model(new_cached_only);
    inferdeck::model::ModelInfo new_prompt_only;
    new_prompt_only.name = "new-prompt-only";
    new_prompt_only.prompt_price_per_million = 0.7;
    routes.registry.register_model(new_prompt_only);
    inferdeck::model::ModelInfo new_completion_only;
    new_completion_only.name = "new-completion-only";
    new_completion_only.completion_price_per_million = 1.1;
    routes.registry.register_model(new_completion_only);
    inferdeck::model::ModelAlias alias;
    alias.name = "stable-priced-model";
    alias.target = model.name;
    REQUIRE(routes.registry.set_alias(alias));

    auto client = routes.client();
    const auto response = client.Get("/api/inferdeck/v1/pricing");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto body = nlohmann::json::parse(response->body);
    const auto find_price = [&body](const std::string& name) {
        return std::find_if(body.begin(), body.end(), [&name](const auto& entry) {
            return entry.value("model_name", "") == name;
        });
    };
    const auto priced = find_price("priced-model");
    const auto aliased = find_price("stable-priced-model");
    REQUIRE(priced != body.end());
    REQUIRE(aliased != body.end());
    CHECK((*priced)["prompt_price_per_million"] == 0.45);
    CHECK((*priced)["cached_prompt_price_per_million"] == 0.04);
    CHECK((*priced)["completion_price_per_million"] == 3.2);
    CHECK((*aliased)["cached_prompt_price_per_million"] == 0.04);
    CHECK((*aliased)["source"] == "model_alias");
    const auto cached = find_price("cached-only");
    const auto prompt = find_price("prompt-only");
    const auto completion = find_price("completion-only");
    REQUIRE(cached != body.end());
    REQUIRE(prompt != body.end());
    REQUIRE(completion != body.end());
    CHECK((*cached)["prompt_price_per_million"] == 1.0);
    CHECK((*cached)["cached_prompt_price_per_million"] == 0.02);
    CHECK((*cached)["completion_price_per_million"] == 2.0);
    CHECK((*prompt)["prompt_price_per_million"] == 0.6);
    CHECK((*prompt)["cached_prompt_price_per_million"] == 0.05);
    CHECK((*prompt)["completion_price_per_million"] == 1.0);
    CHECK((*completion)["prompt_price_per_million"] == 0.4);
    CHECK((*completion)["cached_prompt_price_per_million"] == 0.04);
    CHECK((*completion)["completion_price_per_million"] == 0.9);
    const auto new_cached = find_price("new-cached-only");
    const auto new_prompt = find_price("new-prompt-only");
    const auto new_completion = find_price("new-completion-only");
    REQUIRE(new_cached != body.end());
    REQUIRE(new_prompt != body.end());
    REQUIRE(new_completion != body.end());
    CHECK((*new_cached)["prompt_price_per_million"] == 0.0);
    CHECK((*new_cached)["cached_prompt_price_per_million"] == 0.03);
    CHECK((*new_cached)["completion_price_per_million"] == 0.0);
    CHECK((*new_prompt)["prompt_price_per_million"] == 0.7);
    CHECK((*new_prompt)["cached_prompt_price_per_million"] == 0.7);
    CHECK((*new_prompt)["completion_price_per_million"] == 0.0);
    CHECK((*new_completion)["prompt_price_per_million"] == 0.0);
    CHECK((*new_completion)["cached_prompt_price_per_million"] == 0.0);
    CHECK((*new_completion)["completion_price_per_million"] == 1.1);
}

TEST_CASE("Jobs API exposes measured prompt decode separately from elapsed prefill",
          "[gateway][dashboard][jobs]") {
    TempConfig config;
    ConfigRouteServer routes(config);
    inferdeck::observability::RequestRow row;
    row.request_id = "decode-evidence";
    row.timestamp_unix_ms = 1787011200000LL;
    row.model = "test-model";
    row.status_code = 200;
    row.prompt_tokens = 100;
    row.cached_prompt_tokens = 60;
    row.cache_write_tokens = 40;
    row.prompt_duration_ms = 20.0;
    row.prompt_decode_duration_ms = 8.0;
    row.prompt_decode_tokens = 40;
    routes.stats_db.record_request(row);
    auto client = routes.client();
    const auto response = client.Get("/api/inferdeck/v1/jobs");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto body = nlohmann::json::parse(response->body);
    REQUIRE(body["jobs"].size() == 1);
    CHECK(body["jobs"][0]["id"] == row.request_id);
    CHECK(body["jobs"][0]["promptDurationMs"] == 20.0);
    CHECK(body["jobs"][0]["promptDecodeDurationMs"] == 8.0);
    CHECK(body["jobs"][0]["promptDecodeTokens"] == 40);
}

TEST_CASE("Usage API exposes daily usage for the complete retained history",
          "[gateway][dashboard][usage]") {
    TempConfig config;
    ConfigRouteServer routes(config);
    routes.stats_db.record_request({
        1704067200000LL, "old-model", 100, 50, 0.0, 0.0, 200, -1});
    routes.stats_db.record_request({
        1787011200000LL, "new-model", 10, 5, 0.0, 0.0, 200, -1});
    inferdeck::observability::RequestRow image;
    image.timestamp_unix_ms = 1787011201000LL;
    image.model = "stable-diffusion-v1-5";
    image.modality = "image_generation";
    image.status_code = 200;
    image.generation_duration_ms = 4'000.0;
    image.output_image_count = 2;
    routes.stats_db.record_request(image);
    inferdeck::observability::RequestRow music;
    music.timestamp_unix_ms = 1787011202000LL;
    music.model = "ace-step-v1.5";
    music.modality = "audio_generation";
    music.status_code = 200;
    music.generation_duration_ms = 6'000.0;
    music.output_audio_seconds = 10.0;
    routes.stats_db.record_request(music);
    auto client = routes.client();
    const auto status_response = client.Get("/api/inferdeck/v1/status");
    REQUIRE(status_response);
    REQUIRE(status_response->status == 200);
    const auto status = nlohmann::json::parse(status_response->body);
    CHECK(status["dailyTokenUsageAllTime"] == false);
    const auto sum_tokens = [](const auto& rows) {
        std::int64_t total = 0;
        for (const auto& row : rows) total += row.value("totalTokens", 0LL);
        return total;
    };
    CHECK(sum_tokens(status["tokenUsage"]) == 165);
    CHECK(sum_tokens(status["monthlyTokenUsage"]) == 165);
    const auto find_model = [](const auto& rows, const std::string& model) {
        return std::find_if(rows.begin(), rows.end(), [&model](const auto& row) {
            return row.value("model", "") == model;
        });
    };
    const auto image_usage =
        find_model(status["tokenUsage"], "stable-diffusion-v1-5");
    const auto music_usage = find_model(status["tokenUsage"], "ace-step-v1.5");
    REQUIRE(image_usage != status["tokenUsage"].end());
    REQUIRE(music_usage != status["tokenUsage"].end());
    CHECK((*image_usage)["outputImageCount"] == 2);
    CHECK((*image_usage)["generationDurationMs"] == 4'000.0);
    CHECK((*music_usage)["outputAudioSeconds"] == 10.0);
    CHECK((*music_usage)["generationDurationMs"] == 6'000.0);
    const auto response = client.Get("/api/inferdeck/v1/usage/daily");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto body = nlohmann::json::parse(response->body);
    CHECK(body["dailyTokenUsageAllTime"] == true);
    const auto image_daily =
        find_model(body["dailyTokenUsage"], "stable-diffusion-v1-5");
    const auto music_daily =
        find_model(body["dailyTokenUsage"], "ace-step-v1.5");
    REQUIRE(image_daily != body["dailyTokenUsage"].end());
    REQUIRE(music_daily != body["dailyTokenUsage"].end());
    CHECK((*image_daily)["outputImageCount"] == 2);
    CHECK((*music_daily)["outputAudioSeconds"] == 10.0);
    CHECK(std::any_of(
        body["dailyTokenUsage"].begin(), body["dailyTokenUsage"].end(),
        [](const auto& row) {
            return row.value("model", "") == "old-model" &&
                   row.value("bucket", "") == "2024-01-01";
        }));
}

TEST_CASE("Control model inventory retains InferDeck runtime fields",
          "[gateway][dashboard][models]") {
    TempConfig config;
    ConfigRouteServer routes(config);
    inferdeck::model::ModelInfo info;
    info.name = "dashboard-model";
    info.family = "dashboard-family";
    info.runtime = "llama_cpp";
    info.modality = "text";
    info.capabilities = {"chat_completions"};
    info.context_size = 65536;
    info.vram_required_mb = 8192;
    info.n_slots = 2;
    info.reasoning.supported = true;
    info.reasoning.efforts = {"low", "high"};
    info.reasoning.default_effort = "high";
    info.reasoning.none_disables = true;
    routes.registry.register_model(info);

    auto client = routes.client();
    const auto response = client.Get("/api/inferdeck/v1/models");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto body = nlohmann::json::parse(response->body);
    REQUIRE(body["models"].size() == 1);
    CHECK(body["models"][0]["id"] == "dashboard-model");
    CHECK(body["models"][0]["runtime"] == "llama_cpp");
    CHECK(body["models"][0]["context_size"] == 65536);
    CHECK(body["models"][0]["vram_required_mb"] == 8192);
    CHECK(body["models"][0]["reasoning"]["supported"] == true);
    CHECK(body["models"][0]["reasoning"]["efforts"] ==
          nlohmann::json::array({"low", "high"}));
    CHECK(body["models"][0]["reasoning"]["default"] == "high");
    CHECK(body["models"][0]["reasoning"]["none_disables"] == true);
    CHECK(body["models"][0]["loaded"] == false);
}

TEST_CASE("Model discovery reports an alias's resolved target and its limits",
          "[gateway][dashboard][models][aliases]") {
    TempConfig config;
    ConfigRouteServer routes(config);
    inferdeck::model::ModelInfo large;
    large.name = "large-target";
    large.context_size = 106496;
    large.default_max_output_tokens = 16384;
    large.has_vision = true;
    large.capabilities = {"chat_completions", "responses"};
    large.reasoning = {true, {"low", "medium", "xhigh"}, "xhigh", true, {{"high", "xhigh"}}};
    routes.registry.register_model(large);
    inferdeck::model::ModelInfo compact = large;
    compact.name = "small-target";
    compact.reasoning = {true, {"low", "high", "max"}, "max", true, {{"medium", "high"}}};
    compact.context_size = 32768;
    compact.default_max_output_tokens = 0;
    compact.has_vision = false;
    routes.registry.register_model(compact);
    REQUIRE(routes.registry.set_alias({"normal", "large-target", 32768, {"chat_completions"}}));

    auto client = routes.client();
    const auto find_entry = [&](const std::string& id) {
        const auto response = client.Get("/api/inferdeck/v1/models");
        REQUIRE(response);
        REQUIRE(response->status == 200);
        const nlohmann::json body = nlohmann::json::parse(response->body);
        for (const auto& entry : body["models"]) {
            if (entry["id"] == id) return entry;
        }
        FAIL("missing discovery entry " << id);
        return nlohmann::json{};
    };

    const auto alias = find_entry("normal");
    CHECK(alias["alias"] == true);
    CHECK(alias["resolved_model"] == "large-target");
    CHECK(alias["limits"] == find_entry("large-target")["limits"]);
    CHECK(alias["limits"]["context_tokens"] == 106496);
    CHECK(alias["limits"]["max_output_tokens"] == 106495);
    CHECK(alias["limits"]["default_output_tokens"] == 16384);
    CHECK(alias["has_vision"] == true);
    CHECK(alias["alias_contract"]["required_context_tokens"] == 32768);
    CHECK(alias["alias_contract"]["required_capabilities"] ==
          nlohmann::json::array({"chat_completions"}));

    REQUIRE(routes.registry.set_alias({"normal", "small-target", 32768, {"chat_completions"}}));
    const auto retargeted = find_entry("normal");
    CHECK(retargeted["resolved_model"] == "small-target");
    CHECK(retargeted["limits"]["context_tokens"] == 32768);
    CHECK(retargeted["limits"]["default_output_tokens"].is_null());
    CHECK(retargeted["has_vision"] == false);
    CHECK(retargeted["alias_contract"]["required_context_tokens"] == 32768);

    inferdeck::model::ModelAlias tiered{"everyday", "small-target", 16384, {"chat_completions"}};
    tiered.fallbacks = {"large-target"};
    REQUIRE(routes.registry.set_alias(tiered));
    const auto fallback = find_entry("everyday");
    CHECK(fallback["alias_target"] == "small-target");
    CHECK(fallback["alias_fallbacks"] == nlohmann::json::array({"large-target"}));
    CHECK(fallback["limits"]["context_tokens"] == 32768);
    CHECK(fallback["context_size"] == 32768);
    CHECK(fallback["has_vision"] == false);
    CHECK(fallback["reasoning"]["efforts"] == nlohmann::json::array({"low", "high"}));
    CHECK(fallback["reasoning"]["aliases"] == nlohmann::json{{"medium", "high"}});
    CHECK(fallback["reasoning"]["default"] == "");
    CHECK(fallback["reasoning"]["none_disables"] == true);
}

TEST_CASE("Unloading an alias with fallbacks unloads its resident candidate",
          "[gateway][dashboard][models][aliases]") {
    struct ResidentBackend : inferdeck::model::IBackend {
        explicit ResidentBackend(inferdeck::model::ModelInfo value) : model(std::move(value)) {}
        inferdeck::model::ModelInfo model;
        bool loaded{false};
        const inferdeck::model::ModelInfo& info() const override { return model; }
        inferdeck::foundation::Result<void> load() override { loaded = true; return Ok(); }
        inferdeck::foundation::Result<void> unload() override { loaded = false; return Ok(); }
        bool is_loaded() const override { return loaded; }
        int vram_usage_mb() const override { return 0; }
        int n_slots() const override { return 1; }
        int n_free_slots() const override { return 1; }
        inferdeck::foundation::Result<int> acquire_slot() override { return Ok(0); }
        inferdeck::foundation::Result<void> release_slot(int) override { return Ok(); }
        bool slot_busy(int) const override { return false; }
    };
    TempConfig config;
    ConfigRouteServer routes(config);
    routes.registry.set_factory([](const inferdeck::model::ModelInfo& info) {
        return std::make_unique<ResidentBackend>(info);
    });
    inferdeck::model::ModelInfo large;
    large.name = "large-target";
    large.context_size = 65536;
    routes.registry.register_model(large);
    inferdeck::model::ModelInfo compact = large;
    compact.name = "small-target";
    compact.context_size = 16384;
    routes.registry.register_model(compact);
    inferdeck::model::ModelAlias tiered{"everyday", "small-target", 16384, {"chat_completions"}};
    tiered.fallbacks = {"large-target"};
    REQUIRE(routes.registry.set_alias(tiered));
    REQUIRE(routes.coordinator.load("large-target"));

    const auto subscription = routes.events.subscribe();
    auto client = routes.client();
    const auto unloaded = client.Post(
        "/api/inferdeck/v1/models/unload", R"({"model":"everyday"})", "application/json");
    REQUIRE(unloaded);
    CHECK(unloaded->status == 200);
    CHECK_FALSE(routes.coordinator.is_loaded("large-target"));
    const auto event = subscription->wait_for(std::chrono::seconds{2});
    REQUIRE(event);
    CHECK(event->name == "model");
    const auto payload = nlohmann::json::parse(event->data);
    CHECK(payload["state"] == "unloaded");
    CHECK(payload.value("timestampUnixMs", std::int64_t{0}) > 0);
}

TEST_CASE("Configured external models can be unregistered without rewriting unrelated config",
          "[gateway][dashboard][models]") {
    TempConfig config;
    TempConfig::write(config.base,
        "# keep this header\n"
        "default_model: keep-model\n"
        "model_registry:\n"
        "  - name: external-model\n"
        "    runtime: llama_cpp\n"
        "    gguf_path: C:/models/external.gguf\n"
        "  # keep next model note\n"
        "  - name: keep-model\n"
        "    runtime: llama_cpp\n"
        "    gguf_path: C:/models/keep.gguf\n"
        "observability:\n"
        "  # keep this setting\n"
        "  telemetry_poll_ms: 1000\n");
    ConfigRouteServer routes(config);
    inferdeck::model::ModelInfo external;
    external.name = "external-model";
    external.runtime = "llama_cpp";
    routes.registry.register_model(external);

    auto client = routes.client();
    const auto current_response = client.Get("/api/inferdeck/v1/config");
    REQUIRE(current_response);
    const auto current = nlohmann::json::parse(current_response->body);
    const nlohmann::json request{
        {"model", "external-model"},
        {"revision", current["activeRevision"]},
    };
    const auto removed = client.Post(
        "/api/inferdeck/v1/model-store/unregister", request.dump(),
        "application/json");
    REQUIRE(removed);
    CHECK(removed->status == 200);
    const auto body = nlohmann::json::parse(removed->body);
    CHECK(body["filesDeleted"] == false);
    CHECK_FALSE(routes.registry.has("external-model"));
    const auto active = TempConfig::read(config.active);
    CHECK(active.find("external-model") == std::string::npos);
    CHECK(active.find("keep-model") != std::string::npos);
    CHECK(active.find("# keep this header") != std::string::npos);
    CHECK(active.find("# keep next model note") != std::string::npos);
    CHECK(active.find("# keep this setting") != std::string::npos);
}

TEST_CASE("Unregister finds models in a registry list written at column 0",
          "[gateway][dashboard][models]") {
    TempConfig config;
    TempConfig::write(config.base,
        "default_model: keep-model\n"
        "model_registry:\n"
        "- name: keep-model\n"
        "  runtime: llama_cpp\n"
        "  gguf_path: C:/models/keep.gguf\n"
        "- name: external-model\n"
        "  runtime: llama_cpp\n"
        "  gguf_path: C:/models/external.gguf\n"
        "observability:\n"
        "  telemetry_poll_ms: 1000\n");
    ConfigRouteServer routes(config);
    inferdeck::model::ModelInfo external;
    external.name = "external-model";
    routes.registry.register_model(external);

    auto client = routes.client();
    const auto current = nlohmann::json::parse(client.Get("/api/inferdeck/v1/config")->body);
    const nlohmann::json request{{"model", "external-model"}, {"revision", current["activeRevision"]}};
    const auto removed = client.Post("/api/inferdeck/v1/model-store/unregister", request.dump(),
                                     "application/json");
    REQUIRE(removed);
    CHECK(removed->status == 200);
    const auto active = YAML::Load(TempConfig::read(config.active));
    REQUIRE(active["model_registry"].size() == 1);
    CHECK(active["model_registry"][0]["name"].as<std::string>() == "keep-model");
    CHECK(active["observability"]["telemetry_poll_ms"].as<int>() == 1000);
}

TEST_CASE("Unregister removes a whole entry that has comments between its settings",
          "[gateway][dashboard][models]") {
    const std::string before =
        "model_registry:\n"
        "  - name: \"qwen3.8-27b\"\n"
        "    gguf_path: \"E:/models/Qwen3.8-27B.gguf\"\n"
        "    sampling:\n"
        "      temperature: 1.0\n"
        "\n";
    const std::string entry =
        "  - name: \"qwen3.6-35b-a3b\"\n"
        "    family: \"qwen3.6\"\n"
        "    gguf_path: \"C:/models/Qwen3.6-35B-A3B-Q4_K_M.gguf\"\n"
        "    has_vision: false\n"
        "    # Corrected Qwen3.6 chat template: avoids the \"No user query found in messages.\"\n"
        "    # crash during multi-step tool calling (e.g. OpenCode). See config/templates/.\n"
        "    chat_template_path: \"C:/Inferdeck/config/templates/qwen3.6-fixed.jinja\"\n"
        "    # Qwen3 thinking/reasoning sweet spot (Qwen team).\n"
        "    sampling:\n"
        "      temperature: 0.6\n"
        "      dry_penalty_last_n: 2048\n"
        "    reasoning:\n"
        "      supported: true\n"
        "      efforts: [low, medium, high]\n"
        "\n";
    const std::string after =
        "  # Tuned for tool calling.\n"
        "  - name: \"ornith-1.5-35b-a3b\"\n"
        "    gguf_path: \"F:/models/Ornith-1.5-35B-Q4_K_M.gguf\"\n";
    TempConfig config;
    TempConfig::write(config.base, before + entry + after);
    ConfigRouteServer routes(config);
    inferdeck::model::ModelInfo model;
    model.name = "qwen3.6-35b-a3b";
    routes.registry.register_model(model);

    auto client = routes.client();
    const auto current = nlohmann::json::parse(client.Get("/api/inferdeck/v1/config")->body);
    const auto removed = client.Post(
        "/api/inferdeck/v1/model-store/unregister",
        nlohmann::json{{"model", model.name}, {"revision", current["activeRevision"]}}.dump(),
        "application/json");
    REQUIRE(removed);
    CHECK(removed->status == 200);
    CHECK(TempConfig::read(config.active) == before + after);
}

TEST_CASE("Unregister refuses an edit that would break another model",
          "[gateway][dashboard][models]") {
    TempConfig config;
    TempConfig::write(config.base,
        "model_registry:\n"
        "  - name: external-model\n"
        "    sampling: &shared\n"
        "      temperature: 0.6\n"
        "  - name: keep-model\n"
        "    sampling: *shared\n");
    ConfigRouteServer routes(config);
    inferdeck::model::ModelInfo external;
    external.name = "external-model";
    routes.registry.register_model(external);

    auto client = routes.client();
    const auto current = nlohmann::json::parse(client.Get("/api/inferdeck/v1/config")->body);
    const auto refused = client.Post(
        "/api/inferdeck/v1/model-store/unregister",
        nlohmann::json{{"model", external.name}, {"revision", current["activeRevision"]}}.dump(),
        "application/json");
    REQUIRE(refused);
    CHECK(refused->status == 500);
    CHECK_FALSE(fs::exists(config.active));
    CHECK(routes.registry.has("external-model"));
}

TEST_CASE("Model changes are refused while quantization runs",
          "[gateway][dashboard][models]") {
    TempConfig config;
    TempConfig::write(config.base,
        "model_registry:\n  - name: external-model\n    gguf_path: C:/models/external.gguf\n");
    ModelRegistry store_registry;
    BackendCoordinator store_coordinator{store_registry};
    inferdeck::gateway::ModelStore store(config.root / "store", "", store_coordinator);
    ConfigRouteServer routes(config, {}, {}, &store);
    inferdeck::model::ModelInfo external;
    external.name = "external-model";
    routes.registry.register_model(external);
    auto client = routes.client();
    const auto current = nlohmann::json::parse(client.Get("/api/inferdeck/v1/config")->body);
    const std::string body =
        nlohmann::json{{"model", external.name}, {"revision", current["activeRevision"]}}.dump();

    routes.maintenance_resource.store(ComputeResource::Cpu);
    for (const std::string action : {"remove", "archive", "configure", "unregister"}) {
        INFO(action);
        const auto refused = client.Post(
            "/api/inferdeck/v1/model-store/" + action, body, "application/json");
        REQUIRE(refused);
        CHECK(refused->status == 409);
    }
    routes.maintenance_resource.store(ComputeResource::None);
    CHECK(routes.reloads.load() == 0);
    CHECK_FALSE(fs::exists(config.active));
    CHECK(routes.registry.has("external-model"));
}

TEST_CASE("A refused model delete leaves no active profile and no reload",
          "[gateway][dashboard][models]") {
    TempConfig config;
    const auto store_root = config.root / "store";
    fs::create_directories(store_root);
    const auto artifact = store_root / "shared.gguf";
    TempConfig::write(artifact, "test");
    nlohmann::json manifest = nlohmann::json::object();
    for (const std::string name : {"first-copy", "second-copy"}) {
        manifest[name] = {{"path", artifact.string()}, {"runtime", "llama_cpp"}};
    }
    TempConfig::write(store_root / "installed.json", manifest.dump());
    const std::string original =
        "model_registry:\n"
        "  - name: first-copy\n"
        "    gguf_path: shared.gguf\n"
        "  - name: other-model\n"
        "    gguf_path: other.gguf\n";
    TempConfig::write(config.base, original);
    bool had_active = false;
    SECTION("without an active profile") {}
    SECTION("with an active profile") {
        had_active = true;
        TempConfig::write(config.active, original);
    }
    ModelRegistry store_registry;
    BackendCoordinator store_coordinator{store_registry};
    inferdeck::gateway::ModelStore store(store_root, "", store_coordinator);
    ConfigRouteServer routes(config, {}, {}, &store);
    auto client = routes.client();

    const auto refused = client.Post("/api/inferdeck/v1/model-store/remove",
                                     R"({"model":"first-copy"})", "application/json");
    REQUIRE(refused);
    CHECK(refused->status == 409);
    CHECK(routes.reloads.load() == 0);
    CHECK(fs::exists(artifact));
    CHECK(fs::exists(config.active) == had_active);
    if (had_active) CHECK(TempConfig::read(config.active) == original);
}

TEST_CASE("Log API returns lines that contain invalid UTF-8",
          "[gateway][dashboard][logs]") {
    TempConfig config;
    const auto log_file = config.root / "gateway.log";
    TempConfig::write(log_file, "first line\npath=/\xff\xfe\n");
    ConfigRouteServer routes(config, {}, log_file.string());
    auto client = routes.client();

    const auto response = client.Get("/api/inferdeck/v1/logs");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto logs = nlohmann::json::parse(response->body)["logs"];
    REQUIRE(logs.size() == 2);
    CHECK(logs[0]["message"] == "first line");
}

TEST_CASE("Event streams are capped well below the worker pool",
          "[gateway][dashboard][sse]") {
    constexpr std::size_t stream_limit = 8;
    TempConfig config;
    ConfigRouteServer routes(config);
    std::vector<std::thread> streams;
    for (std::size_t index = 0; index < stream_limit; ++index) {
        streams.emplace_back([&routes] {
            auto client = routes.client();
            (void)client.Get("/api/inferdeck/v1/events/stream",
                             [](const char*, std::size_t) { return true; });
        });
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (routes.events.subscriber_count() < stream_limit &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    const auto opened = routes.events.subscriber_count();
    auto client = routes.client();
    client.set_max_timeout(3000);
    const auto refused = client.Get("/api/inferdeck/v1/events/stream");
    routes.events.close_all();
    for (auto& stream : streams) stream.join();
    CHECK(opened == stream_limit);
    REQUIRE(refused);
    CHECK(refused->status == 503);
}

TEST_CASE("Voice jobs never push generated media out of the history",
          "[gateway][media-history]") {
    TempConfig config;
    struct HistoryReset {
        ~HistoryReset() { (void)inferdeck::gateway::configure_media_history({}); }
    } reset;
    TempConfig::write(config.root / "image-1-1.png", "png");
    nlohmann::json jobs = nlohmann::json::array();
    jobs.push_back({{"id", 1}, {"modality", "image"}, {"state", "completed"},
                    {"outputs", nlohmann::json::array({
                        {{"filename", "image-1-1.png"}, {"content_type", "image/png"}}})}});
    for (int id = 2; id <= 151; ++id) {
        jobs.push_back({{"id", id}, {"state", "completed"},
                        {"modality", id % 2 == 0 ? "audio_transcription" : "audio_speech"}});
    }
    TempConfig::write(config.root / "history.json",
                      nlohmann::json{{"version", 1}, {"jobs", jobs}}.dump());

    REQUIRE(inferdeck::gateway::configure_media_history(config.root));

    CHECK(fs::exists(config.root / "image-1-1.png"));
    CHECK(inferdeck::gateway::media_job_output(1, 0));
    const auto kept = inferdeck::gateway::media_jobs();
    REQUIRE(kept.size() == 101);
    CHECK(kept.front()["id"] == 151);
    CHECK(kept.back()["id"] == 1);
}

TEST_CASE("Media history saves a long prompt cut inside a UTF-8 character",
          "[gateway][media-history]") {
    TempConfig config;
    struct HistoryReset {
        ~HistoryReset() { (void)inferdeck::gateway::configure_media_history({}); }
    } reset;
    REQUIRE(inferdeck::gateway::configure_media_history(config.root));
    ModelRegistry registry;
    BackendCoordinator coordinator{registry};
    inferdeck::observability::Metrics metrics;
    inferdeck::observability::StatsDb stats_db{":memory:"};
    GatewayDeps deps{coordinator, "15", true, {}, 15000, &metrics, &stats_db,
                     nullptr, nullptr, nullptr};
    inferdeck::model::ModelInfo info;
    info.name = "video-model";
    info.capabilities = {"video_generation"};
    registry.register_model(info);

    std::string prompt(508, 'a');
    prompt += "\xe2\x82\xac";
    prompt += std::string(20, 'b');
    httplib::Request request;
    request.method = "POST";
    request.path = "/api/inferdeck/v1/video/generations";
    request.set_header("Content-Type", "application/json");
    request.body = nlohmann::json{{"model", info.name}, {"prompt", prompt}}.dump();
    request.is_connection_closed = [] { return true; };
    httplib::Response response;
    inferdeck::gateway::handle_video_generations(request, response, deps);

    const auto saved = nlohmann::json::parse(TempConfig::read(config.root / "history.json"));
    REQUIRE(saved["jobs"].size() == 1);
    CHECK(saved["jobs"][0]["prompt"] == std::string(508, 'a') + "...");
}

TEST_CASE("Scheduled optimization starts once while the gateway is idle",
          "[gateway][dashboard][optimization][schedule]") {
    TempConfig config;
    ConfigRouteServer routes(config);
    inferdeck::model::ModelInfo model;
    model.name = "scheduled-model";
    model.gguf_path = std::filesystem::absolute(__FILE__).string();
    model.context_size = 32768;
    model.n_slots = 1;
    model.min_slots = 1;
    model.vram_required_mb = 8192;
    model.optimization.schedule_enabled = true;
    model.optimization.schedule_window_start = "00:00";
    model.optimization.schedule_window_end = "23:59";
    routes.registry.register_model(model);
    inferdeck::observability::GpuStats sample;
    sample.available = true;
    sample.vram_total_mb = 32768;
    sample.utilization_pct = 0;
    routes.gpu.record_external_sample(sample);

    inferdeck::gateway::ProfileBenchmarkScheduler scheduler(
        routes.profile_benchmark, routes.coordinator, routes.gpu);
    scheduler.evaluate();
    REQUIRE(routes.profile_benchmark.wait_for_completion(
        std::chrono::seconds{2}));
    scheduler.evaluate();
    const auto statuses = scheduler.statuses();
    const auto status = std::find_if(statuses.begin(), statuses.end(), [](const auto& entry) {
        return entry.model == "scheduled-model";
    });
    REQUIRE(status != statuses.end());
    CHECK(status->last_started_unix_ms > 0);
    CHECK(status->last_finished_unix_ms > 0);
    CHECK(status->last_outcome == "completed");
    CHECK_FALSE(routes.profile_benchmark.snapshot().has_recommendation);
    const auto first_started = status->last_started_unix_ms;
    scheduler.evaluate();
    const auto repeated = scheduler.statuses();
    const auto repeated_status = std::find_if(
        repeated.begin(), repeated.end(), [](const auto& entry) {
            return entry.model == "scheduled-model";
        });
    REQUIRE(repeated_status != repeated.end());
    CHECK(repeated_status->last_started_unix_ms == first_started);
}

TEST_CASE("Invalid active configuration is neither saved nor applied",
          "[gateway][dashboard][config]") {
    TempConfig config;
    ConfigRouteServer routes(config);
    routes.validate = [](const std::string&) {
        return inferdeck::foundation::Err<void>(
            ErrorCode::InvalidArgument, "test validation failure");
    };
    auto client = routes.client();

    const auto current_response = client.Get("/api/inferdeck/v1/config");
    REQUIRE(current_response);
    const auto current = nlohmann::json::parse(current_response->body);
    const nlohmann::json request{
        {"yaml", "invalid: true\n"},
        {"revision", current["activeRevision"]},
    };
    const auto response =
        client.Put("/api/inferdeck/v1/config/active", request.dump(), "application/json");

    REQUIRE(response);
    CHECK(response->status == 400);
    CHECK(routes.reloads.load() == 0);
    CHECK_FALSE(fs::exists(config.active));
}

TEST_CASE("Resetting an active configuration applies the stable baseline",
          "[gateway][dashboard][config]") {
    TempConfig config;
    TempConfig::write(config.active, TempConfig::read(config.base));
    ConfigRouteServer routes(config);
    auto client = routes.client();

    const auto current_response = client.Get("/api/inferdeck/v1/config");
    REQUIRE(current_response);
    const auto current = nlohmann::json::parse(current_response->body);
    httplib::Headers headers{{"If-Match", current["activeRevision"].get<std::string>()}};
    const auto response = client.Delete("/api/inferdeck/v1/config/active", headers);

    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto body = nlohmann::json::parse(response->body);
    CHECK(body["removed"] == true);
    CHECK(body["applyScheduled"] == true);
    CHECK(body["restartRequired"] == false);
    CHECK(routes.reloads.load() == 1);
    CHECK_FALSE(fs::exists(config.active));
}

TEST_CASE("Profile benchmark teardown preserves another maintenance owner",
          "[gateway][dashboard][optimize][maintenance]") {
    inferdeck::model::ModelRegistry registry;
    BackendCoordinator coordinator{registry};
    inferdeck::gateway::SwapTracker swap_tracker;
    std::atomic<ComputeResource> maintenance_resource{ComputeResource::Cpu};
    {
        ProfileBenchmarkManager benchmark{
            coordinator, &swap_tracker, maintenance_resource,
            inferdeck::gateway::ProfileBenchmarkTrialRunner{}};
    }
    CHECK(maintenance_resource.load() == ComputeResource::Cpu);
}

TEST_CASE("Profile analysis returns a quality-first fitting candidate",
          "[gateway][dashboard][optimize]") {
    TempConfig config;
    ConfigRouteServer routes(config);
    inferdeck::model::ModelInfo model;
    model.name = "test-27b";
    model.runtime = "llama_cpp";
    model.gguf_path = "missing-test-artifact.gguf";
    model.context_size = 100000;
    model.n_slots = 4;
    model.min_slots = 1;
    model.vram_required_mb = 24000;
    routes.registry.register_model(model);
    inferdeck::observability::GpuStats gpu;
    gpu.available = true;
    gpu.vram_total_mb = 32768.0;
    gpu.vram_mb = 1024.0;
    gpu.utilization_pct = 1.0;
    routes.gpu.record_external_sample(gpu);
    auto client = routes.client();

    const nlohmann::json request{
        {"model", "test-27b"},
        {"contextPerSlot", 100000},
        {"slots", 4},
        {"minSlots", 1},
        {"nBatch", 2048},
        {"nUbatch", 2048},
        {"cacheTypeK", "q4_0"},
        {"cacheTypeV", "q8_0"},
    };
    const auto response = client.Post(
        "/api/inferdeck/v1/optimize/profile", request.dump(), "application/json");

    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto body = nlohmann::json::parse(response->body);
    CHECK(body["mode"] == "profile_estimate");
    CHECK(body["measured"] == false);
    CHECK(body["weights"]["quality"] == 0.60);
    CHECK(body["recommended"]["fits"] == true);
    CHECK(body["recommended"]["contextPerSlot"].get<int>() <= 100000);
    CHECK(body["recommended"]["slots"].get<int>() <= 4);
}

TEST_CASE("Profile analysis refuses to compete with GPU work",
          "[gateway][dashboard][optimize]") {
    TempConfig config;
    ConfigRouteServer routes(config);
    inferdeck::model::ModelInfo model;
    model.name = "small";
    model.runtime = "llama_cpp";
    model.device = "RTX 2060";
    routes.registry.register_model(model);
    inferdeck::observability::GpuStats gpu;
    gpu.available = true;
    gpu.vram_total_mb = 32768.0;
    gpu.utilization_pct = 1.0;
    gpu.cards = {{"AMD Radeon AI PRO R9700", 1.0, 1024.0, 32768.0, 0.0, true},
                 {"NVIDIA GeForce RTX 2060 SUPER", 50.0, 1024.0, 8192.0, 0.0, true}};
    routes.gpu.record_external_sample(gpu);
    auto client = routes.client();

    const auto response = client.Post(
        "/api/inferdeck/v1/optimize/profile", R"({"model":"small"})",
        "application/json");

    REQUIRE(response);
    CHECK(response->status == 409);
    const auto body = nlohmann::json::parse(response->body);
    CHECK(body["error"]["code"] == "optimization_busy");
}

TEST_CASE("Measured profile benchmark runs candidates and returns real metrics",
          "[gateway][dashboard][optimize][benchmark]") {
    TempConfig config;
    ConfigRouteServer routes(config);
    inferdeck::model::ModelInfo model;
    model.name = "test-27b";
    model.runtime = "llama_cpp";
    model.context_size = 100000;
    model.n_slots = 4;
    model.min_slots = 1;
    model.vram_required_mb = 24000;
    routes.registry.register_model(model);
    inferdeck::observability::GpuStats gpu;
    gpu.available = true;
    gpu.vram_total_mb = 32768.0;
    gpu.utilization_pct = 1.0;
    routes.gpu.record_external_sample(gpu);
    auto client = routes.client();
    const nlohmann::json request{
        {"model", "test-27b"},
        {"contextPerSlot", 100000},
        {"slots", 4},
        {"minSlots", 1},
        {"nBatch", 2048},
        {"nUbatch", 2048},
        {"cacheTypeK", "q4_0"},
        {"cacheTypeV", "q8_0"},
        {"flashAttention", "off"},
        {"candidateLimit", 2},
    };

    const auto started = client.Post(
        "/api/inferdeck/v1/optimize/benchmark", request.dump(), "application/json");
    REQUIRE(started);
    CHECK(started->status == 202);
    REQUIRE(routes.profile_benchmark.wait_for_completion(
        std::chrono::seconds{2}));

    const auto response = client.Get("/api/inferdeck/v1/optimize/benchmark");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto body = nlohmann::json::parse(response->body);
    CHECK(body["state"] == "completed");
    CHECK(body["measured"] == true);
    CHECK(body["restored"] == true);
    CHECK(body["completedCandidates"] == 3);
    REQUIRE(body["baseline"].is_object());
    CHECK(body["baseline"]["completed"] == true);
    CHECK(body["baseline"]["qualityTotal"] == 3);
    CHECK(body["baseline"]["performanceIndex"] == 100.0);
    CHECK(body["baseline"]["flashAttention"] == "off");
    CHECK(body["recommended"].is_null());
    CHECK(body["candidates"].size() == 2);
    CHECK(body["candidates"][0]["averageTokensPerSecond"].get<double>() > 0.0);
    CHECK(body["candidates"][0]["promptTokensPerSecond"].get<double>() > 0.0);
    CHECK(body["candidates"][0]["performanceIndex"].get<double>() > 0.0);
    CHECK(body["candidates"][0]["qualityTotal"] == 3);
    CHECK(body["candidates"][0]["reserveVramMb"] == 8768.0);
    CHECK(body["candidates"][0]["speedScore"].get<double>() <= 1.0);
    CHECK(body["candidates"][1]["speedScore"].get<double>() <= 1.0);
    CHECK(body["candidates"][0]["reasons"][2]
              .get<std::string>()
              .find("Actual peak VRAM") != std::string::npos);
}

TEST_CASE("Measured profile benchmark proves multi-request MTP before recommending it",
          "[gateway][dashboard][optimize][benchmark][mtp]") {
    TempConfig config;
    ConfigRouteServer routes(config);
    inferdeck::model::ModelInfo model;
    model.name = "test-mtp-27b";
    model.runtime = "llama_cpp";
    model.context_size = 100000;
    model.n_slots = 4;
    model.min_slots = 4;
    model.vram_required_mb = 24000;
    model.mtp_enabled = true;
    model.mtp_max_active_requests = 1;
    routes.registry.register_model(model);
    inferdeck::observability::GpuStats gpu;
    gpu.available = true;
    gpu.vram_total_mb = 32768.0;
    routes.gpu.record_external_sample(gpu);
    auto client = routes.client();
    const nlohmann::json request{
        {"model", model.name},
        {"contextPerSlot", model.context_size},
        {"slots", model.n_slots},
        {"minSlots", model.min_slots},
        {"nBatch", 2048},
        {"nUbatch", 2048},
        {"cacheTypeK", "q4_0"},
        {"cacheTypeV", "q4_0"},
        {"candidateLimit", 2},
    };

    const auto started = client.Post(
        "/api/inferdeck/v1/optimize/benchmark", request.dump(), "application/json");
    REQUIRE(started);
    REQUIRE(started->status == 202);
    REQUIRE(routes.profile_benchmark.wait_for_completion(
        std::chrono::seconds{2}));
    const auto response = client.Get("/api/inferdeck/v1/optimize/benchmark");
    REQUIRE(response);
    REQUIRE(response->status == 200);
    const auto body = nlohmann::json::parse(response->body);
    REQUIRE(body["baseline"]["mtpMaxActiveRequests"] == 1);
    REQUIRE(body["candidates"].size() == 2);
    CHECK(body["candidates"][0]["mtpMaxActiveRequests"] == 2);
    CHECK(body["candidates"][1]["mtpMaxActiveRequests"] == 4);
    for (const auto& candidate : body["candidates"]) {
        const int window = candidate["mtpMaxActiveRequests"].get<int>();
        const auto verification = std::find_if(
            candidate["concurrency"].begin(),
            candidate["concurrency"].end(),
            [window](const auto& measured) {
                return measured["requests"].template get<int>() == window;
            });
        REQUIRE(verification != candidate["concurrency"].end());
        CHECK((*verification)["mtpRequests"] == window);
        CHECK((*verification)["mtpAcceptedTokens"].get<int>() > 0);
    }
}

TEST_CASE("Measured benchmark blocks model changes and can be cancelled",
          "[gateway][dashboard][optimize][benchmark]") {
    TempConfig config;
    ConfigRouteServer routes(config);
    routes.benchmark_delay_ms.store(500);
    inferdeck::model::ModelInfo model;
    model.name = "test-27b";
    model.runtime = "llama_cpp";
    model.context_size = 100000;
    model.n_slots = 4;
    model.min_slots = 1;
    model.vram_required_mb = 24000;
    routes.registry.register_model(model);
    inferdeck::observability::GpuStats gpu;
    gpu.available = true;
    gpu.vram_total_mb = 32768.0;
    gpu.utilization_pct = 1.0;
    routes.gpu.record_external_sample(gpu);
    auto client = routes.client();
    const nlohmann::json request{
        {"model", "test-27b"},
        {"contextPerSlot", 100000},
        {"slots", 4},
        {"minSlots", 1},
        {"nBatch", 2048},
        {"nUbatch", 2048},
        {"cacheTypeK", "q4_0"},
        {"cacheTypeV", "q8_0"},
        {"candidateLimit", 2},
    };
    const auto started = client.Post(
        "/api/inferdeck/v1/optimize/benchmark", request.dump(), "application/json");
    REQUIRE(started);
    REQUIRE(started->status == 202);

    inferdeck::model::ModelInfo cpu_model;
    cpu_model.name = "whisper-test";
    cpu_model.runtime = "whisper_cpp";
    cpu_model.modality = "audio_transcription";
    cpu_model.vram_required_mb = 0;
    routes.registry.register_model(cpu_model);
    GatewayDeps resource_deps{
        routes.coordinator, "15", true, {}, 15000, nullptr, nullptr,
        nullptr, &routes.swap_tracker, &routes.maintenance_resource};
    CHECK(inferdeck::gateway::maintenance_blocks_model(resource_deps, "test-27b"));
    CHECK_FALSE(inferdeck::gateway::maintenance_blocks_model(resource_deps, "whisper-test"));

    const auto load = client.Post(
        "/api/inferdeck/v1/models/load", R"({"model":"test-27b"})",
        "application/json");
    REQUIRE(load);
    CHECK(load->status == 503);
    CHECK(nlohmann::json::parse(load->body)["error"]["code"] ==
          "maintenance_mode");

    const auto cancelled = client.Post(
        "/api/inferdeck/v1/optimize/benchmark/cancel", "{}", "application/json");
    REQUIRE(cancelled);
    CHECK(cancelled->status == 202);
    REQUIRE(routes.profile_benchmark.wait_for_completion(
        std::chrono::seconds{2}));
    const auto final = client.Get("/api/inferdeck/v1/optimize/benchmark");
    REQUIRE(final);
    const auto body = nlohmann::json::parse(final->body);
    CHECK(body["state"] == "cancelled");
    CHECK(body["restored"] == true);
    CHECK(routes.maintenance_resource.load() == ComputeResource::None);
    routes.maintenance_resource.store(ComputeResource::Cpu);
    CHECK_FALSE(inferdeck::gateway::maintenance_blocks_model(resource_deps, "test-27b"));
    CHECK(inferdeck::gateway::maintenance_blocks_model(resource_deps, "whisper-test"));
    routes.maintenance_resource.store(ComputeResource::None);
}

TEST_CASE("Measured benchmark only recommends a verified improvement",
          "[gateway][dashboard][optimize][benchmark][improvement]") {
    double prompt_ratio = 1.1;
    double generation_ratio = 1.1;
    double parallel_ratio = 1.1;
    double quality = 1.0;
    bool include_concurrency = true;
    bool complete_quality = true;
    bool valid_baseline = true;
    bool expected = false;
    bool baseline_failure = false;
    bool candidate_failure = false;
    SECTION("slower candidates") {
        prompt_ratio = generation_ratio = parallel_ratio = 0.9;
    }
    SECTION("equal candidates") {
        prompt_ratio = generation_ratio = parallel_ratio = 1.0;
    }
    SECTION("measurement noise") {
        prompt_ratio = generation_ratio = parallel_ratio = 1.01;
    }
    SECTION("prompt regression hidden by faster generation") {
        prompt_ratio = 0.9;
        generation_ratio = 2.0;
    }
    SECTION("concurrency regression hidden by faster generation") {
        parallel_ratio = 0.9;
        generation_ratio = 2.0;
    }
    SECTION("missing concurrent workload") { include_concurrency = false; }
    SECTION("quality regression") { quality = 0.9; }
    SECTION("invalid baseline throughput") { valid_baseline = false; }
    SECTION("nonfinite throughput") { generation_ratio = std::numeric_limits<double>::infinity(); }
    SECTION("nonfinite quality") { quality = std::numeric_limits<double>::quiet_NaN(); }
    SECTION("incomplete quality probes") { complete_quality = false; }
    SECTION("baseline measurement failed") { baseline_failure = true; }
    SECTION("candidate measurement failed") { candidate_failure = true; }
    SECTION("verified improvement") { expected = true; }

    TempConfig config;
    ConfigRouteServer routes(config);
    int calls = 0;
    routes.benchmark_runner = [&](const inferdeck::model::ModelInfo&,
                                  const inferdeck::optimize::ProfileCandidate&,
                                  const std::vector<ProfileBenchmarkPrompt>&,
                                  const std::vector<int>&,
                                  const std::atomic<bool>&,
                                  const ProfileBenchmarkProgress&) {
        const bool baseline = calls++ == 0;
        if ((baseline && baseline_failure) || (!baseline && candidate_failure)) {
            return inferdeck::foundation::Err<ProfileBenchmarkTrialMetrics>(
                ErrorCode::Internal, "benchmark measurement failed");
        }
        ProfileBenchmarkTrialMetrics metrics;
        metrics.prompt_tokens_per_second = 100.0 * (baseline ? (valid_baseline ? 1.0 : 0.0) : prompt_ratio);
        metrics.average_tokens_per_second = 100.0 * (baseline ? 1.0 : generation_ratio);
        metrics.parallel_tokens_per_second = 100.0 * (baseline ? 1.0 : parallel_ratio);
        metrics.peak_vram_mb = 24000.0;
        metrics.quality_score = baseline ? 1.0 : quality;
        metrics.quality_passes = 3;
        metrics.quality_total = baseline || complete_quality ? 3 : 2;
        if (baseline || include_concurrency) {
            ProfileBenchmarkConcurrencyMetrics concurrent;
            concurrent.requests = 2;
            concurrent.aggregate_tokens_per_second = metrics.parallel_tokens_per_second;
            metrics.concurrency.push_back(concurrent);
        }
        return inferdeck::foundation::Ok(std::move(metrics));
    };
    inferdeck::model::ModelInfo model;
    model.name = "improvement-test";
    model.runtime = "llama_cpp";
    model.n_slots = 4;
    routes.registry.register_model(model);
    inferdeck::optimize::ProfileInput input;
    input.model = model.name;
    input.total_vram_mb = 32768.0;
    input.configured_vram_mb = 24000.0;
    input.context_per_slot = 100000;
    input.slots = 4;
    input.min_slots = 4;
    REQUIRE(routes.profile_benchmark.start(model, input, 1));
    REQUIRE(routes.profile_benchmark.wait_for_completion(std::chrono::seconds{2}));
    const auto result = routes.profile_benchmark.snapshot();
    REQUIRE(result.trials.size() == (baseline_failure ? 0 : 1));
    CHECK(result.state == (baseline_failure || candidate_failure ? "failed" : "completed"));
    CHECK(result.restored);
    CHECK(result.has_recommendation == expected);
}

TEST_CASE("Measured benchmark freezes request counts across slot reductions",
          "[gateway][dashboard][optimize][benchmark][workloads]") {
    for (const int baseline_slots : {2, 3, 4}) {
        CAPTURE(baseline_slots);
        TempConfig config;
        ConfigRouteServer routes(config);
        std::vector<std::vector<int>> workloads;
        std::vector<int> measured_slots;
        routes.benchmark_runner = [&](const inferdeck::model::ModelInfo&,
                                      const inferdeck::optimize::ProfileCandidate& candidate,
                                      const std::vector<ProfileBenchmarkPrompt>&,
                                      const std::vector<int>& required_counts,
                                      const std::atomic<bool>&,
                                      const ProfileBenchmarkProgress&) {
            const bool baseline = workloads.empty();
            workloads.push_back(required_counts);
            measured_slots.push_back(candidate.slots);
            ProfileBenchmarkTrialMetrics result;
            result.prompt_tokens_per_second = baseline ? 100.0 : 110.0;
            result.average_tokens_per_second = baseline ? 100.0 : 110.0;
            result.parallel_tokens_per_second = baseline ? 100.0 : 110.0;
            result.peak_vram_mb = 24000.0;
            result.quality_total = result.quality_passes = 3;
            result.quality_score = 1.0;
            for (const int requests : required_counts) {
                ProfileBenchmarkConcurrencyMetrics concurrent;
                concurrent.requests = requests;
                concurrent.aggregate_tokens_per_second = result.parallel_tokens_per_second;
                result.concurrency.push_back(concurrent);
            }
            return inferdeck::foundation::Ok(std::move(result));
        };
        inferdeck::model::ModelInfo model;
        model.name = "slot-transition";
        model.runtime = "llama_cpp";
        model.n_slots = baseline_slots;
        routes.registry.register_model(model);
        inferdeck::optimize::ProfileInput input;
        input.model = model.name;
        input.total_vram_mb = 32768.0;
        input.configured_vram_mb = 35000.0;
        input.context_per_slot = 512;
        input.slots = baseline_slots;
        input.min_slots = 1;
        REQUIRE(routes.profile_benchmark.start(model, input, 1));
        REQUIRE(routes.profile_benchmark.wait_for_completion(std::chrono::seconds{2}));
        const auto result = routes.profile_benchmark.snapshot();
        REQUIRE(workloads.size() == 2);
        CHECK(workloads[0] == workloads[1]);
        CHECK(workloads[0].back() == baseline_slots);
        CHECK(measured_slots[1] < measured_slots[0]);
        CHECK(result.has_recommendation);
    }
}

namespace {

std::string voice_clip(int seconds, int amplitude = 8000, std::uint32_t rate = 16000,
                       std::uint16_t channels = 1) {
    const std::uint32_t bytes = static_cast<std::uint32_t>(seconds) * rate * channels * 2;
    std::string wav = "RIFF";
    const auto put = [&wav](std::uint32_t value, int size) {
        for (int index = 0; index < size; ++index) {
            wav.push_back(static_cast<char>((value >> (8 * index)) & 0xff));
        }
    };
    put(36 + bytes, 4);
    wav += "WAVEfmt ";
    put(16, 4);
    put(1, 2);
    put(channels, 2);
    put(rate, 4);
    put(rate * channels * 2, 4);
    put(channels * 2u, 2);
    put(16, 2);
    wav += "data";
    put(bytes, 4);
    for (std::uint32_t index = 0; index < bytes / 2; ++index) {
        put(static_cast<std::uint16_t>((index / channels / 40) % 2 ? amplitude : -amplitude), 2);
    }
    return wav;
}

httplib::UploadFormDataItems voice_form(const std::string& clip) {
    return {{"model", "clone", "", ""},
            {"name", "Test voice", "", ""},
            {"consent", "I own this voice or have its owner's permission to create a synthetic copy of it.", "", ""},
            {"audio_sample", clip, "clip.wav", "audio/wav"}};
}

}

TEST_CASE("Voice enrolment validates uploads, lists metadata and deletes by ID",
          "[gateway][dashboard][voices]") {
    TempConfig config;
    ConfigRouteServer routes(config);
    const fs::path directory = config.root / "voices";
    inferdeck::model::ModelInfo info;
    info.name = "clone";
    info.runtime = "zonos3";
    info.modality = "audio_speech";
    info.capabilities = {"audio_speech"};
    info.artifacts = {{"speaker_encoder", "encoder.gguf"}, {"voices", directory.string()}};
    routes.registry.register_model(info);

    auto samples = std::make_shared<std::size_t>(0);
    inferdeck::model::ProviderDescriptor stub;
    stub.contract = *inferdeck::model::standard_runtime_contracts().find("zonos3");
    stub.factory = [](const inferdeck::model::ModelInfo&) {
        return std::unique_ptr<inferdeck::model::IBackend>{};
    };
    stub.operation = [samples](const std::string&, const std::string& request) {
        *samples = nlohmann::json::parse(request).at("samples").size();
        return inferdeck::foundation::Result<std::string>(
            nlohmann::json{{"row", std::vector<float>(inferdeck::foundation::kVoiceRowSize, 0.5f)}}.dump());
    };
    ModelRegistry providers;
    inferdeck::model::install_providers(std::span(&stub, 1), providers, {});

    auto client = routes.client();
    const std::string path = "/api/inferdeck/v1/voices";
    const auto refused = [&](const httplib::UploadFormDataItems& items) {
        const auto response = client.Post(path, items);
        REQUIRE(response);
        CHECK(response->status >= 400);
        CHECK(response->status < 500);
        CHECK((!fs::exists(directory) || fs::is_empty(directory)));
    };

    auto items = voice_form(voice_clip(6));
    items.erase(items.begin() + 2);
    refused(items);
    items = voice_form(voice_clip(6));
    items[2].content += " ";
    refused(items);
    items = voice_form(voice_clip(6));
    items.push_back({"extra", "1", "", ""});
    refused(items);
    items = voice_form(voice_clip(6));
    items.push_back({"name", "Again", "", ""});
    refused(items);
    for (const std::string& name : {std::string{}, std::string{"a\nb"}, std::string(257, 'a'), std::string{"\xff"}}) {
        items = voice_form(voice_clip(6));
        items[1].content = name;
        refused(items);
    }
    refused(voice_form(""));
    refused(voice_form(std::string(10 * 1024 * 1024 + 1, 'x')));
    refused(voice_form(voice_clip(6, 0)));
    refused(voice_form(voice_clip(4)));
    refused(voice_form(voice_clip(61)));
    refused(voice_form("not audio at all"));
    CHECK(*samples == 0);

    const auto created = client.Post(path, voice_form(voice_clip(6, 8000, 44100, 2)));
    REQUIRE(created);
    REQUIRE(created->status == 201);
    const auto voice = nlohmann::json::parse(created->body);
    const std::string id = voice["id"];
    CHECK(inferdeck::foundation::is_voice_id(id));
    CHECK(voice["object"] == "audio.voice");
    CHECK(*samples > 95000);
    CHECK(*samples < 97000);
    CHECK(inferdeck::foundation::read_voice_row(directory, id));

    const auto listed = client.Get(path);
    REQUIRE(listed);
    const auto data = nlohmann::json::parse(listed->body)["data"];
    REQUIRE(data.size() == 1);
    CHECK(data[0]["id"] == id);
    CHECK_FALSE(data[0].contains("row"));
    CHECK(listed->body.find("voices") == std::string::npos);

    const auto deleted = client.Delete(path + "/" + id);
    REQUIRE(deleted);
    CHECK(deleted->status == 200);
    CHECK(client.Delete(path + "/" + id)->status == 404);
    CHECK(client.Delete(path + "/voice_nope")->status == 404);
    CHECK_FALSE(inferdeck::foundation::read_voice_row(directory, id));
}

TEST_CASE("Voice IDs and stored voice files are checked strictly", "[gateway][voices]") {
    using inferdeck::foundation::is_voice_id;
    using inferdeck::foundation::read_voice_row;
    const std::string id = "voice_0123456789abcdef0123456789abcdef";
    CHECK(is_voice_id(id));
    CHECK_FALSE(is_voice_id(""));
    CHECK_FALSE(is_voice_id("voice_0123456789ABCDEF0123456789ABCDEF"));
    CHECK_FALSE(is_voice_id(id.substr(0, id.size() - 1)));
    CHECK_FALSE(is_voice_id(id + "0"));
    CHECK_FALSE(is_voice_id(id + std::string(1, '\0')));
    CHECK_FALSE(is_voice_id("voice_../../../../../../etc/passwd000000"));
    CHECK_FALSE(is_voice_id("voice_..\\..\\0123456789abcdef012345678"));
    CHECK_FALSE(is_voice_id("C:/voices/voice_0123456789abcdef012345"));

    TempConfig config;
    const fs::path file = config.root / (id + ".json");
    const auto fails = [&] {
        const auto row = read_voice_row(config.root, id);
        return !row;
    };
    CHECK(fails());
    nlohmann::json voice{{"id", id}, {"name", "a"}, {"created_at", 1},
                         {"row", std::vector<float>(inferdeck::foundation::kVoiceRowSize, 1.0f)}};
    TempConfig::write(file, voice.dump());
    CHECK_FALSE(fails());
    TempConfig::write(file, voice.dump().substr(0, 100));
    CHECK(fails());
    voice["row"][0] = nullptr;
    TempConfig::write(file, voice.dump());
    CHECK(fails());
    voice["row"][0] = 1e300;
    TempConfig::write(file, voice.dump());
    CHECK(fails());
    voice["row"] = std::vector<float>(3, 1.0f);
    TempConfig::write(file, voice.dump());
    CHECK(fails());
}

TEST_CASE("The NAS folder is checked, saved and never returns its password",
          "[gateway][dashboard][models]") {
    TempConfig config;
    TempConfig::write(config.base, "model_registry: []\n");
    ModelRegistry store_registry;
    BackendCoordinator store_coordinator{store_registry};
    const auto model = config.root / "model.gguf";
    TempConfig::write(model, "weights");
    inferdeck::model::ModelInfo info;
    info.name = "m";
    info.gguf_path = model.string();
    store_registry.register_model(info);
    inferdeck::gateway::ModelStore store(config.root / "store", "", store_coordinator);
    ConfigRouteServer routes(config, {}, {}, &store);
    auto client = routes.client();
    const auto set = [&](const nlohmann::json& body) {
        return client.Post("/api/inferdeck/v1/model-store/nas", body.dump(), "application/json");
    };

    CHECK(set({{"root", "relative/folder"}})->status == 400);
    const auto nas = config.root / "nas";
    const auto saved = set({{"root", nas.string()}, {"username", "owner"}, {"password", "nas-secret"}});
    REQUIRE(saved);
    REQUIRE(saved->status == 200);
    CHECK(saved->body.find("nas-secret") == std::string::npos);
    CHECK(fs::is_empty(nas));
    CHECK(store.offload_root() == nas);
    CHECK(routes.reloads.load() == 0);
    CHECK(TempConfig::read(config.active).find("nas-secret") != std::string::npos);
    CHECK(set({{"root", (config.root / "nas2").string()}})->status == 200);
    CHECK(set({{"root", nas.string()}, {"username", "owner"}, {"password", "nas-secret"}})->status == 200);
    for (const std::string path : {"/api/inferdeck/v1/config", "/api/inferdeck/v1/model-store/storage"}) {
        const auto shown = client.Get(path);
        REQUIRE(shown);
        REQUIRE(shown->status == 200);
        CHECK(shown->body.find("nas-secret") == std::string::npos);
    }

    const auto offload = store.offload({"m"});
    REQUIRE(offload);
    for (int attempt = 0; attempt < 500 && !store.is_offloaded("m"); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    REQUIRE(store.is_offloaded("m"));
    const auto refused = set({{"root", ""}});
    REQUIRE(refused);
    CHECK(refused->status == 409);
    CHECK(set({{"root", (config.root / "nas2").string()}})->status == 409);
    CHECK(set({{"root", nas.string()}})->status == 200);
    CHECK(store.offload_root() == nas);
}
