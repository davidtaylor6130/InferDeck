#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "foundation/sha256.hpp"
#include "gateway/model_store.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <iterator>
#include <optional>
#include <thread>

using namespace inferdeck;

namespace {

/// <summary>A resident model that loads and unloads without a runtime.</summary>
class ResidentModel final : public model::IModel {
public:
    explicit ResidentModel(model::ModelInfo info) : info_(std::move(info)) {}
    const model::ModelInfo& info() const noexcept override { return info_; }
    const model::ChatTemplateMeta& chat_template_meta() const noexcept override { return meta_; }
    foundation::Result<void> load() override { loaded_ = true; return foundation::Ok(); }
    foundation::Result<void> unload() override { loaded_ = false; return foundation::Ok(); }
    bool is_loaded() const noexcept override { return loaded_; }
    int vram_usage_mb() const noexcept override { return 0; }
    int n_slots() const noexcept override { return 1; }
    int n_free_slots() const noexcept override { return 1; }
    foundation::Result<int> acquire_slot() override { return foundation::Result<int>(0); }
    foundation::Result<void> release_slot(int) override { return foundation::Ok(); }
    bool slot_busy(int) const noexcept override { return false; }
    foundation::Result<model::InferenceResult> predict(int, const model::InferenceRequest&) override {
        return foundation::Err<model::InferenceResult>(foundation::ErrorCode::Internal, "not used");
    }

private:
    model::ModelInfo info_;
    model::ChatTemplateMeta meta_{};
    std::atomic<bool> loaded_{false};
};

void register_resident_runtime(model::ModelRegistry& registry) {
    registry.register_factory("llama_cpp", [](const model::ModelInfo& info) {
        return std::make_unique<ResidentModel>(info);
    });
}

std::filesystem::path offload_test_root() {
    static std::atomic<int> suffix{0};
    const auto root = std::filesystem::temp_directory_path() /
        ("inferdeck-offload-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
         "-" + std::to_string(suffix.fetch_add(1)));
    std::filesystem::create_directories(root / "models");
    std::filesystem::create_directories(root / "nas");
    return std::filesystem::canonical(root);
}

std::filesystem::path write_file(const std::filesystem::path& path, const std::string& content) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary | std::ios::trunc) << content;
    return path;
}

std::string read_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

std::filesystem::path remote_copy(const std::filesystem::path& nas, const std::string& filename) {
    for (const auto& entry : std::filesystem::recursive_directory_iterator(nas)) {
        if (entry.path().filename() == filename) return entry.path();
    }
    return {};
}

/// <summary>Returns the transfer as it was when first seen in that state, so a retry cannot change it.</summary>
std::optional<gateway::StoreTransfer> wait_for_state(const gateway::ModelStore& store, std::uint64_t id,
                                                     const std::string& state) {
    for (int attempt = 0; attempt < 500; ++attempt) {
        for (const gateway::StoreTransfer& transfer : store.transfers()) {
            if (transfer.id == id && transfer.state == state) return transfer;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    return std::nullopt;
}

std::filesystem::path nas_path(const std::filesystem::path& nas, const std::filesystem::path& local) {
    std::string drive = local.root_name().string();
    std::erase(drive, ':');
    return nas / drive / local.relative_path();
}

/// <summary>Bytes that differ every 4 MB, so a copy continued at the wrong place cannot pass.</summary>
std::string large_content() {
    std::string content(80 * 1024 * 1024, '\0');
    for (std::size_t index = 0; index < content.size(); ++index) {
        content[index] = static_cast<char>((index / 4096 + index) % 251);
    }
    return content;
}

model::ModelInfo offload_info(const std::string& name, const std::filesystem::path& gguf) {
    model::ModelInfo info;
    info.name = name;
    info.gguf_path = gguf.string();
    return info;
}

gateway::StoreTransfer wait_for_transfer(const gateway::ModelStore& store, std::uint64_t id) {
    for (int attempt = 0; attempt < 500; ++attempt) {
        for (const gateway::StoreTransfer& transfer : store.transfers()) {
            if (transfer.id == id && transfer.state != "queued" && transfer.state != "running" &&
                transfer.state != "waiting") {
                return transfer;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    return {};
}

}

#ifdef _WIN32
TEST_CASE("Offload and restore keep the model registered and the bytes identical", "[model-store][offload]") {
    const auto root = offload_test_root();
    const auto model = write_file(root / "models" / "model.gguf", "weights");
    model::ModelRegistry registry;
    model::BackendCoordinator coordinator(registry);
    registry.register_model(offload_info("m", model));
    {
        gateway::ModelStore store(root / "store", "", coordinator);
        store.set_offload_root(root / "nas");
        const auto offload = store.offload({"m"});
        REQUIRE(offload);
        const auto done = wait_for_transfer(store, *offload);
        REQUIRE(done.state == "completed");
        CHECK(done.bytes_done == done.bytes_total);
        CHECK_FALSE(std::filesystem::exists(model));
        CHECK(read_file(remote_copy(root / "nas", "model.gguf")) == "weights");
        CHECK(registry.has("m"));
        CHECK(store.is_offloaded("m"));
        const auto ledger = nlohmann::json::parse(read_file(root / "store" / "offloaded.json"));
        REQUIRE(ledger.size() == 1);
        CHECK(ledger.begin().value().at("size") == 7);

        const auto restore = store.restore({"m"});
        REQUIRE(restore);
        REQUIRE(wait_for_transfer(store, *restore).state == "completed");
        CHECK(read_file(model) == "weights");
        CHECK_FALSE(store.is_offloaded("m"));
        CHECK(std::filesystem::exists(remote_copy(root / "nas", "model.gguf")));

        write_file(remote_copy(root / "nas", "model.gguf").string() + ".partial", "stale");
        const auto again = store.offload({"m"});
        REQUIRE(again);
        REQUIRE(wait_for_transfer(store, *again).state == "completed");
        CHECK_FALSE(std::filesystem::exists(model));
    }
    std::filesystem::remove_all(root);
}

TEST_CASE("Offload never deletes a local file it cannot verify", "[model-store][offload]") {
    const auto root = offload_test_root();
    const auto model = write_file(root / "models" / "model.gguf", "weights");
    model::ModelRegistry registry;
    model::BackendCoordinator coordinator(registry);
    registry.register_model(offload_info("m", model));
    {
        gateway::ModelStore store(root / "store", "", coordinator);
        store.set_offload_root(root / "no-such-share");
        CHECK_FALSE(store.offload({"m"}));
        store.set_offload_root(root / "nas");

        const auto first = store.offload({"m"});
        REQUIRE(first);
        REQUIRE(wait_for_transfer(store, *first).state == "completed");
        const auto remote = remote_copy(root / "nas", "model.gguf");
        write_file(model, "changed");
        CHECK_FALSE(store.is_offloaded("m"));
        const auto second = store.offload({"m"});
        REQUIRE(second);
        CHECK(wait_for_transfer(store, *second).state == "failed");
        CHECK(read_file(model) == "changed");
        CHECK(read_file(remote) == "weights");

        std::filesystem::remove(remote);
        std::uint64_t third = 0;
        const foundation::Result<void> held = coordinator.run_while_unloaded({}, [&]() -> foundation::Result<void> {
            const auto started = store.offload({"m"});
            if (!started) return foundation::Err<void>(started.error().code, started.error().message);
            third = *started;
            for (int attempt = 0; attempt < 500; ++attempt) {
                const auto transfers = store.transfers();
                if (transfers.front().bytes_done == transfers.front().bytes_total) break;
                std::this_thread::sleep_for(std::chrono::milliseconds{10});
            }
            // Windows refuses the write while the store still has the file open to finish the copy.
            for (int attempt = 0; attempt < 500 && read_file(model) != "changed again"; ++attempt) {
                write_file(model, "changed again");
                std::this_thread::sleep_for(std::chrono::milliseconds{10});
            }
            return foundation::Ok();
        });
        REQUIRE(held);
        REQUIRE(third != 0);
        CHECK(wait_for_transfer(store, third).state == "failed");
        CHECK(read_file(model) == "changed again");
    }
    std::filesystem::remove_all(root);
}

TEST_CASE("Restore refuses a damaged NAS copy and leaves it alone", "[model-store][offload]") {
    const auto root = offload_test_root();
    const auto model = write_file(root / "models" / "model.gguf", "weights");
    model::ModelRegistry registry;
    model::BackendCoordinator coordinator(registry);
    registry.register_model(offload_info("m", model));
    {
        gateway::ModelStore store(root / "store", "", coordinator);
        store.set_offload_root(root / "nas");
        const auto offload = store.offload({"m"});
        REQUIRE(offload);
        REQUIRE(wait_for_transfer(store, *offload).state == "completed");
        const auto remote = remote_copy(root / "nas", "model.gguf");
        write_file(remote, "damaged");
        const auto restore = store.restore({"m"});
        REQUIRE(restore);
        CHECK(wait_for_transfer(store, *restore).state == "failed");
        CHECK_FALSE(std::filesystem::exists(model));
        CHECK_FALSE(std::filesystem::exists(model.string() + ".partial"));
        CHECK(read_file(remote) == "damaged");
        const auto gate = gateway::offload_load_gate(store, true);
        const std::size_t before = store.transfers().size();
        const auto refused = gate("m");
        REQUIRE(refused);
        CHECK(refused->code == "model_restore_failed");
        CHECK(store.transfers().size() == before);
        write_file(remote, "weights");
        const auto again = store.restore({"m"});
        REQUIRE(again);
        CHECK(wait_for_transfer(store, *again).state == "completed");
        CHECK(read_file(model) == "weights");
    }
    std::filesystem::remove_all(root);
}

TEST_CASE("Offload moves a model's own files only", "[model-store][offload]") {
    const auto root = offload_test_root();
    const auto models = root / "models";
    const auto first = write_file(models / "big-00001-of-00002.gguf", "one");
    const auto second = write_file(models / "big-00002-of-00002.gguf", "two");
    const auto mmproj = write_file(models / "mmproj.gguf", "projector");
    const auto draft = write_file(models / "draft.gguf", "draft");
    const auto chat_template = write_file(models / "chat.jinja", "template");
    const auto shared = write_file(models / "vae.gguf", "shared");
    const auto own = write_file(models / "dit.gguf", "dit");
    model::ModelRegistry registry;
    model::BackendCoordinator coordinator(registry);
    model::ModelInfo big = offload_info("big", first);
    big.mmproj_path = mmproj.string();
    big.draft_model_path = draft.string();
    big.chat_template_path = chat_template.string();
    big.artifacts = {{"backend", "vulkan"}, {"slots", "8"}, {"draft", draft.string()}};
    registry.register_model(big);
    for (const std::string name : {"turbo", "xl"}) {
        model::ModelInfo info;
        info.name = name;
        info.artifacts = {{"vae", shared.string()}};
        if (name == "xl") info.artifacts["dit"] = own.string();
        registry.register_model(info);
    }
    {
        gateway::ModelStore store(root / "store", "", coordinator);
        store.set_offload_root(root / "nas");
        const auto split = store.offload({"big"});
        REQUIRE(split);
        REQUIRE(wait_for_transfer(store, *split).state == "completed");
        CHECK_FALSE(std::filesystem::exists(first));
        CHECK_FALSE(std::filesystem::exists(second));
        CHECK_FALSE(std::filesystem::exists(mmproj));
        CHECK(std::filesystem::exists(draft));
        CHECK(std::filesystem::exists(chat_template));

        const auto alone = store.offload({"turbo"});
        REQUIRE_FALSE(alone);
        CHECK(alone.error().code == foundation::ErrorCode::AlreadyExists);
        CHECK(alone.error().message.find("xl") != std::string::npos);

        const auto unique = store.offload({"xl"});
        REQUIRE(unique);
        REQUIRE(wait_for_transfer(store, *unique).state == "completed");
        CHECK_FALSE(std::filesystem::exists(own));
        CHECK(std::filesystem::exists(shared));

        const auto last = store.offload({"turbo"});
        REQUIRE(last);
        REQUIRE(wait_for_transfer(store, *last).state == "completed");
        CHECK_FALSE(std::filesystem::exists(shared));

        write_file(first, "one");
        const auto restore = store.restore({"big"});
        REQUIRE(restore);
        const auto done = wait_for_transfer(store, *restore);
        REQUIRE(done.state == "completed");
        CHECK(done.bytes_total == 2 * (std::string("two").size() + std::string("projector").size()));
        CHECK(read_file(second) == "two");
    }
    std::filesystem::remove_all(root);
}

TEST_CASE("Shared files move when every model using them is chosen", "[model-store][offload]") {
    const auto root = offload_test_root();
    const auto shared = write_file(root / "models" / "model.gguf", "weights");
    model::ModelRegistry registry;
    model::BackendCoordinator coordinator(registry);
    registry.register_model(offload_info("deep", shared));
    registry.register_model(offload_info("fast", shared));
    {
        gateway::ModelStore store(root / "store", "", coordinator);
        store.set_offload_root(root / "nas");
        CHECK_FALSE(store.offload({"deep"}));
        const auto both = store.offload({"deep", "fast"});
        REQUIRE(both);
        REQUIRE(wait_for_transfer(store, *both).state == "completed");
        CHECK(store.is_offloaded("deep"));
        CHECK(store.is_offloaded("fast"));
    }
    std::filesystem::remove_all(root);
}

TEST_CASE("An interrupted copy continues from its partial and gives identical bytes", "[model-store][offload]") {
    const auto root = offload_test_root();
    const std::string content = large_content();
    const auto source = write_file(root / "models" / "model.gguf", content);
    const auto destination = root / "nas" / "model.gguf";
    const auto mode = GENERATE(gateway::CopyResume::FromSource, gateway::CopyResume::FromPartial);
    const auto hash = foundation::sha256_file(source);
    REQUIRE(hash);
    const std::string expected = mode == gateway::CopyResume::FromPartial ? *hash : std::string{};
    const auto cancelled = std::make_shared<std::atomic<bool>>(false);
    std::uint64_t first = 0;
    const auto interrupted = gateway::copy_verified(source, destination, expected, cancelled, [&](std::uint64_t bytes) {
        first += bytes;
        if (first >= 72 * 1024 * 1024) cancelled->store(true);
    }, mode);
    REQUIRE_FALSE(interrupted);
    CHECK(std::filesystem::file_size(destination.string() + ".partial") == 72 * 1024 * 1024);

    std::uint64_t copied = 0;
    std::uint64_t kept = 0;
    const auto finished = gateway::copy_verified(source, destination, expected, {},
        [&](std::uint64_t bytes) { copied += bytes; }, mode, [&](std::uint64_t bytes) { kept += bytes; });
    REQUIRE(finished);
    CHECK(kept == 8 * 1024 * 1024);
    // The 72 MB that were left, then the whole file read back.
    CHECK(copied == 72 * 1024 * 1024 + content.size());
    CHECK(read_file(destination) == content);
    CHECK_FALSE(std::filesystem::exists(destination.string() + ".partial"));
    std::filesystem::remove_all(root);
}

TEST_CASE("A corrupted partial is copied again from the start", "[model-store][offload]") {
    const auto root = offload_test_root();
    const std::string content = large_content();
    const auto source = write_file(root / "models" / "model.gguf", content);
    const auto destination = root / "nas" / "model.gguf";
    const auto mode = GENERATE(gateway::CopyResume::FromSource, gateway::CopyResume::FromPartial);
    std::string damaged = content.substr(0, 72 * 1024 * 1024);
    damaged[100] ^= 1;
    write_file(destination.string() + ".partial", damaged);
    const auto expected = foundation::sha256_file(source);
    REQUIRE(expected);
    std::uint64_t kept = 0;
    const auto finished = gateway::copy_verified(source, destination,
        mode == gateway::CopyResume::FromPartial ? *expected : std::string{}, {}, {}, mode,
        [&](std::uint64_t bytes) { kept += bytes; });
    REQUIRE(finished);
    CHECK(kept == 8 * 1024 * 1024);
    CHECK(*finished == *expected);
    CHECK(read_file(destination) == content);
    std::filesystem::remove_all(root);
}

TEST_CASE("Cancelling a transfer removes its partial copy", "[model-store][offload]") {
    const auto root = offload_test_root();
    const auto first = write_file(root / "models" / "first.gguf", "first");
    const auto second = write_file(root / "models" / "second.gguf", "second");
    model::ModelRegistry registry;
    model::BackendCoordinator coordinator(registry);
    registry.register_model(offload_info("first", first));
    registry.register_model(offload_info("second", second));
    {
        gateway::ModelStore store(root / "store", "", coordinator);
        store.set_offload_root(root / "nas");
        const auto partial = nas_path(root / "nas", second).string() + ".partial";
        std::uint64_t cancelled = 0;
        // The first transfer waits at its commit, so the second stays queued.
        const foundation::Result<void> held = coordinator.run_while_unloaded({}, [&]() -> foundation::Result<void> {
            REQUIRE(store.offload({"first"}));
            const auto queued = store.offload({"second"});
            REQUIRE(queued);
            cancelled = *queued;
            write_file(partial, "sec");
            return store.cancel_transfer(cancelled);
        });
        REQUIRE(held);
        CHECK(wait_for_transfer(store, cancelled).state == "cancelled");
        for (int attempt = 0; attempt < 500 && std::filesystem::exists(partial); ++attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        CHECK_FALSE(std::filesystem::exists(partial));
        CHECK(std::filesystem::exists(second));
    }
    std::filesystem::remove_all(root);
}

TEST_CASE("A loaded default model is moved and unloaded at the commit", "[model-store][offload]") {
    const auto root = offload_test_root();
    const auto model = write_file(root / "models" / "model.gguf", "weights");
    model::ModelRegistry registry;
    register_resident_runtime(registry);
    model::BackendCoordinator coordinator(registry);
    registry.register_model(offload_info("m", model));
    REQUIRE(coordinator.load("m"));
    {
        gateway::ModelStore store(root / "store", "", coordinator);
        store.set_offload_root(root / "nas");
        const auto entry = store.storage({"m"})["models"][0];
        CHECK(entry["loaded"] == true);
        CHECK(entry["isDefault"] == true);
        CHECK(entry["blockedReason"] == "");
        const auto offload = store.offload({"m"});
        REQUIRE(offload);
        REQUIRE(wait_for_transfer(store, *offload).state == "completed");
        CHECK_FALSE(coordinator.is_loaded("m"));
        CHECK_FALSE(std::filesystem::exists(model));
    }
    std::filesystem::remove_all(root);
}

TEST_CASE("A move that cannot finish leaves its loaded model in memory", "[model-store][offload]") {
    const auto root = offload_test_root();
    const auto model = write_file(root / "models" / "model.gguf", "weights");
    model::ModelRegistry registry;
    register_resident_runtime(registry);
    model::BackendCoordinator coordinator(registry);
    registry.register_model(offload_info("m", model));
    REQUIRE(coordinator.load("m"));
    {
        gateway::ModelStore store(root / "store", "", coordinator);
        store.set_retry_delay(std::chrono::milliseconds{20});
        store.set_offload_root(root / "nas");
        const auto slot = coordinator.acquire_slot("m");
        REQUIRE(slot);
        const auto offload = store.offload({"m"});
        REQUIRE(offload);
        REQUIRE(wait_for_state(store, *offload, "waiting"));
        CHECK_FALSE(store.offload_root_change_reason({}).empty());
        CHECK(store.offload_root_change_reason(root / "nas").empty());
        registry.register_model(offload_info("also-uses-it", model));
        REQUIRE(coordinator.release_slot("m", *slot));
        CHECK(wait_for_transfer(store, *offload).state != "running");
        CHECK(coordinator.is_loaded("m"));
        CHECK(std::filesystem::exists(model));
    }
    std::filesystem::remove_all(root);
}

TEST_CASE("Restoring a file that is gone from the NAS fails instead of waiting", "[model-store][offload]") {
    const auto root = offload_test_root();
    const auto model = write_file(root / "models" / "model.gguf", "weights");
    model::ModelRegistry registry;
    model::BackendCoordinator coordinator(registry);
    registry.register_model(offload_info("m", model));
    {
        gateway::ModelStore store(root / "store", "", coordinator);
        store.set_offload_root(root / "nas");
        const auto offload = store.offload({"m"});
        REQUIRE(offload);
        REQUIRE(wait_for_transfer(store, *offload).state == "completed");
        CHECK(store.any_offloaded());
        std::filesystem::remove(nas_path(root / "nas", model));
        const auto restore = store.restore({"m"});
        REQUIRE(restore);
        CHECK(wait_for_transfer(store, *restore).state == "failed");
        registry.unregister_model("m");
        CHECK_FALSE(store.any_offloaded());
    }
    std::filesystem::remove_all(root);
}

TEST_CASE("A busy model waits without blocking others and survives a rebuilt store", "[model-store][offload]") {
    const auto root = offload_test_root();
    const auto busy = write_file(root / "models" / "busy.gguf", "busy");
    const auto idle = write_file(root / "models" / "idle.gguf", "idle");
    model::ModelRegistry registry;
    register_resident_runtime(registry);
    model::BackendCoordinator coordinator(registry);
    registry.register_model(offload_info("busy", busy));
    registry.register_model(offload_info("idle", idle));
    REQUIRE(coordinator.load("busy"));
    const auto slot = coordinator.acquire_slot("busy");
    REQUIRE(slot);
    {
        gateway::ModelStore store(root / "store", "", coordinator);
        store.set_retry_delay(std::chrono::milliseconds{20});
        store.set_offload_root(root / "nas");
        const auto waiting = store.offload({"busy"});
        REQUIRE(waiting);
        REQUIRE(wait_for_state(store, *waiting, "waiting"));
        const auto other = store.offload({"idle"});
        REQUIRE(other);
        CHECK(wait_for_transfer(store, *other).state == "completed");
        CHECK(std::filesystem::exists(busy));
        CHECK(coordinator.is_loaded("busy"));
    }
    CHECK(nlohmann::json::parse(read_file(root / "store" / "transfers.json")).size() == 1);
    {
        gateway::ModelStore store(root / "store", "", coordinator);
        store.set_retry_delay(std::chrono::milliseconds{20});
        store.set_offload_root(root / "nas");
        REQUIRE(store.transfers().size() == 1);
        const std::uint64_t id = store.transfers().front().id;
        const auto retried = wait_for_state(store, id, "waiting");
        REQUIRE(retried);
        CHECK(retried->error == "waiting for running requests to finish");
        REQUIRE(coordinator.release_slot("busy", *slot));
        REQUIRE(wait_for_state(store, id, "completed"));
        CHECK_FALSE(std::filesystem::exists(busy));
        CHECK_FALSE(coordinator.is_loaded("busy"));
    }
    std::filesystem::remove_all(root);
}

TEST_CASE("Store models stay registered and protected while on the NAS", "[model-store][offload]") {
    const auto root = offload_test_root();
    const auto model = write_file(root / "store" / "owner" / "model.gguf", "weights");
    write_file(root / "store" / "installed.json",
               nlohmann::json{{"managed", {{"path", model.string()}, {"runtime", "llama_cpp"}}}}.dump());
    {
        model::ModelRegistry registry;
        model::BackendCoordinator coordinator(registry);
        gateway::ModelStore store(root / "store", "", coordinator);
        store.set_offload_root(root / "nas");
        const auto offload = store.offload({"managed"});
        REQUIRE(offload);
        REQUIRE(wait_for_transfer(store, *offload).state == "completed");
    }
    model::ModelRegistry registry;
    model::BackendCoordinator coordinator(registry);
    {
        gateway::ModelStore store(root / "store", "", coordinator);
        CHECK(registry.has("managed"));
        CHECK(store.is_offloaded("managed"));
        CHECK_FALSE(store.remove("managed"));
        CHECK_FALSE(store.archive("managed"));
        CHECK_FALSE(store.quantize("managed", "managed-q4", "q4_k_m"));
        const auto library = store.library();
        const auto entry = std::find_if(library.begin(), library.end(), [](const auto& item) {
            return item.value("name", "") == "managed";
        });
        REQUIRE(entry != library.end());
        CHECK(entry->value("size", 0) == 7);
        CHECK(entry->value("location", "") == "offloaded");
    }
    std::filesystem::remove_all(root);
}
#endif

TEST_CASE("Library lists radiance files and skips the archive", "[model-store][offload]") {
    const auto root = offload_test_root();
    write_file(root / "loose" / "model.rad", "radiance");
    write_file(root / "archive" / "old" / "old.gguf", "archived");
    model::ModelRegistry registry;
    model::BackendCoordinator coordinator(registry);
    {
        gateway::ModelStore store(root / "store", root / "archive", "", coordinator);
        const auto library = store.library();
        REQUIRE(library.size() == 1);
        CHECK(library[0].value("runtime", "") == "radiance");
    }
    std::filesystem::remove_all(root);
}

TEST_CASE("An unreachable archive or NAS folder does not stop the model store", "[model-store][offload]") {
    const auto root = offload_test_root();
    const auto blocker = write_file(root / "blocker", "file");
    model::ModelRegistry registry;
    model::BackendCoordinator coordinator(registry);
    CHECK_NOTHROW([&] {
        gateway::ModelStore store(root / "store", blocker / "archive", "", coordinator);
        store.set_offload_root(blocker / "nas");
        CHECK_FALSE(store.storage().value("reachable", true));
    }());
    std::filesystem::remove_all(root);
}
