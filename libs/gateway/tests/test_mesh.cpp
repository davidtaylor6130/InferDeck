#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <httplib.h>
#include <nlohmann/json.hpp>

#include "gateway/inference_routes.hpp"
#include "gateway/mesh.hpp"
#include "gateway/mesh_tls.hpp"
#include "model/backend_coordinator.hpp"
#include "model/imodel.hpp"
#include "model/model_registry.hpp"

using namespace inferdeck;
using namespace inferdeck::gateway;
using namespace std::chrono_literals;
using foundation::ErrorCode;
using foundation::Ok;
using foundation::Result;

namespace {

const std::string secret(64, 'a');

/// Counts what one machine's models do. `hold` keeps requests running until it is cleared.
struct Activity {
    std::atomic<bool> hold{false};
    std::atomic<int> running{0};
    std::atomic<int> finished{0};
    std::atomic<int> cancelled{0};
    std::atomic<std::size_t> audio_samples{0};
};

class MeshBackend final : public model::IModel, public model::ISpeechBackend, public model::ITranscriptionBackend {
public:
    MeshBackend(model::ModelInfo info, Activity& activity) : info_(std::move(info)), activity_(activity) {}

    const model::ModelInfo& info() const override { return info_; }
    Result<void> load() override { loaded_ = true; return Ok(); }
    Result<void> unload() override { loaded_ = false; return Ok(); }
    bool is_loaded() const override { return loaded_; }
    int vram_usage_mb() const override { return 0; }
    int n_slots() const override { return 1; }
    int n_free_slots() const override { return busy_ ? 0 : 1; }
    Result<int> acquire_slot() override {
        if (busy_.exchange(true)) return foundation::Err<int>(ErrorCode::Unavailable, "busy");
        return Ok(0);
    }
    Result<void> release_slot(int) override { busy_ = false; return Ok(); }
    bool slot_busy(int) const override { return busy_; }

    Result<model::InferenceResult> predict(int, const model::InferenceRequest&) override {
        return answer(nullptr);
    }
    Result<model::InferenceResult> predict_cancellable(int, const model::InferenceRequest&,
                                                       const std::atomic<bool>* cancel) override {
        return answer(cancel);
    }
    Result<model::InferenceResult> predict_stream(int, const model::InferenceRequest&,
                                                  const TokenCallback& callback,
                                                  const std::atomic<bool>* cancel) override {
        model::InferenceDelta delta;
        delta.content = "Hello";
        if (!callback(delta)) return Ok(model::InferenceResult{});
        return answer(cancel);
    }
    Result<void> validate_speech_request(const model::SpeechRequest&) override { return Ok(); }
    Result<model::AudioResult> synthesize(
        int, const model::SpeechRequest& request,
        const std::function<bool(const std::byte*, std::size_t)>& stream) override {
        model::AudioResult result;
        result.content_type = request.format == "wav" ? "audio/wav" : "audio/mpeg";
        const std::vector<std::byte> chunk(100000, std::byte{0x41});
        for (int index = 0; index < 3 && request.format != "wav"; ++index) stream(chunk.data(), chunk.size());
        if (request.format == "wav") result.bytes = chunk;
        return Ok(std::move(result));
    }
    Result<model::TranscriptionResult> transcribe(int, const model::TranscriptionRequest& request,
                                                  const std::function<bool(int)>&) override {
        activity_.audio_samples = request.pcm.size();
        model::TranscriptionResult result;
        result.text = "spoken text";
        return Ok(std::move(result));
    }

private:
    Result<model::InferenceResult> answer(const std::atomic<bool>* cancel) {
        const auto cancelled = [cancel] { return cancel && cancel->load(); };
        ++activity_.running;
        while (activity_.hold && !cancelled()) std::this_thread::sleep_for(2ms);
        --activity_.running;
        if (cancelled()) {
            ++activity_.cancelled;
            return foundation::Err<model::InferenceResult>(ErrorCode::Cancelled, "cancelled");
        }
        ++activity_.finished;
        model::InferenceResult result;
        result.text = "Hello";
        result.prompt_tokens = 1000;
        result.completion_tokens = 1;
        result.duration_ms = 60000.0f;
        result.first_token_duration_ms = 5000.0f;
        result.finish_reason = "stop";
        return Ok(std::move(result));
    }

    model::ModelInfo info_;
    Activity& activity_;
    std::atomic<bool> loaded_{false};
    std::atomic<bool> busy_{false};
};

/// Finds an unused port. The probe must run once, because an idle server keeps its socket open.
int free_port() {
    httplib::Server probe;
    const int port = probe.bind_to_any_port("127.0.0.1");
    std::thread thread([&probe] { probe.listen_after_bind(); });
    probe.wait_until_ready();
    probe.stop();
    thread.join();
    return port;
}

bool eventually(const std::function<bool()>& condition, std::chrono::milliseconds limit = 8s) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!condition()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(10ms);
    }
    return true;
}

/// One gateway with mocked models: the public server, the mesh and its listener.
struct Machine {
    Machine(const std::string& name, const std::vector<std::string>& models, std::vector<std::string> peers,
            const std::string& key = secret)
        : mesh_port(free_port()) {
        registry.register_factory("mock", [this](const model::ModelInfo& info) -> std::unique_ptr<model::IBackend> {
            return std::make_unique<MeshBackend>(info, activity);
        });
        for (const std::string& model_name : models) {
            model::ModelInfo info;
            info.name = model_name;
            info.runtime = "mock";
            info.compute = model::ModelCompute::Cpu;
            info.vram_required_mb = 0;
            info.n_slots = 1;
            if (model_name == "voice") info.capabilities = {"audio_speech"};
            if (model_name == "ears") info.capabilities = {"audio_transcription"};
            if (model_name == "voice" || model_name == "ears") info.modality = info.capabilities.front();
            registry.register_model(info);
        }
        for (const std::string& model_name : models) REQUIRE(coordinator.load(model_name));
        GatewayDeps deps{coordinator, "10"};
        deps.metrics = &metrics;
        deps.swap_tracker = &swaps;
        deps.public_data_plane_access = true;
        MeshHost host;
        host.version = version;
        host.stopping = [this] { return stopping.load(); };
        host.draining = [this] { return draining.load(); };
        host.gpu = [] { return observability::GpuStats{}; };
        host.track_response = [] { return std::make_shared<int>(0); };
        mesh = std::make_unique<Mesh>(
            MeshConfig{name, key, "127.0.0.1:" + std::to_string(mesh_port), std::move(peers)}, std::move(host), deps);
        public_deps = std::make_unique<GatewayDeps>(deps);
        public_deps->peer_models = [this] { return mesh->peer_models(); };
        register_inference_routes(server, [this](httplib::Server::Handler handler) -> httplib::Server::Handler {
            return [this, handler](const httplib::Request& req, httplib::Response& resp) {
                resp.set_header("X-Request-Id", "test-request");
                if (!mesh->relay(req, resp)) handler(req, resp);
            };
        }, *public_deps, nullptr);
        server.Get("/v1/models", [this](const httplib::Request& req, httplib::Response& resp) {
            handle_models(req, resp, *public_deps);
        });
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        mesh->start([](httplib::Server::Handler handler) { return handler; });
    }

    ~Machine() {
        activity.hold = false;
        server.stop();
        thread.join();
        mesh.reset();
    }

    std::string address() const { return "127.0.0.1:" + std::to_string(mesh_port); }

    httplib::Result post(const std::string& path, const nlohmann::json& body) const {
        httplib::Client client("127.0.0.1", port);
        client.set_read_timeout(20s);
        return client.Post(path, body.dump(), "application/json");
    }

    httplib::Result chat(const std::string& model_name, const std::string& text = "hello", bool stream = false) const {
        return post("/v1/chat/completions", {{"model", model_name},
                                             {"stream", stream},
                                             {"messages", {{{"role", "user"}, {"content", text}}}}});
    }

    std::string peer_state(std::size_t index = 0) const { return mesh->describe()["peers"][index]["state"]; }

    static inline std::string version{"1.8.0"};
    Activity activity;
    std::atomic<bool> stopping{false};
    std::atomic<bool> draining{false};
    int mesh_port;
    int port{0};
    model::ModelRegistry registry;
    model::BackendCoordinator coordinator{registry};
    observability::Metrics metrics;
    SwapTracker swaps;
    std::unique_ptr<GatewayDeps> public_deps;
    std::unique_ptr<Mesh> mesh;
    httplib::Server server;
    std::thread thread;
};

std::string error_code(const httplib::Result& result) {
    return nlohmann::json::parse(result->body)["error"]["code"];
}

std::string test_wav() {
    std::string wav = "RIFF....WAVEfmt ";
    const auto put = [&wav](std::uint32_t value, int bytes) {
        for (int index = 0; index < bytes; ++index) wav += static_cast<char>((value >> (8 * index)) & 0xff);
    };
    put(16, 4);
    put(1, 2);
    put(1, 2);
    put(16000, 4);
    put(32000, 4);
    put(2, 2);
    put(16, 2);
    wav += "data";
    put(16000, 4);
    for (int index = 0; index < 8000; ++index) put(static_cast<std::uint32_t>(index % 3000), 2);
    const std::uint32_t size = static_cast<std::uint32_t>(wav.size() - 8);
    for (int index = 0; index < 4; ++index) wav[4 + index] = static_cast<char>((size >> (8 * index)) & 0xff);
    return wav;
}

}

TEST_CASE("Mesh relays requests of every kind to the machine that has the model", "[mesh][relay]") {
    Machine rig("rig", {"chat", "voice", "ears"}, {});
    Machine desk("desk", {"local"}, {rig.address()});
    REQUIRE(eventually([&] { return desk.peer_state() == "ready"; }));

    const httplib::Result answer = desk.chat("chat", std::string(5000, 'x'));
    REQUIRE(answer);
    CHECK(answer->status == 200);
    CHECK(nlohmann::json::parse(answer->body)["choices"][0]["message"]["content"] == "Hello");
    CHECK(nlohmann::json::parse(answer->body)["model"] == "chat");
    CHECK(answer->get_header_value("X-Request-Id") == "test-request");
    CHECK(desk.metrics.total_requests() == 0);
    CHECK(rig.metrics.total_requests() == 1);

    const httplib::Result stream = desk.chat("chat", "hello", true);
    REQUIRE(stream);
    CHECK(stream->get_header_value("Content-Type") == "text/event-stream");
    CHECK(stream->body.find("\"content\":\"Hello\"") != std::string::npos);
    CHECK(stream->body.ends_with("data: [DONE]\n\n"));

    const httplib::Result responses = desk.post("/v1/responses", {{"model", "chat"}, {"input", "hi"}, {"stream", true}});
    REQUIRE(responses);
    CHECK(responses->body.find("event: response.completed") != std::string::npos);

    const httplib::Result wav = desk.post("/v1/audio/speech", {{"model", "voice"}, {"input", "hi"}, {"voice", "default"},
                                                               {"response_format", "wav"}});
    REQUIRE(wav);
    CHECK(wav->body.size() == 100000);
    CHECK(wav->get_header_value("Content-Type") == "audio/wav");
    CHECK_FALSE(wav->has_header("X-InferDeck-Job-Id"));
    const httplib::Result mp3 = desk.post("/v1/audio/speech", {{"model", "voice"}, {"input", "hi"}, {"voice", "default"}});
    REQUIRE(mp3);
    CHECK(mp3->body.size() == 300000);

    httplib::Client client("127.0.0.1", desk.port);
    const httplib::Result text = client.Post("/v1/audio/transcriptions",
        httplib::UploadFormDataItems{{"file", test_wav(), "clip.wav", "audio/wav"}, {"model", "ears", "", ""}});
    REQUIRE(text);
    CHECK(text->status == 200);
    CHECK(nlohmann::json::parse(text->body)["text"] == "spoken text");
    CHECK(rig.activity.audio_samples == 8000);

    const httplib::Result models = client.Get("/v1/models");
    REQUIRE(models);
    CHECK(models->body.find("\"ears\"") != std::string::npos);
    const httplib::Result bad = desk.post("/v1/chat/completions", {{"model", "chat"}, {"messages", 42}});
    REQUIRE(bad);
    CHECK(bad->status == 400);
    const httplib::Result unknown = desk.chat("nothing");
    REQUIRE(unknown);
    CHECK(unknown->status == 404);
}

TEST_CASE("Mesh uses a peer only while this machine is busy", "[mesh][relay]") {
    Machine rig("rig", {"chat"}, {});
    Machine desk("desk", {"chat"}, {rig.address()});
    REQUIRE(eventually([&] { return desk.peer_state() == "ready"; }));
    REQUIRE(desk.chat("chat"));
    CHECK(desk.activity.finished == 1);
    CHECK(rig.activity.finished == 0);

    desk.activity.hold = true;
    std::thread running([&] { (void)desk.chat("chat"); });
    REQUIRE(eventually([&] { return desk.activity.running == 1; }));
    const httplib::Result relayed = desk.chat("chat");
    REQUIRE(relayed);
    CHECK(relayed->status == 200);
    CHECK(rig.activity.finished == 1);

    // Both machines are busy, but the peer's last status still says that it is free.
    rig.activity.hold = true;
    std::thread first([&] { (void)desk.chat("chat"); });
    REQUIRE(eventually([&] { return rig.activity.running == 1; }));
    std::thread second([&] { (void)desk.chat("chat"); });
    CHECK(eventually([&] { return desk.coordinator.queued_request_count() == 1; }));
    desk.activity.hold = false;
    rig.activity.hold = false;
    running.join();
    first.join();
    second.join();
    CHECK(desk.activity.finished == 3);
    CHECK(rig.activity.finished == 2);
}

TEST_CASE("A conversation returns to the machine that holds its prompt cache", "[mesh][relay]") {
    Machine rig("rig", {"chat"}, {});
    Machine desk("desk", {"chat"}, {rig.address()});
    REQUIRE(eventually([&] { return desk.peer_state() == "ready"; }));
    REQUIRE(desk.chat("chat"));
    nlohmann::json body = {{"model", "chat"},
                           {"messages", {{{"role", "user"}, {"content", std::string(32000, 'x')}}}}};
    desk.activity.hold = true;
    std::thread running([&] { (void)desk.chat("chat"); });
    REQUIRE(eventually([&] { return desk.activity.running == 1; }));
    REQUIRE(desk.post("/v1/chat/completions", body));
    CHECK(rig.activity.finished == 1);
    desk.activity.hold = false;
    running.join();

    body["messages"].push_back({{"role", "assistant"}, {"content", "Hello"}});
    body["messages"].push_back({{"role", "user"}, {"content", "and now?"}});
    REQUIRE(desk.post("/v1/chat/completions", body));
    CHECK(rig.activity.finished == 2);
    REQUIRE(desk.chat("chat"));
    CHECK(rig.activity.finished == 2);
}

TEST_CASE("Mesh compares files and the settings that change the answers", "[mesh][security]") {
    model::ModelRegistry registry;
    const auto add = [&registry](const std::string& name, std::map<std::string, std::string> artifacts) {
        model::ModelInfo info;
        info.name = name;
        info.runtime = "sherpa_onnx";
        info.artifacts = std::move(artifacts);
        registry.register_model(info);
    };
    add("cpu", {{"engine", "vits"}, {"provider", "cpu"}, {"num_threads", "4"}});
    add("fast", {{"engine", "vits"}, {"provider", "cuda"}, {"num_threads", "8"}});
    add("other", {{"engine", "kokoro"}, {"provider", "cpu"}});
    add("missing", {{"model", (std::filesystem::temp_directory_path() / "no-such-model.onnx").string()}});
    model::BackendCoordinator coordinator{registry};
    MeshHost host;
    host.stopping = host.draining = [] { return false; };
    host.gpu = [] { return observability::GpuStats{}; };
    Mesh mesh(MeshConfig{"one", secret, "", {}}, host, GatewayDeps{coordinator, "10"});
    mesh.start([](httplib::Server::Handler handler) { return handler; });
    const auto file_id = [&mesh](const std::string& name) { return mesh.local_status(name).models.at(0).file_id; };
    for (const char* name : {"cpu", "fast", "other"}) {
        CAPTURE(name);
        REQUIRE(eventually([&] { return !file_id(name).empty(); }));
    }
    CHECK(file_id("cpu") == file_id("fast"));
    CHECK(file_id("cpu") != file_id("other"));
    CHECK(file_id("missing").empty());
}

TEST_CASE("A burst does not pile up on one peer", "[mesh][relay]") {
    Machine rig("rig", {"chat"}, {});
    Machine desk("desk", {"chat"}, {rig.address()});
    REQUIRE(eventually([&] { return desk.peer_state() == "ready"; }));
    REQUIRE(desk.chat("chat"));
    desk.activity.hold = true;
    rig.activity.hold = true;
    std::atomic<int> succeeded{0};
    std::vector<std::thread> clients;
    for (int index = 0; index < 8; ++index) {
        clients.emplace_back([&] {
            const httplib::Result result = desk.chat("chat");
            if (result && result->status == 200) ++succeeded;
        });
    }
    CHECK(eventually([&] {
        return desk.activity.running == 1 && rig.activity.running == 1 &&
            desk.coordinator.queued_request_count() + rig.coordinator.queued_request_count() == 6;
    }));
    CHECK(rig.coordinator.queued_request_count() <= 4);
    desk.activity.hold = false;
    rig.activity.hold = false;
    for (std::thread& client : clients) client.join();
    CHECK(succeeded == 8);
    CHECK(desk.activity.finished + rig.activity.finished == 9);
}

TEST_CASE("A client that leaves frees the peer", "[mesh][relay]") {
    Machine rig("rig", {"chat"}, {});
    Machine desk("desk", {}, {rig.address()});
    REQUIRE(eventually([&] { return desk.peer_state() == "ready"; }));
    rig.activity.hold = true;
    for (const bool stream : {false, true}) {
        CAPTURE(stream);
        const int cancelled = rig.activity.cancelled;
        httplib::Client client("127.0.0.1", desk.port);
        const nlohmann::json body = {{"model", "chat"}, {"stream", stream},
                                     {"messages", {{{"role", "user"}, {"content", "hello"}}}}};
        std::thread caller([&] { (void)client.Post("/v1/chat/completions", body.dump(), "application/json"); });
        CHECK(eventually([&] { return rig.activity.running == 1; }));
        client.stop();
        caller.join();
        CHECK(eventually([&] { return rig.activity.cancelled == cancelled + 1; }));
        CHECK(eventually([&] { return rig.coordinator.active_request_count() == 0; }));
    }
}

/// A peer that reports an idle model and breaks the connection in the middle of every answer.
struct BrokenPeer {
    explicit BrokenPeer(const std::string& file_id) {
        MeshStatus status;
        status.version = Machine::version;
        status.instance = "broken";
        status.name = "broken";
        status.accepting = true;
        MeshModel model;
        model.name = "chat";
        model.file_id = file_id;
        model.context = 1 << 30;
        model.capabilities = {"chat_completions", "responses"};
        model.usable = true;
        model.loaded = true;
        model.free_slots = 1;
        model.wait_ms = 0.0;
        status.models.push_back(model);
        server = make_mesh_server(secret);
        server->Get("/api/inferdeck/v1/mesh/status",
                    [text = serialize_mesh_status(status)](const httplib::Request&, httplib::Response& resp) {
            resp.set_content(text, "application/json");
        });
        const auto stream = [this](const httplib::Request& req, httplib::Response& resp) {
            ++requests;
            const bool events = req.body.find("\"stream\":true") != std::string::npos;
            if (!events) {
                resp.set_content_provider(1000, "application/json",
                                          [](std::size_t, std::size_t, httplib::DataSink&) { return false; });
                return;
            }
            resp.set_chunked_content_provider("text/event-stream", [sent = false](std::size_t,
                                                                                  httplib::DataSink& sink) mutable {
                const std::string text = "data: {\"part\":1,\"sequence_number\":7}\n\ndata: {\"cut";
                if (sent) {
                    // Long enough for the start of the stream to reach the client on a busy computer.
                    std::this_thread::sleep_for(500ms);
                    return false;
                }
                sent = true;
                return sink.write(text.data(), text.size());
            });
        };
        server->Post("/v1/chat/completions", stream);
        server->Post("/v1/responses", stream);
        port = server->bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server->listen_after_bind(); });
    }
    ~BrokenPeer() {
        server->stop();
        thread.join();
    }

    std::atomic<int> requests{0};
    int port{0};
    std::unique_ptr<httplib::Server> server;
    std::thread thread;
};

TEST_CASE("A peer that disappears during a stream ends it with an error event", "[mesh][failure]") {
    BrokenPeer peer("");
    Machine desk("desk", {}, {"127.0.0.1:" + std::to_string(peer.port)});
    REQUIRE(eventually([&] { return desk.peer_state() == "ready"; }));

    const httplib::Result chat = desk.chat("chat", "hello", true);
    REQUIRE(chat);
    CHECK(chat->body.starts_with("data: {\"part\":1,\"sequence_number\":7}\n\ndata: {\"error\":"));
    CHECK(chat->body.find("mesh_peer_lost") != std::string::npos);
    CHECK(chat->body.find("cut") == std::string::npos);
    CHECK(chat->body.ends_with("data: [DONE]\n\n"));

    const httplib::Result responses =
        desk.post("/v1/responses", {{"model", "chat"}, {"input", "hi"}, {"stream", true}});
    REQUIRE(responses);
    CHECK(responses->body.find("event: error\n") != std::string::npos);
    CHECK(responses->body.find("\"sequence_number\":8") != std::string::npos);
    CHECK(responses->body.find("[DONE]") == std::string::npos);
    CHECK(peer.requests == 2);

    const httplib::Result whole = desk.chat("chat");
    REQUIRE(whole);
    CHECK(whole->status == 503);
    CHECK(error_code(whole) == "mesh_peer_lost");
    CHECK(peer.requests == 3);
}

TEST_CASE("A request whose peer disappears before the answer runs once here", "[mesh][failure]") {
    Machine probe("probe", {"chat"}, {});
    std::string file_id;
    REQUIRE(eventually([&] {
        file_id = probe.mesh->local_status("chat").models.at(0).file_id;
        return !file_id.empty();
    }));
    BrokenPeer peer(file_id);
    Machine desk("desk", {"chat"}, {"127.0.0.1:" + std::to_string(peer.port)});
    REQUIRE(eventually([&] { return desk.peer_state() == "ready"; }));
    REQUIRE(desk.chat("chat"));
    desk.activity.hold = true;
    std::thread running([&] { (void)desk.chat("chat"); });
    REQUIRE(eventually([&] { return desk.activity.running == 1; }));
    httplib::Result result;
    std::thread caller([&] { result = desk.chat("chat"); });
    CHECK(eventually([&] { return desk.coordinator.queued_request_count() == 1; }));
    desk.activity.hold = false;
    caller.join();
    running.join();
    REQUIRE(result);
    CHECK(result->status == 200);
    CHECK(peer.requests == 1);
    CHECK(desk.activity.finished == 3);
}

TEST_CASE("A model whose machine went away is reported as unavailable", "[mesh][failure]") {
    auto rig = std::make_unique<Machine>("rig", std::vector<std::string>{"chat"}, std::vector<std::string>{});
    Machine desk("desk", {"other"}, {rig->address()});
    REQUIRE(eventually([&] { return desk.peer_state() == "ready"; }));
    rig.reset();
    const httplib::Result known = desk.chat("chat");
    REQUIRE(known);
    CHECK(known->status == 503);
    CHECK(error_code(known) == "mesh_peer_unavailable");
    CHECK(known->has_header("Retry-After"));
    const httplib::Result unknown = desk.chat("nothing");
    REQUIRE(unknown);
    CHECK(unknown->status == 404);
    REQUIRE(desk.chat("other"));
}

TEST_CASE("Mesh falls back to this machine when a peer is gone", "[mesh][failure]") {
    auto rig = std::make_unique<Machine>("rig", std::vector<std::string>{"chat"}, std::vector<std::string>{});
    Machine desk("desk", {"chat"}, {rig->address()});
    REQUIRE(eventually([&] { return desk.peer_state() == "ready"; }));
    REQUIRE(desk.chat("chat"));
    desk.activity.hold = true;
    std::thread running([&] { (void)desk.chat("chat"); });
    REQUIRE(eventually([&] { return desk.activity.running == 1; }));
    rig.reset();
    httplib::Result result;
    std::thread caller([&] { result = desk.chat("chat"); });
    CHECK(eventually([&] { return desk.coordinator.queued_request_count() == 1; }));
    desk.activity.hold = false;
    caller.join();
    running.join();
    REQUIRE(result);
    CHECK(result->status == 200);
}

TEST_CASE("A draining peer gets no new requests", "[mesh][failure]") {
    Machine rig("rig", {"chat"}, {});
    Machine desk("desk", {}, {rig.address()});
    REQUIRE(eventually([&] { return desk.peer_state() == "ready"; }));
    rig.draining = true;
    const httplib::Result result = desk.chat("chat");
    REQUIRE(result);
    CHECK(result->status == 503);
    CHECK(error_code(result) == "mesh_peer_unavailable");
    CHECK(rig.activity.finished == 0);
    CHECK(eventually([&] { return desk.peer_state() == "draining"; }));
}

TEST_CASE("Mesh accepts only machines that know the secret", "[mesh][security]") {
    Machine rig("rig", {"chat"}, {});
    Machine stranger("stranger", {}, {rig.address()}, std::string(64, 'b'));
    REQUIRE(eventually([&] { return !stranger.mesh->describe()["peers"][0]["error"].get<std::string>().empty(); }));
    CHECK(stranger.peer_state() == "offline");

    httplib::Client plain("127.0.0.1", rig.mesh_port);
    plain.set_read_timeout(2s);
    CHECK_FALSE(plain.Get("/api/inferdeck/v1/mesh/status"));
    httplib::SSLClient certificate("127.0.0.1", rig.mesh_port);
    certificate.enable_server_certificate_verification(false);
    CHECK_FALSE(certificate.Get("/api/inferdeck/v1/mesh/status"));

    const std::unique_ptr<httplib::SSLClient> peer = make_mesh_client(rig.address(), secret);
    REQUIRE(peer);
    const httplib::Result status = peer->Get("/api/inferdeck/v1/mesh/status");
    REQUIRE(status);
    CHECK(status->status == 200);
    CHECK(status->body.find(secret) == std::string::npos);
    const httplib::Result control = peer->Get("/api/inferdeck/v1/status");
    REQUIRE(control);
    CHECK(control->status == 404);
}

TEST_CASE("Mesh ignores its own address and headers on the public port", "[mesh][security]") {
    Machine rig("rig", {"chat"}, {});
    const std::string own = "127.0.0.1:" + std::to_string(free_port());
    model::ModelRegistry registry;
    model::BackendCoordinator coordinator{registry};
    const GatewayDeps deps{coordinator, "10"};
    MeshHost host;
    host.version = "1.8.0";
    host.stopping = host.draining = [] { return false; };
    host.gpu = [] { return observability::GpuStats{}; };
    host.track_response = [] { return std::make_shared<int>(0); };
    Mesh self(MeshConfig{"self", secret, own, {own}}, host, deps);
    self.start([](httplib::Server::Handler handler) { return handler; });
    CHECK(eventually([&] { return self.describe()["peers"][0]["state"] == "self"; }));

    httplib::Client client("127.0.0.1", rig.port);
    const httplib::Result result = client.Post(
        "/v1/chat/completions", {{"X-InferDeck-Mesh-Model", "chat"}, {"X-InferDeck-Mesh-Priority", "100"}},
        R"({"model":"nothing","messages":[{"role":"user","content":"hi"}]})", "application/json");
    REQUIRE(result);
    CHECK(result->status == 404);
}
