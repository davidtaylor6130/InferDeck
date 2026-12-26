#include "model/backend_coordinator.hpp"

#include <algorithm>

namespace inferdeck::model {

/// <summary>
/// Reports load, queue and measured speed of every registered model, or of `only`. A mesh peer reads this to estimate when a
/// request would finish here, so the memory rules stay inside this class.
/// </summary>
std::vector<ModelReport> BackendCoordinator::report(const std::string& only) const {
    std::vector<ModelReport> out;
    const std::vector<std::string> names = only.empty() ? registry_.list() : std::vector<std::string>{only};
    for (const std::string& name : names) {
        const foundation::Result<ModelInfo> info = registry_.get_info_result(name);
        if (!info) continue;
        const std::lock_guard<std::mutex> lock(mutex_);
        ModelReport model;
        model.name = name;
        model.queued = static_cast<int>(std::ranges::count(waiters_, name, &SlotWaiter::model));
        const auto active = active_requests_by_model_.find(name);
        if (active != active_requests_by_model_.end()) model.active = active->second;
        const auto cost = model_costs_.find(name);
        if (cost != model_costs_.end()) {
            model.load_ms = cost->second.load_ms;
            model.request_ms = cost->second.request_ms;
            model.prompt_ms_per_token = cost->second.prompt_ms_per_token;
        }
        const auto instance = instances_.find(name);
        if (instance != instances_.end() && instance->second && instance->second->is_loaded()) {
            const bool resizing = resizing_models_.contains(name);
            model.loaded = true;
            model.healthy = resizing || instance->second->execution_healthy();
            model.slots = instance->second->n_slots();
            model.free_slots = resizing ? 0 : instance->second->n_free_slots();
        } else {
            model.slots = std::max(1, info->n_slots);
            model.make_room_ms = make_room_ms_locked(name, *info);
        }
        out.push_back(std::move(model));
    }
    return out;
}

/// <summary>
/// Estimates how long a model that is not loaded waits for memory on its graphics card: the rest of the swap hold
/// and the time to load the evicted models again. Nothing when a running request must end first.
/// </summary>
std::optional<double> BackendCoordinator::make_room_ms_locked(const std::string& name, const ModelInfo& info) const {
    if (info.compute == ModelCompute::Cpu || info.vram_required_mb <= 0) return 0.0;
    const GpuPool* gpu = gpu_locked(name);
    std::vector<std::string> evicted;
    if (gpu->budget_mb > 0) {
        if (available_vram_locked(gpu) >= info.vram_required_mb) return 0.0;
        bool reserved = false;
        const std::vector<CapacityStep> steps =
            plan_capacity(capacity_options_locked(name, gpu, {}, reserved), info.vram_required_mb,
                          [this, gpu](const PlannedSlots& planned) { return available_vram_locked(gpu, planned); });
        if (steps.empty()) return std::nullopt;
        for (const CapacityStep& step : steps) {
            if (step.slots == 0) evicted.push_back(step.name);
        }
    } else {
        // Without a memory reading only one model stays loaded.
        for (const auto& [other, backend] : instances_) {
            if (!backend || !backend->is_loaded() || backend->info().compute == ModelCompute::Cpu) continue;
            const auto active = active_requests_by_model_.find(other);
            if (active != active_requests_by_model_.end() && active->second > 0) return std::nullopt;
            evicted.push_back(other);
        }
    }
    double hold_ms = 0.0;
    double reload_ms = 0.0;
    for (const std::string& other : evicted) {
        const auto use = model_use_.find(other);
        if (use != model_use_.end()) {
            hold_ms = std::max(hold_ms, std::chrono::duration<double, std::milli>(
                                            use->second.last_used + swap_hold_ - clock::now()).count());
        }
        const auto cost = model_costs_.find(other);
        if (cost != model_costs_.end()) reload_ms += cost->second.load_ms;
    }
    return hold_ms + reload_ms;
}

}
