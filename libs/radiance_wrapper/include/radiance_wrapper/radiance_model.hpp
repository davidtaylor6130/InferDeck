#pragma once

#include <atomic>
#include <memory>

#include "model/imodel.hpp"

namespace inferdeck::radiance_wrapper {

/// <summary>A model served by the Radiance C++/HIP engine, loaded in-process from radiance_embed.dll.</summary>
class RadianceModel final : public model::IModel {
public:
    explicit RadianceModel(model::ModelInfo info);
    ~RadianceModel() override;

    const model::ModelInfo& info() const override;
    foundation::Result<void> load() override;
    foundation::Result<void> unload() override;
    foundation::Result<void> unload(const model::LifecycleControl& control) override;
    bool is_loaded() const override;
    bool execution_healthy() const override;
    int vram_usage_mb() const override;
    int n_slots() const override;
    int min_slots() const override;
    bool can_resize_slots() const override;
    int estimate_vram_mb(int slots) const override;
    int additional_vram_reserve_mb() const override;
    bool live_vram_accounting_complete() const override;
    foundation::Result<void> resize_slots(int slots) override;
    int n_free_slots() const override;
    foundation::Result<int> acquire_slot() override;
    foundation::Result<void> release_slot(int slot_id) override;
    bool slot_busy(int slot_id) const override;
    void request_cancel() override;

    foundation::Result<model::InferenceResult> predict(
        int slot_id, const model::InferenceRequest& request) override;
    foundation::Result<model::InferenceResult> predict_cancellable(
        int slot_id, const model::InferenceRequest& request, const std::atomic<bool>* cancel) override;
    foundation::Result<model::InferenceResult> predict_stream(
        int slot_id, const model::InferenceRequest& request, const TokenCallback& callback,
        const std::atomic<bool>* cancel) override;

private:
    foundation::Result<void> open_engine();
    foundation::Result<void> close_engine(const model::LifecycleControl& control);

    struct State;
    std::unique_ptr<State> state_;
};

}
