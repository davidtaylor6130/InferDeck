#include "model/backend_coordinator.hpp"
#include "foundation/logging.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iostream>
#include <limits>
#include <thread>
#include <utility>

namespace inferdeck::model {
foundation::Result<RequestDemand> BackendCoordinator::estimate_request_demand(
    const std::string& name, const InferenceRequest& req) const {
    std::unique_lock<std::recursive_mutex> lifecycle_lock(swap_mutex_);
    const IModel* model = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = instances_.find(name);
        if (it == instances_.end() || !it->second || !it->second->is_loaded())
            return foundation::Err<RequestDemand>(foundation::ErrorCode::NotFound,
                                                  "model not loaded: " + name);
        model = dynamic_cast<const IModel*>(it->second.get());
        if (!model) return foundation::Err<RequestDemand>(foundation::ErrorCode::InvalidArgument,
                                                           "backend is not a generation model: " + name);
    }
    return model->estimate_request_demand(req);
}

foundation::Result<void> BackendCoordinator::prepare_request_capacity(
    const std::string& name, const RequestDemand& demand,
    const LifecycleControl& control) {
    return prepare_request_capacity(name, demand, control, true);
}

foundation::Result<void> BackendCoordinator::prepare_request_capacity(
    const std::string& name, const RequestDemand& demand,
    const LifecycleControl& control, bool evict_borrowers) {
    std::unique_lock<std::recursive_mutex> lifecycle_lock(swap_mutex_, std::defer_lock);
    while (!lifecycle_lock.try_lock()) {
        if (control.is_cancelled() || shutting_down_.load())
            return foundation::Err<void>(foundation::ErrorCode::Cancelled,
                                         "request capacity preparation cancelled: " + name);
        if (control.is_expired())
            return foundation::Err<void>(foundation::ErrorCode::Timeout,
                                         "timeout waiting for a model swap to finish: " + name);
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    bool lending = false;
    bool restoring = false;
    int pool_capacity = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = instances_.find(name);
        const bool loaded = it != instances_.end() && it->second && it->second->is_loaded();
        pool_capacity = loaded ? it->second->context_pool_capacity() : 0;
        const bool exceeds = loaded &&
            (std::max(demand.required_context, demand.aggregate_context) > pool_capacity ||
             std::max(demand.required_sequences, demand.aggregate_sequences) >
                 it->second->n_slots());
        const bool reduced = loaded && reduced_lenders_.contains(name);
        if (reduced && exceeds) restore_wanted_.insert(name);
        const auto active = active_requests_by_model_.find(name);
        const bool idle = active == active_requests_by_model_.end() || active->second == 0;
        lending = exceeds && context_borrowers_.contains(name);
        restoring = reduced && idle && restore_wanted_.contains(name);
    }
    if (lending || (restoring && evict_borrowers)) {
        auto released = release_context_borrowers(name, control, !lending);
        if (!released) {
            if (lending) return foundation::Err<void>(released.error().code, released.error().message);
            restoring = false;
        } else if (*released) {
            if (lending) return foundation::Err<void>(foundation::ErrorCode::ResourceBusy,
                "context restore for " + name + " waits for active co-resident models");
            restoring = false;
        }
    }
    RequestDemand effective = demand;
    if (restoring) effective.aggregate_context = std::max(effective.aggregate_context, pool_capacity + 1);
    IModel* model = nullptr;
    int capacity_before = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = instances_.find(name);
        if (it == instances_.end() || !it->second || !it->second->is_loaded())
            return foundation::Err<void>(foundation::ErrorCode::NotFound,
                                         "model not loaded: " + name);
        capacity_before = it->second->context_pool_capacity();
        if (resizing_models_.contains(name))
            return foundation::Err<void>(foundation::ErrorCode::ResourceBusy,
                                         "request capacity is already being prepared: " + name);
        model = dynamic_cast<IModel*>(it->second.get());
        if (!model) return foundation::Err<void>(foundation::ErrorCode::InvalidArgument,
                                                  "backend is not a generation model: " + name);
        resizing_models_.insert(name);
    }
    foundation::Result<void> result;
    try {
        result = model->ensure_request_capacity(effective, control);
        if (!result && restoring && !lending) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                restore_wanted_.erase(name);
            }
            result = model->ensure_request_capacity(demand, control);
        }
    } catch (const std::exception& error) {
        result = foundation::Err<void>(foundation::ErrorCode::Internal,
            std::string("request capacity preparation threw: ") + error.what());
    } catch (...) {
        result = foundation::Err<void>(foundation::ErrorCode::Internal,
            "request capacity preparation threw");
    }
    foundation::LOG_INFO("request_capacity_prepared", "model={} context={} sequences={} success={}",
             name, demand.aggregate_context, demand.aggregate_sequences, result.has_value());
    {
        std::lock_guard<std::mutex> lock(mutex_);
        resizing_models_.erase(name);
        const int capacity_after = model->context_pool_capacity();
        if (result && capacity_after != capacity_before) {
            if (lending || (restoring && evict_borrowers)) context_borrowers_.erase(name);
            if ((lending || restoring) && !context_borrowers_.contains(name))
                reduced_lenders_.erase(name);
            restore_wanted_.erase(name);
            invalidate_vram_observation_locked();
        }
        if (restoring) restore_wanted_.erase(name);
        if (result) {
            const auto hold = continuation_holds_.find(name);
            const bool preserve_continuation = hold != continuation_holds_.end() &&
                hold->second.generation == resource_generation_ &&
                model->info().runtime == "vllm_radiance" && model->n_slots() == 1;
            ++resource_generation_;
            if (preserve_continuation) hold->second.generation = resource_generation_;
        }
    }
    cv_.notify_all();
    return result;
}
foundation::Result<InferenceResult> BackendCoordinator::predict(
    const std::string& name, int lease_id, const InferenceRequest& req,
    const std::atomic<bool>* cancel) {
    IModel* inst = nullptr;
    int backend_slot = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = instances_.find(name);
        if (it == instances_.end() || !it->second) {
            return foundation::Err<InferenceResult>(foundation::ErrorCode::NotFound,
                                                      "model not loaded: " + name);
        }
        inst = dynamic_cast<IModel*>(it->second.get());
        if (!inst || !it->second->info().supports("chat_completions")) {
            return foundation::Err<InferenceResult>(foundation::ErrorCode::InvalidArgument,
                                                      "backend does not support text generation: " + name);
        }
        auto slot = backend_slot_for_lease_locked(name, lease_id);
        if (!slot) {
            return foundation::Err<InferenceResult>(slot.error().code, slot.error().message);
        }
        backend_slot = *slot;
    }
    // Safe to call unlocked: the caller holds a slot, so unload() drains before
    // the instance can be destroyed.
    if (req.progress) req.progress->slot.store(backend_slot);
    auto result = inst->predict_cancellable(backend_slot, req, cancel);
    record_request_cost(name, result);
    return result;
}

foundation::Result<InferenceResult> BackendCoordinator::predict_stream(
    const std::string& name, int lease_id, const InferenceRequest& req,
    const IModel::TokenCallback& callback, const std::atomic<bool>* cancel) {
    IModel* inst = nullptr;
    int backend_slot = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = instances_.find(name);
        if (it == instances_.end() || !it->second) {
            return foundation::Err<InferenceResult>(foundation::ErrorCode::NotFound,
                                                      "model not loaded: " + name);
        }
        inst = dynamic_cast<IModel*>(it->second.get());
        if (!inst || !it->second->info().supports("chat_completions")) {
            return foundation::Err<InferenceResult>(foundation::ErrorCode::InvalidArgument,
                                                      "backend does not support text generation: " + name);
        }
        auto slot = backend_slot_for_lease_locked(name, lease_id);
        if (!slot) {
            return foundation::Err<InferenceResult>(slot.error().code, slot.error().message);
        }
        backend_slot = *slot;
    }
    if (req.progress) req.progress->slot.store(backend_slot);
    auto result = inst->predict_stream(backend_slot, req, callback, cancel);
    record_request_cost(name, result);
    return result;
}

void BackendCoordinator::record_request_cost(const std::string& name,
                                             const foundation::Result<InferenceResult>& result) {
    if (!result || result->duration_ms <= 0.0f) return;
    std::lock_guard<std::mutex> lock(mutex_);
    ModelCost& cost = model_costs_[name];
    track_average(cost.request_ms, result->duration_ms);
    track_average(cost.prompt_tokens, result->prompt_tokens);
    const int uncached = result->prompt_tokens - result->cached_prompt_tokens;
    if (uncached >= 512 && result->first_token_duration_ms > 0.0f) {
        track_average(cost.prompt_ms_per_token, result->first_token_duration_ms / uncached);
    }
}

foundation::Result<EmbeddingResult> BackendCoordinator::embed(
    const std::string& name, int lease_id, const EmbeddingRequest& request,
    const std::function<bool()>& cancelled) {
    IEmbeddingBackend* backend = nullptr;
    int backend_slot = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = instances_.find(name);
        if (it == instances_.end() || !it->second) {
            return foundation::Err<EmbeddingResult>(foundation::ErrorCode::NotFound,
                                                      "model not loaded: " + name);
        }
        backend = dynamic_cast<IEmbeddingBackend*>(it->second.get());
        if (!backend || !it->second->info().supports("embeddings")) {
            return foundation::Err<EmbeddingResult>(foundation::ErrorCode::InvalidArgument,
                                                      "backend does not support embeddings: " + name);
        }
        auto slot = backend_slot_for_lease_locked(name, lease_id);
        if (!slot) {
            return foundation::Err<EmbeddingResult>(slot.error().code, slot.error().message);
        }
        backend_slot = *slot;
    }
    return backend->embed(backend_slot, request, cancelled);
}

foundation::Result<DecisionResult> BackendCoordinator::decide(
    const std::string& name, int lease_id, const DecisionRequest& request,
    const std::function<bool()>& cancelled) {
    IDecisionBackend* backend = nullptr;
    int backend_slot = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = instances_.find(name);
        if (it == instances_.end() || !it->second) {
            return foundation::Err<DecisionResult>(foundation::ErrorCode::NotFound,
                                                   "model not loaded: " + name);
        }
        backend = dynamic_cast<IDecisionBackend*>(it->second.get());
        if (!backend || !it->second->info().supports("decisions")) {
            return foundation::Err<DecisionResult>(foundation::ErrorCode::InvalidArgument,
                                                   "backend does not support decisions: " + name);
        }
        auto slot = backend_slot_for_lease_locked(name, lease_id);
        if (!slot) {
            return foundation::Err<DecisionResult>(slot.error().code, slot.error().message);
        }
        backend_slot = *slot;
    }
    return backend->decide(backend_slot, request, cancelled);
}

foundation::Result<ImageGenerationResult> BackendCoordinator::generate_images(
    const std::string& name, int lease_id, const ImageGenerationRequest& request,
    const std::function<bool(int)>& progress) {
    IImageBackend* backend = nullptr;
    int backend_slot = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = instances_.find(name);
        if (it == instances_.end() || !it->second) {
            return foundation::Err<ImageGenerationResult>(foundation::ErrorCode::NotFound,
                                                           "model not loaded: " + name);
        }
        backend = dynamic_cast<IImageBackend*>(it->second.get());
        if (!backend || !it->second->info().supports("image_generation")) {
            return foundation::Err<ImageGenerationResult>(foundation::ErrorCode::InvalidArgument,
                                                           "backend does not support image generation: " + name);
        }
        auto slot = backend_slot_for_lease_locked(name, lease_id);
        if (!slot) {
            return foundation::Err<ImageGenerationResult>(slot.error().code, slot.error().message);
        }
        backend_slot = *slot;
    }
    return backend->generate_images(backend_slot, request, progress);
}

foundation::Result<AudioGenerationResult> BackendCoordinator::generate_audio(
    const std::string& name, int lease_id,
    const AudioGenerationRequest& request,
    const std::function<bool(int)>& progress) {
    IAudioGenerationBackend* backend = nullptr;
    int backend_slot = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = instances_.find(name);
        if (it == instances_.end() || !it->second) {
            return foundation::Err<AudioGenerationResult>(
                foundation::ErrorCode::NotFound,
                "model not loaded: " + name);
        }
        backend = dynamic_cast<IAudioGenerationBackend*>(it->second.get());
        if (!backend ||
            !it->second->info().supports("audio_generation")) {
            return foundation::Err<AudioGenerationResult>(
                foundation::ErrorCode::InvalidArgument,
                "backend does not support audio generation: " + name);
        }
        auto slot = backend_slot_for_lease_locked(name, lease_id);
        if (!slot) {
            return foundation::Err<AudioGenerationResult>(
                slot.error().code, slot.error().message);
        }
        backend_slot = *slot;
    }
    return backend->generate_audio(backend_slot, request, progress);
}

foundation::Result<VideoGenerationResult> BackendCoordinator::generate_video(
    const std::string& name, int lease_id,
    const VideoGenerationRequest& request,
    const std::function<bool(int)>& progress) {
    IVideoBackend* backend = nullptr;
    int backend_slot = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = instances_.find(name);
        if (it == instances_.end() || !it->second) {
            return foundation::Err<VideoGenerationResult>(
                foundation::ErrorCode::NotFound,
                "model not loaded: " + name);
        }
        backend = dynamic_cast<IVideoBackend*>(it->second.get());
        if (!backend || !it->second->info().supports("video_generation")) {
            return foundation::Err<VideoGenerationResult>(
                foundation::ErrorCode::InvalidArgument,
                "backend does not support video generation: " + name);
        }
        auto slot = backend_slot_for_lease_locked(name, lease_id);
        if (!slot) {
            return foundation::Err<VideoGenerationResult>(
                slot.error().code, slot.error().message);
        }
        backend_slot = *slot;
    }
    return backend->generate_video(backend_slot, request, progress);
}

foundation::Result<AudioResult> BackendCoordinator::synthesize(
    const std::string& name, int lease_id, const SpeechRequest& request,
    const std::function<bool(const std::byte*, std::size_t)>& stream) {
    ISpeechBackend* backend = nullptr;
    int backend_slot = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = instances_.find(name);
        if (it == instances_.end() || !it->second) {
            return foundation::Err<AudioResult>(foundation::ErrorCode::NotFound,
                                                 "model not loaded: " + name);
        }
        backend = dynamic_cast<ISpeechBackend*>(it->second.get());
        if (!backend || !it->second->info().supports("audio_speech")) {
            return foundation::Err<AudioResult>(foundation::ErrorCode::InvalidArgument,
                                                 "backend does not support speech synthesis: " + name);
        }
        auto slot = backend_slot_for_lease_locked(name, lease_id);
        if (!slot) {
            return foundation::Err<AudioResult>(slot.error().code, slot.error().message);
        }
        backend_slot = *slot;
    }
    return backend->synthesize(backend_slot, request, stream);
}

foundation::Result<void> BackendCoordinator::validate_speech_request(
    const std::string& name, const SpeechRequest& request) {
    ISpeechBackend* pinned = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = instances_.find(name);
        if (it != instances_.end() && it->second) {
            if (draining_models_.contains(name)) {
                return foundation::Err<void>(foundation::ErrorCode::Unavailable,
                                             "model is draining: " + name);
            }
            pinned = dynamic_cast<ISpeechBackend*>(it->second.get());
            if (!pinned || !it->second->info().supports("audio_speech")) {
                return foundation::Err<void>(
                    foundation::ErrorCode::InvalidArgument,
                    "backend does not support speech synthesis: " + name);
            }
            ++validation_pins_[name];
        }
    }
    if (pinned) {
        foundation::Result<void> validated = foundation::Ok();
        try {
            validated = pinned->validate_speech_request(request);
        } catch (const std::exception& error) {
            validated = foundation::Err<void>(foundation::ErrorCode::Internal,
                                              std::string("speech validation failed: ") + error.what());
        } catch (...) {
            validated = foundation::Err<void>(foundation::ErrorCode::Internal,
                                              "speech validation failed");
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto pin = validation_pins_.find(name);
            if (pin != validation_pins_.end() && pin->second > 0) --pin->second;
        }
        cv_.notify_all();
        return validated;
    }
    auto created = registry_.create_result(name);
    if (!created) {
        return foundation::Err<void>(created.error().code,
                                     created.error().message);
    }
    auto* backend = dynamic_cast<ISpeechBackend*>(created->get());
    if (!backend || !(*created)->info().supports("audio_speech")) {
        return foundation::Err<void>(
            foundation::ErrorCode::InvalidArgument,
            "backend does not support speech synthesis: " + name);
    }
    return backend->validate_speech_request(request);
}

foundation::Result<TranscriptionResult> BackendCoordinator::transcribe(
    const std::string& name, int lease_id, const TranscriptionRequest& request,
    const std::function<bool(int)>& progress) {
    ITranscriptionBackend* backend = nullptr;
    int backend_slot = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = instances_.find(name);
        if (it == instances_.end() || !it->second) {
            return foundation::Err<TranscriptionResult>(foundation::ErrorCode::NotFound,
                                                         "model not loaded: " + name);
        }
        backend = dynamic_cast<ITranscriptionBackend*>(it->second.get());
        if (!backend || !it->second->info().supports("audio_transcription")) {
            return foundation::Err<TranscriptionResult>(foundation::ErrorCode::InvalidArgument,
                                                         "backend does not support transcription: " + name);
        }
        auto slot = backend_slot_for_lease_locked(name, lease_id);
        if (!slot) {
            return foundation::Err<TranscriptionResult>(slot.error().code, slot.error().message);
        }
        backend_slot = *slot;
    }
    return backend->transcribe(backend_slot, request, progress);
}

void BackendCoordinator::drain_active(std::chrono::milliseconds timeout) {
    auto deadline = clock::now() + timeout;
    std::unique_lock<std::mutex> lock(mutex_);
    while (active_requests_ > 0 && clock::now() < deadline) {
        cv_.wait_for(lock, std::chrono::milliseconds{50});
    }
}

void BackendCoordinator::request_shutdown() {
    shutting_down_.store(true);
    request_swap_cancel();
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [name, backend] : instances_) {
        if (backend) backend->request_cancel();
    }
    cv_.notify_all();
}

int BackendCoordinator::active_request_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_requests_;
}

int BackendCoordinator::active_request_count(const std::string& name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto active = active_requests_by_model_.find(name);
    return active == active_requests_by_model_.end() ? 0 : active->second;
}

}
