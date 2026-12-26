#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "gateway/mesh_choice.hpp"
#include "gateway/mesh_conversations.hpp"
#include "gateway/mesh_tls.hpp"

using namespace inferdeck::gateway;

namespace {

MeshModel idle_model() {
    MeshModel model;
    model.name = "m";
    model.file_id = "llama_cpp-1-a";
    model.context = 8192;
    model.capabilities = {"chat_completions"};
    model.usable = true;
    model.loaded = true;
    model.slots = 2;
    model.free_slots = 2;
    model.wait_ms = 0.0;
    model.load_ms = 20000.0;
    model.request_ms = 9000.0;
    model.prompt_ms_per_token = 1.0;
    model.output_ms_per_token = 20.0;
    return model;
}

MeshModel busy_model(double wait_ms) {
    MeshModel model = idle_model();
    model.free_slots = 0;
    model.wait_ms = wait_ms;
    return model;
}

MeshRequest chat_request(double prompt_tokens = 1000.0) {
    return {"m", "chat_completions", false, true, prompt_tokens, 100.0};
}

MeshStatus ready_status(MeshModel model) {
    MeshStatus status;
    status.version = "1.8.2";
    status.instance = "peer";
    status.name = "rig";
    status.accepting = true;
    status.models = {std::move(model)};
    return status;
}

}

TEST_CASE("Mesh keeps a request on an idle machine", "[mesh][choice]") {
    const MeshModel local = idle_model();
    MeshModel fast = idle_model();
    fast.output_ms_per_token = 1.0;
    CHECK(choose_mesh_peers(chat_request(), &local, 0.0, {{0, &fast, 1.0, 0.0}}).empty());
}

TEST_CASE("Mesh sends a waiting request to an idle peer", "[mesh][choice]") {
    const MeshModel local = busy_model(9000.0);
    const MeshModel peer = idle_model();
    const std::vector<MeshChoice> choices = choose_mesh_peers(chat_request(), &local, 0.0, {{3, &peer, 5.0, 0.0}});
    REQUIRE(choices.size() == 1);
    CHECK(choices[0].peer == 3);
    CHECK(choices[0].finish_ms == Catch::Approx(3005.0));
    // Here 12000 ms, less 20 percent, less 3005 ms of transfer and work on the peer.
    REQUIRE(choices[0].max_wait_ms);
    CHECK(*choices[0].max_wait_ms == Catch::Approx(6595.0));
}

TEST_CASE("Mesh ignores a small gain", "[mesh][choice]") {
    const MeshModel local = busy_model(900.0);
    const MeshModel peer = idle_model();
    CHECK(choose_mesh_peers(chat_request(), &local, 0.0, {{0, &peer, 1.0, 0.0}}).empty());
}

TEST_CASE("Mesh prefers a loaded peer over loading here", "[mesh][choice]") {
    MeshModel local = idle_model();
    local.loaded = false;
    local.free_slots = 0;
    const MeshModel peer = idle_model();
    CHECK(choose_mesh_peers(chat_request(), &local, 0.0, {{0, &peer, 1.0, 0.0}}).size() == 1);
    MeshModel evicting = local;
    evicting.wait_ms = 30000.0;
    CHECK(choose_mesh_peers(chat_request(), &local, 0.0, {{0, &evicting, 1.0, 0.0}}).empty());
    CHECK(choose_mesh_peers(chat_request(), &evicting, 0.0, {{0, &local, 1.0, 0.0}}).size() == 1);
}

TEST_CASE("Unknown speeds in a mesh favour neither machine", "[mesh][choice]") {
    MeshModel local = busy_model(500.0);
    MeshModel peer = idle_model();
    peer.prompt_ms_per_token.reset();
    peer.output_ms_per_token.reset();
    CHECK(choose_mesh_peers(chat_request(), &local, 0.0, {{0, &peer, 0.0, 0.0}}).empty());
    local.wait_ms = 9000.0;
    const std::vector<MeshChoice> choices = choose_mesh_peers(chat_request(), &local, 0.0, {{0, &peer, 0.0, 0.0}});
    REQUIRE(choices.size() == 1);
    CHECK(choices[0].finish_ms == Catch::Approx(3000.0));
}

TEST_CASE("Mesh uses a peer with an unknown wait only for a model this machine cannot run", "[mesh][choice]") {
    const MeshModel local = busy_model(90000.0);
    MeshModel peer = busy_model(0.0);
    peer.wait_ms.reset();
    CHECK(choose_mesh_peers(chat_request(), &local, 0.0, {{0, &peer, 0.0, 0.0}}).empty());
    const std::vector<MeshChoice> choices = choose_mesh_peers(chat_request(), nullptr, 0.0, {{0, &peer, 0.0, 0.0}});
    REQUIRE(choices.size() == 1);
    CHECK_FALSE(choices[0].max_wait_ms);
}

TEST_CASE("A long conversation stays where its prompt cache is", "[mesh][choice]") {
    const MeshModel busy = busy_model(5000.0);
    const MeshModel idle = idle_model();
    const MeshRequest request = chat_request(40000.0);
    CHECK(choose_mesh_peers(request, &busy, 39000.0, {{0, &idle, 1.0, 0.0}}).empty());
    CHECK(choose_mesh_peers(request, &idle, 0.0, {{0, &busy, 1.0, 39000.0}}).size() == 1);
    CHECK(choose_mesh_peers(chat_request(100.0), &idle, 0.0, {{0, &busy, 1.0, 90.0}}).empty());
}

TEST_CASE("Mesh orders several peers and limits the wait on each", "[mesh][choice]") {
    const MeshModel first = busy_model(1000.0);
    const MeshModel second = busy_model(4000.0);
    const std::vector<MeshChoice> choices =
        choose_mesh_peers(chat_request(), nullptr, 0.0, {{0, &second, 0.0, 0.0}, {1, &first, 0.0, 0.0}});
    REQUIRE(choices.size() == 2);
    CHECK(choices[0].peer == 1);
    REQUIRE(choices[0].max_wait_ms);
    CHECK(*choices[0].max_wait_ms == Catch::Approx(5000.0));
    CHECK_FALSE(choices[1].max_wait_ms);
}

TEST_CASE("Mesh checks that a peer can stand in for this machine", "[mesh][choice]") {
    const MeshModel local = idle_model();
    const MeshRequest request = chat_request();
    const auto eligible = [&](const MeshStatus& peer, const MeshModel* here) {
        return eligible_mesh_model(request, peer, "1.8.0", here) != nullptr;
    };
    const MeshStatus ready = ready_status(idle_model());
    CHECK(eligible(ready, &local));
    CHECK(eligible(ready, nullptr));

    MeshStatus peer = ready;
    peer.version = "1.9.0";
    CHECK_FALSE(eligible(peer, &local));
    peer = ready;
    peer.protocol = mesh_protocol + 1;
    CHECK_FALSE(eligible(peer, &local));
    peer = ready;
    peer.accepting = false;
    CHECK_FALSE(eligible(peer, &local));
    peer = ready;
    peer.models[0].usable = false;
    CHECK_FALSE(eligible(peer, nullptr));
    peer = ready;
    peer.models[0].file_id = "llama_cpp-1-b";
    CHECK_FALSE(eligible(peer, &local));
    CHECK(eligible(peer, nullptr));
    peer = ready;
    peer.models[0].context = 4096;
    CHECK_FALSE(eligible(peer, &local));
    peer = ready;
    peer.models[0].capabilities.clear();
    CHECK_FALSE(eligible(peer, &local));

    MeshModel unread = local;
    unread.file_id.clear();
    CHECK_FALSE(eligible(ready, &unread));
    MeshModel seeing = local;
    seeing.vision = true;
    CHECK_FALSE(eligible(ready, &seeing));

    MeshRequest compatible = request;
    compatible.compatibility = true;
    CHECK(eligible_mesh_model(compatible, ready, "1.8.0", &local) == nullptr);
}

TEST_CASE("Mesh status survives the round trip and rejects bad input", "[mesh][choice]") {
    MeshStatus status = ready_status(busy_model(1.0));
    status.models[0].wait_ms.reset();
    status.devices = {{"RX 7900 XTX", 24560, 3100}, {"unknown", 0, std::nullopt}};
    const std::optional<MeshStatus> parsed = parse_mesh_status(serialize_mesh_status(status));
    REQUIRE(parsed);
    CHECK(parsed->models[0].name == "m");
    CHECK_FALSE(parsed->models[0].wait_ms);
    CHECK(parsed->models[0].load_ms == 20000.0);
    CHECK(parsed->devices[0].vram_free_mb == 3100);
    CHECK_FALSE(parsed->devices[1].vram_free_mb);
    CHECK_FALSE(parse_mesh_status("{}"));
    CHECK_FALSE(parse_mesh_status("<html>"));
    CHECK_FALSE(parse_mesh_status(R"({"protocol":1,"version":2})"));
    CHECK(parse_mesh_status(R"({"protocol":9,"version":"9.0.0","instance":"i","name":"n"})"));
}

TEST_CASE("Mesh remembers where a conversation ran", "[mesh][conversation]") {
    const nlohmann::json first = {{"messages", {{{"role", "user"}, {"content", "What is a mesh?"}}}}};
    nlohmann::json second = first;
    second["messages"].push_back({{"role", "assistant"}, {"content", "Several machines."}});
    second["messages"].push_back({{"role", "user"}, {"content", "Thanks"}});
    nlohmann::json other = first;
    other["tools"] = {{{"type", "function"}}};

    MeshConversations conversations;
    const MeshConversations::clock::time_point now = MeshConversations::clock::now();
    const std::vector<MeshPrefix> prefixes = conversation_prefixes("m", first);
    REQUIRE(prefixes.size() == 1);
    conversations.remember(prefixes.back().hash, "rig", now);
    const MeshConversations::Match match = conversations.find(conversation_prefixes("m", second), now);
    CHECK(match.instance == "rig");
    CHECK(match.tokens == Catch::Approx(prefixes.back().tokens));
    CHECK(conversations.find(conversation_prefixes("other", second), now).instance.empty());
    CHECK(conversations.find(conversation_prefixes("m", other), now).instance.empty());
    CHECK(conversations.find(prefixes, now + std::chrono::minutes{31}).instance.empty());
    CHECK(estimate_tokens({{"url", "data:image/png;base64," + std::string(1000000, 'A')}}) == 1000.0);
}

TEST_CASE("Mesh addresses need a host and a port", "[mesh][address]") {
    CHECK(parse_mesh_address("192.0.2.20:11437") == std::pair<std::string, int>{"192.0.2.20", 11437});
    CHECK(parse_mesh_address("rig.lan:1") == std::pair<std::string, int>{"rig.lan", 1});
    CHECK(parse_mesh_address("[2001:db8::1]:11437") == std::pair<std::string, int>{"2001:db8::1", 11437});
    for (const char* address : {"", "rig", ":11437", "rig:", "rig:0", "rig:65536", "rig:1x", "2001:db8::1:11437",
                                "[]:11437"}) {
        CAPTURE(address);
        CHECK_FALSE(parse_mesh_address(address));
    }
}
