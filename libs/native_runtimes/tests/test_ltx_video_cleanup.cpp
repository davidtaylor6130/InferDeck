#include <catch2/catch_test_macros.hpp>
#include "native_runtimes/diffusion_runtime_lock.hpp"
#include "native_runtimes/image_memory_policy.hpp"
#include "native_runtimes/ltx_video_backend.hpp"
#include "native_runtimes/ltx_video_encoder.hpp"
#include <stable-diffusion.h>
#include <atomic>
#include <chrono>
#include <stdexcept>
#include <thread>

namespace {
enum class Failure { None, Throw, Cancel };
Failure failure{Failure::None};
sd_progress_cb_t callback{};
void* callback_data{};
int freed_images{};
int freed_audio{};
int context_value{};
std::string observed_backend{};
}

extern "C" {
void sd_set_log_callback(sd_log_cb_t, void*) {}
void sd_set_progress_callback(sd_progress_cb_t cb, void* data) { callback = cb; callback_data = data; }
void sd_ctx_params_init(sd_ctx_params_t* params) { *params = {}; }
void sd_vid_gen_params_init(sd_vid_gen_params_t* params) { *params = {}; }
sd_ctx_t* new_sd_ctx(const sd_ctx_params_t* params) {
    observed_backend = params != nullptr && params->backend != nullptr ? params->backend : "";
    return reinterpret_cast<sd_ctx_t*>(&context_value);
}
void free_sd_ctx(sd_ctx_t*) {}
bool sd_ctx_supports_video_generation(const sd_ctx_t*) { return true; }
void sd_cancel_generation(sd_ctx_t*, sd_cancel_mode_t) {}
void free_sd_images(sd_image_t* images, int count) {
    for (int index = 0; index < count; ++index) delete[] images[index].data;
    delete[] images;
    ++freed_images;
}
void free_sd_audio(sd_audio_t* audio) { delete[] audio->data; delete audio; ++freed_audio; }
void free_sd_video_generation_result(sd_video_generation_result_t* result) {
    if (!result) return;
    free_sd_images(result->frames, result->frame_count);
    if (result->audio) free_sd_audio(result->audio);
    delete result;
}
bool generate_video(sd_ctx_t*, const sd_vid_gen_params_t*, sd_video_generation_result_t** result_out) {
    auto* frames = new sd_image_t[1]{};
    frames[0] = {512, 320, 3, new uint8_t[512 * 320 * 3]{}};
    *result_out = new sd_video_generation_result_t{frames, 1, new sd_audio_t{16000, 1, 160, new float[160]{}}, 0, nullptr};
    if (callback) callback(1, 2, 0.0f, callback_data);
    if (failure == Failure::Throw) throw std::runtime_error("injected failure");
    return failure != Failure::Cancel;
}
}

namespace inferdeck::native_runtimes {
#if defined(_WIN32)
const char* ltx_video_content_type() noexcept { return "video/mp4"; }
#else
const char* ltx_video_content_type() noexcept { return "video/x-msvideo"; }
#endif
foundation::Result<std::vector<std::byte>> encode_ltx_video(sd_image_t*, int, int, const sd_audio_t*) {
    return foundation::Ok(std::vector<std::byte>{std::byte{1}});
}
}

inferdeck::model::ModelInfo fixture_info() {
    inferdeck::model::ModelInfo info;
    info.name = "ltx-test";
    info.artifacts["diffusion_model"] = "diffusion.gguf";
    info.artifacts["llm"] = "text.gguf";
    info.artifacts["embeddings_connectors"] = "connectors.safetensors";
    info.artifacts["vae"] = "video-vae.safetensors";
    return info;
}

TEST_CASE("LTX backend cleans native allocations after exception") {
    failure = Failure::Throw; freed_images = 0; freed_audio = 0; observed_backend.clear();
    auto backend = inferdeck::native_runtimes::make_ltx_video_backend(fixture_info());
    REQUIRE(backend->load());
    CHECK(observed_backend == inferdeck::native_runtimes::diffusion_backend("diffusion=vulkan0,te=cpu"));
    auto* video = dynamic_cast<inferdeck::model::IVideoBackend*>(backend.get());
    REQUIRE(video);
    inferdeck::model::VideoGenerationRequest request;
    request.prompt = "fixture";
    const auto result = video->generate_video(0, request);
    REQUIRE_FALSE(result);
    CHECK(result.error().code == inferdeck::foundation::ErrorCode::Internal);
    CHECK(freed_images == 1);
    CHECK(freed_audio == 1);
    CHECK(callback == nullptr);
}

TEST_CASE("LTX backend cleans cancellation and recovers") {
    failure = Failure::Cancel; freed_images = 0; freed_audio = 0;
    auto backend = inferdeck::native_runtimes::make_ltx_video_backend(fixture_info());
    REQUIRE(backend->load());
    CHECK(observed_backend == inferdeck::native_runtimes::diffusion_backend("diffusion=vulkan0,te=cpu"));
    auto* video = dynamic_cast<inferdeck::model::IVideoBackend*>(backend.get());
    REQUIRE(video);
    inferdeck::model::VideoGenerationRequest request;
    request.prompt = "fixture";
    const auto cancelled = video->generate_video(0, request, [](int) { return false; });
    REQUIRE_FALSE(cancelled);
    CHECK(cancelled.error().code == inferdeck::foundation::ErrorCode::Cancelled);
    CHECK(freed_images == 1);
    CHECK(freed_audio == 1);
    failure = Failure::None;
    const auto recovered = video->generate_video(0, request);
    REQUIRE(recovered);
    CHECK(recovered->content_type == inferdeck::native_runtimes::ltx_video_content_type());
    CHECK(recovered->output_video_seconds > 0.0);
    CHECK(callback == nullptr);
}

TEST_CASE("Separate providers of one process share the diffusion lock", "[ltx-video][lock]") {
    inferdeck::native_runtimes::DiffusionRuntimeMutex image_provider;
    inferdeck::native_runtimes::DiffusionRuntimeMutex video_provider;
    std::atomic<bool> entered{false};
    image_provider.lock();
    std::thread waiter([&] {
        video_provider.lock();
        entered = true;
        video_provider.unlock();
    });
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    CHECK_FALSE(entered);
    image_provider.unlock();
    waiter.join();
    CHECK(entered);
}
