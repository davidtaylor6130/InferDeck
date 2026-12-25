#include "model/backend_coordinator.hpp"
#include "model_roles.hpp"
#include "foundation/logging.hpp"
#include "model/gpu_name.hpp"
#include "model/runtime_contract.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iostream>
#include <limits>
#include <thread>
#include <utility>
#include <unordered_set>
#include <vector>

namespace inferdeck::model {

namespace {

constexpr auto live_vram_observation_ttl = std::chrono::seconds{3};

}
bool BackendCoordinator::is_loaded(const std::string& name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = instances_.find(name);
    if (it == instances_.end() || !it->second) return false;
    return it->second->is_loaded();
}

bool BackendCoordinator::is_ready(const std::string& name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto backend = instances_.find(name);
    return !resizing_models_.contains(name) &&
        backend != instances_.end() && backend->second &&
        backend->second->is_loaded() && backend->second->execution_healthy();
}

std::optional<std::string> BackendCoordinator::get_loaded_model() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_loaded_;
}

std::optional<std::string> BackendCoordinator::selected_model() const {
    return get_loaded_model();
}

ModelIdentitySnapshot BackendCoordinator::identity_snapshot(
    std::string requested, std::string resolved) const {
    std::lock_guard<std::mutex> lock(mutex_);
    ModelIdentitySnapshot snapshot;
    snapshot.requested = std::move(requested);
    snapshot.resolved = std::move(resolved);
    snapshot.selected = current_loaded_;
    for (const auto& [name, backend] : instances_) {
        if (backend && backend->is_loaded()) snapshot.resident.push_back(name);
    }
    for (const auto& [name, active] : active_requests_by_model_) {
        if (active > 0) snapshot.executing.push_back(name);
    }
    std::sort(snapshot.resident.begin(), snapshot.resident.end());
    std::sort(snapshot.executing.begin(), snapshot.executing.end());
    return snapshot;
}

std::vector<std::string> BackendCoordinator::get_loaded_models() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> loaded;
    for (const auto& [name, backend] : instances_) {
        if (backend && backend->is_loaded()) loaded.push_back(name);
    }
    std::sort(loaded.begin(), loaded.end());
    return loaded;
}

std::vector<std::string> BackendCoordinator::unhealthy_models() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> names;
    for (const auto& [name, backend] : instances_) {
        if (backend && backend->is_loaded() && !resizing_models_.contains(name) && !backend->execution_healthy()) names.push_back(name);
    }
    std::sort(names.begin(), names.end());
    return names;
}

std::vector<std::string> BackendCoordinator::degraded_models() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> names;
    for (const auto& [name, backend] : instances_) {
        if (backend && backend->is_loaded() && backend->compute_degraded()) names.push_back(name);
    }
    std::sort(names.begin(), names.end());
    return names;
}

std::vector<ResidencyInfo> BackendCoordinator::residency() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ResidencyInfo> out;
    for (const auto& [name, backend] : instances_) {
        if (!backend || !backend->is_loaded()) continue;
        const auto active = active_requests_by_model_.find(name);
        const auto& info = backend->info();
        out.push_back({name, info.runtime, info.modality,
                       to_string(info.role), to_string(info.compute),
                       to_string(info.residency), info.admission_pool,
                       info.concurrency_auto ? backend->n_slots() : info.concurrency_limit, info.memory_required_mb,
                       info.eviction_eligible,
                       backend->n_slots(),
                       resizing_models_.contains(name) ? 0 : backend->n_free_slots(),
                       active == active_requests_by_model_.end() ? 0 : active->second,
                       backend->estimate_vram_mb(backend->n_slots()),
                       current_loaded_ && *current_loaded_ == name,
                       resizing_models_.contains(name),
                       info.concurrency_auto, backend->context_pool_capacity(),
                       resizing_models_.contains(name) || backend->execution_healthy(),
                       backend->info().compute != ModelCompute::Cpu && backend->estimate_vram_mb(backend->n_slots()) > 0
                           ? gpu_locked(name)->name : std::string{}});
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
    return out;
}

int BackendCoordinator::get_vram_usage() const {
    std::lock_guard<std::mutex> lock(mutex_);
    int total = 0;
    for (const auto& [_, m] : instances_) {
        if (m && m->is_loaded()) {
            total += m->vram_usage_mb();
        }
    }
    return total;
}

void BackendCoordinator::set_vram_budget(int total_mb, int safety_margin_mb) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const int budget = std::max(0, total_mb);
        const int margin = std::max(0, safety_margin_mb);
        changed = budget != configured_budget_mb_ || margin != vram_safety_margin_mb_;
        if (changed) {
            configured_budget_mb_ = budget;
            gpus_.front().budget_mb = budget;
            vram_safety_margin_mb_ = margin;
            ++resource_generation_;
        }
    }
    if (changed) cv_.notify_all();
}

bool BackendCoordinator::observe_gpu_locked(GpuPool& gpu, const GpuMemory& memory, time_point sampled_at) {
    if (sampled_at < gpu.invalidated_at) return false;
    if (memory.total_mb <= 0 || memory.used_mb < 0) {
        const bool changed = gpu.total_mb != 0 || gpu.used_mb != 0 || gpu.sampled_at != time_point{};
        gpu.used_mb = 0;
        gpu.total_mb = 0;
        gpu.sampled_at = {};
        return changed;
    }
    const int used_mb = std::min(std::max(memory.used_mb, memory.process_committed_mb), memory.total_mb);
    const bool changed = !live_vram_observation_fresh_locked(&gpu) ||
        gpu.total_mb != memory.total_mb || gpu.used_mb != used_mb;
    gpu.total_mb = memory.total_mb;
    gpu.used_mb = used_mb;
    gpu.sampled_at = sampled_at;
    return changed;
}

void BackendCoordinator::update_vram_observation(
    int used_mb, int total_mb, int process_committed_mb, time_point sampled_at) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        changed = observe_gpu_locked(gpus_.front(), {{}, used_mb, total_mb, process_committed_mb}, sampled_at);
        if (changed) ++resource_generation_;
    }
    if (changed) cv_.notify_all();
}

void BackendCoordinator::update_gpu_memory(const std::vector<GpuMemory>& gpus, time_point sampled_at) {
    if (gpus.empty()) return;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        changed = gpus_.size() != gpus.size();
        gpus_.resize(gpus.size());
        for (std::size_t index = 0; index < gpus.size(); ++index) {
            GpuPool& gpu = gpus_[index];
            if (gpu.name != gpus[index].name) {
                gpu = GpuPool{gpus[index].name, gpu.budget_mb, 0, 0, {}, gpu.invalidated_at};
                changed = true;
            }
            const int card_mb = gpus[index].total_mb;
            gpu.budget_mb = index > 0 ? card_mb
                : card_mb > 0 ? std::min(configured_budget_mb_, card_mb) : configured_budget_mb_;
            changed = observe_gpu_locked(gpu, gpus[index], sampled_at) || changed;
        }
        if (changed) ++resource_generation_;
    }
    if (changed) cv_.notify_all();
}

const BackendCoordinator::GpuPool* BackendCoordinator::gpu_locked(const std::string& name) const {
    const auto placed = placed_.find(name);
    if (placed != placed_.end()) {
        auto card = std::ranges::find(gpus_, placed->second, &GpuPool::name);
        const auto instance = instances_.find(name);
        // Loaded before the first sample named the cards: only a pinned model can be on another one.
        if (card == gpus_.end() && placed->second.empty() && instance != instances_.end() && instance->second) {
            card = std::ranges::find_if(gpus_, [&instance](const GpuPool& gpu) {
                return gpu_name_matches(gpu.name, instance->second->info().device);
            });
        }
        return card == gpus_.end() ? &gpus_.front() : &*card;
    }
    const auto instance = instances_.find(name);
    if (gpus_.size() < 2 || (instance != instances_.end() && instance->second && instance->second->is_loaded())) {
        return &gpus_.front();
    }
    const auto info = registry_.get_info_result(name);
    return info ? place_locked(name, *info) : &gpus_.front();
}

const BackendCoordinator::GpuPool* BackendCoordinator::place_locked(
    const std::string& name, const ModelInfo& info) const {
    const GpuPool* largest = &gpus_.front();
    if (gpus_.size() < 2) return largest;
    const auto pinned = std::ranges::find_if(gpus_, [&info](const GpuPool& gpu) {
        return gpu_name_matches(gpu.name, info.device);
    });
    if (pinned != gpus_.end()) return &*pinned;
    if (info.vram_required_mb <= 0 || !runtime_runs_on_any_gpu(info.runtime)) return largest;

    enum class Room { Free, AfterReclaim, AfterEviction, Busy };
    std::optional<std::tuple<Room, time_point, int>> best_rank;
    const GpuPool* best = largest;
    std::unordered_set<std::string> seen;
    for (const GpuPool& gpu : gpus_) {
        // ponytail: cards with the same name count as one, because runtimes find a card by name.
        if (!seen.insert(gpu.name).second || gpu.budget_mb - vram_safety_margin_mb_ < info.vram_required_mb) continue;
        const auto refused = refused_cards_.find(name);
        if (refused != refused_cards_.end()) {
            const auto until = refused->second.find(gpu.name);
            if (until != refused->second.end() && clock::now() < until->second) continue;
        }
        Room room = Room::Busy;
        time_point newest{};
        const int available = available_vram_locked(&gpu);
        if (available >= info.vram_required_mb) {
            room = Room::Free;
        } else {
            std::int64_t reclaimable_mb = 0;
            for (const auto& [other, backend] : instances_) {
                const auto active = active_requests_by_model_.find(other);
                if (backend && backend->is_loaded() && gpu_locked(other) == &gpu && !resizing_models_.contains(other) &&
                    (active == active_requests_by_model_.end() || active->second == 0) &&
                    backend->execution_healthy() && backend->can_reclaim_idle_context()) {
                    reclaimable_mb += backend->reclaimable_idle_context_mb();
                }
            }
            bool reserved = false;
            const auto steps = plan_capacity(capacity_options_locked(name, &gpu, {}, reserved), info.vram_required_mb,
                [this, &gpu](const PlannedSlots& planned) { return available_vram_locked(&gpu, planned); });
            if (available + reclaimable_mb >= info.vram_required_mb) {
                room = Room::AfterReclaim;
            } else if (!steps.empty()) {
                room = Room::AfterEviction;
                for (const CapacityStep& step : steps) {
                    const auto use = model_use_.find(step.name);
                    if (use != model_use_.end()) newest = std::max({newest, use->second.loaded, use->second.last_used});
                }
            }
        }
        const std::tuple<Room, time_point, int> rank{
            room, newest, room == Room::Busy ? -gpu.budget_mb : gpu.budget_mb};
        if (best_rank && rank >= *best_rank) continue;
        best_rank = rank;
        best = &gpu;
    }
    return best;
}

std::vector<CapacityOption> BackendCoordinator::capacity_options_locked(
    const std::string& name, const GpuPool* gpu,
    const std::unordered_set<std::string>& resize_failures, bool& reserved) const {
    std::vector<CapacityOption> options;
    for (const auto& [loaded_name, instance] : instances_) {
        const auto active = active_requests_by_model_.find(loaded_name);
        if (loaded_name == name || !instance || !instance->is_loaded() || gpu_locked(loaded_name) != gpu ||
            (active != active_requests_by_model_.end() && active->second > 0) ||
            instance->info().residency == ResidencyPolicy::Always) continue;
        if (std::ranges::any_of(priority_sessions_, [&](const auto& entry) {
                return entry.second.model == loaded_name && entry.second.live(clock::now());
            })) {
            reserved = true;
            continue;
        }
        CapacityOption option;
        option.name = loaded_name;
        option.vram_mb = instance->estimate_vram_mb(instance->n_slots());
        if (option.vram_mb <= 0) continue;
        if (const auto use = model_use_.find(loaded_name); use != model_use_.end()) {
            option.last_used = std::max(use->second.loaded, use->second.last_used);
        }
        option.can_unload = instance->info().eviction_eligible;
        if (instance->can_resize_slots() && !resize_failures.contains(loaded_name)) {
            for (int slots = instance->n_slots() - 1; slots >= instance->min_slots(); --slots) {
                option.smaller.emplace_back(slots, instance->estimate_vram_mb(slots));
            }
        }
        options.push_back(std::move(option));
    }
    return options;
}

int BackendCoordinator::vram_budget_mb() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return gpus_.front().budget_mb;
}

int BackendCoordinator::vram_available_mb() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return available_vram_locked(&gpus_.front());
}

std::string BackendCoordinator::last_resource_decision() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_resource_decision_;
}

const IBackend* BackendCoordinator::get_backend(const std::string& name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = instances_.find(name);
    if (it == instances_.end() || !it->second) return nullptr;
    return it->second.get();
}

const IModel* BackendCoordinator::get_model(const std::string& name) const {
    return dynamic_cast<const IModel*>(get_backend(name));
}
int BackendCoordinator::available_vram_locked(const GpuPool* gpu, const PlannedSlots& planned) const {
    if (!gpu || gpu->budget_mb <= 0) return 0;
    std::int64_t estimated = 0;
    std::int64_t released = 0;
    std::int64_t reserved = 0;
    std::int64_t resident = 0;
    bool accounting_complete = true;
    for (const auto& [name, backend] : instances_) {
        if (!backend || !backend->is_loaded() || gpu_locked(name) != gpu) continue;
        const int current = std::max(0, backend->estimate_vram_mb(backend->n_slots()));
        if (current <= 0) continue;
        const auto plan = planned.find(name);
        const int target = plan == planned.end() ? current
            : plan->second <= 0 ? 0 : std::clamp(backend->estimate_vram_mb(plan->second), 0, current);
        const bool complete = backend->live_vram_accounting_complete();
        const int pending = complete ? std::max(0, backend->additional_vram_reserve_mb()) : 0;
        const int target_resident = std::max(0, target - pending);
        estimated += target;
        released += std::max(0, current - pending) - target_resident;
        resident += target_resident;
        if (target <= 0) continue;
        reserved += complete ? pending : target;
        accounting_complete = accounting_complete && complete;
    }
    const int declared_available = static_cast<int>(std::max<std::int64_t>(
        0, static_cast<std::int64_t>(gpu->budget_mb) - vram_safety_margin_mb_ - estimated));
    if (!live_vram_observation_fresh_locked(gpu)) return declared_available;
    const std::int64_t observed = std::max<std::int64_t>(0, gpu->used_mb - released);
    const std::int64_t other_processes = std::max<std::int64_t>(0, observed - resident);
    const std::int64_t desktop_reserve = std::max<std::int64_t>(0, vram_safety_margin_mb_ - other_processes);
    const int observed_available = static_cast<int>(std::max<std::int64_t>(
        0, std::min(gpu->budget_mb, gpu->total_mb) - observed - desktop_reserve - reserved));
    return accounting_complete ? observed_available : std::min(declared_available, observed_available);
}

bool BackendCoordinator::live_vram_observation_fresh_locked(const GpuPool* gpu) const {
    return gpu && gpu->total_mb > 0 &&
        gpu->sampled_at != time_point{} &&
        clock::now() - gpu->sampled_at <= live_vram_observation_ttl;
}

bool BackendCoordinator::live_vram_observation_usable_locked(const GpuPool* gpu) const {
    if (!live_vram_observation_fresh_locked(gpu)) return false;
    for (const auto& [name, backend] : instances_) {
        if (backend && backend->is_loaded() && gpu_locked(name) == gpu &&
            backend->estimate_vram_mb(backend->n_slots()) > 0 &&
            !backend->live_vram_accounting_complete()) {
            return false;
        }
    }
    return true;
}

void BackendCoordinator::invalidate_vram_observation_locked(const std::string& name) {
    const GpuPool* gpu = gpu_locked(name);
    for (GpuPool& candidate : gpus_) {
        if (&candidate != gpu) continue;
        candidate.sampled_at = {};
        candidate.invalidated_at = clock::now();
    }
}

void BackendCoordinator::select_primary_locked() {
    current_loaded_.reset();
    int selected_vram = -1;
    for (const auto& [name, backend] : instances_) {
        if (backend && backend->is_loaded() && is_primary_model(backend->info())) {
            const int vram = backend->estimate_vram_mb(backend->n_slots());
            if (vram < selected_vram ||
                (vram == selected_vram && current_loaded_ && name > *current_loaded_)) {
                continue;
            }
            current_loaded_ = name;
            selected_vram = vram;
        }
    }
}

foundation::Result<void> BackendCoordinator::prepare_capacity_for(
    const std::string& name, const LifecycleControl& control,
    bool force_idle_reclaim) {
    if (control.is_cancelled()) {
        return foundation::Err<void>(foundation::ErrorCode::Cancelled,
                                     "capacity preparation cancelled: " + name);
    }
    if (control.is_expired()) {
        return foundation::Err<void>(foundation::ErrorCode::Timeout,
                                     "capacity preparation timed out: " + name);
    }
    auto priority_allowed = require_priority_session_allows(name);
    if (!priority_allowed) return priority_allowed;
    auto info = registry_.get_info_result(name);
    if (!info) return foundation::Err<void>(info.error().code, info.error().message);
    const int required = info->vram_required_mb;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto existing = instances_.find(name);
        if (existing != instances_.end() && existing->second && existing->second->is_loaded()) {
            last_resource_decision_ = name + " already resident";
            return foundation::Ok();
        }
        // Decided once per load, so freeing memory and loading happen on the same card.
        const GpuPool* gpu = place_locked(name, *info);
        placed_[name] = gpu->name;
        if (!info->device.empty() && !gpu->name.empty() && !gpu_name_matches(gpu->name, info->device)) {
            foundation::LOG_WARN("gpu_setting_ignored", "model={} device={} used={}", name, info->device, gpu->name);
        }
        if (!force_idle_reclaim && (gpu->budget_mb <= 0 || available_vram_locked(gpu) >= required)) {
            last_resource_decision_ = live_vram_observation_usable_locked(gpu)
                ? name + " fits live GPU headroom"
                : name + " fits configured VRAM budget";
            foundation::LOG_INFO("vram_admitted",
                                 "model={} gpu={} required_mb={} available_mb={} observed_used_mb={} decision={}",
                                 name, gpu->name, required, available_vram_locked(gpu), gpu->used_mb,
                                 last_resource_decision_);
            return foundation::Ok();
        }
        const int maximum_available = std::max(0, gpu->budget_mb - vram_safety_margin_mb_);
        if (gpu->budget_mb > 0 && required > maximum_available) {
            last_resource_decision_ = "insufficient VRAM for " + name;
            return foundation::Err<void>(foundation::ErrorCode::OutOfMemory,
                "insufficient VRAM for " + name + ": required_mb=" + std::to_string(required) +
                " available_mb=" + std::to_string(maximum_available));
        }
    }

    std::unordered_set<std::string> reclaim_attempts;
    while (!control.is_cancelled() && !control.is_expired()) {
        std::string candidate;
        IBackend* backend = nullptr;
        bool had_observation = false;
        int previous_observed_mb = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const GpuPool* gpu = gpu_locked(name);
            if (!force_idle_reclaim && available_vram_locked(gpu) >= required) return foundation::Ok();
            for (const auto& [loaded_name, instance] : instances_) {
                const auto active = active_requests_by_model_.find(loaded_name);
                if (loaded_name == name || resizing_models_.contains(loaded_name) ||
                    reclaim_attempts.contains(loaded_name) ||
                    !instance || !instance->is_loaded() || gpu_locked(loaded_name) != gpu ||
                    !instance->execution_healthy() ||
                    (active != active_requests_by_model_.end() && active->second > 0) ||
                    instance->estimate_vram_mb(instance->n_slots()) <= 0 ||
                    !instance->can_reclaim_idle_context()) continue;
                candidate = loaded_name;
                backend = instance.get();
                reclaim_attempts.insert(candidate);
                resizing_models_.insert(candidate);
                had_observation = live_vram_observation_fresh_locked(gpu);
                previous_observed_mb = gpu ? gpu->used_mb : 0;
                break;
            }
        }
        if (candidate.empty()) break;
        priority_allowed = require_priority_session_allows(name);
        if (!priority_allowed) {
            std::lock_guard<std::mutex> lock(mutex_);
            resizing_models_.erase(candidate);
            cv_.notify_all();
            return priority_allowed;
        }
        foundation::Result<bool> reclaimed = false;
        try {
            reclaimed = backend->reclaim_idle_context(required, control);
        } catch (const std::exception& error) {
            reclaimed = foundation::Err<bool>(foundation::ErrorCode::Internal,
                std::string("idle context reclamation failed: ") + error.what());
        } catch (...) {
            reclaimed = foundation::Err<bool>(foundation::ErrorCode::Internal,
                "idle context reclamation failed");
        }
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (reclaimed && *reclaimed) {
                last_resource_decision_ = "reclaimed idle context from " + candidate + " for " + name;
                context_borrowers_[candidate].insert(name);
                reduced_lenders_.insert(candidate);
                invalidate_vram_observation_locked(name);
                ++resource_generation_;
                if (had_observation) {
                    const auto deadline = std::min(control.deadline,
                        clock::now() + live_vram_observation_ttl);
                    cv_.wait_until(lock, deadline, [&] {
                        const GpuPool* gpu = gpu_locked(name);
                        return live_vram_observation_fresh_locked(gpu) && gpu->used_mb < previous_observed_mb;
                    });
                }
            }
            resizing_models_.erase(candidate);
        }
        cv_.notify_all();
        if (reclaimed && *reclaimed) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (available_vram_locked(gpu_locked(name)) >= required) return foundation::Ok();
        }
        if (!reclaimed) return foundation::Err<void>(reclaimed.error().code, reclaimed.error().message);
    }

    if (force_idle_reclaim) return foundation::Err<void>(foundation::ErrorCode::OutOfMemory, "unable to reclaim idle context for " + name);

    std::unordered_set<std::string> resize_failures;
    while (true) {
        if (control.is_cancelled()) {
            return foundation::Err<void>(foundation::ErrorCode::Cancelled,
                                         "capacity release cancelled: " + name);
        }
        if (control.is_expired()) {
            return foundation::Err<void>(foundation::ErrorCode::Timeout,
                                         "capacity release timed out: " + name);
        }
        CapacityStep step;
        IBackend* backend = nullptr;
        bool had_observation = false;
        int previous_observed_mb = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const GpuPool* gpu = gpu_locked(name);
            if (available_vram_locked(gpu) >= required) return foundation::Ok();
            bool reserved = false;
            const auto plan = plan_capacity(capacity_options_locked(name, gpu, resize_failures, reserved), required,
                [this, gpu](const PlannedSlots& planned) { return available_vram_locked(gpu, planned); });
            if (plan.empty()) {
                if (!reserved) break;
                ++resource_generation_;
                last_resource_decision_ = "voice session keeps its chat model instead of loading " + name;
                cv_.notify_all();
                return foundation::Err<void>(foundation::ErrorCode::ResourceBusy, last_resource_decision_);
            }
            step = plan.front();
            if (step.slots > 0) {
                backend = instances_.at(step.name).get();
                resizing_models_.insert(step.name);
                had_observation = live_vram_observation_fresh_locked(gpu);
                previous_observed_mb = gpu ? gpu->used_mb : 0;
            }
        }
        priority_allowed = require_priority_session_allows(name);
        if (!priority_allowed) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (step.slots > 0) resizing_models_.erase(step.name);
            cv_.notify_all();
            return priority_allowed;
        }
        if (step.slots <= 0) {
            auto unloaded = unload_with_control(step.name, control);
            if (!unloaded) return unloaded;
            std::lock_guard<std::mutex> lock(mutex_);
            last_resource_decision_ = "evicted idle " + step.name + " for " + name;
            continue;
        }
        foundation::Result<void> resized;
        try {
            resized = backend->resize_slots(step.slots, control);
        } catch (...) {
            resized = foundation::Err<void>(foundation::ErrorCode::Internal, "resize threw");
        }
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (resized) {
                last_resource_decision_ = "shrunk " + step.name + " to " +
                    std::to_string(step.slots) + " slots for " + name;
                model_costs_[step.name].waited_ms = 0.0;
                invalidate_vram_observation_locked(name);
                ++resource_generation_;
                if (had_observation) {
                    cv_.wait_until(lock, std::min(control.deadline, clock::now() + std::chrono::milliseconds{1500}), [&] {
                        const GpuPool* gpu = gpu_locked(name);
                        return live_vram_observation_fresh_locked(gpu) && gpu->used_mb < previous_observed_mb;
                    });
                }
            } else {
                resize_failures.insert(step.name);
                foundation::LOG_WARN("slot_shrink_failed", "model={} slots={} for={} error={}",
                                     step.name, step.slots, name, resized.error().message);
            }
            resizing_models_.erase(step.name);
        }
        cv_.notify_all();
    }

    int available = 0;
    int maximum_available = 0;
    bool blocked_by_active = false;
    std::string blockers;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const GpuPool* gpu = gpu_locked(name);
        available = available_vram_locked(gpu);
        for (const auto& [loaded_name, backend] : instances_) {
            const auto active = active_requests_by_model_.find(loaded_name);
            if (!backend || !backend->is_loaded() || gpu_locked(loaded_name) != gpu ||
                backend->estimate_vram_mb(backend->n_slots()) <= 0 ||
                active == active_requests_by_model_.end() || active->second <= 0) {
                continue;
            }
            if (!blockers.empty()) blockers += ",";
            blockers += loaded_name;
            blocked_by_active = true;
        }
        maximum_available = std::max(0, (gpu ? gpu->budget_mb : 0) - vram_safety_margin_mb_);
        if (blocked_by_active && required <= maximum_available) {
            last_resource_decision_ = "waiting for active residency before loading " + name;
        } else {
            last_resource_decision_ = "insufficient VRAM for " + name;
        }
    }
    if (blocked_by_active && required <= maximum_available) {
        return foundation::Err<void>(foundation::ErrorCode::ResourceBusy,
            "VRAM capacity for " + name + " is temporarily held by active model(s): " + blockers);
    }
    return foundation::Err<void>(foundation::ErrorCode::OutOfMemory,
        "insufficient VRAM for " + name + ": required_mb=" + std::to_string(required) +
        " available_mb=" + std::to_string(available));
}

void BackendCoordinator::grow_slots(const std::string& name, const std::function<bool()>& cancelled) {
    const auto retry_in = [this, &name](std::chrono::milliseconds delay) {
        std::lock_guard<std::mutex> lock(mutex_);
        model_costs_[name].grow_after = clock::now() + delay;
    };
    std::unique_lock<std::recursive_mutex> lifecycle_lock(swap_mutex_, std::try_to_lock);
    if (!lifecycle_lock.owns_lock()) return retry_in(std::chrono::milliseconds{500});
    if (!require_priority_session_allows(name)) return retry_in(std::chrono::seconds{5});
    const LifecycleControl control{clock::now() + std::chrono::minutes{2}, cancelled};
    IBackend* backend = nullptr;
    int slots = 0;
    while (true) {
        std::string candidate;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = instances_.find(name);
            const auto active = active_requests_by_model_.find(name);
            if (it == instances_.end() || !it->second || !it->second->is_loaded() ||
                draining_models_.contains(name) || resizing_models_.contains(name) ||
                (active != active_requests_by_model_.end() && active->second > 0)) return;
            backend = it->second.get();
            slots = backend->info().n_slots;
            const int needed = backend->estimate_vram_mb(slots) - backend->estimate_vram_mb(backend->n_slots());
            const GpuPool* gpu = gpu_locked(name);
            if (available_vram_locked(gpu) >= needed) {
                resizing_models_.insert(name);
                break;
            }
            for (const auto& [other, instance] : instances_) {
                if (other != name && gpu_locked(other) == gpu && yields_for_growth_locked(other, clock::now())) {
                    candidate = other;
                    break;
                }
            }
        }
        if (candidate.empty() || !unload_with_control(candidate, control)) return retry_in(std::chrono::seconds{5});
    }
    cv_.notify_all();
    const auto began = clock::now();
    foundation::Result<void> resized;
    try {
        resized = backend->resize_slots(slots, control);
    } catch (const std::exception& error) {
        resized = foundation::Err<void>(foundation::ErrorCode::Internal, error.what());
    } catch (...) {
        resized = foundation::Err<void>(foundation::ErrorCode::Internal, "resize threw");
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        resizing_models_.erase(name);
        ModelCost& cost = model_costs_[name];
        cost.hold_since = {};
        if (resized) {
            cost.load_ms = std::chrono::duration<double, std::milli>(clock::now() - began).count();
            cost.waited_ms = 0.0;
            last_resource_decision_ = "grew " + name + " to " + std::to_string(slots) + " slots";
        } else {
            cost.grow_after = clock::now() + std::chrono::minutes{1};
        }
        invalidate_vram_observation_locked(name);
        ++resource_generation_;
    }
    cv_.notify_all();
    if (resized) foundation::LOG_INFO("slots_grown", "model={} slots={}", name, slots);
    else foundation::LOG_WARN("slot_growth_failed", "model={} error={}", name, resized.error().message);
}

foundation::Result<bool> BackendCoordinator::release_context_borrowers(
    const std::string& lender, const LifecycleControl& control, bool respect_hold) {
    std::vector<std::string> evictions;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto borrowers = context_borrowers_.find(lender);
        if (borrowers == context_borrowers_.end()) return false;
        const auto lender_active = active_requests_by_model_.find(lender);
        if (lender_active != active_requests_by_model_.end() && lender_active->second > 0) return true;
        for (auto it = borrowers->second.begin(); it != borrowers->second.end();) {
            const auto instance = instances_.find(*it);
            if (instance == instances_.end() || !instance->second ||
                !instance->second->is_loaded()) {
                it = borrowers->second.erase(it);
                continue;
            }
            const auto& info = instance->second->info();
            if (!info.eviction_eligible || info.residency == ResidencyPolicy::Always) {
                last_resource_decision_ = "context restore for " + lender +
                    " blocked by non-evictable " + *it;
                return foundation::Err<bool>(foundation::ErrorCode::OutOfMemory,
                    "context restore for " + lender + " is blocked by resident model " + *it);
            }
            const auto active = active_requests_by_model_.find(*it);
            if (draining_models_.contains(*it) || resizing_models_.contains(*it) ||
                (active != active_requests_by_model_.end() && active->second > 0)) return true;
            const auto use = model_use_.find(*it);
            if (respect_hold && swap_hold_ > std::chrono::milliseconds::zero() &&
                use != model_use_.end() &&
                clock::now() - std::max(use->second.loaded, use->second.last_used) < swap_hold_) {
                return true;
            }
            evictions.push_back(*it);
            ++it;
        }
        if (evictions.empty()) {
            context_borrowers_.erase(borrowers);
            return false;
        }
    }
    for (const auto& candidate : evictions) {
        if (control.is_cancelled()) {
            return foundation::Err<bool>(foundation::ErrorCode::Cancelled,
                                         "context restore cancelled: " + lender);
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto active = active_requests_by_model_.find(candidate);
            if ((active != active_requests_by_model_.end() && active->second > 0) ||
                draining_models_.contains(candidate) || resizing_models_.contains(candidate)) {
                return true;
            }
        }
        auto unloaded = unload_with_control(candidate, control);
        if (!unloaded) {
            if (unloaded.error().code == foundation::ErrorCode::Cancelled)
                return foundation::Err<bool>(unloaded.error().code, unloaded.error().message);
            return true;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        last_resource_decision_ = "evicted idle " + candidate + " to restore context for " + lender;
    }
    return false;
}

foundation::Result<void> BackendCoordinator::require_priority_session_allows(
    const std::string& name) {
    bool blocked = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto now = clock::now();
        const bool media = model_is_priority_media_locked(name);
        const GpuPool* gpu = gpu_locked(name);
        for (const auto& [_, session] : priority_sessions_) {
            if (!session.live(now)) continue;
            if (!media && session.model != name && gpu_locked(session.model) == gpu) {
                blocked = true;
                break;
            }
        }
        if (blocked) {
            ++resource_generation_;
            last_resource_decision_ =
                "voice session reserved before loading " + name;
        }
    }
    if (!blocked) return foundation::Ok();
    cv_.notify_all();
    return foundation::Err<void>(
        foundation::ErrorCode::ResourceBusy,
        "voice session has priority before loading model: " + name);
}

}
