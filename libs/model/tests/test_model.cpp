#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "model/backend_coordinator.hpp"
#include "model/gpu_name.hpp"
#include "model/imodel.hpp"
#include "model/model_registry.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <thread>
#include <utility>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace inferdeck::model;
using inferdeck::foundation::ErrorCode;
using inferdeck::foundation::Ok;
using inferdeck::foundation::Err;
using inferdeck::foundation::Result;

namespace {

struct CallRecord {
    std::string method;
    std::string detail;
};

class IModelMock : public IModel {
public:
    ModelInfo model_info{};
    std::atomic<bool> load_should_fail{false};
    std::atomic<ErrorCode> load_failure_code{ErrorCode::Internal};
    std::atomic<bool> unload_should_fail{false};
    std::atomic<int> load_delay_ms{0};
    std::atomic<bool> load_started{false};
    std::function<void()> load_gate{};
    std::atomic<bool> loaded{false};
    std::atomic<bool> healthy{true};
    std::atomic<bool> degraded{false};
    std::atomic<int> vram_mb{4096};
    std::atomic<int> additional_vram_mb{0};
    std::atomic<int> reclaimable_mb{0};
    std::atomic<bool> reclaim_throws{false};
    std::function<void()> reclaim_gate{};
    mutable std::atomic<int> guarded_query_count{0};
    std::atomic<bool> reclaim_in_progress{false};
    std::atomic<bool> live_vram_accounting{true};
    std::atomic<int> max_slots{2};
    std::atomic<int> pool_capacity{0};
    std::function<Result<void>(const RequestDemand&)> capacity_handler{};
    std::vector<int> busy_slots;
    std::vector<std::pair<int, InferenceRequest>> predictions;
    std::atomic<int> next_slot_to_assign{0};
    std::vector<CallRecord> calls;
    std::string text_to_return{"hello world"};
    std::function<bool()> execution_gate{};
    std::mutex calls_mtx;
    ChatTemplateMeta chat_meta_{};

    explicit IModelMock(ModelInfo info) : model_info(std::move(info)) {
        busy_slots.assign(max_slots.load(), 0);
    }

    void record(const std::string& method, const std::string& detail = {}) {
        std::lock_guard<std::mutex> lock(calls_mtx);
        calls.push_back({method, detail});
    }

    const ModelInfo& info() const override { return model_info; }
    const ChatTemplateMeta& chat_template_meta() const override { return chat_meta_; }

    Result<void> load() override {
        record("load");
        load_started.store(true);
        if (load_should_fail.load()) {
            return Err<void>(load_failure_code.load(), "mock load failure");
        }
        if (load_gate) load_gate();
        int delay = load_delay_ms.load();
        if (delay > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        }
        loaded.store(true);
        return Ok();
    }

    Result<void> unload() override {
        record("unload");
        if (unload_should_fail.load()) {
            return Err<void>(ErrorCode::Internal, "mock unload failure");
        }
        loaded.store(false);
        busy_slots.assign(max_slots.load(), 0);
        return Ok();
    }

    bool is_loaded() const override { return loaded.load(); }
    bool compute_degraded() const override { return degraded.load(); }
    bool execution_healthy() const override {
        if (reclaim_in_progress.load()) ++guarded_query_count;
        return healthy.load();
    }
    int vram_usage_mb() const override { return estimate_vram_mb(max_slots.load()); }
    bool can_reclaim_idle_context() const override {
        return reclaimable_mb.load() > 0;
    }
    int reclaimable_idle_context_mb() const override { return reclaimable_mb.load(); }
    Result<bool> reclaim_idle_context(int reserve_mb, const LifecycleControl& control) override {
        if (control.is_cancelled()) return Err<bool>(ErrorCode::Cancelled, "cancelled");
        record("reclaim_context", std::to_string(reserve_mb));
        if (reclaim_gate) reclaim_gate();
        if (reclaim_throws.load()) throw std::runtime_error("injected reclaim failure");
        const int freed = reclaimable_mb.exchange(0);
        vram_mb.fetch_sub(freed);
        return freed > 0;
    }
    int additional_vram_reserve_mb() const override {
        return additional_vram_mb.load();
    }
    int context_pool_capacity() const override { return pool_capacity.load(); }
    Result<void> ensure_request_capacity(const RequestDemand& demand,
                                         const LifecycleControl&) override {
        record("ensure_capacity", std::to_string(std::max(demand.required_context, demand.aggregate_context)));
        return capacity_handler ? capacity_handler(demand) : Ok();
    }
    bool live_vram_accounting_complete() const override {
        return live_vram_accounting.load();
    }
    int n_slots() const override { return max_slots.load(); }
    int min_slots() const override { return model_info.min_slots; }
    bool can_resize_slots() const override {
        return model_info.vram_fixed_mb > 0 && model_info.vram_per_slot_mb > 0 &&
               max_slots.load() > model_info.min_slots;
    }
    int estimate_vram_mb(int slots) const override {
        if (model_info.vram_fixed_mb > 0 && model_info.vram_per_slot_mb > 0) {
            return model_info.vram_fixed_mb + model_info.vram_per_slot_mb * slots;
        }
        return vram_mb.load();
    }
    Result<void> resize_slots(int slots) override {
        if (slots < model_info.min_slots || slots > model_info.n_slots) {
            return Err<void>(ErrorCode::InvalidArgument, "invalid capacity");
        }
        if (n_free_slots() != max_slots.load()) {
            return Err<void>(ErrorCode::Unavailable, "active slots");
        }
        max_slots.store(slots);
        busy_slots.assign(slots, 0);
        return Ok();
    }

    int n_free_slots() const override {
        if (reclaim_in_progress.load()) ++guarded_query_count;
        int busy = 0;
        for (int b : busy_slots) if (b) ++busy;
        return max_slots.load() - busy;
    }

    Result<int> acquire_slot() override {
        record("acquire_slot");
        for (int i = 0; i < static_cast<int>(busy_slots.size()); ++i) {
            if (busy_slots[i] == 0) {
                busy_slots[i] = 1;
                return Ok(i);
            }
        }
        return Err<int>(ErrorCode::Unavailable, "no free slots");
    }

    Result<void> release_slot(int slot_id) override {
        record("release_slot:" + std::to_string(slot_id));
        if (slot_id < 0 || slot_id >= static_cast<int>(busy_slots.size())) {
            return Err<void>(ErrorCode::InvalidArgument, "invalid slot_id");
        }
        busy_slots[slot_id] = 0;
        return Ok();
    }

    bool slot_busy(int slot_id) const override {
        if (slot_id < 0 || slot_id >= static_cast<int>(busy_slots.size())) return false;
        return busy_slots[slot_id] != 0;
    }

    Result<InferenceResult> predict(int slot_id, const InferenceRequest& req) override {
        record("predict:" + std::to_string(slot_id));
        if (execution_gate && !execution_gate()) {
            return Err<InferenceResult>(ErrorCode::Timeout,
                                        "execution rendezvous timed out");
        }
        std::lock_guard<std::mutex> lock(calls_mtx);
        predictions.emplace_back(slot_id, req);
        InferenceResult r;
        r.text = text_to_return;
        r.prompt_tokens = 10;
        r.completion_tokens = 5;
        r.duration_ms = 100.0f;
        r.tokens_per_second = 50.0f;
        return Ok(r);
    }
};

class IBackendMock : public IBackend {
public:
    explicit IBackendMock(ModelInfo info) : info_(std::move(info)) {}

    const ModelInfo& info() const override { return info_; }
    Result<void> load() override { loaded_ = true; return Ok(); }
    Result<void> unload() override { loaded_ = false; busy_ = false; return Ok(); }
    bool is_loaded() const override { return loaded_; }
    int vram_usage_mb() const override { return loaded_ ? info_.vram_required_mb : 0; }
    int n_slots() const override { return 1; }
    int n_free_slots() const override { return busy_ ? 0 : 1; }
    Result<int> acquire_slot() override {
        if (busy_) return Err<int>(ErrorCode::Unavailable, "busy");
        busy_ = true;
        return Ok(0);
    }
    Result<void> release_slot(int slot_id) override {
        if (slot_id != 0) return Err<void>(ErrorCode::InvalidArgument, "invalid slot");
        busy_ = false;
        return Ok();
    }
    bool slot_busy(int slot_id) const override { return slot_id == 0 && busy_; }

private:
    ModelInfo info_;
    bool loaded_{false};
    bool busy_{false};
};

class EmbeddingBackendMock : public IBackendMock, public IEmbeddingBackend {
public:
    explicit EmbeddingBackendMock(ModelInfo info) : IBackendMock(std::move(info)) {}

    Result<EmbeddingResult> embed(
        int, const EmbeddingRequest& request,
        const std::function<bool()>& cancelled = {}) override {
        if (cancelled && cancelled()) {
            return Err<EmbeddingResult>(ErrorCode::Cancelled, "cancelled");
        }
        EmbeddingResult result;
        result.embeddings.resize(request.inputs.size(), std::vector<float>{1.0f, 2.0f});
        result.prompt_tokens = static_cast<int>(request.inputs.size());
        return Ok(std::move(result));
    }
};

class ImageBackendMock : public IBackendMock, public IImageBackend {
public:
    explicit ImageBackendMock(ModelInfo info) : IBackendMock(std::move(info)) {}

    std::function<bool()> execution_gate{};

    Result<ImageGenerationResult> generate_images(
        int, const ImageGenerationRequest&,
        const std::function<bool(int)>& = {}) override {
        if (execution_gate && !execution_gate()) {
            return Err<ImageGenerationResult>(ErrorCode::Timeout,
                                              "execution rendezvous timed out");
        }
        ImageGenerationResult result;
        result.png_images.push_back({std::byte{0x89}});
        return Ok(std::move(result));
    }
};

class VideoBackendMock : public IBackendMock, public IVideoBackend {
public:
    explicit VideoBackendMock(ModelInfo info) : IBackendMock(std::move(info)) {}

    int last_slot{-1};
    VideoGenerationRequest last_request{};

    Result<VideoGenerationResult> generate_video(
        int slot_id, const VideoGenerationRequest& request,
        const std::function<bool(int)>& progress = {}) override {
        last_slot = slot_id;
        last_request = request;
        if (progress) progress(100);
        VideoGenerationResult result;
        result.video_bytes.push_back(std::byte{0x01});
        result.content_type = "video/x-msvideo";
        result.output_video_seconds = static_cast<double>(request.frames) /
            static_cast<double>(request.fps);
        return Ok(std::move(result));
    }
};

IModelMock* as_mock(IModel* m) { return static_cast<IModelMock*>(m); }

ModelInfo make_info(const std::string& name, const std::string& family = "qwen3.6") {
    ModelInfo i;
    i.name = name;
    i.family = family;
    i.gguf_path = "C:/models/" + name + ".gguf";
    i.n_slots = 2;
    i.vram_required_mb = 18000;
    i.context_size = 65536;
    i.has_vision = (name.find("27b") != std::string::npos);
    return i;
}

} // namespace

TEST_CASE("ModelRegistry: register, has, get_info, list", "[model][registry]") {
    ModelRegistry reg;
    reg.register_model(make_info("qwen3.6-27b"));
    reg.register_model(make_info("qwen3-coder-next", "qwen3-coder"));

    REQUIRE(reg.has("qwen3.6-27b"));
    REQUIRE(reg.has("qwen3-coder-next"));
    REQUIRE_FALSE(reg.has("missing"));

    REQUIRE(reg.size() == 2);
    auto listing = reg.list();
    REQUIRE(listing.size() == 2);
    REQUIRE(listing[0] == "qwen3-coder-next");
    REQUIRE(listing[1] == "qwen3.6-27b");

    const auto& i = reg.get_info("qwen3.6-27b");
    REQUIRE(i.name == "qwen3.6-27b");
    REQUIRE(i.family == "qwen3.6");
    REQUIRE(i.n_slots == 2);
    REQUIRE(i.has_vision);
}

TEST_CASE("ModelRegistry: unregister removes entry", "[model][registry]") {
    ModelRegistry reg;
    reg.register_model(make_info("a"));
    reg.register_model(make_info("b"));
    REQUIRE(reg.size() == 2);
    reg.unregister_model("a");
    REQUIRE(reg.size() == 1);
    REQUIRE_FALSE(reg.has("a"));
    REQUIRE(reg.has("b"));
}

TEST_CASE("ModelRegistry: create uses factory", "[model][registry]") {
    ModelRegistry reg;
    reg.register_model(make_info("foo"));
    reg.set_factory([](const ModelInfo& info) -> std::unique_ptr<IModel> {
        return std::make_unique<IModelMock>(info);
    });
    auto m = reg.create("foo");
    REQUIRE(m != nullptr);
    REQUIRE(m->info().name == "foo");
    auto missing = reg.create("missing");
    REQUIRE(missing == nullptr);
    auto no_factory = ModelRegistry{};
    no_factory.register_model(make_info("bar"));
    auto none = no_factory.create("bar");
    REQUIRE(none == nullptr);
}

TEST_CASE("ModelRegistry: selects runtime factory", "[model][registry]") {
    ModelRegistry reg;
    reg.register_factory("llama_cpp", [](const ModelInfo& info) {
        auto backend = std::make_unique<IModelMock>(info);
        backend->text_to_return = "llama";
        return backend;
    });
    reg.register_factory("image_cpp", [](const ModelInfo& info) {
        return std::make_unique<IBackendMock>(info);
    });
    auto text = make_info("text");
    auto image = make_info("image");
    image.runtime = "image_cpp";
    image.modality = "image";
    image.capabilities = {"image_generation"};
    reg.register_model(text);
    reg.register_model(image);

    REQUIRE(reg.has_factory("llama_cpp"));
    REQUIRE(reg.has_factory("image_cpp"));
    REQUIRE(dynamic_cast<IModel*>(reg.create("text").get()) != nullptr);
    REQUIRE(dynamic_cast<IModel*>(reg.create("image").get()) == nullptr);
}

TEST_CASE("ModelRegistry: reports missing runtime", "[model][registry]") {
    ModelRegistry reg;
    auto info = make_info("missing-runtime");
    info.runtime = "unknown";
    reg.register_model(info);
    auto result = reg.create_result(info.name);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error().code == ErrorCode::Unavailable);
}

TEST_CASE("Unavailable Radiance runtime never falls back to llama",
          "[model][registry][radiance]")
{
    ModelRegistry registry;
    bool llama_called = false;
    registry.register_factory("llama_cpp", [&](const ModelInfo& info)
    {
        llama_called = true;
        return std::make_unique<IModelMock>(info);
    });
    ModelInfo info = make_info("qwen-candidate");
    info.runtime = "radiance";
    registry.register_model(info);
    const auto result = registry.create_result(info.name);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == ErrorCode::Unavailable);
    CHECK(result.error().message == "runtime not registered: radiance");
    CHECK_FALSE(llama_called);
}

TEST_CASE("ModelRegistry: register rejects empty name", "[model][registry]") {
    ModelRegistry reg;
    REQUIRE_THROWS_AS(reg.register_model(ModelInfo{}), std::invalid_argument);
}

TEST_CASE("BackendCoordinator: load marks current_loaded_", "[model][coordinator]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        return std::make_unique<IModelMock>(i);
    });
    reg.register_model(make_info("a"));
    BackendCoordinator c(reg);
    REQUIRE(c.load("a").has_value());
    REQUIRE(c.is_loaded("a"));
    REQUIRE(c.get_loaded_model().has_value());
    REQUIRE(c.get_loaded_model().value() == "a");
    REQUIRE(c.get_vram_usage() == 4096);
}

TEST_CASE("BackendCoordinator: rejects text execution on non-text backend", "[model][coordinator]") {
    ModelRegistry reg;
    reg.register_factory("image_cpp", [](const ModelInfo& info) {
        return std::make_unique<IBackendMock>(info);
    });
    auto info = make_info("image");
    info.runtime = "image_cpp";
    info.modality = "image";
    info.capabilities = {"image_generation"};
    reg.register_model(info);
    BackendCoordinator coordinator(reg);
    REQUIRE(coordinator.load(info.name).has_value());
    auto slot = coordinator.acquire_slot(info.name);
    REQUIRE(slot.has_value());
    auto result = coordinator.predict(info.name, slot.value(), InferenceRequest{});
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error().code == ErrorCode::InvalidArgument);
    REQUIRE(coordinator.release_slot(info.name, slot.value()).has_value());
}

TEST_CASE("BackendCoordinator: routes embeddings by capability", "[model][coordinator]") {
    ModelRegistry reg;
    reg.register_factory("embedding_cpp", [](const ModelInfo& info) {
        return std::make_unique<EmbeddingBackendMock>(info);
    });
    auto info = make_info("embedding");
    info.runtime = "embedding_cpp";
    info.modality = "embedding";
    info.capabilities = {"embeddings"};
    reg.register_model(info);
    BackendCoordinator coordinator(reg);
    REQUIRE(coordinator.load(info.name).has_value());
    auto slot = coordinator.acquire_slot(info.name);
    REQUIRE(slot.has_value());
    EmbeddingRequest request;
    request.inputs = {EmbeddingTextInput{"one"},
                      EmbeddingTokenInput{{1, 2, 3}}};
    auto result = coordinator.embed(info.name, *slot, request);
    REQUIRE(result.has_value());
    REQUIRE(result->embeddings.size() == 2);
    REQUIRE(result->prompt_tokens == 2);
    REQUIRE(coordinator.release_slot(info.name, *slot).has_value());
}

TEST_CASE("BackendCoordinator: load of unregistered model fails", "[model][coordinator]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        return std::make_unique<IModelMock>(i);
    });
    BackendCoordinator c(reg);
    auto r = c.load("nonexistent");
    REQUIRE_FALSE(r.has_value());
    REQUIRE(r.error().code == ErrorCode::NotFound);
}

TEST_CASE("BackendCoordinator: load failure surfaces error", "[model][coordinator]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        auto m = std::make_unique<IModelMock>(i);
        m->load_should_fail.store(true);
        return m;
    });
    reg.register_model(make_info("a"));
    BackendCoordinator c(reg);
    auto r = c.load("a");
    REQUIRE_FALSE(r.has_value());
    REQUIRE(r.error().code == ErrorCode::Internal);
    REQUIRE_FALSE(c.is_loaded("a"));
    REQUIRE_FALSE(c.get_loaded_model().has_value());
}

TEST_CASE("BackendCoordinator: load is idempotent", "[model][coordinator]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        return std::make_unique<IModelMock>(i);
    });
    reg.register_model(make_info("a"));
    BackendCoordinator c(reg);
    REQUIRE(c.load("a").has_value());
    auto* m = c.get_model("a");
    REQUIRE(m != nullptr);
    auto* mock = as_mock(const_cast<IModel*>(m));
    REQUIRE(mock != nullptr);
    std::size_t before = mock->calls.size();
    REQUIRE(c.load("a").has_value());
    REQUIRE(mock->calls.size() == before);
}

TEST_CASE("BackendCoordinator: ensure_loaded is no-op when loaded", "[model][coordinator]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        return std::make_unique<IModelMock>(i);
    });
    reg.register_model(make_info("a"));
    BackendCoordinator c(reg);
    REQUIRE(c.ensure_loaded("a").has_value());
    auto* m = c.get_model("a");
    auto* mock = as_mock(const_cast<IModel*>(m));
    std::size_t before = mock->calls.size();
    REQUIRE(c.ensure_loaded("a").has_value());
    REQUIRE(mock->calls.size() == before);
}

TEST_CASE("BackendCoordinator: ensure_loaded triggers load", "[model][coordinator]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        return std::make_unique<IModelMock>(i);
    });
    reg.register_model(make_info("a"));
    BackendCoordinator c(reg);
    REQUIRE(c.ensure_loaded("a").has_value());
    REQUIRE(c.is_loaded("a"));
}

TEST_CASE("BackendCoordinator: unload_current clears current_loaded_", "[model][coordinator]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        return std::make_unique<IModelMock>(i);
    });
    reg.register_model(make_info("a"));
    BackendCoordinator c(reg);
    REQUIRE(c.load("a").has_value());
    REQUIRE(c.unload_current().has_value());
    REQUIRE_FALSE(c.get_loaded_model().has_value());
    REQUIRE_FALSE(c.is_loaded("a"));
    REQUIRE(c.get_vram_usage() == 0);
}

TEST_CASE("BackendCoordinator: unload with no model loaded is ok", "[model][coordinator]") {
    ModelRegistry reg;
    BackendCoordinator c(reg);
    REQUIRE(c.unload_current().has_value());
}

TEST_CASE("BackendCoordinator: swap_to unloads previous and loads new", "[model][coordinator]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        return std::make_unique<IModelMock>(i);
    });
    reg.register_model(make_info("a"));
    reg.register_model(make_info("b"));
    BackendCoordinator c(reg);
    REQUIRE(c.load("a").has_value());
    REQUIRE(c.swap_to("b").has_value());
    REQUIRE(c.get_loaded_model().value() == "b");
    REQUIRE_FALSE(c.is_loaded("a"));
    REQUIRE(c.is_loaded("b"));
}

TEST_CASE("BackendCoordinator: swap_to same model is no-op", "[model][coordinator]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        return std::make_unique<IModelMock>(i);
    });
    reg.register_model(make_info("a"));
    BackendCoordinator c(reg);
    REQUIRE(c.load("a").has_value());
    auto* m = c.get_model("a");
    auto* mock = as_mock(const_cast<IModel*>(m));
    std::size_t before = mock->calls.size();
    REQUIRE(c.swap_to("a").has_value());
    REQUIRE(mock->calls.size() == before);
}

TEST_CASE("BackendCoordinator: concurrent swaps serialize model loads", "[model][coordinator]") {
    std::atomic<int> active_loads{0};
    std::atomic<int> max_active_loads{0};

    class SerialLoadMock : public IModelMock {
    public:
        std::atomic<int>& active_loads;
        std::atomic<int>& max_active_loads;

        SerialLoadMock(ModelInfo info, std::atomic<int>& active, std::atomic<int>& max_active)
            : IModelMock(std::move(info)), active_loads(active), max_active_loads(max_active) {
            load_delay_ms.store(100);
        }

        Result<void> load() override {
            int active = active_loads.fetch_add(1) + 1;
            int observed = max_active_loads.load();
            while (active > observed &&
                   !max_active_loads.compare_exchange_weak(observed, active)) {
            }
            auto r = IModelMock::load();
            active_loads.fetch_sub(1);
            return r;
        }
    };

    ModelRegistry reg;
    reg.set_factory([&](const ModelInfo& i) -> std::unique_ptr<IModel> {
        return std::make_unique<SerialLoadMock>(i, active_loads, max_active_loads);
    });
    reg.register_model(make_info("a"));
    reg.register_model(make_info("b"));
    BackendCoordinator c(reg);

    std::thread t1([&] { REQUIRE(c.swap_to("a").has_value()); });
    std::thread t2([&] { REQUIRE(c.swap_to("b").has_value()); });
    t1.join();
    t2.join();

    REQUIRE(max_active_loads.load() == 1);
}

TEST_CASE("BackendCoordinator: load completion preserves an admitted slot",
          "[model][coordinator][load-admission]")
{
    std::promise<void> published;
    std::promise<void> resume_load;
    std::future<void> ready = published.get_future();
    std::future<void> resume = resume_load.get_future();

    class PublishingLoadMock : public IModelMock
    {
    public:
        PublishingLoadMock(ModelInfo info, std::promise<void>& published,
                           std::future<void>& resume)
            : IModelMock(std::move(info)), m_published(published), m_resume(resume)
        {
        }

        Result<void> load() override
        {
            Result<void> result = IModelMock::load();
            m_published.set_value();
            m_resume.wait();
            return result;
        }

        Result<void> reset_all_slots() override
        {
            busy_slots.assign(max_slots.load(), 0);
            return Ok();
        }

        Result<InferenceResult> predict(
            int slot_id, const InferenceRequest& request) override
        {
            if (!slot_busy(slot_id))
            {
                return Err<InferenceResult>(ErrorCode::InvalidArgument,
                                            "slot not acquired");
            }
            return IModelMock::predict(slot_id, request);
        }

    private:
        std::promise<void>& m_published;
        std::future<void>& m_resume;
    };

    ModelRegistry registry;
    registry.set_factory([&](const ModelInfo& info) -> std::unique_ptr<IModel>
    {
        return std::make_unique<PublishingLoadMock>(info, published, resume);
    });
    registry.register_model(make_info("a"));
    BackendCoordinator coordinator(registry);
    Result<void> loaded = Err<void>(ErrorCode::Internal, "load not completed");
    std::thread loader([&] { loaded = coordinator.load("a"); });
    ready.wait();
    AcquireSlotOptions options;
    options.block = false;
    Result<int> slot = coordinator.acquire_slot("a", options);
    resume_load.set_value();
    loader.join();

    REQUIRE(loaded);
    REQUIRE(slot);
    CHECK(coordinator.active_request_count() == 1);
    Result<InferenceResult> predicted = coordinator.predict("a", *slot, {});
    REQUIRE(predicted);
    CHECK(predicted->text == "hello world");
    REQUIRE(coordinator.release_slot("a", *slot));
    CHECK(coordinator.active_request_count() == 0);
}

TEST_CASE("BackendCoordinator: failed resident recovery drains leases and preserves peers",
          "[model][coordinator][failed-recovery]")
{
    std::atomic<int> created{0};
    std::atomic<int> destroyed{0};
    bool fail_replacement = false;
    class RecoveringMock : public IModelMock
    {
    public:
        RecoveringMock(ModelInfo info, std::atomic<int>& destroyed)
            : IModelMock(std::move(info)), m_destroyed(destroyed)
        {
        }
        ~RecoveringMock() override { ++m_destroyed; }
    private:
        std::atomic<int>& m_destroyed;
    };
    ModelRegistry registry;
    registry.set_factory([&](const ModelInfo& info) -> std::unique_ptr<IModel>
    {
        std::unique_ptr<IModelMock> backend;
        if (info.name == "failed")
        {
            backend = std::make_unique<RecoveringMock>(info, destroyed);
            backend->load_should_fail.store(++created > 1 && fail_replacement);
        }
        else
        {
            backend = std::make_unique<IModelMock>(info);
        }
        backend->vram_mb.store(info.vram_required_mb);
        backend->max_slots.store(info.n_slots);
        backend->busy_slots.assign(info.n_slots, 0);
        return backend;
    });
    ModelInfo failed_info = make_info("failed");
    failed_info.n_slots = 3;
    failed_info.vram_required_mb = 4000;
    ModelInfo peer_info = make_info("peer");
    peer_info.vram_required_mb = 3000;
    registry.register_model(failed_info);
    registry.register_model(peer_info);
    BackendCoordinator coordinator(registry);
    coordinator.set_vram_budget(8000, 0);
    REQUIRE(coordinator.swap_to("failed"));
    REQUIRE(coordinator.swap_to("peer"));
    const IBackend* peer = coordinator.get_backend("peer");
    const Result<int> first = coordinator.acquire_slot("failed");
    const Result<int> second = coordinator.acquire_slot("failed");
    const Result<int> peer_slot = coordinator.acquire_slot("peer");
    REQUIRE(first);
    REQUIRE(second);
    REQUIRE(peer_slot);
    IModelMock* failed = as_mock(const_cast<IModel*>(coordinator.get_model("failed")));
    failed->healthy.store(false);
    CHECK(coordinator.is_loaded("failed"));
    CHECK_FALSE(coordinator.is_ready("failed"));
    CHECK(coordinator.get_loaded_models() == std::vector<std::string>{"failed", "peer"});
    CHECK(coordinator.get_vram_usage() == 7000);
    AcquireSlotOptions immediate;
    immediate.block = false;
    const Result<int> rejected = coordinator.acquire_slot("failed", immediate);
    CHECK_FALSE(rejected);
    if (rejected) REQUIRE(coordinator.release_slot("failed", *rejected));

    std::atomic<bool> cancel{false};
    std::atomic<int> cancellation_checks{0};
    std::atomic<bool> signalled{false};
    std::promise<bool> drain_entered;
    std::future<bool> draining = drain_entered.get_future();
    std::future<Result<void>> recovery = std::async(std::launch::async, [&]
    {
        Result<void> result = coordinator.load_with_lock_deadline(
            "failed", std::chrono::steady_clock::now() + std::chrono::seconds{5}, [&]
            {
                if (++cancellation_checks >= 2 && !signalled.exchange(true))
                    drain_entered.set_value(true);
                return cancel.load();
            });
        if (!signalled.exchange(true)) drain_entered.set_value(false);
        return result;
    });
    CHECK(draining.get());
    CHECK(destroyed.load() == 0);
    CHECK(coordinator.active_request_count("failed") == 2);
    CHECK(coordinator.get_vram_usage() == 7000);
    CHECK(coordinator.get_backend("peer") == peer);
    cancel.store(true);
    const Result<void> cancelled = recovery.get();
    CHECK_FALSE(cancelled);
    if (!cancelled) CHECK(cancelled.error().code == ErrorCode::Cancelled);
    CHECK(destroyed.load() == 0);
    CHECK(coordinator.is_loaded("failed"));
    REQUIRE(coordinator.release_slot("failed", *first));
    REQUIRE(coordinator.release_slot("failed", *second));

    SECTION("replacement succeeds") {}
    SECTION("replacement load fails once") { fail_replacement = true; }
    int preparations = 0;
    AcquireSlotOptions options;
    options.timeout = std::chrono::seconds{5};
    options.prepare = [&]
    {
        ++preparations;
        return coordinator.swap_to_cancellable("failed", std::chrono::seconds{5});
    };
    const Result<int> replacement = coordinator.acquire_slot("failed", options);
    CHECK(preparations == 1);
    CHECK(created.load() == 2);
    CHECK(destroyed.load() == 1);
    CHECK(coordinator.get_backend("peer") == peer);
    CHECK(coordinator.is_ready("peer"));
    CHECK(coordinator.predict("peer", *peer_slot, {}));
    if (fail_replacement)
    {
        CHECK_FALSE(replacement);
        CHECK_FALSE(coordinator.is_loaded("failed"));
        CHECK(coordinator.get_vram_usage() == 3000);
    }
    else
    {
        CHECK(replacement);
        CHECK(coordinator.is_ready("failed"));
        CHECK(coordinator.get_vram_usage() == 7000);
        if (replacement) CHECK(coordinator.predict("failed", *replacement, {}));
    }
    if (replacement) REQUIRE(coordinator.release_slot("failed", *replacement));
    REQUIRE(coordinator.release_slot("peer", *peer_slot));
    CHECK(coordinator.active_request_count() == 0);
}

TEST_CASE("BackendCoordinator: failed recovery preserves reduced slot capacity",
          "[model][coordinator][failed-recovery-capacity]")
{
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) -> std::unique_ptr<IModel>
    {
        std::unique_ptr<IModelMock> backend = std::make_unique<IModelMock>(info);
        backend->vram_mb.store(info.vram_required_mb);
        return backend;
    });
    ModelInfo failed_info = make_info("failed");
    failed_info.vram_fixed_mb = 3000;
    failed_info.vram_per_slot_mb = 1000;
    failed_info.vram_required_mb = 5000;
    ModelInfo peer_info = make_info("peer");
    peer_info.vram_required_mb = 5000;
    registry.register_model(failed_info);
    registry.register_model(peer_info);
    BackendCoordinator coordinator(registry);
    coordinator.set_vram_budget(9000, 0);
    REQUIRE(coordinator.swap_to("failed"));
    REQUIRE(coordinator.swap_to("peer"));
    REQUIRE(coordinator.get_backend("failed")->n_slots() == 1);
    REQUIRE(coordinator.get_vram_usage() == 9000);
    const IBackend* peer = coordinator.get_backend("peer");
    const Result<int> peer_slot = coordinator.acquire_slot("peer");
    REQUIRE(peer_slot);
    as_mock(const_cast<IModel*>(coordinator.get_model("failed")))->healthy.store(false);

    REQUIRE(coordinator.swap_to("failed"));
    CHECK(coordinator.is_ready("failed"));
    CHECK(coordinator.get_backend("failed")->n_slots() == 1);
    CHECK(coordinator.get_vram_usage() == 9000);
    CHECK(coordinator.get_backend("peer") == peer);
    CHECK(coordinator.predict("peer", *peer_slot, {}));
    REQUIRE(coordinator.release_slot("peer", *peer_slot));
}

TEST_CASE("BackendCoordinator: acquire_slot returns slot id", "[model][coordinator]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        return std::make_unique<IModelMock>(i);
    });
    reg.register_model(make_info("a"));
    BackendCoordinator c(reg);
    REQUIRE(c.load("a").has_value());
    auto s1 = c.acquire_slot("a");
    REQUIRE(s1.has_value());
    auto s2 = c.acquire_slot("a");
    REQUIRE(s2.has_value());
    REQUIRE(s1.value() != s2.value());
    REQUIRE(c.active_request_count() == 2);
    REQUIRE(c.release_slot("a", s1.value()).has_value());
    REQUIRE(c.release_slot("a", s2.value()).has_value());
    REQUIRE(c.active_request_count() == 0);
}

TEST_CASE("BackendCoordinator: acquire_slot fails when no model loaded", "[model][coordinator]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        return std::make_unique<IModelMock>(i);
    });
    reg.register_model(make_info("a"));
    BackendCoordinator c(reg);
    auto r = c.acquire_slot("a");
    REQUIRE_FALSE(r.has_value());
    REQUIRE(r.error().code == ErrorCode::NotFound);
}

TEST_CASE("BackendCoordinator: acquire_slot times out when all busy (non-blocking)", "[model][coordinator]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        return std::make_unique<IModelMock>(i);
    });
    reg.register_model(make_info("a"));
    BackendCoordinator c(reg);
    REQUIRE(c.load("a").has_value());
    auto s1 = c.acquire_slot("a");
    REQUIRE(s1.has_value());
    auto s2 = c.acquire_slot("a");
    REQUIRE(s2.has_value());
    AcquireSlotOptions opts;
    opts.block = false;
    auto r = c.acquire_slot("a", opts);
    REQUIRE_FALSE(r.has_value());
    REQUIRE(r.error().code == ErrorCode::Unavailable);
    REQUIRE(c.release_slot("a", s1.value()).has_value());
    REQUIRE(c.release_slot("a", s2.value()).has_value());
}

TEST_CASE("BackendCoordinator: acquire_slot times out when all busy (blocking, short timeout)", "[model][coordinator]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        return std::make_unique<IModelMock>(i);
    });
    reg.register_model(make_info("a"));
    BackendCoordinator c(reg);
    REQUIRE(c.load("a").has_value());
    auto s1 = c.acquire_slot("a");
    REQUIRE(s1.has_value());
    auto s2 = c.acquire_slot("a");
    REQUIRE(s2.has_value());
    AcquireSlotOptions opts;
    opts.timeout = std::chrono::milliseconds{100};
    auto r = c.acquire_slot("a", opts);
    REQUIRE_FALSE(r.has_value());
    REQUIRE(r.error().code == ErrorCode::Timeout);
    REQUIRE(c.release_slot("a", s1.value()).has_value());
    REQUIRE(c.release_slot("a", s2.value()).has_value());
}

TEST_CASE("BackendCoordinator: acquire_slot succeeds after release", "[model][coordinator]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        return std::make_unique<IModelMock>(i);
    });
    reg.register_model(make_info("a"));
    BackendCoordinator c(reg);
    REQUIRE(c.load("a").has_value());
    auto s1 = c.acquire_slot("a");
    REQUIRE(s1.has_value());
    auto s2 = c.acquire_slot("a");
    REQUIRE(s2.has_value());
    AcquireSlotOptions opts;
    opts.timeout = std::chrono::milliseconds{50};
    auto blocked = c.acquire_slot("a", opts);
    REQUIRE_FALSE(blocked.has_value());
    REQUIRE(c.release_slot("a", s1.value()).has_value());
    auto s3 = c.acquire_slot("a");
    REQUIRE(s3.has_value());
    REQUIRE(c.release_slot("a", s3.value()).has_value());
    REQUIRE(c.release_slot("a", s2.value()).has_value());
}

TEST_CASE("BackendCoordinator: duplicate release cannot affect a newer lease",
          "[model][coordinator][lease]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        auto model = std::make_unique<IModelMock>(i);
        model->max_slots.store(1);
        model->busy_slots.assign(1, 0);
        return model;
    });
    reg.register_model(make_info("a"));
    BackendCoordinator coordinator(reg);
    REQUIRE(coordinator.load("a").has_value());

    auto first = coordinator.acquire_slot("a");
    REQUIRE(first.has_value());
    REQUIRE(coordinator.release_slot("a", *first).has_value());

    auto second = coordinator.acquire_slot("a");
    REQUIRE(second.has_value());
    REQUIRE(*second != *first);
    REQUIRE(coordinator.release_slot("a", *first).has_value());
    REQUIRE(coordinator.active_request_count("a") == 1);

    auto stale = coordinator.predict("a", *first, InferenceRequest{});
    REQUIRE_FALSE(stale.has_value());
    REQUIRE(stale.error().code == ErrorCode::InvalidArgument);
    REQUIRE(coordinator.predict("a", *second, InferenceRequest{}).has_value());

    AcquireSlotOptions non_blocking;
    non_blocking.block = false;
    auto third = coordinator.acquire_slot("a", non_blocking);
    REQUIRE_FALSE(third.has_value());
    REQUIRE(third.error().code == ErrorCode::Unavailable);
    REQUIRE(coordinator.release_slot("a", *second).has_value());
    REQUIRE(coordinator.active_request_count() == 0);
}

TEST_CASE("BackendCoordinator: unload blocks admission without holding coordinator mutex",
          "[model][coordinator][drain]") {
    std::atomic<bool> unload_started{false};
    std::atomic<bool> allow_unload{false};

    class BlockingUnloadMock : public IModelMock {
    public:
        BlockingUnloadMock(ModelInfo info, std::atomic<bool>& started,
                           std::atomic<bool>& allow)
            : IModelMock(std::move(info)), started_(started), allow_(allow) {
            max_slots.store(2);
            busy_slots.assign(2, 0);
        }

        Result<void> unload() override {
            started_.store(true);
            while (!allow_.load()) std::this_thread::yield();
            return IModelMock::unload();
        }

    private:
        std::atomic<bool>& started_;
        std::atomic<bool>& allow_;
    };

    ModelRegistry reg;
    reg.set_factory([&](const ModelInfo& i) -> std::unique_ptr<IModel> {
        return std::make_unique<BlockingUnloadMock>(i, unload_started, allow_unload);
    });
    reg.register_model(make_info("a"));
    BackendCoordinator coordinator(reg);
    REQUIRE(coordinator.load("a").has_value());
    auto held = coordinator.acquire_slot("a");
    REQUIRE(held.has_value());

    auto unloading = std::async(std::launch::async, [&] {
        return coordinator.unload("a");
    });

    bool drain_observed = false;
    bool probe_release_failed = false;
    const auto drain_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{1};
    while (std::chrono::steady_clock::now() < drain_deadline) {
        AcquireSlotOptions options;
        options.block = false;
        auto probe = coordinator.acquire_slot("a", options);
        if (!probe && probe.error().message == "model is draining: a") {
            drain_observed = true;
            break;
        }
        if (probe && !coordinator.release_slot("a", *probe)) {
            probe_release_failed = true;
            break;
        }
        std::this_thread::yield();
    }

    REQUIRE(coordinator.release_slot("a", *held).has_value());
    const auto start_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{1};
    while (!unload_started.load() && std::chrono::steady_clock::now() < start_deadline) {
        std::this_thread::yield();
    }

    auto query = std::async(std::launch::async, [&] {
        return coordinator.active_request_count();
    });
    const bool query_completed =
        query.wait_for(std::chrono::milliseconds{100}) == std::future_status::ready;
    AcquireSlotOptions options;
    options.block = false;
    auto during_unload = coordinator.acquire_slot("a", options);

    allow_unload.store(true);
    const auto unloaded = unloading.get();
    const auto active = query.get();

    REQUIRE(drain_observed);
    REQUIRE_FALSE(probe_release_failed);
    REQUIRE(unload_started.load());
    REQUIRE(query_completed);
    REQUIRE(active == 0);
    REQUIRE_FALSE(during_unload.has_value());
    REQUIRE(during_unload.error().code == ErrorCode::Unavailable);
    REQUIRE(unloaded.has_value());
    REQUIRE_FALSE(coordinator.is_loaded("a"));
}

TEST_CASE("BackendCoordinator: request queue is FIFO at equal priority", "[model][coordinator][queue]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        auto model = std::make_unique<IModelMock>(i);
        model->max_slots.store(1);
        model->busy_slots.assign(1, 0);
        return model;
    });
    reg.register_model(make_info("a"));
    BackendCoordinator coordinator(reg);
    REQUIRE(coordinator.load("a").has_value());
    auto held = coordinator.acquire_slot("a");
    REQUIRE(held.has_value());

    std::vector<int> order;
    std::mutex order_mutex;
    auto run = [&](int id) {
        auto slot = coordinator.acquire_slot("a");
        if (!slot) return;
        {
            std::lock_guard lock(order_mutex);
            order.push_back(id);
        }
        (void)coordinator.release_slot("a", *slot);
    };
    std::thread first(run, 1);
    while (coordinator.queued_request_count() != 1) std::this_thread::yield();
    std::thread second(run, 2);
    while (coordinator.queued_request_count() != 2) std::this_thread::yield();
    REQUIRE(coordinator.release_slot("a", *held).has_value());
    first.join();
    second.join();
    REQUIRE(order == std::vector<int>{1, 2});
}

TEST_CASE("BackendCoordinator: higher priority request advances first", "[model][coordinator][queue]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        auto model = std::make_unique<IModelMock>(i);
        model->max_slots.store(1);
        model->busy_slots.assign(1, 0);
        return model;
    });
    reg.register_model(make_info("a"));
    BackendCoordinator coordinator(reg);
    REQUIRE(coordinator.load("a").has_value());
    auto held = coordinator.acquire_slot("a");
    REQUIRE(held.has_value());

    std::vector<int> order;
    std::mutex order_mutex;
    auto run = [&](int id, int priority) {
        AcquireSlotOptions options;
        options.priority = priority;
        auto slot = coordinator.acquire_slot("a", options);
        if (!slot) return;
        {
            std::lock_guard lock(order_mutex);
            order.push_back(id);
        }
        (void)coordinator.release_slot("a", *slot);
    };
    std::thread low(run, 1, 0);
    while (coordinator.queued_request_count() != 1) std::this_thread::yield();
    std::thread high(run, 2, 10);
    while (coordinator.queued_request_count() != 2) std::this_thread::yield();
    REQUIRE(coordinator.release_slot("a", *held).has_value());
    low.join();
    high.join();
    REQUIRE(order == std::vector<int>{2, 1});
}

TEST_CASE("BackendCoordinator: queued request can be cancelled", "[model][coordinator][queue]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        auto model = std::make_unique<IModelMock>(i);
        model->max_slots.store(1);
        model->busy_slots.assign(1, 0);
        return model;
    });
    reg.register_model(make_info("a"));
    BackendCoordinator coordinator(reg);
    REQUIRE(coordinator.load("a").has_value());
    auto held = coordinator.acquire_slot("a");
    REQUIRE(held.has_value());

    std::atomic<bool> cancel{false};
    Result<int> result = Err<int>(ErrorCode::Internal, "not run");
    std::thread waiter([&] {
        AcquireSlotOptions options;
        options.cancelled = [&] { return cancel.load(); };
        result = coordinator.acquire_slot("a", options);
    });
    while (coordinator.queued_request_count() != 1) std::this_thread::yield();
    cancel.store(true);
    waiter.join();
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error().code == ErrorCode::Cancelled);
    REQUIRE(coordinator.queued_request_count() == 0);
    REQUIRE(coordinator.release_slot("a", *held).has_value());
}

TEST_CASE("BackendCoordinator: bounded queue rejects overflow", "[model][coordinator][queue]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        auto model = std::make_unique<IModelMock>(i);
        model->max_slots.store(1);
        model->busy_slots.assign(1, 0);
        return model;
    });
    reg.register_model(make_info("a"));
    BackendCoordinator coordinator(reg);
    coordinator.set_max_queue_size(1);
    REQUIRE(coordinator.load("a").has_value());
    auto held = coordinator.acquire_slot("a");
    REQUIRE(held.has_value());

    std::atomic<bool> cancel{false};
    std::thread waiter([&] {
        AcquireSlotOptions options;
        options.cancelled = [&] { return cancel.load(); };
        (void)coordinator.acquire_slot("a", options);
    });
    while (coordinator.queued_request_count() != 1) std::this_thread::yield();
    auto overflow = coordinator.acquire_slot("a");
    REQUIRE_FALSE(overflow.has_value());
    REQUIRE(overflow.error().code == ErrorCode::Unavailable);
    cancel.store(true);
    waiter.join();
    REQUIRE(coordinator.release_slot("a", *held).has_value());
}

TEST_CASE("BackendCoordinator: queued request remains admitted across model swap", "[model][coordinator][queue]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        auto model = std::make_unique<IModelMock>(i);
        model->max_slots.store(1);
        model->busy_slots.assign(1, 0);
        return model;
    });
    reg.register_model(make_info("a"));
    reg.register_model(make_info("b"));
    BackendCoordinator coordinator(reg);
    REQUIRE(coordinator.load("a").has_value());
    auto held = coordinator.acquire_slot("a");
    REQUIRE(held.has_value());

    Result<int> result = Err<int>(ErrorCode::Internal, "not run");
    std::thread waiter([&] {
        AcquireSlotOptions options;
        options.prepare = [&] { return coordinator.swap_to("b"); };
        result = coordinator.acquire_slot("b", options);
    });
    while (coordinator.queued_request_count() != 1) std::this_thread::yield();
    REQUIRE(coordinator.queue().front().model == "b");
    REQUIRE(coordinator.release_slot("a", *held).has_value());
    waiter.join();
    REQUIRE(result.has_value());
    REQUIRE(coordinator.is_loaded("b"));
    REQUIRE(coordinator.release_slot("b", *result).has_value());
}

TEST_CASE("BackendCoordinator: predict routes to model", "[model][coordinator]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        return std::make_unique<IModelMock>(i);
    });
    reg.register_model(make_info("a"));
    BackendCoordinator c(reg);
    REQUIRE(c.load("a").has_value());
    auto s = c.acquire_slot("a");
    REQUIRE(s.has_value());
    InferenceRequest req;
    req.prompt = "hi";
    req.max_output_tokens = 8;
    auto r = c.predict("a", s.value(), req);
    REQUIRE(r.has_value());
    REQUIRE(r.value().text == "hello world");
    REQUIRE(r.value().completion_tokens == 5);
    REQUIRE(c.release_slot("a", s.value()).has_value());
}

TEST_CASE("BackendCoordinator: vram_usage sums loaded models", "[model][coordinator]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        auto m = std::make_unique<IModelMock>(i);
        m->vram_mb.store(8000);
        return m;
    });
    reg.register_model(make_info("a"));
    reg.register_model(make_info("b"));
    BackendCoordinator c(reg);
    REQUIRE(c.load("a").has_value());
    REQUIRE(c.get_vram_usage() == 8000);
    REQUIRE(c.swap_to("b").has_value());
    REQUIRE(c.get_vram_usage() == 8000);
}

TEST_CASE("BackendCoordinator: keeps two models resident when budget fits", "[model][coordinator][residency]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        return backend;
    });
    auto a = make_info("a");
    auto b = make_info("b");
    a.vram_required_mb = 4000;
    b.vram_required_mb = 4000;
    reg.register_model(a);
    reg.register_model(b);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(9000, 1000);

    REQUIRE(coordinator.swap_to("a").has_value());
    REQUIRE(coordinator.swap_to("b").has_value());
    REQUIRE(coordinator.is_loaded("a"));
    REQUIRE(coordinator.is_loaded("b"));
    REQUIRE(coordinator.get_loaded_model() == "b");
    REQUIRE(coordinator.get_loaded_models() == std::vector<std::string>{"a", "b"});
    REQUIRE(coordinator.vram_available_mb() == 0);
}

TEST_CASE("BackendCoordinator: default VRAM reserve leaves 2048 MB free",
          "[model][coordinator][residency]") {
    ModelRegistry registry;
    BackendCoordinator coordinator(registry);
    coordinator.set_vram_budget(32476);
    CHECK(coordinator.vram_available_mb() == 32476 - 2048);
}

TEST_CASE("BackendCoordinator: safety margin absorbs observed desktop VRAM",
          "[model][coordinator][residency]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(info);
        backend->vram_mb.store(info.vram_required_mb);
        backend->max_slots.store(1);
        backend->busy_slots.assign(1, 0);
        return backend;
    });
    auto chat = make_info("chat");
    chat.n_slots = 1;
    chat.min_slots = 1;
    chat.vram_required_mb = 30000;
    registry.register_model(chat);

    SECTION("desktop usage below the margin is not reserved twice") {
        BackendCoordinator coordinator(registry);
        coordinator.set_vram_budget(32476, 2048);
        coordinator.update_vram_observation(750, 32624);
        CHECK(coordinator.vram_available_mb() == 32476 - 2048);
        CHECK(coordinator.swap_to("chat").has_value());
        CHECK(coordinator.is_loaded("chat"));
    }
    SECTION("desktop usage above the margin still blocks the load") {
        BackendCoordinator coordinator(registry);
        coordinator.set_vram_budget(32476, 2048);
        coordinator.update_vram_observation(3000, 32624);
        CHECK(coordinator.vram_available_mb() == 32476 - 3000);
        CHECK_FALSE(coordinator.swap_to("chat").has_value());
        CHECK_FALSE(coordinator.is_loaded("chat"));
    }
    SECTION("desktop usage equal to the margin is reserved once") {
        BackendCoordinator coordinator(registry);
        coordinator.set_vram_budget(32476, 2048);
        coordinator.update_vram_observation(2048, 32624);
        CHECK(coordinator.vram_available_mb() == 32476 - 2048);
    }
    auto small = make_info("small");
    small.n_slots = 1;
    small.min_slots = 1;
    small.vram_required_mb = 20000;
    registry.register_model(small);
    SECTION("resident usage is not counted as desktop usage") {
        BackendCoordinator coordinator(registry);
        coordinator.set_vram_budget(32476, 2048);
        REQUIRE(coordinator.swap_to("small").has_value());
        coordinator.update_vram_observation(20000 + 750, 32624);
        CHECK(coordinator.vram_available_mb() == 32476 - 2048 - 20000);
    }
    SECTION("overestimated resident keeps the full margin") {
        BackendCoordinator coordinator(registry);
        coordinator.set_vram_budget(32476, 2048);
        REQUIRE(coordinator.swap_to("small").has_value());
        coordinator.update_vram_observation(18000, 32624);
        CHECK(coordinator.vram_available_mb() == 32476 - 2048 - 18000);
    }
}

TEST_CASE("BackendCoordinator: live headroom preserves an overestimated resident model",
          "[model][coordinator][residency][concurrency]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(info);
        backend->vram_mb.store(info.vram_required_mb);
        backend->max_slots.store(1);
        backend->busy_slots.assign(1, 0);
        return backend;
    });
    auto chat = make_info("chat");
    chat.n_slots = 1;
    chat.min_slots = 1;
    chat.vram_required_mb = 26000;
    auto music = make_info("music");
    music.role = ModelRole::Media;
    music.modality = "audio_generation";
    music.capabilities = {"audio_generation"};
    music.n_slots = 1;
    music.min_slots = 1;
    music.vram_required_mb = 8000;
    registry.register_model(chat);
    registry.register_model(music);
    BackendCoordinator coordinator(registry);
    coordinator.set_vram_budget(32000, 1000);

    REQUIRE(coordinator.swap_to("chat"));
    coordinator.update_vram_observation(21000, 32000);
    CHECK(coordinator.vram_available_mb() == 10000);
    REQUIRE(coordinator.swap_to("music"));

    CHECK(coordinator.is_loaded("chat"));
    CHECK(coordinator.is_loaded("music"));
    CHECK(coordinator.get_loaded_model() == "chat");
    CHECK(coordinator.last_resource_decision() ==
          "music fits live GPU headroom");
}

TEST_CASE("BackendCoordinator: a resident model paged out of VRAM is evicted before a swap",
          "[model][coordinator][residency][concurrency]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(info);
        backend->vram_mb.store(info.vram_required_mb);
        backend->max_slots.store(1);
        backend->busy_slots.assign(1, 0);
        return backend;
    });
    for (const auto* name : {"qwen", "flint"}) {
        auto info = make_info(name);
        info.n_slots = 1;
        info.min_slots = 1;
        info.vram_required_mb = 30000;
        registry.register_model(info);
    }
    BackendCoordinator coordinator(registry);
    coordinator.set_vram_budget(32624, 2048);
    REQUIRE(coordinator.swap_to("qwen"));

    coordinator.update_vram_observation(500, 32624, 26984);
    CHECK(coordinator.vram_available_mb() == 32624 - 2048 - 26984);
    REQUIRE(coordinator.swap_to("flint"));

    CHECK_FALSE(coordinator.is_loaded("qwen"));
    CHECK(coordinator.is_loaded("flint"));
}

TEST_CASE("BackendCoordinator: a VRAM sample taken before a load finished is ignored",
          "[model][coordinator][residency][concurrency]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(info);
        backend->vram_mb.store(info.vram_required_mb);
        return backend;
    });
    auto chat = make_info("chat");
    chat.vram_required_mb = 26000;
    registry.register_model(chat);
    BackendCoordinator coordinator(registry);
    coordinator.set_vram_budget(32000, 1000);

    const auto before_load = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
    REQUIRE(coordinator.swap_to("chat"));
    coordinator.update_vram_observation(500, 32000, 0, before_load);
    CHECK(coordinator.vram_available_mb() == 5000);
    coordinator.update_vram_observation(21000, 32000);
    CHECK(coordinator.vram_available_mb() == 10000);
}

TEST_CASE("BackendCoordinator: invalid live VRAM falls back to declared capacity",
          "[model][coordinator][residency][concurrency]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(info);
        backend->vram_mb.store(info.vram_required_mb);
        backend->max_slots.store(1);
        backend->busy_slots.assign(1, 0);
        return backend;
    });
    auto chat = make_info("chat");
    chat.n_slots = 1;
    chat.min_slots = 1;
    chat.vram_required_mb = 26000;
    auto music = make_info("music");
    music.role = ModelRole::Media;
    music.modality = "audio_generation";
    music.capabilities = {"audio_generation"};
    music.n_slots = 1;
    music.min_slots = 1;
    music.vram_required_mb = 8000;
    registry.register_model(chat);
    registry.register_model(music);
    BackendCoordinator coordinator(registry);
    coordinator.set_vram_budget(32000, 1000);

    REQUIRE(coordinator.swap_to("chat"));
    coordinator.update_vram_observation(21000, 32000);
    CHECK(coordinator.vram_available_mb() == 10000);
    coordinator.update_vram_observation(-1, 32000);
    CHECK(coordinator.vram_available_mb() == 5000);
    REQUIRE(coordinator.swap_to("music"));

    CHECK_FALSE(coordinator.is_loaded("chat"));
    CHECK(coordinator.is_loaded("music"));
}

TEST_CASE("BackendCoordinator: incomplete live accounting uses declared capacity",
          "[model][coordinator][residency][concurrency]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(info);
        backend->vram_mb.store(info.vram_required_mb);
        backend->max_slots.store(1);
        backend->busy_slots.assign(1, 0);
        if (info.name == "image") {
            backend->live_vram_accounting.store(false);
        }
        return backend;
    });
    auto image = make_info("image");
    image.role = ModelRole::Media;
    image.modality = "image";
    image.capabilities = {"image_generation"};
    image.n_slots = 1;
    image.min_slots = 1;
    image.vram_required_mb = 4000;
    auto chat = make_info("chat");
    chat.n_slots = 1;
    chat.min_slots = 1;
    chat.vram_required_mb = 28000;
    registry.register_model(image);
    registry.register_model(chat);
    BackendCoordinator coordinator(registry);
    coordinator.set_vram_budget(32000, 1000);

    REQUIRE(coordinator.swap_to("image"));
    coordinator.update_vram_observation(2000, 32000);
    CHECK(coordinator.vram_available_mb() == 25000);
    REQUIRE(coordinator.swap_to("chat"));

    CHECK_FALSE(coordinator.is_loaded("image"));
    CHECK(coordinator.is_loaded("chat"));
}

TEST_CASE("BackendCoordinator: live headroom reserves lazy resident allocations",
          "[model][coordinator][residency][concurrency]") {
    ModelRegistry registry;
    IModelMock* music_backend = nullptr;
    registry.set_factory([&music_backend](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(info);
        backend->vram_mb.store(info.vram_required_mb);
        backend->max_slots.store(1);
        backend->busy_slots.assign(1, 0);
        if (info.name == "music") {
            backend->additional_vram_mb.store(8000);
            music_backend = backend.get();
        }
        return backend;
    });
    auto chat = make_info("chat");
    chat.n_slots = 1;
    chat.min_slots = 1;
    chat.vram_required_mb = 21000;
    auto music = make_info("music");
    music.role = ModelRole::Media;
    music.modality = "audio_generation";
    music.capabilities = {"audio_generation"};
    music.n_slots = 1;
    music.min_slots = 1;
    music.vram_required_mb = 8000;
    registry.register_model(chat);
    registry.register_model(music);
    BackendCoordinator coordinator(registry);
    coordinator.set_vram_budget(32000, 1000);

    REQUIRE(coordinator.swap_to("chat"));
    coordinator.update_vram_observation(21000, 32000);
    REQUIRE(coordinator.swap_to("music"));
    REQUIRE(music_backend != nullptr);
    coordinator.update_vram_observation(21000, 32000);

    CHECK(coordinator.vram_available_mb() == 2000);
}

TEST_CASE("BackendCoordinator: live pressure prevents unsafe co-residency",
          "[model][coordinator][residency][concurrency]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(info);
        backend->vram_mb.store(info.vram_required_mb);
        backend->max_slots.store(1);
        backend->busy_slots.assign(1, 0);
        return backend;
    });
    auto chat = make_info("chat");
    chat.n_slots = 1;
    chat.min_slots = 1;
    chat.vram_required_mb = 4000;
    auto image = make_info("image");
    image.role = ModelRole::Media;
    image.modality = "image";
    image.capabilities = {"image_generation"};
    image.n_slots = 1;
    image.min_slots = 1;
    image.vram_required_mb = 4000;
    registry.register_model(chat);
    registry.register_model(image);
    BackendCoordinator coordinator(registry);
    coordinator.set_vram_budget(32000, 1000);

    REQUIRE(coordinator.swap_to("chat"));
    coordinator.update_vram_observation(29000, 32000);
    REQUIRE(coordinator.swap_to("image"));

    CHECK_FALSE(coordinator.is_loaded("chat"));
    CHECK(coordinator.is_loaded("image"));
}

TEST_CASE("BackendCoordinator: co-resident GPU models use independent admission pools",
          "[model][coordinator][queue][residency][concurrency]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(info);
        backend->vram_mb.store(info.vram_required_mb);
        backend->max_slots.store(1);
        backend->busy_slots.assign(1, 0);
        return backend;
    });
    auto chat = make_info("chat");
    chat.n_slots = 1;
    chat.min_slots = 1;
    chat.vram_required_mb = 20000;
    auto image = make_info("image");
    image.role = ModelRole::Media;
    image.modality = "image";
    image.capabilities = {"image_generation"};
    image.n_slots = 1;
    image.min_slots = 1;
    image.vram_required_mb = 4000;
    registry.register_model(chat);
    registry.register_model(image);
    BackendCoordinator coordinator(registry);
    coordinator.set_vram_budget(32000, 1000);
    REQUIRE(coordinator.swap_to("chat"));
    REQUIRE(coordinator.swap_to("image"));

    const auto chat_slot = coordinator.acquire_slot("chat");
    REQUIRE(chat_slot);
    AcquireSlotOptions immediate;
    immediate.block = false;
    const auto image_slot = coordinator.acquire_slot("image", immediate);
    REQUIRE(image_slot);
    CHECK(coordinator.active_request_count() == 2);
    CHECK(coordinator.active_request_count("chat") == 1);
    CHECK(coordinator.active_request_count("image") == 1);
    REQUIRE(coordinator.release_slot("image", *image_slot));
    REQUIRE(coordinator.release_slot("chat", *chat_slot));
}

TEST_CASE("BackendCoordinator: co-resident model execution overlaps",
          "[model][coordinator][execution][residency][concurrency]") {
    ModelRegistry registry;
    IModelMock* chat_backend = nullptr;
    ImageBackendMock* image_backend = nullptr;
    registry.set_factory(
        [&chat_backend, &image_backend](const ModelInfo& info)
            -> std::unique_ptr<IBackend> {
            if (info.supports("image_generation")) {
                auto backend = std::make_unique<ImageBackendMock>(info);
                image_backend = backend.get();
                return backend;
            }
            auto backend = std::make_unique<IModelMock>(info);
            backend->vram_mb.store(info.vram_required_mb);
            backend->max_slots.store(1);
            backend->busy_slots.assign(1, 0);
            chat_backend = backend.get();
            return backend;
        });
    auto chat = make_info("chat");
    chat.n_slots = 1;
    chat.min_slots = 1;
    chat.vram_required_mb = 20000;
    auto image = make_info("image");
    image.role = ModelRole::Media;
    image.modality = "image";
    image.capabilities = {"image_generation"};
    image.n_slots = 1;
    image.min_slots = 1;
    image.vram_required_mb = 4000;
    registry.register_model(chat);
    registry.register_model(image);
    BackendCoordinator coordinator(registry);
    coordinator.set_vram_budget(32000, 1000);
    REQUIRE(coordinator.swap_to("chat"));
    REQUIRE(coordinator.swap_to("image"));
    REQUIRE(chat_backend != nullptr);
    REQUIRE(image_backend != nullptr);

    std::mutex rendezvous_mutex;
    std::condition_variable rendezvous_cv;
    int arrivals = 0;
    const auto rendezvous = [&] {
        std::unique_lock<std::mutex> lock(rendezvous_mutex);
        ++arrivals;
        rendezvous_cv.notify_all();
        return rendezvous_cv.wait_for(
            lock, std::chrono::seconds{1}, [&] { return arrivals == 2; });
    };
    chat_backend->execution_gate = rendezvous;
    image_backend->execution_gate = rendezvous;

    const auto chat_slot = coordinator.acquire_slot("chat");
    const auto image_slot = coordinator.acquire_slot("image");
    REQUIRE(chat_slot);
    REQUIRE(image_slot);
    auto chat_execution = std::async(std::launch::async, [&] {
        return coordinator.predict("chat", *chat_slot, InferenceRequest{});
    });
    auto image_execution = std::async(std::launch::async, [&] {
        return coordinator.generate_images(
            "image", *image_slot, ImageGenerationRequest{}, {});
    });

    REQUIRE(chat_execution.wait_for(std::chrono::seconds{2}) ==
            std::future_status::ready);
    REQUIRE(image_execution.wait_for(std::chrono::seconds{2}) ==
            std::future_status::ready);
    CHECK(chat_execution.get());
    CHECK(image_execution.get());
    REQUIRE(coordinator.release_slot("image", *image_slot));
    REQUIRE(coordinator.release_slot("chat", *chat_slot));
}

TEST_CASE("BackendCoordinator: shrinks idle capacity before loading", "[model][coordinator][residency]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        return backend;
    });
    auto a = make_info("a");
    a.vram_fixed_mb = 3000;
    a.vram_per_slot_mb = 1000;
    a.vram_required_mb = 5000;
    auto b = make_info("b");
    b.vram_required_mb = 5000;
    reg.register_model(a);
    reg.register_model(b);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(9000, 0);

    REQUIRE(coordinator.swap_to("a").has_value());
    REQUIRE(coordinator.swap_to("b").has_value());
    REQUIRE(coordinator.is_loaded("a"));
    REQUIRE(coordinator.is_loaded("b"));
    REQUIRE(coordinator.get_backend("a")->n_slots() == 1);
    REQUIRE(coordinator.get_vram_usage() == 9000);
}

TEST_CASE("Slot policy weighs reloads against waiting", "[model][residency][slots]") {
    ModelCost cost;
    cost.load_ms = 17000;
    cost.request_ms = 10000;
    cost.prompt_tokens = 20000;
    cost.prompt_ms_per_token = 0.1;
    CHECK_FALSE(growing_pays(cost, 1, 8, 1));
    CHECK_FALSE(growing_pays(cost, 1, 8, 2));
    CHECK(growing_pays(cost, 1, 8, 8));
    CHECK_FALSE(growing_pays(cost, 2, 8, 8));
    CHECK_FALSE(growing_pays(cost, 8, 8, 20));
    cost.waited_ms = 30000;
    CHECK(growing_pays(cost, 1, 8, 2));
    CHECK_FALSE(growing_pays(cost, 1, 8, 1));
    cost.waited_ms = 0;
    CHECK_FALSE(growing_pays(cost, 1, 8, 8, 60000));
    cost.request_ms = 0;
    CHECK_FALSE(growing_pays(cost, 1, 8, 8));
    const auto start = ModelCost::clock::now();
    add_wait(cost, 10000, start);
    add_wait(cost, 0, start + std::chrono::minutes{60});
    CHECK(cost.waited_ms < 100);
}

TEST_CASE("Capacity plan frees the least recently used model first", "[model][residency][slots]") {
    const auto now = ModelCost::clock::now();
    const auto option = [now](const char* name, int idle_minutes, int fixed_mb, int slot_mb, int slots, int min_slots) {
        CapacityOption value{name, now - std::chrono::minutes{idle_minutes}, fixed_mb + slot_mb * slots, true, {}};
        for (int count = slots - 1; count >= min_slots; --count) {
            value.smaller.emplace_back(count, fixed_mb + slot_mb * count);
        }
        return value;
    };
    const auto chat = [&](int idle_minutes) { return option("chat", idle_minutes, 22240, 555, 8, 4); };
    const auto decision = [&](int idle_minutes) { return option("decision", idle_minutes, 3791, 0, 1, 1); };
    const auto check = [](const std::vector<CapacityStep>& steps,
                          const std::vector<std::pair<std::string, int>>& expected) {
        REQUIRE(steps.size() == expected.size());
        for (std::size_t index = 0; index < steps.size(); ++index) {
            CHECK(steps[index].name == expected[index].first);
            CHECK(steps[index].slots == expected[index].second);
        }
    };

    const auto plan = [](const std::vector<CapacityOption>& options, int required_mb) {
        return plan_capacity(options, required_mb, [&options](const PlannedSlots& planned) {
            int free_mb = 0;
            for (const CapacityOption& value : options) {
                const auto target = planned.find(value.name);
                if (target == planned.end()) continue;
                const auto smaller = std::ranges::find(value.smaller, target->second, &std::pair<int, int>::first);
                free_mb += value.vram_mb - (smaller == value.smaller.end() ? 0 : smaller->second);
            }
            return free_mb;
        });
    };

    check(plan({chat(60), decision(1)}, 1100), {{"chat", 6}});
    check(plan({chat(1), decision(60)}, 1100), {{"decision", 0}});
    check(plan({chat(1), decision(60)}, 4500), {{"decision", 0}, {"chat", 6}});
    check(plan({chat(60), decision(1)}, 3000), {{"chat", 0}});
    check(plan({chat(1), decision(60)}, 20000), {{"chat", 0}});
    check(plan({chat(60), decision(1)}, 60000), {});

    auto pinned = chat(60);
    pinned.can_unload = false;
    check(plan({pinned, decision(1)}, 3000), {{"decision", 0}});
    check(plan({pinned, decision(1)}, 5000), {{"chat", 4}, {"decision", 0}});
}

TEST_CASE("BackendCoordinator: a model counted twice gives up only the slots it must",
          "[model][coordinator][residency][slots]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        backend->live_vram_accounting.store(i.name != "chat");
        backend->max_slots.store(i.n_slots);
        backend->busy_slots.assign(i.n_slots, 0);
        return backend;
    });
    auto chat = make_info("chat");
    chat.n_slots = chat.concurrency_limit = 4;
    chat.min_slots = 1;
    chat.vram_fixed_mb = 1000;
    chat.vram_per_slot_mb = 1000;
    chat.vram_required_mb = 5000;
    auto speech = make_info("speech");
    speech.vram_required_mb = 2000;
    reg.register_model(chat);
    reg.register_model(speech);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(10000, 0);
    REQUIRE(coordinator.swap_to("chat"));
    coordinator.update_vram_observation(5000, 10000);
    REQUIRE(coordinator.vram_available_mb() == 0);

    REQUIRE(coordinator.swap_to("speech"));
    CHECK(coordinator.get_backend("chat")->n_slots() == 3);
}

TEST_CASE("BackendCoordinator: a slow model shrinks instead of unloading the first time",
          "[model][coordinator][residency][slots]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        backend->max_slots.store(i.n_slots);
        backend->busy_slots.assign(i.n_slots, 0);
        return backend;
    });
    auto old_model = make_info("old");
    old_model.vram_required_mb = 2000;
    auto chat = make_info("chat");
    chat.n_slots = chat.concurrency_limit = 4;
    chat.min_slots = 1;
    chat.vram_fixed_mb = 3000;
    chat.vram_per_slot_mb = 1000;
    chat.vram_required_mb = 7000;
    auto speech = make_info("speech");
    speech.vram_required_mb = 3000;
    reg.register_model(old_model);
    reg.register_model(chat);
    reg.register_model(speech);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(9000, 0);
    REQUIRE(coordinator.swap_to("old"));
    REQUIRE(coordinator.swap_to("chat"));

    REQUIRE(coordinator.swap_to("speech"));
    CHECK_FALSE(coordinator.is_loaded("old"));
    CHECK(coordinator.is_loaded("chat"));
    CHECK(coordinator.get_backend("chat")->n_slots() == 3);
}

TEST_CASE("Graphics card names match by part, and Vulkan backends are pinned to one card", "[model][gpu]") {
    CHECK(gpu_name_matches("NVIDIA GeForce RTX 2060 SUPER", "rtx 2060"));
    CHECK_FALSE(gpu_name_matches("AMD Radeon AI PRO R9700", "2060"));
    CHECK_FALSE(gpu_name_matches("AMD Radeon AI PRO R9700", ""));
    CHECK(pin_vulkan_backend("vulkan", "Vulkan1") == "Vulkan1");
    CHECK(pin_vulkan_backend("diffusion=vulkan0,te=cpu", "Vulkan1") == "Vulkan1,diffusion=Vulkan1,te=cpu");
    CHECK(pin_vulkan_backend("cpu", "Vulkan1") == "cpu");
}

TEST_CASE("BackendCoordinator: a model on a second card does not disturb the first",
          "[model][coordinator][residency][gpu]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        return backend;
    });
    const auto add = [&reg](const char* name, int vram_mb, const char* device) {
        auto info = make_info(name);
        info.vram_required_mb = vram_mb;
        info.device = device;
        reg.register_model(info);
    };
    add("chat", 27000, "");
    add("decision", 3800, "2060");
    add("speech", 2000, "RTX 2060");
    add("large", 5000, "2060");
    add("other", 9000, "");
    add("missing", 1000, "RTX 9999");
    add("small", 1000, "2060");
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(32000, 1000);
    const auto report = [&coordinator](int first_used, int second_used) {
        coordinator.update_gpu_memory({{"AMD Radeon AI PRO R9700", first_used, 32000},
                                       {"NVIDIA GeForce RTX 2060 SUPER", second_used, 8000}},
                                      std::chrono::steady_clock::now());
    };
    report(-1, -1);

    REQUIRE(coordinator.swap_to("chat"));
    REQUIRE(coordinator.swap_to("decision"));
    REQUIRE(coordinator.swap_to("speech"));
    CHECK(coordinator.get_loaded_models() == std::vector<std::string>{"chat", "decision", "speech"});

    SECTION("a full second card frees only its own models") {
        REQUIRE(coordinator.swap_to("large"));
        CHECK(coordinator.is_loaded("chat"));
        CHECK_FALSE(coordinator.is_loaded("decision"));
    }
    SECTION("a full first card frees only its own models") {
        REQUIRE(coordinator.swap_to("other"));
        CHECK_FALSE(coordinator.is_loaded("chat"));
        CHECK(coordinator.is_loaded("decision"));
        CHECK(coordinator.is_loaded("speech"));
    }
    SECTION("measured use is applied to its own card") {
        report(27500, 7900);
        CHECK(coordinator.vram_available_mb() == 32000 - 27500 - 500);
    }
    SECTION("a request waiting for one card does not hold up the other") {
        const auto chat_lease = coordinator.acquire_slot("chat");
        REQUIRE(chat_lease);
        Result<int> blocked = Err<int>(ErrorCode::Internal, "not completed");
        std::jthread waiter([&] {
            AcquireSlotOptions options;
            options.timeout = std::chrono::seconds{5};
            options.priority = 100;
            options.prepare = [&] { return coordinator.swap_to("other"); };
            blocked = coordinator.acquire_slot("other", options);
        });
        for (int attempt = 0; attempt < 500 &&
             coordinator.last_resource_decision().find("waiting for active residency") == std::string::npos; ++attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
        AcquireSlotOptions options;
        options.timeout = std::chrono::milliseconds{500};
        const auto decision_lease = coordinator.acquire_slot("decision", options);
        CHECK(decision_lease);
        CHECK(coordinator.queued_request_count() == 1);
        REQUIRE(coordinator.release_slot("chat", *chat_lease));
        waiter.join();
        CHECK(blocked);
        CHECK(coordinator.is_loaded("decision"));
    }
    SECTION("models that are fully counted in measured use are not counted twice") {
        report(27500, 5900);
        REQUIRE(coordinator.swap_to("small"));
        CHECK(coordinator.is_loaded("decision"));
        CHECK(coordinator.is_loaded("speech"));
    }
    SECTION("a voice session protects its chat model but not from its own speech or the other card") {
        REQUIRE(coordinator.unload("speech"));
        REQUIRE(coordinator.unload("decision"));
        const auto token = coordinator.reserve_priority_session("voice", "chat", std::chrono::seconds{5});
        CHECK(coordinator.swap_to("speech"));
        CHECK(coordinator.swap_to("decision"));
        const auto refused = coordinator.swap_to("other");
        REQUIRE_FALSE(refused);
        CHECK(refused.error().code == ErrorCode::ResourceBusy);
        CHECK(coordinator.is_loaded("chat"));
        AcquireSlotOptions options;
        options.timeout = std::chrono::milliseconds{500};
        CHECK(coordinator.acquire_slot("decision", options));
        coordinator.release_priority_session("voice", token);
    }
    SECTION("the load report estimates the wait for memory per card") {
        coordinator.set_swap_hysteresis(std::chrono::seconds{15}, std::chrono::seconds{60});
        const auto chat_lease = coordinator.acquire_slot("chat");
        REQUIRE(chat_lease);
        std::map<std::string, ModelReport> models;
        for (ModelReport& model : coordinator.report()) models[model.name] = std::move(model);
        CHECK(models.size() == 7);
        CHECK(models["chat"].loaded);
        CHECK(models["chat"].active == 1);
        CHECK_FALSE(models["large"].loaded);
        CHECK(models["small"].make_room_ms == 0.0);
        REQUIRE(models["large"].make_room_ms);
        CHECK(*models["large"].make_room_ms > 10000.0);
        CHECK_FALSE(models["other"].make_room_ms);
        REQUIRE(coordinator.release_slot("chat", *chat_lease));
        const std::vector<ModelReport> one = coordinator.report("other");
        REQUIRE(one.size() == 1);
        CHECK(one[0].make_room_ms);
        CHECK(coordinator.report("unknown").empty());
    }
    SECTION("a card that is not fitted is ignored") {
        CHECK(coordinator.swap_to("missing"));
        CHECK(coordinator.is_loaded("chat"));
    }
}

TEST_CASE("BackendCoordinator: a model without a device setting goes to the best card",
          "[model][coordinator][residency][gpu]") {
    ModelRegistry reg;
    std::map<std::string, std::string> built_for;
    std::string broken_card;
    std::string uncreatable_card;
    reg.set_factory([&](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        if (!uncreatable_card.empty() && i.device == uncreatable_card) return nullptr;
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        backend->load_should_fail.store(!broken_card.empty() && i.device == broken_card);
        built_for[i.name] = i.device;
        return backend;
    });
    const auto add = [&reg](const char* name, int vram_mb) {
        auto info = make_info(name);
        info.vram_required_mb = vram_mb;
        reg.register_model(info);
    };
    add("chat", 27000);
    add("decision", 3800);
    add("speech", 2500);
    add("medium", 5500);
    add("large", 20000);
    add("impossible", 120000);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(32000, 1000);
    const std::string big = "AMD Radeon AI PRO R9700";
    const std::string small = "NVIDIA GeForce RTX 2060 SUPER";
    coordinator.update_gpu_memory({{big, -1, 32000}, {small, -1, 8000}}, std::chrono::steady_clock::now());
    const auto card_of = [&coordinator](const std::string& name) {
        for (const auto& resident : coordinator.residency()) if (resident.name == name) return resident.gpu;
        return std::string{};
    };
    const auto use = [&coordinator](const std::string& name) {
        const auto slot = coordinator.acquire_slot(name);
        REQUIRE(slot);
        REQUIRE(coordinator.release_slot(name, *slot));
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    };

    SECTION("small models take the small card and leave the large one free") {
        REQUIRE(coordinator.swap_to("decision"));
        REQUIRE(coordinator.swap_to("speech"));
        REQUIRE(coordinator.swap_to("chat"));
        CHECK(card_of("decision") == small);
        CHECK(card_of("speech") == small);
        CHECK(card_of("chat") == big);
        CHECK(built_for["decision"] == small);
        CHECK(built_for["chat"].empty());
    }
    SECTION("the card whose models are unused longest makes room") {
        REQUIRE(coordinator.swap_to("chat"));
        REQUIRE(coordinator.swap_to("decision"));
        REQUIRE(coordinator.swap_to("speech"));
        const bool chat_is_older = GENERATE(true, false);
        use(chat_is_older ? "chat" : "decision");
        use(chat_is_older ? "decision" : "speech");
        use(chat_is_older ? "speech" : "chat");
        REQUIRE(coordinator.swap_to("medium"));
        CHECK(card_of("medium") == (chat_is_older ? big : small));
        CHECK(coordinator.is_loaded("chat") == !chat_is_older);
        CHECK(coordinator.is_loaded("speech") == chat_is_older);
    }
    SECTION("a model that fits only the large card clears it, however recently it was used") {
        REQUIRE(coordinator.swap_to("decision"));
        REQUIRE(coordinator.swap_to("chat"));
        use("chat");
        REQUIRE(coordinator.swap_to("large"));
        CHECK(card_of("large") == big);
        CHECK(coordinator.is_loaded("decision"));
    }
    SECTION("a busy card does not stop a load on the other") {
        REQUIRE(coordinator.swap_to("chat"));
        REQUIRE(coordinator.swap_to("decision"));
        const auto slot = coordinator.acquire_slot("chat");
        REQUIRE(slot);
        REQUIRE(coordinator.swap_to("medium"));
        CHECK(card_of("medium") == small);
        CHECK_FALSE(coordinator.is_loaded("decision"));
        REQUIRE(coordinator.release_slot("chat", *slot));
    }
    SECTION("a model that fits no card is refused and nothing is unloaded") {
        REQUIRE(coordinator.swap_to("chat"));
        const auto refused = coordinator.swap_to("impossible");
        REQUIRE_FALSE(refused);
        CHECK(refused.error().code == ErrorCode::OutOfMemory);
        CHECK(coordinator.is_loaded("chat"));
    }
    SECTION("a card that cannot run the model is skipped for the next one") {
        broken_card = small;
        REQUIRE(coordinator.swap_to("decision"));
        CHECK(card_of("decision") == big);
        broken_card.clear();
    }
    SECTION("a card on which the runtime cannot be created is skipped too") {
        uncreatable_card = small;
        REQUIRE(coordinator.swap_to("decision"));
        CHECK(card_of("decision") == big);
        uncreatable_card.clear();
    }
    SECTION("losing a card leaves the other one working") {
        REQUIRE(coordinator.swap_to("chat"));
        coordinator.update_gpu_memory({{big, -1, 32000}}, std::chrono::steady_clock::now());
        REQUIRE(coordinator.swap_to("decision"));
        CHECK(card_of("decision") == big);
    }
}

TEST_CASE("BackendCoordinator: a device setting holds before the cards are known and for models without a size",
          "[model][coordinator][residency][gpu]") {
    ModelRegistry reg;
    std::string built_for;
    reg.set_factory([&](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        built_for = i.device;
        return std::make_unique<IModelMock>(i);
    });
    auto info = make_info("pinned");
    info.device = "RTX 2060";
    info.vram_required_mb = GENERATE(0, 2000);
    reg.register_model(info);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(32000, 1000);
    const std::string small = "NVIDIA GeForce RTX 2060 SUPER";
    const std::vector<GpuMemory> cards{{"AMD Radeon AI PRO R9700", -1, 32000}, {small, -1, 8000}};
    const bool known_first = GENERATE(true, false);
    if (known_first) coordinator.update_gpu_memory(cards, std::chrono::steady_clock::now());
    REQUIRE(coordinator.swap_to("pinned"));
    if (!known_first) coordinator.update_gpu_memory(cards, std::chrono::steady_clock::now());
    CHECK(built_for == "RTX 2060");
    REQUIRE(coordinator.residency().size() == 1);
    CHECK(coordinator.residency().front().gpu == small);
}

TEST_CASE("BackendCoordinator: a CPU model is not reported on a graphics card",
          "[model][coordinator][residency][gpu]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IBackend> { return std::make_unique<IModelMock>(i); });
    auto info = make_info("helper");
    info.compute = GENERATE(ModelCompute::Cpu, ModelCompute::VulkanGpu);
    info.role = ModelRole::Media;
    info.admission_pool = "helper";
    info.resource_metadata_explicit = true;
    info.vram_required_mb = 900;
    reg.register_model(info);
    BackendCoordinator coordinator(reg);
    coordinator.update_gpu_memory({{"AMD Radeon AI PRO R9700", -1, 32000}}, std::chrono::steady_clock::now());
    REQUIRE(coordinator.swap_to("helper"));
    REQUIRE(coordinator.residency().size() == 1);
    CHECK(coordinator.residency().front().gpu.empty() == (info.compute == ModelCompute::Cpu));
}

TEST_CASE("BackendCoordinator: the configured budget never exceeds the card that is fitted",
          "[model][coordinator][residency][gpu]") {
    ModelRegistry reg;
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(30000, 1000);
    const GpuMemory large{"AMD Radeon AI PRO R9700", 100, 32000};
    const GpuMemory small{"NVIDIA GeForce RTX 2060 SUPER", 100, 8000};
    const auto now = std::chrono::steady_clock::now();
    coordinator.update_gpu_memory({large, small}, now);
    CHECK(coordinator.vram_budget_mb() == 30000);
    coordinator.update_gpu_memory({small}, now + std::chrono::milliseconds{1});
    CHECK(coordinator.vram_budget_mb() == 8000);
    coordinator.update_gpu_memory({large, small}, now + std::chrono::milliseconds{2});
    CHECK(coordinator.vram_budget_mb() == 30000);
}

TEST_CASE("BackendCoordinator: shrinks once and grows back only when waiting costs more",
          "[model][coordinator][residency][slots]") {
    ModelRegistry reg;
    IModelMock* big = nullptr;
    reg.set_factory([&](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        if (i.name == "big") {
            big = backend.get();
            backend->max_slots.store(i.n_slots);
            backend->busy_slots.assign(i.n_slots, 0);
        }
        return backend;
    });
    auto large = make_info("big");
    large.n_slots = large.concurrency_limit = 4;
    large.min_slots = 1;
    large.vram_fixed_mb = 3000;
    large.vram_per_slot_mb = 1000;
    large.vram_required_mb = 7000;
    auto small = make_info("small");
    small.vram_required_mb = 4000;
    auto huge = make_info("huge");
    huge.vram_required_mb = 8000;
    reg.register_model(large);
    reg.register_model(small);
    reg.register_model(huge);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(9000, 0);
    REQUIRE(coordinator.swap_to("big"));

    SECTION("a model that cannot fit either way is not worth a resize") {
        REQUIRE(coordinator.swap_to("huge"));
        CHECK_FALSE(coordinator.is_loaded("big"));
    }
    SECTION("the second model fits after one resize") {
        REQUIRE(coordinator.swap_to("small"));
        CHECK(coordinator.is_loaded("big"));
        REQUIRE(big->n_slots() == 2);
        CHECK(coordinator.last_resource_decision().find("shrunk big to 2 slots") != std::string::npos);

        const bool measured = GENERATE(true, false);
        AcquireSlotOptions options;
        options.timeout = std::chrono::seconds{5};
        auto first = coordinator.acquire_slot("big", options);
        auto second = coordinator.acquire_slot("big", options);
        REQUIRE(first);
        REQUIRE(second);
        if (measured) REQUIRE(coordinator.predict("big", *first, InferenceRequest{}));
        std::vector<std::future<Result<int>>> queued;
        for (int i = 0; i < 4; ++i) {
            queued.push_back(std::async(std::launch::async, [&] {
                auto slot = coordinator.acquire_slot("big", options);
                if (slot) {
                    std::this_thread::sleep_for(std::chrono::milliseconds{20});
                    (void)coordinator.release_slot("big", *slot);
                }
                return slot;
            }));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{150});
        REQUIRE(coordinator.release_slot("big", *first));
        AcquireSlotOptions brief;
        brief.timeout = std::chrono::seconds{1};
        const auto other = coordinator.acquire_slot("small", brief);
        REQUIRE(other);
        REQUIRE(coordinator.release_slot("small", *other));
        REQUIRE(coordinator.release_slot("big", *second));
        for (auto& slot : queued) CHECK(slot.get());
        CHECK(big->n_slots() == (measured ? 4 : 2));
        CHECK(coordinator.is_loaded("small") == !measured);
    }
}

TEST_CASE("BackendCoordinator: active model defers eviction", "[model][coordinator][residency]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        return backend;
    });
    auto a = make_info("a");
    a.vram_fixed_mb = 3000;
    a.vram_per_slot_mb = 1000;
    a.vram_required_mb = 5000;
    auto b = make_info("b");
    b.vram_required_mb = 5000;
    reg.register_model(a);
    reg.register_model(b);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(9000, 0);

    REQUIRE(coordinator.swap_to("a").has_value());
    auto slot = coordinator.acquire_slot("a");
    REQUIRE(slot.has_value());
    auto result = coordinator.swap_to("b");
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error().code == ErrorCode::ResourceBusy);
    REQUIRE(coordinator.is_loaded("a"));
    REQUIRE_FALSE(coordinator.is_loaded("b"));
    REQUIRE(coordinator.release_slot("a", *slot).has_value());
}

TEST_CASE("BackendCoordinator: impossible residency remains a hard VRAM error",
          "[model][coordinator][residency]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        return backend;
    });
    auto model = make_info("too-large");
    model.vram_required_mb = 10000;
    reg.register_model(model);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(9000, 0);

    auto result = coordinator.swap_to("too-large");
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == ErrorCode::OutOfMemory);
}

TEST_CASE("BackendCoordinator: capacity-blocked request stays queued until active release",
          "[model][coordinator][queue][residency]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        backend->max_slots.store(1);
        backend->busy_slots.assign(1, 0);
        return backend;
    });
    auto active = make_info("gemma");
    active.vram_required_mb = 5000;
    active.n_slots = 1;
    active.min_slots = 1;
    auto waiting = make_info("qwen");
    waiting.vram_required_mb = 5000;
    waiting.n_slots = 1;
    waiting.min_slots = 1;
    reg.register_model(active);
    reg.register_model(waiting);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(9000, 0);

    REQUIRE(coordinator.swap_to("gemma").has_value());
    auto held = coordinator.acquire_slot("gemma");
    REQUIRE(held.has_value());

    Result<int> result = Err<int>(ErrorCode::Internal, "not run");
    std::jthread waiter([&] {
        AcquireSlotOptions options;
        options.timeout = std::chrono::seconds{2};
        options.prepare = [&] { return coordinator.swap_to("qwen"); };
        result = coordinator.acquire_slot("qwen", options);
    });
    for (int attempt = 0; attempt < 500 &&
         coordinator.last_resource_decision().find("waiting for active residency") ==
             std::string::npos;
         ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    CHECK(coordinator.last_resource_decision().find("waiting for active residency") !=
          std::string::npos);
    CHECK_FALSE(coordinator.is_loaded("qwen"));
    REQUIRE(coordinator.release_slot("gemma", *held).has_value());
    waiter.join();

    REQUIRE(result.has_value());
    CHECK_FALSE(coordinator.is_loaded("gemma"));
    CHECK(coordinator.is_loaded("qwen"));
    REQUIRE(coordinator.release_slot("qwen", *result).has_value());
}

TEST_CASE("BackendCoordinator: blocked high priority residency waiter prevents lower priority slot admission",
          "[model][coordinator][queue][residency][priority]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& info) -> std::unique_ptr<IModel> {
        auto backend = std::make_unique<IModelMock>(info);
        backend->vram_mb.store(info.vram_required_mb);
        if (info.name == "qwen3.8-27b") {
            backend->max_slots.store(4);
            backend->busy_slots.assign(4, 0);
        } else {
            backend->max_slots.store(1);
            backend->busy_slots.assign(1, 0);
        }
        return backend;
    });

    auto active = make_info("qwen3.8-27b");
    active.vram_fixed_mb = 2000;
    active.vram_per_slot_mb = 1500;
    active.vram_required_mb = 8000;
    active.n_slots = 4;
    active.min_slots = 1;
    active.concurrency_limit = 4;
    active.admission_pool = "qwen3.8-27b";
    auto urgent = make_info("qwen3.5-4b");
    urgent.vram_required_mb = 4000;
    urgent.n_slots = 1;
    urgent.min_slots = 1;
    urgent.concurrency_limit = 1;
    urgent.admission_pool = "qwen3.5-4b";
    auto sidecar = make_info("whisper-cpu");
    sidecar.role = ModelRole::Media;
    sidecar.compute = ModelCompute::Cpu;
    sidecar.vram_required_mb = 0;
    sidecar.n_slots = 1;
    sidecar.min_slots = 1;
    sidecar.admission_pool = "whisper-cpu";
    sidecar.resource_metadata_explicit = true;
    reg.register_model(active);
    reg.register_model(urgent);
    reg.register_model(sidecar);

    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(9000, 0);
    REQUIRE(coordinator.swap_to(active.name));
    REQUIRE(coordinator.load(sidecar.name));
    const auto active_lease = coordinator.acquire_slot(active.name);
    REQUIRE(active_lease);

    Result<int> urgent_result = Err<int>(ErrorCode::Internal, "not completed");
    std::jthread urgent_waiter([&] {
        AcquireSlotOptions options;
        options.timeout = std::chrono::seconds{2};
        options.priority = 100;
        options.prepare = [&] { return coordinator.swap_to(urgent.name); };
        urgent_result = coordinator.acquire_slot(urgent.name, options);
    });
    for (int attempt = 0; attempt < 500 &&
         coordinator.last_resource_decision().find("waiting for active residency") ==
             std::string::npos;
         ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    REQUIRE(coordinator.last_resource_decision().find("waiting for active residency") !=
            std::string::npos);
    coordinator.update_vram_observation(8000, 9000);

    std::atomic<bool> lower_acquired{false};
    Result<int> lower_result = Err<int>(ErrorCode::Internal, "not completed");
    std::jthread lower_waiter([&] {
        AcquireSlotOptions options;
        options.timeout = std::chrono::seconds{2};
        options.priority = 0;
        lower_result = coordinator.acquire_slot(active.name, options);
        lower_acquired.store(lower_result.has_value());
    });
    for (int attempt = 0; attempt < 100 && coordinator.queued_request_count() < 2; ++attempt)
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    REQUIRE(coordinator.queued_request_count() == 2);
    CHECK(coordinator.queue().front().model == urgent.name);
    std::atomic<bool> sidecar_acquired{false};
    Result<int> sidecar_result = Err<int>(ErrorCode::Internal, "not completed");
    std::jthread sidecar_waiter([&] {
        AcquireSlotOptions options;
        options.timeout = std::chrono::seconds{2};
        sidecar_result = coordinator.acquire_slot(sidecar.name, options);
        sidecar_acquired.store(sidecar_result.has_value());
    });
    for (int attempt = 0; attempt < 100 && !sidecar_acquired.load(); ++attempt)
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    sidecar_waiter.join();
    REQUIRE(sidecar_result.has_value());
    REQUIRE(coordinator.release_slot(sidecar.name, *sidecar_result));
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    CHECK_FALSE(lower_acquired.load());

    if (lower_acquired.load()) {
        REQUIRE(coordinator.release_slot(active.name, *lower_result));
    }
    REQUIRE(coordinator.release_slot(active.name, *active_lease));
    urgent_waiter.join();
    REQUIRE(urgent_result.has_value());
    REQUIRE(coordinator.is_loaded(urgent.name));
    REQUIRE(coordinator.get_backend(active.name)->n_slots() == 2);
    REQUIRE(coordinator.release_slot(urgent.name, *urgent_result));

    lower_waiter.join();
    REQUIRE(lower_result.has_value());
    REQUIRE(coordinator.release_slot(active.name, *lower_result));
}

TEST_CASE("BackendCoordinator: VRAM pressure preserves zero-VRAM voice residency",
          "[model][coordinator][residency][voice]") {
    ModelRegistry reg;
    const auto factory = [](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        backend->max_slots.store(1);
        backend->busy_slots.assign(1, 0);
        return backend;
    };
    reg.set_factory(factory);
    reg.register_factory("sherpa_onnx", factory);
    auto voice = make_info("voice");
    voice.runtime = "sherpa_onnx";
    voice.modality = "audio_speech";
    voice.vram_required_mb = 0;
    voice.n_slots = 1;
    voice.min_slots = 1;
    auto active = make_info("gemma");
    active.vram_required_mb = 5000;
    active.n_slots = 1;
    active.min_slots = 1;
    auto target = make_info("qwen");
    target.vram_required_mb = 5000;
    target.n_slots = 1;
    target.min_slots = 1;
    reg.register_model(voice);
    reg.register_model(active);
    reg.register_model(target);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(9000, 0);

    REQUIRE(coordinator.load("gemma").has_value());
    REQUIRE(coordinator.load("voice").has_value());
    CHECK(coordinator.get_loaded_model() == "gemma");
    auto held = coordinator.acquire_slot("gemma");
    REQUIRE(held.has_value());

    auto blocked = coordinator.swap_to("qwen");
    REQUIRE_FALSE(blocked.has_value());
    CHECK(blocked.error().code == ErrorCode::ResourceBusy);
    CHECK(coordinator.is_loaded("voice"));
    CHECK(coordinator.get_loaded_model() == "gemma");

    REQUIRE(coordinator.release_slot("gemma", *held).has_value());
    REQUIRE(coordinator.swap_to("qwen").has_value());
    CHECK(coordinator.is_loaded("voice"));
    CHECK_FALSE(coordinator.is_loaded("gemma"));
    CHECK(coordinator.is_loaded("qwen"));
    CHECK(coordinator.get_loaded_model() == "qwen");
}

TEST_CASE("BackendCoordinator: resident voice bypasses a capacity-blocked LLM waiter",
          "[model][coordinator][queue][residency][voice]") {
    ModelRegistry reg;
    const auto factory = [](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        backend->max_slots.store(1);
        backend->busy_slots.assign(1, 0);
        return backend;
    };
    reg.set_factory(factory);
    reg.register_factory("sherpa_onnx", factory);
    auto voice = make_info("voice");
    voice.runtime = "sherpa_onnx";
    voice.modality = "audio_speech";
    voice.vram_required_mb = 0;
    voice.n_slots = 1;
    voice.min_slots = 1;
    auto active = make_info("gemma");
    active.vram_required_mb = 5000;
    active.n_slots = 1;
    active.min_slots = 1;
    auto target = make_info("qwen");
    target.vram_required_mb = 5000;
    target.n_slots = 1;
    target.min_slots = 1;
    reg.register_model(voice);
    reg.register_model(active);
    reg.register_model(target);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(9000, 0);
    REQUIRE(coordinator.load("gemma"));
    REQUIRE(coordinator.load("voice"));
    auto held = coordinator.acquire_slot("gemma");
    REQUIRE(held);

    Result<int> qwen_slot = Err<int>(ErrorCode::Internal, "not completed");
    std::jthread waiter([&] {
        AcquireSlotOptions options;
        options.timeout = std::chrono::seconds{2};
        options.prepare = [&] { return coordinator.swap_to("qwen"); };
        qwen_slot = coordinator.acquire_slot("qwen", options);
    });
    for (int attempt = 0; attempt < 100 &&
         coordinator.last_resource_decision().find("waiting") == std::string::npos;
         ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    REQUIRE(coordinator.last_resource_decision().find("waiting") != std::string::npos);

    AcquireSlotOptions voice_options;
    voice_options.timeout = std::chrono::milliseconds{100};
    auto voice_slot = coordinator.acquire_slot("voice", voice_options);
    REQUIRE(voice_slot);
    REQUIRE(coordinator.release_slot("voice", *voice_slot));
    REQUIRE(coordinator.release_slot("gemma", *held));
    waiter.join();
    REQUIRE(qwen_slot);
    REQUIRE(coordinator.release_slot("qwen", *qwen_slot));
}

TEST_CASE("BackendCoordinator: resident voice bypasses a preparing LLM waiter",
          "[model][coordinator][queue][residency][voice]") {
    ModelRegistry reg;
    const auto factory = [](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        backend->max_slots.store(1);
        backend->busy_slots.assign(1, 0);
        if (i.name == "qwen") backend->load_delay_ms.store(300);
        return backend;
    };
    reg.set_factory(factory);
    reg.register_factory("sherpa_onnx", factory);
    auto voice = make_info("voice");
    voice.runtime = "sherpa_onnx";
    voice.modality = "audio_speech";
    voice.vram_required_mb = 0;
    voice.n_slots = 1;
    voice.min_slots = 1;
    auto active = make_info("gemma");
    active.vram_required_mb = 5000;
    active.n_slots = 1;
    active.min_slots = 1;
    auto target = make_info("qwen");
    target.vram_required_mb = 5000;
    target.n_slots = 1;
    target.min_slots = 1;
    reg.register_model(voice);
    reg.register_model(active);
    reg.register_model(target);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(9000, 0);
    REQUIRE(coordinator.load("gemma"));
    REQUIRE(coordinator.load("voice"));
    auto held = coordinator.acquire_slot("gemma");
    REQUIRE(held);

    Result<int> qwen_slot = Err<int>(ErrorCode::Internal, "not completed");
    std::atomic<bool> qwen_acquired{false};
    std::jthread waiter([&] {
        AcquireSlotOptions options;
        options.timeout = std::chrono::seconds{2};
        options.prepare = [&] { return coordinator.swap_to("qwen"); };
        qwen_slot = coordinator.acquire_slot("qwen", options);
        qwen_acquired.store(qwen_slot.has_value());
    });
    for (int attempt = 0; attempt < 500 &&
         coordinator.last_resource_decision().find("waiting") == std::string::npos;
         ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    REQUIRE(coordinator.last_resource_decision().find("waiting") != std::string::npos);
    REQUIRE(coordinator.release_slot("gemma", *held));

    IModelMock* qwen = nullptr;
    for (int attempt = 0; attempt < 500; ++attempt) {
        qwen = const_cast<IModelMock*>(
            dynamic_cast<const IModelMock*>(coordinator.get_backend("qwen")));
        if (qwen && qwen->load_started.load() && !qwen->loaded.load()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    REQUIRE(qwen);
    REQUIRE(qwen->load_started.load());
    REQUIRE_FALSE(qwen->loaded.load());

    AcquireSlotOptions voice_options;
    voice_options.timeout = std::chrono::milliseconds{100};
    auto voice_slot = coordinator.acquire_slot("voice", voice_options);
    REQUIRE(voice_slot);
    std::this_thread::sleep_for(std::chrono::milliseconds{350});
    CHECK_FALSE(qwen_acquired.load());
    REQUIRE(coordinator.release_slot("voice", *voice_slot));
    waiter.join();
    REQUIRE(qwen_slot);
    REQUIRE(coordinator.release_slot("qwen", *qwen_slot));
}

TEST_CASE("BackendCoordinator: runnable voice bypasses a busy loaded waiter",
          "[model][coordinator][queue][residency][voice]") {
    ModelRegistry reg;
    const auto factory = [](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        backend->max_slots.store(1);
        backend->busy_slots.assign(1, 0);
        return backend;
    };
    reg.set_factory(factory);
    reg.register_factory("sherpa_onnx", factory);
    auto chat = make_info("chat");
    chat.n_slots = 1;
    chat.min_slots = 1;
    auto voice = make_info("voice");
    voice.runtime = "sherpa_onnx";
    voice.modality = "audio_speech";
    voice.vram_required_mb = 0;
    voice.n_slots = 1;
    voice.min_slots = 1;
    reg.register_model(chat);
    reg.register_model(voice);
    BackendCoordinator coordinator(reg);
    REQUIRE(coordinator.load("chat"));
    REQUIRE(coordinator.load("voice"));
    auto held = coordinator.acquire_slot("chat");
    REQUIRE(held);

    Result<int> queued = Err<int>(ErrorCode::Internal, "not completed");
    std::jthread waiter([&] {
        AcquireSlotOptions options;
        options.timeout = std::chrono::seconds{2};
        queued = coordinator.acquire_slot("chat", options);
    });
    for (int attempt = 0; attempt < 500 && coordinator.queued_request_count() == 0;
         ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    REQUIRE(coordinator.queued_request_count() == 1);

    AcquireSlotOptions voice_options;
    voice_options.timeout = std::chrono::milliseconds{100};
    auto voice_slot = coordinator.acquire_slot("voice", voice_options);
    REQUIRE(voice_slot);
    REQUIRE(coordinator.release_slot("voice", *voice_slot));
    REQUIRE(coordinator.release_slot("chat", *held));
    waiter.join();
    REQUIRE(queued);
    REQUIRE(coordinator.release_slot("chat", *queued));
}

namespace {

void register_competing_models(ModelRegistry& reg) {
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        backend->max_slots.store(1);
        backend->busy_slots.assign(1, 0);
        return backend;
    });
    for (const char* name : {"a", "b"}) {
        auto info = make_info(name);
        info.vram_required_mb = 5000;
        info.n_slots = 1;
        info.min_slots = 1;
        reg.register_model(info);
    }
}

void run_turn_on_a(BackendCoordinator& coordinator) {
    AcquireSlotOptions options;
    options.timeout = std::chrono::seconds{2};
    options.prepare = [&] { return coordinator.swap_to("a"); };
    auto slot = coordinator.acquire_slot("a", options);
    REQUIRE(slot);
    REQUIRE(coordinator.release_slot("a", *slot));
}

}

TEST_CASE("BackendCoordinator: swap hysteresis keeps a warm model across a tool-call gap",
          "[model][coordinator][queue][residency]") {
    ModelRegistry reg;
    register_competing_models(reg);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(5000, 0);
    coordinator.set_swap_hysteresis(std::chrono::milliseconds{300},
                                    std::chrono::seconds{5});
    run_turn_on_a(coordinator);

    const auto b_started = std::chrono::steady_clock::now();
    Result<int> b_slot = Err<int>(ErrorCode::Internal, "not completed");
    std::jthread other_agent([&] {
        AcquireSlotOptions options;
        options.timeout = std::chrono::seconds{5};
        options.prepare = [&] { return coordinator.swap_to("b"); };
        b_slot = coordinator.acquire_slot("b", options);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    run_turn_on_a(coordinator);
    CHECK(coordinator.is_loaded("a"));
    CHECK_FALSE(coordinator.is_loaded("b"));

    other_agent.join();
    REQUIRE(b_slot);
    CHECK(coordinator.is_loaded("b"));
    CHECK(std::chrono::steady_clock::now() - b_started >= std::chrono::milliseconds{350});
    REQUIRE(coordinator.release_slot("b", *b_slot));
}

TEST_CASE("BackendCoordinator: swap hysteresis is bounded and bypassable",
          "[model][coordinator][queue][residency]") {
    ModelRegistry reg;
    register_competing_models(reg);
    BackendCoordinator coordinator(reg);
    int budget = 5000;
    int priority = 0;
    auto hold = std::chrono::milliseconds{10000};
    auto quantum = std::chrono::milliseconds{10000};
    auto max_wait = std::chrono::milliseconds{1000};
    bool a_keeps_working = false;
    SECTION("quantum ends deferral while the other agent keeps the model warm") {
        hold = std::chrono::milliseconds{300};
        quantum = std::chrono::milliseconds{800};
        max_wait = std::chrono::milliseconds{3000};
        a_keeps_working = true;
    }
    SECTION("higher priority skips deferral") { priority = 10; }
    SECTION("co-resident fit skips deferral") { budget = 10000; }
    coordinator.set_vram_budget(budget, 0);
    coordinator.set_swap_hysteresis(hold, quantum);
    run_turn_on_a(coordinator);

    std::jthread agent_a([&](std::stop_token stop) {
        while (a_keeps_working && !stop.stop_requested()) {
            AcquireSlotOptions options;
            options.timeout = std::chrono::seconds{5};
            options.prepare = [&] { return coordinator.swap_to("a"); };
            auto slot = coordinator.acquire_slot("a", options);
            if (slot) (void)coordinator.release_slot("a", *slot);
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
        }
    });
    const auto started = std::chrono::steady_clock::now();
    AcquireSlotOptions options;
    options.timeout = std::chrono::seconds{5};
    options.priority = priority;
    options.prepare = [&] { return coordinator.swap_to("b"); };
    auto b_slot = coordinator.acquire_slot("b", options);
    REQUIRE(b_slot);
    const auto waited = std::chrono::steady_clock::now() - started;
    CHECK(waited < max_wait);
    if (a_keeps_working) CHECK(waited >= std::chrono::milliseconds{700});
    CHECK(coordinator.is_loaded("b"));
    CHECK(coordinator.is_loaded("a") == (budget == 10000));
    REQUIRE(coordinator.release_slot("b", *b_slot));
}

TEST_CASE("BackendCoordinator: swap hysteresis does not delay a co-resident load admitted by idle context reclaim",
          "[model][coordinator][queue][residency][context-reclaim]") {
    ModelRegistry reg;
    IModelMock* warm = nullptr;
    reg.set_factory([&](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        backend->max_slots.store(1);
        backend->busy_slots.assign(1, 0);
        if (i.name == "a") warm = backend.get();
        return backend;
    });
    for (const char* name : {"a", "b"}) {
        auto info = make_info(name);
        info.vram_required_mb = 5000;
        info.n_slots = 1;
        info.min_slots = 1;
        reg.register_model(info);
    }
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(8000, 0);
    coordinator.set_swap_hysteresis(std::chrono::seconds{10}, std::chrono::seconds{10});
    run_turn_on_a(coordinator);
    REQUIRE(warm);
    warm->reclaimable_mb.store(2000);

    const auto started = std::chrono::steady_clock::now();
    AcquireSlotOptions options;
    options.timeout = std::chrono::seconds{5};
    options.prepare = [&] { return coordinator.swap_to("b"); };
    auto b_slot = coordinator.acquire_slot("b", options);
    REQUIRE(b_slot);
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{2});
    CHECK(coordinator.is_loaded("a"));
    CHECK(coordinator.is_loaded("b"));
    CHECK(warm->reclaimable_mb.load() == 0);
    REQUIRE(coordinator.release_slot("b", *b_slot));
}

TEST_CASE("BackendCoordinator: insufficient idle context reclaim does not evict a warm model during the swap hold",
          "[model][coordinator][queue][residency][context-reclaim]") {
    ModelRegistry reg;
    IModelMock* warm = nullptr;
    reg.set_factory([&](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        backend->max_slots.store(1);
        backend->busy_slots.assign(1, 0);
        if (i.name == "a") warm = backend.get();
        return backend;
    });
    for (const char* name : {"a", "b"}) {
        auto info = make_info(name);
        info.vram_required_mb = 5000;
        info.n_slots = 1;
        info.min_slots = 1;
        reg.register_model(info);
    }
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(8000, 0);
    coordinator.set_swap_hysteresis(std::chrono::seconds{10}, std::chrono::seconds{10});
    run_turn_on_a(coordinator);
    REQUIRE(warm);
    warm->reclaimable_mb.store(1000);

    AcquireSlotOptions options;
    options.timeout = std::chrono::milliseconds{1000};
    options.prepare = [&] { return coordinator.swap_to("b"); };
    auto b_slot = coordinator.acquire_slot("b", options);
    CHECK_FALSE(b_slot);
    CHECK(coordinator.is_loaded("a"));
    CHECK_FALSE(coordinator.is_loaded("b"));
    CHECK(warm->reclaimable_mb.load() == 1000);
    CHECK(warm->n_slots() == 1);
    CHECK(warm->vram_mb.load() == 5000);
}

TEST_CASE("BackendCoordinator: one cold prepare completes before another can swap",
          "[model][coordinator][queue][residency]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        backend->max_slots.store(1);
        backend->busy_slots.assign(1, 0);
        if (i.name == "a") backend->load_delay_ms.store(150);
        return backend;
    });
    auto a = make_info("a");
    a.vram_required_mb = 5000;
    a.n_slots = 1;
    a.min_slots = 1;
    auto b = make_info("b");
    b.vram_required_mb = 5000;
    b.n_slots = 1;
    b.min_slots = 1;
    reg.register_model(a);
    reg.register_model(b);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(5000, 0);

    Result<int> a_slot = Err<int>(ErrorCode::Internal, "not completed");
    std::jthread first([&] {
        AcquireSlotOptions options;
        options.timeout = std::chrono::seconds{2};
        options.prepare = [&] { return coordinator.swap_to("a"); };
        a_slot = coordinator.acquire_slot("a", options);
    });
    IModelMock* a_backend = nullptr;
    for (int attempt = 0; attempt < 500; ++attempt) {
        a_backend = const_cast<IModelMock*>(
            dynamic_cast<const IModelMock*>(coordinator.get_backend("a")));
        if (a_backend && a_backend->load_started.load() &&
            !a_backend->loaded.load()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    REQUIRE(a_backend);
    REQUIRE(a_backend->load_started.load());
    REQUIRE_FALSE(a_backend->loaded.load());

    Result<int> b_slot = Err<int>(ErrorCode::Internal, "not completed");
    std::atomic<bool> b_acquired{false};
    std::jthread second([&] {
        AcquireSlotOptions options;
        options.timeout = std::chrono::seconds{2};
        options.priority = 100;
        options.prepare = [&] { return coordinator.swap_to("b"); };
        b_slot = coordinator.acquire_slot("b", options);
        b_acquired.store(b_slot.has_value());
    });
    first.join();

    REQUIRE(a_slot);
    CHECK(coordinator.is_loaded("a"));
    CHECK_FALSE(coordinator.is_loaded("b"));
    CHECK_FALSE(b_acquired.load());
    const auto* b_backend = dynamic_cast<const IModelMock*>(
        coordinator.get_backend("b"));
    CHECK((!b_backend || !b_backend->load_started.load()));

    REQUIRE(coordinator.release_slot("a", *a_slot));
    second.join();
    REQUIRE(b_slot);
    CHECK_FALSE(coordinator.is_loaded("a"));
    CHECK(coordinator.is_loaded("b"));
    REQUIRE(coordinator.release_slot("b", *b_slot));
}

TEST_CASE("BackendCoordinator: primary selection uses modality rather than VRAM",
          "[model][coordinator][residency]") {
    ModelRegistry reg;
    const auto factory = [](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        return backend;
    };
    reg.set_factory(factory);
    reg.register_factory("sherpa_onnx", factory);
    auto gpu_text = make_info("gpu-text");
    gpu_text.vram_required_mb = 4096;
    auto cpu_text = make_info("cpu-text");
    cpu_text.vram_required_mb = 0;
    auto voice = make_info("voice");
    voice.runtime = "sherpa_onnx";
    voice.modality = "audio_speech";
    voice.vram_required_mb = 0;
    reg.register_model(gpu_text);
    reg.register_model(cpu_text);
    reg.register_model(voice);
    BackendCoordinator coordinator(reg);

    REQUIRE(coordinator.load("gpu-text"));
    REQUIRE(coordinator.load("cpu-text"));
    REQUIRE(coordinator.load("voice"));
    CHECK(coordinator.get_loaded_model() == "cpu-text");
    REQUIRE(coordinator.unload_current());
    CHECK_FALSE(coordinator.is_loaded("cpu-text"));
    CHECK(coordinator.is_loaded("gpu-text"));
    CHECK(coordinator.is_loaded("voice"));
    CHECK(coordinator.get_loaded_model() == "gpu-text");
}

TEST_CASE("BackendCoordinator: no-budget sidecar swap preserves the primary model",
          "[model][coordinator][residency][voice]") {
    ModelRegistry reg;
    const auto factory = [](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        return backend;
    };
    reg.set_factory(factory);
    reg.register_factory("sherpa_onnx", factory);
    auto text = make_info("text");
    text.vram_required_mb = 4096;
    auto voice = make_info("voice");
    voice.runtime = "sherpa_onnx";
    voice.modality = "audio_speech";
    voice.vram_required_mb = 0;
    reg.register_model(text);
    reg.register_model(voice);
    BackendCoordinator coordinator(reg);

    REQUIRE(coordinator.load("text"));
    REQUIRE(coordinator.swap_to("voice"));
    CHECK(coordinator.is_loaded("text"));
    CHECK(coordinator.is_loaded("voice"));
    CHECK(coordinator.get_loaded_model() == "text");
}

TEST_CASE("BackendCoordinator: cold sidecar acquires during a GPU prepare",
          "[model][coordinator][residency][voice]") {
    ModelRegistry reg;
    auto allow_qwen = std::make_shared<std::atomic<bool>>(false);
    auto allow_voice = std::make_shared<std::atomic<bool>>(false);
    const auto factory = [allow_qwen, allow_voice](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        if (i.name == "qwen") {
            backend->load_gate = [allow_qwen] {
                while (!allow_qwen->load()) std::this_thread::yield();
            };
        }
        if (i.name == "voice") {
            backend->load_gate = [allow_voice] {
                while (!allow_voice->load()) std::this_thread::yield();
            };
        }
        return backend;
    };
    reg.set_factory(factory);
    reg.register_factory("sherpa_onnx", factory);
    auto qwen = make_info("qwen");
    qwen.vram_required_mb = 5000;
    auto voice = make_info("voice");
    voice.runtime = "sherpa_onnx";
    voice.modality = "audio_speech";
    voice.vram_required_mb = 0;
    reg.register_model(qwen);
    reg.register_model(voice);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(5000, 0);

    AcquireSlotOptions qwen_options;
    qwen_options.timeout = std::chrono::seconds{1};
    qwen_options.prepare = [&] { return coordinator.swap_to("qwen"); };
    Result<int> qwen_slot = Err<int>(ErrorCode::Internal, "not completed");
    std::atomic<bool> qwen_acquired{false};
    std::jthread loader([&] {
        qwen_slot = coordinator.acquire_slot("qwen", qwen_options);
        qwen_acquired.store(qwen_slot.has_value());
    });
    IModelMock* qwen_backend = nullptr;
    for (int attempt = 0; attempt < 500; ++attempt) {
        qwen_backend = const_cast<IModelMock*>(
            dynamic_cast<const IModelMock*>(coordinator.get_backend("qwen")));
        if (qwen_backend && qwen_backend->load_started.load() &&
            !qwen_backend->loaded.load()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    REQUIRE(qwen_backend);
    REQUIRE(qwen_backend->load_started.load());
    REQUIRE_FALSE(qwen_backend->loaded.load());
    AcquireSlotOptions voice_options;
    voice_options.timeout = std::chrono::seconds{1};
    voice_options.priority = 100;
    voice_options.prepare = [&] { return coordinator.swap_to("voice"); };
    Result<int> voice_slot = Err<int>(ErrorCode::Internal, "not completed");
    std::jthread voice_loader([&] {
        voice_slot = coordinator.acquire_slot("voice", voice_options);
    });
    IModelMock* voice_backend = nullptr;
    for (int attempt = 0; attempt < 500; ++attempt) {
        voice_backend = const_cast<IModelMock*>(
            dynamic_cast<const IModelMock*>(coordinator.get_backend("voice")));
        if (voice_backend && voice_backend->load_started.load()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    const bool voice_started_during_qwen_prepare =
        voice_backend && voice_backend->load_started.load();
    allow_qwen->store(true);
    for (int attempt = 0; attempt < 500 && !qwen_backend->loaded.load(); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    CHECK(voice_started_during_qwen_prepare);
    CHECK(qwen_backend->loaded.load());
    CHECK_FALSE(qwen_acquired.load());
    allow_voice->store(true);
    voice_loader.join();
    REQUIRE(voice_slot);
    CHECK(coordinator.is_loaded("voice"));
    REQUIRE(coordinator.release_slot("voice", *voice_slot));
    loader.join();
    REQUIRE(qwen_slot);
    REQUIRE(coordinator.release_slot("qwen", *qwen_slot));
    CHECK(coordinator.is_loaded("qwen"));
}

TEST_CASE("BackendCoordinator: cold sidecar lock wait respects deadline",
          "[model][coordinator][voice][deadline]") {
    ModelRegistry reg;
    auto release_first = std::make_shared<std::atomic<bool>>(false);
    const auto factory = [release_first](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(info);
        backend->vram_mb.store(0);
        if (info.name == "voice-a") {
            backend->load_gate = [release_first] {
                while (!release_first->load()) std::this_thread::yield();
            };
        }
        return backend;
    };
    reg.set_factory(factory);
    reg.register_factory("sherpa_onnx", factory);
    auto voice_a = make_info("voice-a");
    voice_a.runtime = "sherpa_onnx";
    voice_a.modality = "audio_speech";
    voice_a.vram_required_mb = 0;
    auto voice_b = voice_a;
    voice_b.name = "voice-b";
    reg.register_model(voice_a);
    reg.register_model(voice_b);
    BackendCoordinator coordinator(reg);

    Result<void> first_load = Err<void>(ErrorCode::Internal, "not completed");
    std::jthread first([&] { first_load = coordinator.load("voice-a"); });
    IModelMock* first_backend = nullptr;
    for (int attempt = 0; attempt < 500; ++attempt) {
        first_backend = const_cast<IModelMock*>(
            dynamic_cast<const IModelMock*>(coordinator.get_backend("voice-a")));
        if (first_backend && first_backend->load_started.load()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    const auto second_load = coordinator.load_with_lock_deadline(
        "voice-b", std::chrono::steady_clock::now() +
            std::chrono::milliseconds{30}, {});
    release_first->store(true);
    first.join();

    REQUIRE(first_backend);
    REQUIRE(first_backend->load_started.load());
    REQUIRE(first_load);
    REQUIRE_FALSE(second_load);
    CHECK(second_load.error().code == ErrorCode::Timeout);
    CHECK_FALSE(coordinator.is_loaded("voice-b"));
}

TEST_CASE("BackendCoordinator: voice session reservation bridges media gaps",
          "[model][coordinator][queue][voice]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(info);
        backend->max_slots.store(1);
        backend->busy_slots.assign(1, 0);
        return backend;
    });
    auto qwen = make_info("qwen");
    qwen.n_slots = 1;
    auto gemma = make_info("gemma");
    gemma.n_slots = 1;
    reg.register_model(qwen);
    reg.register_model(gemma);
    BackendCoordinator coordinator(reg);
    REQUIRE(coordinator.load("qwen"));
    REQUIRE(coordinator.load("gemma"));
    auto held_qwen = coordinator.acquire_slot("qwen");
    REQUIRE(held_qwen);

    Result<int> queued_qwen = Err<int>(ErrorCode::Internal, "not completed");
    std::atomic<bool> qwen_acquired{false};
    std::jthread qwen_waiter([&] {
        AcquireSlotOptions options;
        options.timeout = std::chrono::seconds{1};
        queued_qwen = coordinator.acquire_slot("qwen", options);
        qwen_acquired.store(queued_qwen.has_value());
    });
    for (int attempt = 0; attempt < 500 && coordinator.queued_request_count() == 0;
         ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    REQUIRE(coordinator.queued_request_count() == 1);
    const auto session_token = coordinator.reserve_priority_session(
        "openwebui", "gemma", std::chrono::milliseconds{20});
    const auto held_session =
        coordinator.hold_priority_session("openwebui", "gemma");
    REQUIRE(held_session == session_token);
    REQUIRE(coordinator.release_slot("qwen", *held_qwen));
    std::this_thread::sleep_for(std::chrono::milliseconds{30});
    CHECK_FALSE(qwen_acquired.load());

    AcquireSlotOptions voice_chat;
    voice_chat.priority = 100;
    voice_chat.reservation_key = "openwebui";
    auto gemma_slot = coordinator.acquire_slot("gemma", voice_chat);
    REQUIRE(gemma_slot);
    std::this_thread::sleep_for(std::chrono::milliseconds{30});
    REQUIRE(coordinator.release_slot("gemma", *gemma_slot));
    coordinator.complete_priority_session_hold(
        "openwebui", session_token, std::chrono::milliseconds{100});
    std::this_thread::sleep_for(std::chrono::milliseconds{30});
    CHECK_FALSE(qwen_acquired.load());

    coordinator.release_priority_session("openwebui", session_token);
    qwen_waiter.join();
    REQUIRE(queued_qwen);
    REQUIRE(coordinator.release_slot("qwen", *queued_qwen));
}

TEST_CASE("BackendCoordinator: stale voice token cannot clear a newer session",
          "[model][coordinator][voice]") {
    ModelRegistry reg;
    reg.register_model(make_info("gemma"));
    BackendCoordinator coordinator(reg);
    const auto old_token = coordinator.reserve_priority_session(
        "openwebui", "gemma", std::chrono::seconds{1});
    const auto new_token = coordinator.reserve_priority_session(
        "openwebui", "gemma", std::chrono::seconds{1});

    coordinator.release_priority_session("openwebui", old_token);
    CHECK(coordinator.priority_session_matches("openwebui", "gemma"));
    coordinator.release_priority_session("openwebui", new_token);
    CHECK_FALSE(coordinator.priority_session_matches("openwebui", "gemma"));
}

TEST_CASE("BackendCoordinator: voice reservation stops a destructive GPU swap",
          "[model][coordinator][voice][residency]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(info);
        backend->vram_mb.store(info.vram_required_mb);
        return backend;
    });
    auto gemma = make_info("gemma");
    gemma.vram_required_mb = 5000;
    auto qwen = make_info("qwen");
    qwen.vram_required_mb = 5000;
    reg.register_model(gemma);
    reg.register_model(qwen);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(5000, 0);
    REQUIRE(coordinator.load("gemma"));
    const auto token = coordinator.reserve_priority_session(
        "openwebui", "gemma", std::chrono::seconds{1});

    const auto swapped = coordinator.swap_to("qwen");

    REQUIRE_FALSE(swapped);
    CHECK(swapped.error().code == ErrorCode::ResourceBusy);
    CHECK(coordinator.is_loaded("gemma"));
    CHECK_FALSE(coordinator.is_loaded("qwen"));
    coordinator.release_priority_session("openwebui", token);
}

TEST_CASE("BackendCoordinator: GPU speech frees other models but not the chat a voice session reserved",
          "[model][coordinator][voice][residency]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(info);
        backend->vram_mb.store(info.vram_required_mb);
        return backend;
    });
    auto chat = make_info("chat");
    chat.vram_required_mb = 5000;
    auto other = make_info("other");
    other.vram_required_mb = 2000;
    auto speech = make_info("speech");
    speech.vram_required_mb = 2000;
    speech.role = ModelRole::Media;
    speech.capabilities = {"audio_speech"};
    for (const auto& info : {chat, other, speech}) reg.register_model(info);
    BackendCoordinator coordinator(reg);
    const bool room_without_chat = GENERATE(true, false);
    coordinator.set_vram_budget(room_without_chat ? 7000 : 6000, 0);
    REQUIRE(coordinator.load("chat"));
    if (room_without_chat) REQUIRE(coordinator.load("other"));
    const auto token = coordinator.reserve_priority_session("voice", "chat", std::chrono::seconds{5});

    const auto loaded = coordinator.swap_to("speech");

    CHECK(loaded.has_value() == room_without_chat);
    CHECK(coordinator.is_loaded("chat"));
    CHECK_FALSE(coordinator.is_loaded("other"));
    if (!loaded) CHECK(loaded.error().code == ErrorCode::ResourceBusy);
    coordinator.release_priority_session("voice", token);
    CHECK(coordinator.swap_to("speech"));
}

TEST_CASE("BackendCoordinator: evicts idle model only after resize options", "[model][coordinator][residency]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        return backend;
    });
    auto a = make_info("a");
    auto b = make_info("b");
    a.vram_required_mb = 5000;
    b.vram_required_mb = 5000;
    reg.register_model(a);
    reg.register_model(b);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(9000, 0);

    REQUIRE(coordinator.swap_to("a").has_value());
    REQUIRE(coordinator.swap_to("b").has_value());
    REQUIRE_FALSE(coordinator.is_loaded("a"));
    REQUIRE(coordinator.is_loaded("b"));
}

TEST_CASE("BackendCoordinator: restores residency after target load failure", "[model][coordinator][residency]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        backend->load_should_fail.store(i.name == "b");
        return backend;
    });
    auto a = make_info("a");
    auto b = make_info("b");
    a.vram_required_mb = 5000;
    b.vram_required_mb = 5000;
    reg.register_model(a);
    reg.register_model(b);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(9000, 0);

    REQUIRE(coordinator.swap_to("a").has_value());
    auto result = coordinator.swap_to("b");
    REQUIRE_FALSE(result.has_value());
    REQUIRE(coordinator.is_loaded("a"));
    REQUIRE_FALSE(coordinator.is_loaded("b"));
    REQUIRE(coordinator.get_loaded_model() == "a");
}

TEST_CASE("BackendCoordinator: zero-budget swap restores failed replacement",
          "[model][coordinator][residency]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(info);
        backend->load_should_fail.store(info.name == "replacement");
        return backend;
    });
    reg.register_model(make_info("current"));
    reg.register_model(make_info("replacement"));
    BackendCoordinator coordinator(reg);

    REQUIRE(coordinator.swap_to("current"));
    const auto result = coordinator.swap_to("replacement");
    REQUIRE_FALSE(result);
    REQUIRE(coordinator.is_loaded("current"));
    REQUIRE_FALSE(coordinator.is_loaded("replacement"));
    REQUIRE(coordinator.selected_model() == "current");
    REQUIRE(coordinator.last_resource_decision().find("restored") !=
            std::string::npos);
}

TEST_CASE("BackendCoordinator: swap to missing runtime preserves resident model", "[model][coordinator][runtime-preflight]") {
    int resident_creations = 0;
    ModelRegistry reg;
    reg.set_factory([&](const ModelInfo& i) -> std::unique_ptr<IModel> {
        if (i.name == "resident") ++resident_creations;
        return std::make_unique<IModelMock>(i);
    });
    reg.register_model(make_info("resident"));
    auto broken = make_info("broken-runtime");
    broken.runtime = "never_registered";
    reg.register_model(broken);
    BackendCoordinator coordinator(reg);
    REQUIRE(coordinator.swap_to("resident").has_value());

    const auto result = coordinator.swap_to("broken-runtime");
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error().code == ErrorCode::Unavailable);
    CHECK(coordinator.is_loaded("resident"));
    CHECK(coordinator.get_loaded_model().value_or("") == "resident");
    CHECK_FALSE(coordinator.is_loaded("broken-runtime"));
    CHECK(resident_creations == 1);
    int unloads = 0;
    auto* resident_mock = as_mock(const_cast<IModel*>(coordinator.get_model("resident")));
    REQUIRE(resident_mock != nullptr);
    for (const auto& call : resident_mock->calls) {
        unloads += call.method == "unload";
    }
    CHECK(unloads == 0);
}

TEST_CASE("BackendCoordinator: swap to missing runtime preserves resident model even over budget", "[model][coordinator][runtime-preflight]") {
    int resident_creations = 0;
    ModelRegistry reg;
    reg.set_factory([&](const ModelInfo& i) -> std::unique_ptr<IModel> {
        if (i.name == "resident") ++resident_creations;
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        return backend;
    });
    auto resident = make_info("resident");
    resident.vram_required_mb = 9000;
    auto broken = make_info("broken-runtime");
    broken.runtime = "never_registered";
    broken.vram_required_mb = 9000;
    reg.register_model(resident);
    reg.register_model(broken);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(10000, 0);
    REQUIRE(coordinator.swap_to("resident").has_value());

    const auto result = coordinator.swap_to("broken-runtime");
    REQUIRE_FALSE(result.has_value());
    CHECK(coordinator.is_loaded("resident"));
    CHECK(coordinator.get_loaded_model().value_or("") == "resident");
    CHECK(resident_creations == 1);
}

TEST_CASE("BackendCoordinator: missing runtime does not drain active resident work",
          "[model][coordinator][runtime-preflight]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& info) -> std::unique_ptr<IModel> {
        return std::make_unique<IModelMock>(info);
    });
    auto resident = make_info("resident");
    resident.vram_required_mb = 9000;
    reg.register_model(resident);
    auto broken = make_info("broken-runtime");
    broken.runtime = "never_registered";
    broken.vram_required_mb = 9000;
    reg.register_model(broken);
    BackendCoordinator coordinator(reg);
    SECTION("single resident") {}
    SECTION("memory budget") {
        coordinator.set_vram_budget(10000, 0);
    }
    REQUIRE(coordinator.swap_to("resident"));
    const auto slot = coordinator.acquire_slot("resident");
    REQUIRE(slot);

    const auto result = coordinator.swap_to_cancellable(
        "broken-runtime", std::chrono::milliseconds{100});
    CHECK_FALSE(result);
    if (!result) CHECK(result.error().code == ErrorCode::Unavailable);
    CHECK(coordinator.active_request_count("resident") == 1);
    CHECK_FALSE(coordinator.swap_in_progress());
    InferenceRequest request;
    request.prompt = "continue resident work";
    CHECK(coordinator.predict("resident", *slot, request));
    REQUIRE(coordinator.release_slot("resident", *slot));
    CHECK(coordinator.active_request_count() == 0);
    CHECK(coordinator.is_ready("resident"));
}

TEST_CASE("BackendCoordinator: unregister refuses loaded model", "[model][coordinator]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        return std::make_unique<IModelMock>(i);
    });
    reg.register_model(make_info("a"));
    BackendCoordinator c(reg);
    REQUIRE(c.load("a").has_value());
    auto r = c.unregister("a");
    REQUIRE_FALSE(r.has_value());
    REQUIRE(r.error().code == ErrorCode::AlreadyExists);
    REQUIRE(c.is_loaded("a"));
}

TEST_CASE("BackendCoordinator: register_existing adds to registry", "[model][coordinator]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IModel> {
        return std::make_unique<IModelMock>(i);
    });
    BackendCoordinator c(reg);
    REQUIRE(c.register_existing(make_info("a")).has_value());
    REQUIRE(c.load("a").has_value());
}

TEST_CASE("ModelRegistry: stable aliases enforce their compatibility contract", "[model][alias]") {
    ModelRegistry registry;
    auto primary = make_info("primary");
    primary.context_size = 32768;
    primary.capabilities = {"chat_completions", "responses"};
    auto compatible = make_info("compatible");
    compatible.context_size = 65536;
    compatible.capabilities = primary.capabilities;
    auto incompatible = make_info("incompatible");
    incompatible.context_size = 8192;
    incompatible.capabilities = {"chat_completions"};
    registry.register_model(primary);
    registry.register_model(compatible);
    registry.register_model(incompatible);

    auto created = registry.set_alias({"production", "primary"});
    REQUIRE(created);
    CHECK(created->required_context_size == 32768);
    REQUIRE(registry.resolve("production"));
    CHECK(*registry.resolve("production") == "primary");

    auto retargeted = registry.set_alias({"production", "compatible"});
    REQUIRE(retargeted);
    REQUIRE(registry.resolve("production"));
    CHECK(*registry.resolve("production") == "compatible");

    const auto rejected = registry.set_alias({"production", "incompatible"});
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().message.find("context_size") != std::string::npos);
    REQUIRE(registry.resolve("production"));
    CHECK(*registry.resolve("production") == "compatible");
    REQUIRE_FALSE(registry.set_alias({"nested", "production"}));
    REQUIRE_FALSE(registry.set_alias({"primary", "compatible"}));
}

TEST_CASE("ModelRegistry: alias fallbacks prefer a resident candidate", "[model][alias]") {
    ModelRegistry registry;
    auto compact = make_info("small");
    compact.context_size = 16384;
    auto large = make_info("large");
    large.context_size = 100000;
    auto tiny = make_info("tiny");
    tiny.context_size = 4096;
    registry.register_model(compact);
    registry.register_model(large);
    registry.register_model(tiny);

    ModelAlias everyday{"everyday", "small"};
    everyday.fallbacks = {"large"};
    REQUIRE(registry.set_alias(everyday));
    std::unordered_set<std::string> resident;
    const auto ready = [&](const std::string& name) { return resident.contains(name); };

    CHECK(*registry.resolve("everyday", ready) == "small");
    CHECK(*registry.resolve("Everyday", ready) == "small");
    CHECK_FALSE(registry.resolve("everyda"));
    resident = {"large"};
    CHECK(*registry.resolve("everyday", ready) == "large");
    CHECK(*registry.resolve("everyday") == "small");
    resident = {"large", "small"};
    CHECK(*registry.resolve("everyday", ready) == "small");
    CHECK(*registry.resolve("large", ready) == "large");
    CHECK_THROWS_AS(registry.unregister_model("large"), std::invalid_argument);

    ModelAlias narrow{"narrow", "small"};
    narrow.fallbacks = {"tiny"};
    const auto incompatible = registry.set_alias(narrow);
    REQUIRE_FALSE(incompatible);
    CHECK(incompatible.error().message.find("fallback tiny") != std::string::npos);
    ModelAlias duplicate{"duplicate", "small"};
    duplicate.fallbacks = {"large", "large"};
    REQUIRE_FALSE(registry.set_alias(duplicate));
    ModelAlias self{"self", "small"};
    self.fallbacks = {"small"};
    REQUIRE_FALSE(registry.set_alias(self));
    ModelAlias missing{"missing", "small"};
    missing.fallbacks = {"absent"};
    REQUIRE_FALSE(registry.set_alias(missing));
}

TEST_CASE("BackendCoordinator: explicit CPU helper never becomes selected",
          "[model][coordinator][resources][helper]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        return std::make_unique<IModelMock>(info);
    });
    auto conversation = make_info("conversation");
    conversation.role = ModelRole::Conversation;
    conversation.compute = ModelCompute::VulkanGpu;
    conversation.residency = ResidencyPolicy::Managed;
    conversation.admission_pool = "conversation";
    conversation.concurrency_limit = conversation.n_slots;
    conversation.eviction_eligible = true;
    conversation.resource_metadata_explicit = true;
    auto helper = make_info("helper");
    helper.role = ModelRole::Helper;
    helper.compute = ModelCompute::Cpu;
    helper.residency = ResidencyPolicy::OnDemand;
    helper.admission_pool = "helper";
    helper.concurrency_limit = 1;
    helper.n_slots = 1;
    helper.min_slots = 1;
    helper.memory_required_mb = 64;
    helper.eviction_eligible = false;
    helper.resource_metadata_explicit = true;
    registry.register_model(conversation);
    registry.register_model(helper);
    BackendCoordinator coordinator(registry);

    REQUIRE(coordinator.load("conversation"));
    REQUIRE(coordinator.load("helper"));
    CHECK(coordinator.selected_model() == "conversation");
    REQUIRE(coordinator.swap_to("helper"));
    CHECK(coordinator.selected_model() == "conversation");
    REQUIRE(coordinator.is_loaded("helper"));
    REQUIRE(coordinator.is_loaded("conversation"));

    const auto residency = coordinator.residency();
    const auto found = std::find_if(
        residency.begin(), residency.end(),
        [](const auto& item) { return item.name == "helper"; });
    REQUIRE(found != residency.end());
    CHECK(found->role == "helper");
    CHECK(found->compute == "cpu");
    CHECK(found->residency == "on_demand");
    CHECK_FALSE(found->primary);
    CHECK(found->eviction_eligible);

    const auto slot = coordinator.acquire_slot("helper");
    REQUIRE(slot);
    const auto identities = coordinator.identity_snapshot("helper-alias", "helper");
    CHECK(identities.requested == "helper-alias");
    CHECK(identities.resolved == "helper");
    CHECK(identities.selected == "conversation");
    CHECK(identities.resident == std::vector<std::string>{"conversation", "helper"});
    CHECK(identities.executing == std::vector<std::string>{"helper"});
    REQUIRE(coordinator.release_slot("helper", *slot));
}

TEST_CASE("BackendCoordinator: an idle on-demand model unloads and a managed one stays",
          "[model][coordinator][residency]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) { return std::make_unique<IModelMock>(info); });
    registry.register_factory("whisper_cpp", [](const ModelInfo& info) { return std::make_unique<IModelMock>(info); });
    auto speech = make_info("speech");
    speech.runtime = "whisper_cpp";
    speech.modality = "audio_transcription";
    speech.vram_required_mb = 0;
    registry.register_model(speech);
    registry.register_model(make_info("chat"));
    CHECK(registry.get_info_result("speech")->residency == ResidencyPolicy::OnDemand);
    BackendCoordinator coordinator(registry);
    REQUIRE(coordinator.load("chat"));
    REQUIRE(coordinator.load("speech"));

    coordinator.unload_idle(std::chrono::hours{1});
    CHECK(coordinator.is_loaded("speech"));
    const auto slot = coordinator.acquire_slot("speech");
    REQUIRE(slot);
    coordinator.unload_idle(std::chrono::milliseconds{0});
    CHECK(coordinator.is_loaded("speech"));
    REQUIRE(coordinator.release_slot("speech", *slot));
    coordinator.unload_idle(std::chrono::milliseconds{0});
    CHECK_FALSE(coordinator.is_loaded("speech"));
    CHECK(coordinator.is_loaded("chat"));
    CHECK(coordinator.load("speech"));
}

TEST_CASE("ModelRegistry: impossible explicit resources are rejected",
          "[model][resources]") {
    ModelRegistry registry;
    auto helper = make_info("bad-helper");
    helper.role = ModelRole::Helper;
    helper.compute = ModelCompute::VulkanGpu;
    helper.residency = ResidencyPolicy::OnDemand;
    helper.admission_pool = "helper";
    helper.concurrency_limit = 1;
    helper.eviction_eligible = false;
    helper.resource_metadata_explicit = true;
    CHECK_THROWS_AS(registry.register_model(helper), std::invalid_argument);
}

TEST_CASE("BackendCoordinator: admission pool limits span models",
          "[model][coordinator][resources][admission]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        return std::make_unique<IModelMock>(info);
    });
    const auto make_helper = [](const std::string& name) {
        auto info = make_info(name);
        info.role = ModelRole::Helper;
        info.compute = ModelCompute::Cpu;
        info.residency = ResidencyPolicy::OnDemand;
        info.admission_pool = "helper";
        info.n_slots = 1;
        info.min_slots = 1;
        info.concurrency_limit = 1;
        info.eviction_eligible = false;
        info.resource_metadata_explicit = true;
        return info;
    };
    registry.register_model(make_helper("helper-a"));
    registry.register_model(make_helper("helper-b"));
    BackendCoordinator coordinator(registry);
    REQUIRE(coordinator.load("helper-a"));
    REQUIRE(coordinator.load("helper-b"));

    const auto first = coordinator.acquire_slot("helper-a");
    REQUIRE(first);
    AcquireSlotOptions immediate;
    immediate.block = false;
    const auto rejected = coordinator.acquire_slot("helper-b", immediate);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().code == ErrorCode::Unavailable);
    REQUIRE(coordinator.release_slot("helper-a", *first));
    const auto second = coordinator.acquire_slot("helper-b", immediate);
    REQUIRE(second);
    REQUIRE(coordinator.release_slot("helper-b", *second));
}

TEST_CASE("BackendCoordinator: reclaims idle context without unloading weights",
          "[model][coordinator][context-reclaim]") {
    ModelRegistry reg;
    IModelMock* resident = nullptr;
    reg.set_factory([&](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(info);
        backend->vram_mb.store(info.vram_required_mb);
        if (info.name == "resident") {
            resident = backend.get();
            backend->reclaimable_mb.store(1000);
        }
        return backend;
    });
    auto a = make_info("resident");
    auto b = make_info("incoming");
    a.vram_required_mb = b.vram_required_mb = 5000;
    reg.register_model(a);
    reg.register_model(b);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(9000, 0);
    REQUIRE(coordinator.swap_to(a.name));
    REQUIRE(resident);

    SECTION("idle pool shrinks before any model is evicted") {
        REQUIRE(coordinator.swap_to(b.name));
        REQUIRE(coordinator.is_loaded(a.name));
        CHECK(coordinator.is_loaded(b.name));
        CHECK(resident->n_slots() == 2);
        CHECK(coordinator.get_vram_usage() == 9000);
        int loads = 0;
        int unloads = 0;
        int reclaims = 0;
        for (const CallRecord& call : resident->calls) {
            loads += call.method == "load";
            unloads += call.method == "unload";
            if (call.method == "reclaim_context") {
                ++reclaims;
                CHECK(call.detail == "5000");
            }
        }
        CHECK(loads == 1);
        CHECK(unloads == 0);
        CHECK(reclaims == 1);
    }
    SECTION("weights that may not be evicted allow idle context reclamation") {
        resident->model_info.eviction_eligible = false;
        REQUIRE(coordinator.swap_to(b.name));
        REQUIRE(coordinator.is_loaded(a.name));
        CHECK(resident->reclaimable_mb == 0);
        CHECK(coordinator.is_ready(a.name));
    }
    SECTION("active work is not reclaimed or evicted") {
        const auto slot = coordinator.acquire_slot(a.name);
        REQUIRE(slot);
        const auto loaded = coordinator.swap_to(b.name);
        CHECK_FALSE(loaded);
        CHECK(coordinator.is_loaded(a.name));
        CHECK(resident->reclaimable_mb == 1000);
        REQUIRE(coordinator.release_slot(a.name, *slot));
    }
    SECTION("rebuild barrier avoids backend locks while status and queues remain usable") {
        std::promise<void> started;
        std::promise<void> release;
        const std::shared_future<void> released = release.get_future().share();
        resident->reclaim_gate = [&] {
            resident->reclaim_in_progress.store(true);
            started.set_value();
            released.wait();
            resident->reclaim_in_progress.store(false);
        };
        auto loading = std::async(std::launch::async, [&] {
            return coordinator.swap_to(b.name);
        });
        const bool entered = started.get_future().wait_for(std::chrono::seconds{2}) ==
            std::future_status::ready;
        if (!entered) {
            release.set_value();
            loading.wait();
            FAIL("reclamation did not enter its barrier");
        }
        CHECK_FALSE(coordinator.is_ready(a.name));
        const auto states = coordinator.residency();
        CHECK(states.size() == 1);
        if (!states.empty()) {
            CHECK(states[0].resizing);
            CHECK(states[0].free_slots == 0);
        }
        AcquireSlotOptions immediate;
        immediate.block = false;
        CHECK_FALSE(coordinator.acquire_slot(a.name, immediate));
        AcquireSlotOptions bounded;
        bounded.timeout = std::chrono::milliseconds{30};
        CHECK_FALSE(coordinator.acquire_slot(a.name, bounded));
        const int guarded_queries = resident->guarded_query_count.load();
        release.set_value();
        REQUIRE(loading.get());
        CHECK(guarded_queries == 0);
        CHECK(coordinator.is_ready(a.name));
    }
    SECTION("reclamation waits for the next hardware publication before eviction") {
        coordinator.update_vram_observation(5000, 9000);
        std::promise<void> reclaimed;
        resident->reclaim_gate = [&] {
            resident->vram_mb.fetch_add(1000);
            reclaimed.set_value();
        };
        auto publishing = std::async(std::launch::async, [&] {
            reclaimed.get_future().wait();
            std::this_thread::sleep_for(std::chrono::milliseconds{750});
            coordinator.update_vram_observation(4000, 9000);
        });
        const auto loaded = coordinator.swap_to(b.name);
        publishing.get();
        REQUIRE(loaded);
        REQUIRE(coordinator.is_loaded(a.name));
        CHECK(coordinator.is_loaded(b.name));
    }
    SECTION("backend exception clears admission barrier") {
        resident->reclaim_throws.store(true);
        CHECK_FALSE(coordinator.swap_to(b.name));
        const auto states = coordinator.residency();
        REQUIRE(states.size() == 1);
        CHECK_FALSE(states[0].resizing);
        AcquireSlotOptions options;
        options.block = false;
        const auto slot = coordinator.acquire_slot(a.name, options);
        REQUIRE(slot);
        REQUIRE(coordinator.release_slot(a.name, *slot));
    }
}

TEST_CASE("BackendCoordinator: co-resident borrower yields when the lender needs its context back",
          "[model][coordinator][context-reclaim]") {
    ModelRegistry reg;
    IModelMock* lender = nullptr;
    BackendCoordinator* coordinator_ptr = nullptr;
    reg.set_factory([&](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(info);
        backend->vram_mb.store(info.vram_required_mb);
        if (info.name == "large") {
            lender = backend.get();
            backend->reclaimable_mb.store(1000);
            backend->pool_capacity.store(8000);
        }
        return backend;
    });
    auto large = make_info("large");
    auto compact = make_info("small");
    large.vram_required_mb = compact.vram_required_mb = 5000;
    reg.register_model(large);
    reg.register_model(compact);
    BackendCoordinator coordinator(reg);
    coordinator_ptr = &coordinator;
    coordinator.set_vram_budget(9000, 0);
    REQUIRE(coordinator.swap_to(large.name));
    REQUIRE(lender);
    lender->capacity_handler = [&](const RequestDemand& demand) -> Result<void> {
        if (std::max(demand.required_context, demand.aggregate_context) <= lender->pool_capacity.load())
            return Ok();
        if (coordinator_ptr->is_loaded("small"))
            return Err<void>(ErrorCode::OutOfMemory, "context growth below demand");
        lender->vram_mb.fetch_add(1000);
        lender->pool_capacity.store(8000);
        return Ok();
    };
    const auto control = [] {
        return LifecycleControl{LifecycleControl::clock::now() + std::chrono::seconds{5}, {}};
    };
    const auto lender_calls = [&](const std::string& method) {
        int count = 0;
        for (const CallRecord& call : lender->calls) count += call.method == method;
        return count;
    };

    SECTION("an evicting model is not unloaded when its context can shrink") {
        REQUIRE(coordinator.swap_to(compact.name));
        lender->pool_capacity.store(4000);
        CHECK(coordinator.is_loaded(large.name));
        CHECK(coordinator.is_loaded(compact.name));
        CHECK(lender_calls("reclaim_context") == 1);
        CHECK(lender_calls("unload") == 0);

        SECTION("demand within the reduced pool keeps the borrower resident") {
            REQUIRE(coordinator.prepare_request_capacity(
                large.name, RequestDemand{0, 0, 3000, 1, 3000, 1}, control()));
            CHECK(coordinator.is_loaded(compact.name));
        }
        SECTION("demand beyond the reduced pool evicts the idle borrower and restores the lender") {
            REQUIRE(coordinator.prepare_request_capacity(
                large.name, RequestDemand{0, 0, 6000, 1, 6000, 1}, control()));
            CHECK_FALSE(coordinator.is_loaded(compact.name));
            CHECK(coordinator.is_ready(large.name));
            CHECK(lender->pool_capacity.load() == 8000);
            CHECK(lender_calls("unload") == 0);
            CHECK(coordinator.last_resource_decision().find("restore context") != std::string::npos);
        }
        SECTION("an active borrower defers the restore instead of failing it") {
            const auto slot = coordinator.acquire_slot(compact.name);
            REQUIRE(slot);
            const auto deferred = coordinator.prepare_request_capacity(
                large.name, RequestDemand{0, 0, 6000, 1, 6000, 1}, control());
            REQUIRE_FALSE(deferred);
            CHECK(deferred.error().code == ErrorCode::ResourceBusy);
            CHECK(coordinator.is_loaded(compact.name));
            REQUIRE(coordinator.release_slot(compact.name, *slot));
            REQUIRE(coordinator.prepare_request_capacity(
                large.name, RequestDemand{0, 0, 6000, 1, 6000, 1}, control()));
            CHECK_FALSE(coordinator.is_loaded(compact.name));
        }
    }
    SECTION("partial growth keeps the borrower until a larger demand needs it") {
        REQUIRE(coordinator.swap_to(compact.name));
        lender->pool_capacity.store(4000);
        lender->capacity_handler = [&](const RequestDemand& demand) -> Result<void> {
            const int needed = std::max(demand.required_context, demand.aggregate_context);
            if (needed < lender->pool_capacity.load()) return Ok();
            if (coordinator_ptr->is_loaded("small") && needed >= 6000)
                return Err<void>(ErrorCode::OutOfMemory, "context growth below demand");
            lender->pool_capacity.store(needed + 1);
            return Ok();
        };
        coordinator.update_vram_observation(1000, 9000);
        CHECK(coordinator.vram_available_mb() == 8000);
        REQUIRE(coordinator.prepare_request_capacity(
            large.name, RequestDemand{0, 0, 4000, 1, 4000, 1}, control()));
        CHECK(lender->pool_capacity.load() == 4001);
        CHECK(coordinator.is_loaded(compact.name));
        CHECK(coordinator.vram_available_mb() == 0);
        coordinator.update_vram_observation(0, 0);
        REQUIRE(coordinator.prepare_request_capacity(
            large.name, RequestDemand{0, 0, 6000, 1, 6000, 1}, control()));
        CHECK_FALSE(coordinator.is_loaded(compact.name));
        CHECK(lender->pool_capacity.load() == 6001);
    }
    SECTION("unloading the borrower regrows an idle lender without reloading weights") {
        REQUIRE(coordinator.swap_to(compact.name));
        lender->pool_capacity.store(4000);
        REQUIRE(coordinator.unload(compact.name));
        CHECK(lender->pool_capacity.load() == 8000);
        CHECK(lender_calls("ensure_capacity") == 1);
        CHECK(lender_calls("unload") == 0);
        CHECK(coordinator.is_ready(large.name));
    }
    SECTION("overlapping demand restores the lender at the next idle gap") {
        REQUIRE(coordinator.swap_to(compact.name));
        lender->pool_capacity.store(4000);
        AcquireSlotOptions options;
        options.timeout = std::chrono::seconds{5};
        options.demand = [] { return Ok(RequestDemand{0, 0, 3000, 1, 0, 0}); };
        options.prepare_capacity = [&](const RequestDemand& demand, const LifecycleControl& lifecycle) {
            return coordinator.prepare_request_capacity(large.name, demand, lifecycle);
        };
        const auto first = coordinator.acquire_slot(large.name, options);
        REQUIRE(first);
        auto second = std::async(std::launch::async, [&] {
            return coordinator.acquire_slot(large.name, options);
        });
        CHECK(second.wait_for(std::chrono::milliseconds{300}) == std::future_status::timeout);
        CHECK(coordinator.is_loaded(compact.name));
        CHECK(lender->pool_capacity.load() == 4000);
        REQUIRE(coordinator.release_slot(large.name, *first));
        const auto admitted = second.get();
        REQUIRE(admitted);
        CHECK_FALSE(coordinator.is_loaded(compact.name));
        CHECK(lender->pool_capacity.load() == 8000);
        CHECK(lender_calls("unload") == 0);
        REQUIRE(coordinator.release_slot(large.name, *admitted));
    }
    const auto mark_restore = [&] {
        AcquireSlotOptions options;
        options.timeout = std::chrono::seconds{5};
        options.demand = [] { return Ok(RequestDemand{0, 0, 3000, 1, 0, 0}); };
        options.prepare_capacity = [&](const RequestDemand& demand, const LifecycleControl& lifecycle) {
            return coordinator.prepare_request_capacity(large.name, demand, lifecycle);
        };
        const auto slot = coordinator.acquire_slot(large.name, options);
        REQUIRE(slot);
        const auto deferred = coordinator.prepare_request_capacity(
            large.name, RequestDemand{0, 0, 3000, 1, 6000, 1}, control());
        REQUIRE_FALSE(deferred);
        CHECK(deferred.error().code == ErrorCode::ResourceBusy);
        REQUIRE(coordinator.release_slot(large.name, *slot));
    };
    const auto ensure_details = [&] {
        std::vector<std::string> details;
        for (const CallRecord& call : lender->calls) {
            if (call.method == "ensure_capacity") details.push_back(call.detail);
        }
        return details;
    };
    SECTION("an opportunistic restore respects the swap hold while a forced one does not") {
        coordinator.set_swap_hysteresis(std::chrono::seconds{10}, std::chrono::seconds{10});
        REQUIRE(coordinator.swap_to(compact.name));
        lender->pool_capacity.store(4000);
        mark_restore();
        REQUIRE(coordinator.prepare_request_capacity(
            large.name, RequestDemand{0, 0, 3000, 1, 3000, 1}, control()));
        CHECK(coordinator.is_loaded(compact.name));
        CHECK(lender->pool_capacity.load() == 4000);
        REQUIRE(coordinator.prepare_request_capacity(
            large.name, RequestDemand{0, 0, 6000, 1, 6000, 1}, control()));
        CHECK_FALSE(coordinator.is_loaded(compact.name));
        CHECK(lender->pool_capacity.load() == 8000);
    }
    SECTION("a busy borrower does not block a request that fits") {
        REQUIRE(coordinator.swap_to(compact.name));
        lender->pool_capacity.store(4000);
        mark_restore();
        const auto borrowed = coordinator.acquire_slot(compact.name);
        REQUIRE(borrowed);
        REQUIRE(coordinator.prepare_request_capacity(
            large.name, RequestDemand{0, 0, 3000, 1, 3000, 1}, control()));
        CHECK(coordinator.is_loaded(compact.name));
        CHECK(lender->pool_capacity.load() == 4000);
        REQUIRE(coordinator.release_slot(compact.name, *borrowed));
    }
    SECTION("a non-evictable borrower does not block a request that fits") {
        REQUIRE(coordinator.swap_to(compact.name));
        lender->pool_capacity.store(4000);
        mark_restore();
        auto* borrower = dynamic_cast<IModelMock*>(const_cast<IBackend*>(coordinator.get_backend(compact.name)));
        REQUIRE(borrower);
        borrower->model_info.eviction_eligible = false;
        REQUIRE(coordinator.prepare_request_capacity(
            large.name, RequestDemand{0, 0, 3000, 1, 3000, 1}, control()));
        CHECK(coordinator.is_loaded(compact.name));
    }
    SECTION("a restore that cannot fit falls back to the request and clears the mark") {
        REQUIRE(coordinator.swap_to(compact.name));
        lender->pool_capacity.store(4000);
        lender->capacity_handler = [&](const RequestDemand& demand) -> Result<void> {
            if (std::max(demand.required_context, demand.aggregate_context) <= lender->pool_capacity.load())
                return Ok();
            return Err<void>(ErrorCode::OutOfMemory, "context growth below demand");
        };
        mark_restore();
        REQUIRE(coordinator.prepare_request_capacity(
            large.name, RequestDemand{0, 0, 3000, 1, 3000, 1}, control()));
        CHECK(ensure_details() == std::vector<std::string>{"3000", "4001", "3000"});
        REQUIRE(coordinator.prepare_request_capacity(
            large.name, RequestDemand{0, 0, 3000, 1, 3000, 1}, control()));
        CHECK(ensure_details().size() == 4);
        CHECK(ensure_details().back() == "3000");
    }
    SECTION("restore marks are cleared when the lender reloads") {
        REQUIRE(coordinator.swap_to(compact.name));
        lender->pool_capacity.store(4000);
        mark_restore();
        REQUIRE(coordinator.unload(large.name));
        REQUIRE(coordinator.load(large.name));
        lender->pool_capacity.store(4000);
        REQUIRE(coordinator.prepare_request_capacity(
            large.name, RequestDemand{0, 0, 3000, 1, 3000, 1}, control()));
        CHECK(ensure_details() == std::vector<std::string>{"3000"});
        CHECK(coordinator.is_loaded(compact.name));
    }
    SECTION("simultaneous arrivals on an idle reduced lender see their combined demand") {
        REQUIRE(coordinator.swap_to(compact.name));
        lender->pool_capacity.store(4000);
        std::mutex gate_mutex;
        std::condition_variable gate_cv;
        bool first_entered = false;
        bool resume = false;
        std::atomic<int> second_aggregate{0};
        AcquireSlotOptions first_options;
        first_options.timeout = std::chrono::seconds{5};
        first_options.demand = [] { return Ok(RequestDemand{0, 0, 3000, 1, 0, 0}); };
        first_options.prepare_capacity = [&](const RequestDemand& demand, const LifecycleControl& lifecycle) {
            {
                std::unique_lock lock(gate_mutex);
                first_entered = true;
                gate_cv.notify_all();
                gate_cv.wait(lock, [&] { return resume; });
            }
            return coordinator.prepare_request_capacity(large.name, demand, lifecycle);
        };
        AcquireSlotOptions second_options = first_options;
        second_options.prepare_capacity = [&](const RequestDemand& demand, const LifecycleControl& lifecycle) {
            second_aggregate.store(demand.aggregate_context);
            return coordinator.prepare_request_capacity(large.name, demand, lifecycle);
        };
        auto first = std::async(std::launch::async, [&] { return coordinator.acquire_slot(large.name, first_options); });
        {
            std::unique_lock lock(gate_mutex);
            REQUIRE(gate_cv.wait_for(lock, std::chrono::seconds{2}, [&] { return first_entered; }));
        }
        auto second = std::async(std::launch::async, [&] { return coordinator.acquire_slot(large.name, second_options); });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        while (second_aggregate.load() == 0 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        {
            std::lock_guard lock(gate_mutex);
            resume = true;
        }
        gate_cv.notify_all();
        CHECK(second_aggregate.load() == 6000);
        const auto first_slot = first.get();
        const auto second_slot = second.get();
        REQUIRE(first_slot);
        REQUIRE(second_slot);
        CHECK_FALSE(coordinator.is_loaded(compact.name));
        CHECK(lender->pool_capacity.load() == 8000);
        REQUIRE(coordinator.release_slot(large.name, *first_slot));
        REQUIRE(coordinator.release_slot(large.name, *second_slot));
    }
    SECTION("a busy lender keeps its borrower until it is idle") {
        REQUIRE(coordinator.swap_to(compact.name));
        lender->pool_capacity.store(4000);
        const auto slot = coordinator.acquire_slot(large.name);
        REQUIRE(slot);
        const auto deferred = coordinator.prepare_request_capacity(
            large.name, RequestDemand{0, 0, 6000, 1, 6000, 1}, control());
        REQUIRE_FALSE(deferred);
        CHECK(deferred.error().code == ErrorCode::ResourceBusy);
        CHECK(coordinator.is_loaded(compact.name));
        CHECK(lender_calls("ensure_capacity") == 0);
        REQUIRE(coordinator.release_slot(large.name, *slot));
    }
    SECTION("a non-evictable borrower fails the restore before touching the lender") {
        REQUIRE(coordinator.swap_to(compact.name));
        lender->pool_capacity.store(4000);
        auto* borrower = dynamic_cast<IModelMock*>(const_cast<IBackend*>(coordinator.get_backend(compact.name)));
        REQUIRE(borrower);
        borrower->model_info.eviction_eligible = false;
        const auto blocked = coordinator.prepare_request_capacity(
            large.name, RequestDemand{0, 0, 6000, 1, 6000, 1}, control());
        REQUIRE_FALSE(blocked);
        CHECK(blocked.error().code == ErrorCode::OutOfMemory);
        CHECK(coordinator.is_loaded(compact.name));
        CHECK(lender_calls("ensure_capacity") == 0);
    }
    SECTION("a cancelled restore keeps the borrower") {
        REQUIRE(coordinator.swap_to(compact.name));
        lender->pool_capacity.store(4000);
        const LifecycleControl cancelled{
            LifecycleControl::clock::now() + std::chrono::seconds{5}, [] { return true; }};
        const auto result = coordinator.prepare_request_capacity(
            large.name, RequestDemand{0, 0, 6000, 1, 6000, 1}, cancelled);
        REQUIRE_FALSE(result);
        CHECK(result.error().code == ErrorCode::Cancelled);
        CHECK(coordinator.is_loaded(compact.name));
    }
    SECTION("a reloaded lender forgets borrowers from its previous residency") {
        REQUIRE(coordinator.swap_to(compact.name));
        REQUIRE(coordinator.unload(large.name));
        REQUIRE(coordinator.load(large.name));
        REQUIRE(coordinator.prepare_request_capacity(
            large.name, RequestDemand{0, 0, 9000, 1, 9000, 1}, control()));
        CHECK(coordinator.is_loaded(compact.name));
    }
    SECTION("a model that cannot shrink is still evicted") {
        lender->reclaimable_mb.store(0);
        REQUIRE(coordinator.swap_to(compact.name));
        CHECK_FALSE(coordinator.is_loaded(large.name));
        CHECK(coordinator.is_loaded(compact.name));
    }
}

TEST_CASE("BackendCoordinator: a lender regrows partially, then fully, as borrowers leave",
          "[model][coordinator][context-reclaim]") {
    for (const bool automatic : {false, true}) {
        CAPTURE(automatic);
        ModelRegistry reg;
        IModelMock* lender = nullptr;
        BackendCoordinator* coordinator_ptr = nullptr;
        reg.set_factory([&](const ModelInfo& info) -> std::unique_ptr<IBackend> {
            auto backend = std::make_unique<IModelMock>(info);
            backend->vram_mb.store(info.vram_required_mb);
            if (info.name == "lender") {
                lender = backend.get();
                backend->reclaimable_mb.store(1000);
                backend->pool_capacity.store(8000);
            }
            return backend;
        });
        auto lender_info = make_info("lender");
        lender_info.vram_required_mb = 6000;
        lender_info.concurrency_auto = automatic;
        lender_info.context_pool_auto = automatic;
        auto first = make_info("first");
        first.vram_required_mb = 6000;
        auto second = make_info("second");
        second.vram_required_mb = 1000;
        reg.register_model(lender_info);
        reg.register_model(first);
        reg.register_model(second);
        BackendCoordinator coordinator(reg);
        coordinator_ptr = &coordinator;
        coordinator.set_vram_budget(11000, 0);
        REQUIRE(coordinator.load("lender"));
        REQUIRE(coordinator.swap_to("first"));
        lender->reclaimable_mb.store(1000);
        REQUIRE(coordinator.swap_to("second"));
        REQUIRE(coordinator.is_loaded("lender"));
        REQUIRE(coordinator.is_loaded("first"));
        REQUIRE(coordinator.is_loaded("second"));
        lender->pool_capacity.store(4000);
        lender->capacity_handler = [&](const RequestDemand& demand) -> Result<void> {
            if (std::max(demand.required_context, demand.aggregate_context) <= lender->pool_capacity.load())
                return Ok();
            const int resident = static_cast<int>(coordinator_ptr->is_loaded("first")) +
                static_cast<int>(coordinator_ptr->is_loaded("second"));
            if (resident == 2) return Err<void>(ErrorCode::OutOfMemory, "context growth below demand");
            lender->pool_capacity.store(resident == 1 ? 6000 : 8000);
            return Ok();
        };
        const auto control = [] {
            return LifecycleControl{LifecycleControl::clock::now() + std::chrono::seconds{5}, {}};
        };

        REQUIRE(coordinator.unload("second"));
        CHECK(lender->pool_capacity.load() == 6000);
        CHECK(coordinator.is_loaded("first"));
        REQUIRE(coordinator.prepare_request_capacity(
            "lender", RequestDemand{0, 0, 7000, 1, 7000, 1}, control()));
        CHECK_FALSE(coordinator.is_loaded("first"));
        CHECK(lender->pool_capacity.load() == 8000);
        int unloads = 0;
        for (const CallRecord& call : lender->calls) unloads += call.method == "unload";
        CHECK(unloads == 0);
    }
}

TEST_CASE("BackendCoordinator: restore evicts all borrowers or none",
          "[model][coordinator][context-reclaim]") {
    ModelRegistry reg;
    std::unordered_map<std::string, IModelMock*> mocks;
    reg.set_factory([&](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(info);
        backend->vram_mb.store(info.vram_required_mb);
        if (info.name.starts_with("lender")) {
            backend->reclaimable_mb.store(1000);
            backend->pool_capacity.store(4000);
        }
        mocks[info.name] = backend.get();
        return backend;
    });
    const auto add = [&](const std::string& name, int vram) {
        auto info = make_info(name);
        info.vram_required_mb = vram;
        reg.register_model(info);
    };
    add("lender-a", 5000);
    add("lender-b", 5000);
    add("first", 6000);
    add("second", 1000);
    add("shared", 7000);
    BackendCoordinator coordinator(reg);
    coordinator.set_vram_budget(15000, 0);
    const auto control = [] {
        return LifecycleControl{LifecycleControl::clock::now() + std::chrono::seconds{5}, {}};
    };
    const RequestDemand restore{0, 0, 6000, 1, 6000, 1};
    REQUIRE(coordinator.load("lender-a"));
    REQUIRE(coordinator.load("lender-b"));

    SECTION("one busy borrower defers the restore without partial eviction") {
        mocks["lender-b"]->reclaimable_mb.store(0);
        REQUIRE(coordinator.swap_to("first"));
        mocks["lender-a"]->reclaimable_mb.store(1000);
        REQUIRE(coordinator.swap_to("second"));
        REQUIRE(coordinator.is_loaded("first"));
        REQUIRE(coordinator.is_loaded("second"));
        const auto slot = coordinator.acquire_slot("second");
        REQUIRE(slot);
        const auto deferred = coordinator.prepare_request_capacity("lender-a", restore, control());
        REQUIRE_FALSE(deferred);
        CHECK(deferred.error().code == ErrorCode::ResourceBusy);
        CHECK(coordinator.is_loaded("first"));
        CHECK(coordinator.is_loaded("second"));
        REQUIRE(coordinator.release_slot("second", *slot));
        REQUIRE(coordinator.prepare_request_capacity("lender-a", restore, control()));
        CHECK_FALSE(coordinator.is_loaded("first"));
        CHECK_FALSE(coordinator.is_loaded("second"));
    }
    SECTION("a shared borrower leaving marks its other lender for restore") {
        REQUIRE(coordinator.swap_to("shared"));
        REQUIRE(coordinator.prepare_request_capacity("lender-a", restore, control()));
        CHECK_FALSE(coordinator.is_loaded("shared"));
        REQUIRE(coordinator.prepare_request_capacity(
            "lender-b", RequestDemand{0, 0, 3000, 1, 3000, 1}, control()));
        std::vector<std::string> details;
        for (const CallRecord& call : mocks["lender-b"]->calls) {
            if (call.method == "ensure_capacity") details.push_back(call.detail);
        }
        CHECK(details == std::vector<std::string>{"4001"});
    }
    SECTION("a borrower shared by two lenders is forgotten by both once it unloads") {
        REQUIRE(coordinator.swap_to("shared"));
        REQUIRE(coordinator.is_loaded("lender-a"));
        REQUIRE(coordinator.is_loaded("lender-b"));
        REQUIRE(coordinator.prepare_request_capacity("lender-a", restore, control()));
        CHECK_FALSE(coordinator.is_loaded("shared"));
        REQUIRE(coordinator.load("shared"));
        REQUIRE(coordinator.prepare_request_capacity("lender-b", restore, control()));
        CHECK(coordinator.is_loaded("shared"));
    }
}

TEST_CASE("Automatic concurrency admits to backend capacity rather than the role cap",
          "[model][coordinator][resources][automatic]") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        auto backend = std::make_unique<IModelMock>(info);
        backend->max_slots.store(3);
        backend->busy_slots.assign(3, 0);
        return backend;
    });
    ModelInfo info = make_info("automatic");
    info.n_slots = 1;
    info.concurrency_limit = 1;
    info.concurrency_auto = true;
    registry.register_model(info);
    BackendCoordinator coordinator(registry);
    AcquireSlotOptions options;
    options.timeout = std::chrono::milliseconds(100);
    options.prepare = [&] { return coordinator.load(info.name); };
    std::vector<int> leases;
    for (int i = 0; i < 3; ++i) {
        const auto lease = coordinator.acquire_slot(info.name, options);
        REQUIRE(lease);
        leases.push_back(*lease);
    }
    CHECK(coordinator.active_request_count() == 3);
    CHECK(coordinator.residency().front().concurrency_limit == 3);
    for (int lease : leases) REQUIRE(coordinator.release_slot(info.name, lease));
}

TEST_CASE("BackendCoordinator: demand reservations include active leases")
{
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        return std::make_unique<IModelMock>(info);
    });
    auto info = make_info("demand");
    info.n_slots = 2;
    info.concurrency_auto = true;
    info.context_pool_auto = true;
    registry.register_model(info);
    BackendCoordinator coordinator(registry);
    REQUIRE(coordinator.load(info.name));

    std::mutex values_mutex;
    std::vector<int> aggregate_values;
    AcquireSlotOptions options;
    options.demand = [] { return Ok(RequestDemand{0, 500, 500, 1, 0}); };
    options.prepare_capacity = [&](const RequestDemand& demand, const LifecycleControl&) {
        std::lock_guard lock(values_mutex);
        aggregate_values.push_back(demand.aggregate_context);
        return Ok();
    };
    const auto first = coordinator.acquire_slot(info.name, options);
    REQUIRE(first);
    const auto second = coordinator.acquire_slot(info.name, options);
    REQUIRE(second);
    REQUIRE(coordinator.release_slot(info.name, *second));
    REQUIRE(coordinator.release_slot(info.name, *first));
    REQUIRE(aggregate_values.size() == 2);
    CHECK(aggregate_values[0] == 500);
    CHECK(aggregate_values[1] == 1000);
}
TEST_CASE("BackendCoordinator: busy demand waits and cancellation cleans waiter")
{
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        return std::make_unique<IModelMock>(info);
    });
    auto info = make_info("demand-busy");
    info.n_slots = 2;
    info.concurrency_auto = true;
    info.context_pool_auto = true;
    registry.register_model(info);
    BackendCoordinator coordinator(registry);
    REQUIRE(coordinator.load(info.name));

    AcquireSlotOptions first_options;
    first_options.demand = [] { return Ok(RequestDemand{0, 500, 500, 1, 0}); };
    first_options.prepare_capacity = [](const RequestDemand&, const LifecycleControl&) { return Ok(); };
    const auto first = coordinator.acquire_slot(info.name, first_options);
    REQUIRE(first);

    std::atomic<bool> cancelled{false};
    std::atomic<int> attempts{0};
    std::promise<Result<int>> queued_result;
    auto queued_future = queued_result.get_future();
    std::thread queued_worker([&] {
        AcquireSlotOptions options;
        options.timeout = std::chrono::seconds(5);
        options.cancelled = [&] { return cancelled.load(); };
        options.demand = [] { return Ok(RequestDemand{0, 500, 500, 1, 0}); };
        options.prepare_capacity = [&](const RequestDemand& demand, const LifecycleControl&) {
            CHECK(demand.aggregate_context >= 1000);
            CHECK(demand.aggregate_sequences >= 2);
            ++attempts;
            if (coordinator.active_request_count(info.name) > 0)
                return Err<void>(ErrorCode::ResourceBusy, "active peer");
            return Ok();
        };
        queued_result.set_value(coordinator.acquire_slot(info.name, options));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(attempts.load() == 1);
    CHECK(coordinator.queued_request_count() == 1);
    REQUIRE(coordinator.release_slot(info.name, *first));
    REQUIRE(queued_future.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    const auto second = queued_future.get();
    REQUIRE(second);
    REQUIRE(coordinator.release_slot(info.name, *second));
    queued_worker.join();
    CHECK(attempts.load() == 2);
    CHECK(coordinator.queued_request_count() == 0);
    CHECK(coordinator.active_request_count(info.name) == 0);

    cancelled.store(false);
    const auto held = coordinator.acquire_slot(info.name, first_options);
    REQUIRE(held);
    std::promise<Result<int>> cancelled_result;
    auto cancelled_future = cancelled_result.get_future();
    std::thread cancelled_thread([&] {
        AcquireSlotOptions options;
        options.timeout = std::chrono::seconds(5);
        options.cancelled = [&] { return cancelled.load(); };
        options.demand = [] { return Ok(RequestDemand{0, 500, 500, 1, 0}); };
        options.prepare_capacity = [](const RequestDemand&, const LifecycleControl&) {
            return Err<void>(ErrorCode::ResourceBusy, "active peer");
        };
        cancelled_result.set_value(coordinator.acquire_slot(info.name, options));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    cancelled.store(true);
    REQUIRE(cancelled_future.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    const auto cancelled_slot = cancelled_future.get();
    CHECK_FALSE(cancelled_slot);
    CHECK(cancelled_slot.error().code == ErrorCode::Cancelled);
    cancelled_thread.join();
    REQUIRE(coordinator.release_slot(info.name, *held));
    CHECK(coordinator.queued_request_count() == 0);
    CHECK(coordinator.active_request_count(info.name) == 0);
}
TEST_CASE("BackendCoordinator: demand preflight runs with full current pool")
{
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) { return std::make_unique<IModelMock>(info); });
    auto info = make_info("full-pool-demand");
    info.n_slots = 1;
    info.concurrency_auto = true;
    info.context_pool_auto = true;
    registry.register_model(info);
    BackendCoordinator coordinator(registry);
    REQUIRE(coordinator.load(info.name));
    AcquireSlotOptions first_options;
    first_options.demand = [] { return Ok(RequestDemand{0, 500, 500, 1, 0}); };
    first_options.prepare_capacity = [](const RequestDemand&, const LifecycleControl&) { return Ok(); };
    const auto first = coordinator.acquire_slot(info.name, first_options);
    REQUIRE(first);
    std::atomic<int> attempts{0};
    std::atomic<int> max_context{0};
    std::atomic<int> max_sequences{0};
    std::promise<Result<int>> result_promise;
    auto result_future = result_promise.get_future();
    std::thread worker([&] {
        AcquireSlotOptions options;
        options.timeout = std::chrono::seconds(5);
        options.demand = [] { return Ok(RequestDemand{0, 500, 500, 1, 0}); };
        options.prepare_capacity = [&](const RequestDemand& demand, const LifecycleControl&) {
            max_context.store(demand.aggregate_context);
            max_sequences.store(demand.aggregate_sequences);
            const int call = ++attempts;
            if (call == 1) return Err<void>(ErrorCode::ResourceBusy, "active");
            return Ok();
        };
        result_promise.set_value(coordinator.acquire_slot(info.name, options));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(attempts.load() == 1);
    CHECK(max_context.load() == 1000);
    CHECK(max_sequences.load() == 2);
    CHECK(coordinator.queued_request_count() == 1);
    REQUIRE(coordinator.release_slot(info.name, *first));
    REQUIRE(result_future.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    const auto second = result_future.get();
    REQUIRE(second);
    REQUIRE(coordinator.release_slot(info.name, *second));
    worker.join();
    CHECK(attempts.load() == 2);
    CHECK(coordinator.queued_request_count() == 0);
}
TEST_CASE("BackendCoordinator: retained demand survives paused capacity callback")
{
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) { return std::make_unique<IModelMock>(info); });
    auto info = make_info("paused-demand");
    info.n_slots = 1;
    info.concurrency_auto = true;
    info.context_pool_auto = true;
    registry.register_model(info);
    BackendCoordinator coordinator(registry);
    REQUIRE(coordinator.load(info.name));

    AcquireSlotOptions first_options;
    first_options.demand = [] { return Ok(RequestDemand{0, 500, 500, 1, 0}); };
    first_options.prepare_capacity = [](const RequestDemand&, const LifecycleControl&) { return Ok(); };
    const auto first = coordinator.acquire_slot(info.name, first_options);
    REQUIRE(first);

    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool entered = false;
    bool resume = false;
    std::atomic<int> calls{0};
    std::promise<Result<int>> result_promise;
    auto result_future = result_promise.get_future();
    std::thread worker([&] {
        AcquireSlotOptions options;
        options.timeout = std::chrono::seconds(5);
        options.demand = [] { return Ok(RequestDemand{0, 500, 500, 1, 0}); };
        options.prepare_capacity = [&](const RequestDemand& demand, const LifecycleControl&) {
            CHECK(demand.aggregate_context == 1000);
            CHECK(demand.aggregate_sequences == 2);
            const int call = ++calls;
            if (call == 1) {
                std::unique_lock lock(gate_mutex);
                entered = true;
                gate_cv.notify_all();
                gate_cv.wait(lock, [&] { return resume; });
                return Err<void>(ErrorCode::ResourceBusy, "active peer");
            }
            return Ok();
        };
        result_promise.set_value(coordinator.acquire_slot(info.name, options));
    });
    {
        std::unique_lock lock(gate_mutex);
        REQUIRE(gate_cv.wait_for(lock, std::chrono::seconds(2), [&] { return entered; }));
    }
    CHECK(coordinator.active_request_count(info.name) == 1);
    REQUIRE(coordinator.release_slot(info.name, *first));
    {
        std::lock_guard lock(gate_mutex);
        resume = true;
    }
    gate_cv.notify_all();
    REQUIRE(result_future.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    const auto second = result_future.get();
    REQUIRE(second);
    REQUIRE(coordinator.release_slot(info.name, *second));
    worker.join();
    CHECK(calls.load() == 2);
    CHECK(coordinator.active_request_count(info.name) == 0);
}
TEST_CASE("BackendCoordinator: native OOM reclaims idle context before one retry",
          "[model][coordinator][context-reclaim]") {
    ModelRegistry registry;
    IModelMock* resident = nullptr;
    IModelMock* incoming = nullptr;
    bool memory_reclaimed = false;
    int incoming_instances = 0;
    registry.set_factory([&](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(info);
        backend->vram_mb.store(info.vram_required_mb);
        if (info.name == "oom-resident") {
            resident = backend.get();
            backend->reclaimable_mb.store(1000);
            backend->reclaim_gate = [&] {
                memory_reclaimed = true;
            };
        } else {
            incoming = backend.get();
            ++incoming_instances;
            backend->load_should_fail.store(!memory_reclaimed);
            backend->load_failure_code.store(ErrorCode::OutOfMemory);
        }
        return backend;
    });
    auto first = make_info("oom-resident");
    auto second = make_info("oom-incoming");
    first.vram_required_mb = second.vram_required_mb = 5000;
    registry.register_model(first);
    registry.register_model(second);
    BackendCoordinator coordinator(registry);
    coordinator.set_vram_budget(20000, 0);
    REQUIRE(coordinator.swap_to(first.name));
    REQUIRE(resident != nullptr);
    REQUIRE(coordinator.swap_to(second.name));
    CHECK(coordinator.is_loaded(first.name));
    CHECK(coordinator.is_loaded(second.name));
    int reclaims = 0;
    int unloads = 0;
    int attempts = 0;
    for (const auto& call : resident->calls) {
        reclaims += call.method == "reclaim_context";
        unloads += call.method == "unload";
    }
    for (const auto& call : incoming->calls) attempts += call.method == "load";
    CHECK(reclaims == 1);
    CHECK(unloads == 0);
    CHECK(attempts == 1);
    CHECK(incoming_instances == 2);
}

TEST_CASE("BackendCoordinator: rechecks capacity after another waiter acquires") {
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) {
        return std::make_unique<IModelMock>(info);
    });
    auto info = make_info("stale-demand");
    info.concurrency_auto = info.context_pool_auto = true;
    registry.register_model(info);
    BackendCoordinator coordinator(registry);
    REQUIRE(coordinator.load(info.name));
    std::promise<void> entered;
    std::promise<void> resume;
    auto resumed = resume.get_future().share();
    auto started = entered.get_future();
    std::atomic<int> calls{0};
    std::atomic<bool> observed_peer{false};
    AcquireSlotOptions first_options;
    first_options.timeout = std::chrono::seconds(3);
    first_options.demand = [] { return Ok(RequestDemand{0, 500, 500, 1, 0}); };
    first_options.prepare_capacity = [&](const RequestDemand& demand, const LifecycleControl&) {
        if (++calls == 1) {
            entered.set_value();
            resumed.wait_for(std::chrono::seconds(2));
            return Ok();
        }
        if (demand.aggregate_context == 1000 && demand.aggregate_sequences == 2)
            observed_peer.store(true);
        if (coordinator.active_request_count() > 0)
            return Err<void>(ErrorCode::ResourceBusy, "peer active");
        return Ok();
    };
    auto first = std::async(std::launch::async, [&] {
        return coordinator.acquire_slot(info.name, first_options);
    });
    REQUIRE(started.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    AcquireSlotOptions second_options;
    second_options.timeout = std::chrono::seconds(1);
    second_options.demand = first_options.demand;
    second_options.prepare_capacity = [](const RequestDemand&, const LifecycleControl&) { return Ok(); };
    const auto second = coordinator.acquire_slot(info.name, second_options);
    resume.set_value();
    REQUIRE(second);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (!observed_peer.load() && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(observed_peer.load());
    REQUIRE(coordinator.release_slot(info.name, *second));
    const auto first_lease = first.get();
    REQUIRE(first_lease);
    REQUIRE(coordinator.release_slot(info.name, *first_lease));
}

TEST_CASE("BackendCoordinator dispatches video generation through its lease",
          "[model][coordinator][video]") {
    ModelRegistry registry;
    VideoBackendMock* backend = nullptr;
    registry.set_factory([&](const ModelInfo& info) -> std::unique_ptr<IBackend> {
        auto created = std::make_unique<VideoBackendMock>(info);
        backend = created.get();
        return created;
    });

    auto info = make_info("video");
    info.modality = "video";
    info.capabilities = {"video_generation"};
    info.role = ModelRole::Media;
    info.n_slots = 1;
    info.min_slots = 1;
    registry.register_model(info);

    const auto registered = registry.get_info(info.name);
    CHECK(registered.role == ModelRole::Media);
    CHECK(registered.supports("video_generation"));

    BackendCoordinator coordinator(registry);
    REQUIRE(coordinator.load(info.name));
    const auto lease = coordinator.acquire_slot(info.name);
    REQUIRE(lease);

    VideoGenerationRequest request;
    request.prompt = "a cat walking";
    request.frames = 33;
    request.fps = 24;
    const auto result = coordinator.generate_video(
        info.name, *lease, request, [](int percent) { return percent == 100; });
    REQUIRE(result);
    REQUIRE(backend != nullptr);
    CHECK(backend->last_slot == 0);
    CHECK(backend->last_request.prompt == request.prompt);
    CHECK(result->video_bytes.size() == 1);
    CHECK(result->content_type == "video/x-msvideo");
    CHECK(result->output_video_seconds == 33.0 / 24.0);
    REQUIRE(coordinator.release_slot(info.name, *lease));
}

namespace {
std::atomic<int> speech_validations{0};
class SpeechMock : public IModelMock, public ISpeechBackend {
public:
    using IModelMock::IModelMock;
    Result<void> validate_speech_request(const SpeechRequest&) override {
        ++speech_validations;
        return Ok();
    }
    Result<AudioResult> synthesize(int, const SpeechRequest&,
        const std::function<bool(const std::byte*, std::size_t)>&) override {
        return Err<AudioResult>(ErrorCode::Internal, "unused");
    }
};
}

TEST_CASE("BackendCoordinator: speech validation reuses the resident backend",
          "[model][coordinator][voice]") {
    ModelRegistry reg;
    std::atomic<int> created{0};
    reg.set_factory([&created](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        ++created;
        return std::make_unique<SpeechMock>(i);
    });
    auto voice = make_info("voice");
    voice.modality = "audio_speech";
    voice.capabilities = {"audio_speech"};
    voice.vram_required_mb = 0;
    reg.register_model(voice);
    BackendCoordinator coordinator(reg);
    REQUIRE(coordinator.load("voice").has_value());
    const int after_load = created.load();
    speech_validations = 0;
    for (int i = 0; i < 3; ++i) {
        REQUIRE(coordinator.validate_speech_request("voice", SpeechRequest{}).has_value());
    }
    CHECK(created.load() == after_load);
    CHECK(speech_validations.load() == 3);
}

TEST_CASE("BackendCoordinator: concurrent voice reservations release independently",
          "[model][coordinator][voice]") {
    ModelRegistry reg;
    BackendCoordinator coordinator(reg);
    const auto grace = std::chrono::milliseconds{60000};
    const auto first = coordinator.reserve_priority_session("client", "chat", grace);
    const auto second = coordinator.reserve_priority_session("client", "chat", grace);
    REQUIRE(first != 0);
    coordinator.release_priority_session("client", second);
    CHECK(coordinator.priority_session_matches("client", "chat"));
    coordinator.release_priority_session("client", first);
    CHECK_FALSE(coordinator.priority_session_matches("client", "chat"));

    const auto kept = coordinator.reserve_priority_session("client", "chat", grace);
    CHECK(coordinator.refresh_priority_session("client", kept, grace));
    const auto failing = coordinator.reserve_priority_session("client", "chat", grace);
    coordinator.refresh_priority_session("client", failing, grace);
    CHECK(coordinator.priority_session_matches("client", "chat"));
}

TEST_CASE("BackendCoordinator: a kept voice session survives other requests' releases",
          "[model][coordinator][voice]") {
    ModelRegistry reg;
    BackendCoordinator coordinator(reg);
    const auto grace = std::chrono::milliseconds{60000};
    const auto kept = coordinator.reserve_priority_session("client", "chat", grace);
    REQUIRE(coordinator.refresh_priority_session("client", kept, grace));
    const auto other = coordinator.reserve_priority_session("client", "chat", grace);
    coordinator.release_priority_session("client", other);
    CHECK(coordinator.priority_session_matches("client", "chat"));

    const auto a = coordinator.reserve_priority_session("peer", "chat", grace);
    const auto b = coordinator.reserve_priority_session("peer", "chat", grace);
    REQUIRE(coordinator.refresh_priority_session("peer", b, grace));
    coordinator.release_priority_session("peer", a);
    CHECK(coordinator.priority_session_matches("peer", "chat"));
    const auto turn = coordinator.reserve_priority_session("peer", "chat", grace);
    coordinator.release_priority_session("peer", turn, true);
    CHECK_FALSE(coordinator.priority_session_matches("peer", "chat"));
}

TEST_CASE("BackendCoordinator: in-flight voice reservation is retained but expires for blocking",
          "[model][coordinator][voice]") {
    ModelRegistry reg;
    BackendCoordinator coordinator(reg);
    const auto token = coordinator.reserve_priority_session("client", "chat", std::chrono::milliseconds{1});
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    CHECK_FALSE(coordinator.priority_session_matches("client", "chat"));
    const auto second = coordinator.reserve_priority_session("client", "chat", std::chrono::milliseconds{1});
    CHECK(second == token);
    coordinator.release_priority_session("client", second);
    coordinator.release_priority_session("client", token);
    const auto fresh = coordinator.reserve_priority_session("client", "chat", std::chrono::milliseconds{60000});
    CHECK(fresh != token);
}

TEST_CASE("BackendCoordinator: a long voice reservation does not stall a peer's primary request",
          "[model][coordinator][voice]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        backend->max_slots.store(2);
        backend->busy_slots.assign(2, 0);
        return backend;
    });
    auto chat = make_info("chat");
    chat.vram_required_mb = 0;
    chat.n_slots = 2;
    chat.min_slots = 2;
    reg.register_model(chat);
    BackendCoordinator coordinator(reg);
    REQUIRE(coordinator.load("chat").has_value());
    const auto token = coordinator.reserve_priority_session("stt-client", "chat", std::chrono::milliseconds{1});
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    AcquireSlotOptions options;
    options.block = false;
    options.reservation_key = "peer";
    auto slot = coordinator.acquire_slot("chat", options);
    REQUIRE(slot.has_value());
    REQUIRE(coordinator.release_slot("chat", *slot).has_value());
    coordinator.release_priority_session("stt-client", token);
}

TEST_CASE("BackendCoordinator: a queued background media waiter does not stall primary requests",
          "[model][coordinator][voice]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        backend->max_slots.store(i.n_slots);
        backend->busy_slots.assign(static_cast<std::size_t>(i.n_slots), 0);
        return backend;
    });
    auto chat = make_info("chat");
    chat.vram_required_mb = 0;
    chat.n_slots = 2;
    chat.min_slots = 2;
    auto voice = make_info("voice");
    voice.role = ModelRole::Media;
    voice.modality = "audio_transcription";
    voice.capabilities = {"audio_transcription"};
    voice.vram_required_mb = 0;
    voice.n_slots = 1;
    voice.min_slots = 1;
    reg.register_model(chat);
    reg.register_model(voice);
    BackendCoordinator coordinator(reg);
    REQUIRE(coordinator.load("chat").has_value());
    REQUIRE(coordinator.load("voice").has_value());
    AcquireSlotOptions running_options;
    running_options.background = true;
    auto running = coordinator.acquire_slot("voice", running_options);
    REQUIRE(running.has_value());

    const auto peer_acquire = [&] {
        AcquireSlotOptions options;
        options.timeout = std::chrono::milliseconds{250};
        options.reservation_key = "peer";
        return coordinator.acquire_slot("chat", options);
    };
    for (const bool background : {true, false}) {
        std::jthread waiter([&] {
            AcquireSlotOptions options;
            options.timeout = std::chrono::milliseconds{400};
            options.background = background;
            (void)coordinator.acquire_slot("voice", options);
        });
        for (int attempt = 0; attempt < 100 && coordinator.queued_request_count() == 0; ++attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
        REQUIRE(coordinator.queued_request_count() == 1);
        auto slot = peer_acquire();
        CHECK(slot.has_value() == background);
        if (slot) REQUIRE(coordinator.release_slot("chat", *slot).has_value());
    }
    REQUIRE(coordinator.release_slot("voice", *running).has_value());
}

TEST_CASE("coordinator lists degraded models only while loaded", "[coordinator][health]")
{
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) -> std::unique_ptr<IModel>
    {
        auto backend = std::make_unique<IModelMock>(info);
        backend->max_slots.store(info.n_slots);
        backend->busy_slots.assign(info.n_slots, 0);
        return backend;
    });
    registry.register_model(make_info("gpu"));
    BackendCoordinator coordinator(registry);
    CHECK(coordinator.degraded_models().empty());
    REQUIRE(coordinator.load("gpu"));
    CHECK(coordinator.degraded_models().empty());
    as_mock(const_cast<IModel*>(coordinator.get_model("gpu")))->degraded.store(true);
    CHECK(coordinator.degraded_models() == std::vector<std::string>{"gpu"});
    CHECK(coordinator.unhealthy_models().empty());
    REQUIRE(coordinator.unload("gpu"));
    CHECK(coordinator.degraded_models().empty());
}

TEST_CASE("coordinator reports an unhealthy model and recovers it on the next load", "[coordinator][health]")
{
    ModelRegistry registry;
    registry.set_factory([](const ModelInfo& info) -> std::unique_ptr<IModel>
    {
        auto backend = std::make_unique<IModelMock>(info);
        backend->max_slots.store(info.n_slots);
        backend->busy_slots.assign(info.n_slots, 0);
        return backend;
    });
    registry.register_model(make_info("gpu"));
    BackendCoordinator coordinator(registry);
    REQUIRE(coordinator.load("gpu"));
    CHECK(coordinator.unhealthy_models().empty());
    as_mock(const_cast<IModel*>(coordinator.get_model("gpu")))->healthy.store(false);
    CHECK(coordinator.unhealthy_models() == std::vector<std::string>{"gpu"});
    CHECK_FALSE(coordinator.residency().front().healthy);
    CHECK_FALSE(coordinator.is_ready("gpu"));
    REQUIRE(coordinator.ensure_loaded("gpu"));
    CHECK(coordinator.is_ready("gpu"));
    CHECK(coordinator.unhealthy_models().empty());
}

namespace {
ModelInfo sized_info(const std::string& name, int vram) {
    auto info = make_info(name);
    info.vram_required_mb = vram;
    return info;
}
void use_sized_mocks(ModelRegistry& reg) {
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        if (i.name == "slow") backend->load_delay_ms.store(1500);
        return backend;
    });
}

}

TEST_CASE("BackendCoordinator: an impossible load keeps the resident model",
          "[model][coordinator][residency]") {
    ModelRegistry reg;
    use_sized_mocks(reg);
    reg.register_model(sized_info("resident", 3000));
    reg.register_model(sized_info("too-large", 20000));
    BackendCoordinator c(reg);
    c.set_vram_budget(9000, 0);
    REQUIRE(c.swap_to("resident").has_value());
    const auto result = c.swap_to("too-large");
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == ErrorCode::OutOfMemory);
    CHECK(c.is_loaded("resident"));
}

TEST_CASE("BackendCoordinator: a load blocked by an active model keeps idle peers",
          "[model][coordinator][residency]") {
    ModelRegistry reg;
    use_sized_mocks(reg);
    reg.register_model(sized_info("active", 5000));
    reg.register_model(sized_info("idle", 3000));
    reg.register_model(sized_info("wanted", 8000));
    BackendCoordinator c(reg);
    c.set_vram_budget(9000, 0);
    REQUIRE(c.swap_to("active").has_value());
    REQUIRE(c.swap_to("idle").has_value());
    const auto slot = c.acquire_slot("active");
    REQUIRE(slot.has_value());
    const auto result = c.swap_to("wanted");
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == ErrorCode::ResourceBusy);
    CHECK(c.is_loaded("idle"));
    REQUIRE(c.release_slot("active", *slot).has_value());
}

TEST_CASE("BackendCoordinator: a demand estimate honours the queue deadline during a peer load",
          "[model][coordinator][residency]") {
    ModelRegistry reg;
    use_sized_mocks(reg);
    reg.register_model(sized_info("resident", 1000));
    reg.register_model(sized_info("slow", 1000));
    BackendCoordinator c(reg);
    c.set_vram_budget(9000, 0);
    REQUIRE(c.swap_to("resident").has_value());
    std::thread loader([&] { (void)c.swap_to("slow"); });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    AcquireSlotOptions options;
    options.timeout = std::chrono::milliseconds(200);
    options.demand = [&] {
        return c.estimate_request_demand("resident", InferenceRequest{},
            LifecycleControl{std::chrono::steady_clock::now() + options.timeout, {}});
    };
    const auto start = std::chrono::steady_clock::now();
    const auto slot = c.acquire_slot("resident", options);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    loader.join();
    INFO("elapsed_ms=" << ms << " slot=" << slot.has_value());
    CHECK(ms < 500);
    if (slot) (void)c.release_slot("resident", *slot);
}

TEST_CASE("BackendCoordinator: a throwing queue callback fails only its own request",
          "[model][coordinator][residency]") {
    ModelRegistry reg;
    use_sized_mocks(reg);
    reg.register_model(sized_info("a", 1000));
    reg.register_model(sized_info("b", 1000));
    BackendCoordinator c(reg);
    c.set_vram_budget(9000, 0);
    AcquireSlotOptions bad;
    bad.prepare = []() -> Result<void> { throw std::runtime_error("boom"); };
    const auto failed = c.acquire_slot("a", bad);
    REQUIRE_FALSE(failed.has_value());
    CHECK(failed.error().code == ErrorCode::Internal);
    CHECK(c.queued_request_count() == 0);
    AcquireSlotOptions good;
    good.timeout = std::chrono::milliseconds(1000);
    good.prepare = [&] { return c.swap_to("b"); };
    const auto slot = c.acquire_slot("b", good);
    CHECK(slot.has_value());
}

TEST_CASE("BackendCoordinator: swap_in_progress stays true while another swap runs",
          "[model][coordinator][residency]") {
    ModelRegistry reg;
    use_sized_mocks(reg);
    reg.register_model(sized_info("slow", 1000));
    reg.register_model(sized_info("other", 1000));
    BackendCoordinator c(reg);
    c.set_vram_budget(9000, 0);
    std::thread loader([&] { (void)c.swap_to_cancellable("slow", std::chrono::seconds(10)); });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(c.swap_in_progress());
    (void)c.swap_to_cancellable("other", std::chrono::milliseconds(100));
    CHECK_FALSE(c.is_loaded("slow"));
    CHECK(c.swap_in_progress());
    loader.join();
}

TEST_CASE("BackendCoordinator: VRAM held by another process does not cost the resident model",
          "[model][coordinator][residency]") {
    ModelRegistry reg;
    use_sized_mocks(reg);
    reg.register_model(sized_info("resident", 8000));
    reg.register_model(sized_info("wanted", 20000));
    BackendCoordinator c(reg);
    c.set_vram_budget(32000, 1000);
    REQUIRE(c.swap_to("resident").has_value());
    c.update_vram_observation(24000, 32000);
    const auto result = c.swap_to("wanted");
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == ErrorCode::OutOfMemory);
    CHECK(c.is_loaded("resident"));
}

TEST_CASE("BackendCoordinator: an idle model counted in the live reading still makes room",
          "[model][coordinator][residency]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        backend->live_vram_accounting.store(i.name != "decision");
        return backend;
    });
    auto helper = sized_info("helper", 900);
    helper.role = ModelRole::Helper;
    helper.compute = ModelCompute::Cpu;
    helper.residency = ResidencyPolicy::OnDemand;
    helper.resource_metadata_explicit = true;
    helper.eviction_eligible = false;
    reg.register_model(helper);
    reg.register_model(sized_info("decision", 3791));
    reg.register_model(sized_info("default", 27500));
    BackendCoordinator c(reg);
    c.set_vram_budget(32021, 1024);
    REQUIRE(c.swap_to("helper").has_value());
    REQUIRE(c.swap_to("decision").has_value());
    c.update_vram_observation(4281, 32021);
    REQUIRE(c.vram_available_mb() == 22925);
    const auto result = c.swap_to("default");
    INFO((result ? std::string{} : result.error().message));
    CHECK(result.has_value());
    CHECK(c.is_loaded("default"));
    CHECK(c.is_loaded("helper"));
    CHECK_FALSE(c.is_loaded("decision"));
}

TEST_CASE("BackendCoordinator: memory a model has not used yet is not counted as freed twice",
          "[model][coordinator][residency]") {
    ModelRegistry reg;
    reg.set_factory([](const ModelInfo& i) -> std::unique_ptr<IBackend> {
        auto backend = std::make_unique<IModelMock>(i);
        backend->vram_mb.store(i.vram_required_mb);
        backend->additional_vram_mb.store(i.name == "lazy" ? i.vram_required_mb : 0);
        return backend;
    });
    reg.register_model(sized_info("lazy", 8192));
    reg.register_model(sized_info("wanted", 10000));
    BackendCoordinator c(reg);
    c.set_vram_budget(32000, 1000);
    REQUIRE(c.swap_to("lazy").has_value());
    c.update_vram_observation(24000, 32000);
    const auto result = c.swap_to("wanted");
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == ErrorCode::OutOfMemory);
    CHECK(c.is_loaded("lazy"));
}
