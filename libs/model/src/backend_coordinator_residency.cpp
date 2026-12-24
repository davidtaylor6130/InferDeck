#include "model/backend_coordinator.hpp"
#include "model_roles.hpp"
#include "foundation/logging.hpp"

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
constexpr int eviction_estimate_error_divisor = 8;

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
                       resizing_models_.contains(name) || backend->execution_healthy()});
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
        changed = budget != vram_budget_mb_ || margin != vram_safety_margin_mb_;
        if (changed) {
            vram_budget_mb_ = budget;
            vram_safety_margin_mb_ = margin;
            ++resource_generation_;
        }
    }
    if (changed) cv_.notify_all();
}

void BackendCoordinator::update_vram_observation(
    int used_mb, int total_mb, int process_committed_mb, time_point sampled_at) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (sampled_at < vram_invalidated_at_) return;
        const bool was_fresh = live_vram_observation_fresh_locked();
        if (total_mb <= 0 || used_mb < 0) {
            changed = observed_vram_total_mb_ != 0 ||
                observed_vram_used_mb_ != 0 ||
                observed_vram_at_ != time_point{};
            observed_vram_used_mb_ = 0;
            observed_vram_total_mb_ = 0;
            observed_vram_at_ = {};
        } else {
            const int clamped_used_mb = std::min(std::max(used_mb, process_committed_mb), total_mb);
            changed = !was_fresh ||
                observed_vram_total_mb_ != total_mb ||
                observed_vram_used_mb_ != clamped_used_mb;
            observed_vram_total_mb_ = total_mb;
            observed_vram_used_mb_ = clamped_used_mb;
            observed_vram_at_ = sampled_at;
        }
        if (changed) ++resource_generation_;
    }
    if (changed) cv_.notify_all();
}

int BackendCoordinator::vram_budget_mb() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return vram_budget_mb_;
}

int BackendCoordinator::vram_available_mb() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return available_vram_locked();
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
int BackendCoordinator::estimated_vram_locked() const {
    int total = 0;
    for (const auto& [_, backend] : instances_) {
        if (backend && backend->is_loaded()) {
            total += backend->estimate_vram_mb(backend->n_slots());
        }
    }
    return total;
}

int BackendCoordinator::available_vram_locked(
    const std::unordered_set<std::string>& unloaded) const {
    if (vram_budget_mb_ <= 0) return 0;
    std::int64_t released = 0;
    std::int64_t released_observed = 0;
    for (const auto& [name, backend] : instances_) {
        if (!unloaded.contains(name) || !backend || !backend->is_loaded()) continue;
        const int estimate = std::max(0, backend->estimate_vram_mb(backend->n_slots()));
        released += estimate;
        released_observed += backend->live_vram_accounting_complete()
            ? std::max(0, estimate - std::max(0, backend->additional_vram_reserve_mb()))
            : estimate;
    }
    const int declared_available = static_cast<int>(std::clamp<std::int64_t>(
        static_cast<std::int64_t>(vram_budget_mb_) - vram_safety_margin_mb_ -
            estimated_vram_locked() + released,
        0, std::numeric_limits<int>::max()));
    if (live_vram_observation_fresh_locked()) {
        const int capacity =
            std::min(vram_budget_mb_, observed_vram_total_mb_);
        std::int64_t reserved = 0;
        std::int64_t resident = 0;
        bool accounting_complete = true;
        for (const auto& [name, backend] : instances_) {
            const int estimate = backend && backend->is_loaded()
                ? backend->estimate_vram_mb(backend->n_slots()) : 0;
            if (estimate <= 0 || unloaded.contains(name)) continue;
            const int pending = std::max(0, backend->additional_vram_reserve_mb());
            const bool complete = backend->live_vram_accounting_complete();
            accounting_complete = accounting_complete && complete;
            reserved += complete ? pending : estimate;
            resident += complete ? std::max(0, estimate - pending) : estimate;
        }
        const std::int64_t observed =
            std::max<std::int64_t>(0, observed_vram_used_mb_ - released_observed);
        const std::int64_t other_processes =
            std::max<std::int64_t>(0, observed - resident);
        const std::int64_t desktop_reserve = std::max<std::int64_t>(
            0, static_cast<std::int64_t>(vram_safety_margin_mb_) - other_processes);
        const std::int64_t available =
            static_cast<std::int64_t>(capacity) - observed - desktop_reserve - reserved;
        const int observed_available = static_cast<int>(
            std::clamp<std::int64_t>(
                available, 0, std::numeric_limits<int>::max()));
        return accounting_complete
            ? observed_available
            : std::min(declared_available, observed_available);
    }
    return declared_available;
}

bool BackendCoordinator::live_vram_observation_fresh_locked() const {
    return observed_vram_total_mb_ > 0 &&
        observed_vram_at_ != time_point{} &&
        clock::now() - observed_vram_at_ <= live_vram_observation_ttl;
}

bool BackendCoordinator::live_vram_observation_usable_locked() const {
    if (!live_vram_observation_fresh_locked()) return false;
    for (const auto& [_, backend] : instances_) {
        if (backend && backend->is_loaded() &&
            backend->estimate_vram_mb(backend->n_slots()) > 0 &&
            !backend->live_vram_accounting_complete()) {
            return false;
        }
    }
    return true;
}

void BackendCoordinator::invalidate_vram_observation_locked() {
    observed_vram_at_ = {};
    vram_invalidated_at_ = clock::now();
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
        if (!force_idle_reclaim && (vram_budget_mb_ <= 0 || available_vram_locked() >= required)) {
            last_resource_decision_ = live_vram_observation_usable_locked()
                ? name + " fits live GPU headroom"
                : name + " fits configured VRAM budget";
            foundation::LOG_INFO("vram_admitted",
                                 "model={} required_mb={} available_mb={} observed_used_mb={} decision={}",
                                 name, required, available_vram_locked(), observed_vram_used_mb_,
                                 last_resource_decision_);
            return foundation::Ok();
        }
        const int maximum_available = std::max(0, vram_budget_mb_ - vram_safety_margin_mb_);
        if (vram_budget_mb_ > 0 && required > maximum_available) {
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
            if (!force_idle_reclaim && available_vram_locked() >= required) return foundation::Ok();
            for (const auto& [loaded_name, instance] : instances_) {
                const auto active = active_requests_by_model_.find(loaded_name);
                if (loaded_name == name || resizing_models_.contains(loaded_name) ||
                    reclaim_attempts.contains(loaded_name) ||
                    !instance || !instance->is_loaded() || !instance->execution_healthy() ||
                    (active != active_requests_by_model_.end() && active->second > 0) ||
                    instance->estimate_vram_mb(instance->n_slots()) <= 0 ||
                    !instance->can_reclaim_idle_context()) continue;
                candidate = loaded_name;
                backend = instance.get();
                reclaim_attempts.insert(candidate);
                resizing_models_.insert(candidate);
                had_observation = live_vram_observation_fresh_locked();
                previous_observed_mb = observed_vram_used_mb_;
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
                invalidate_vram_observation_locked();
                ++resource_generation_;
                if (had_observation) {
                    const auto deadline = std::min(control.deadline,
                        clock::now() + live_vram_observation_ttl);
                    cv_.wait_until(lock, deadline, [&] {
                        return live_vram_observation_fresh_locked() &&
                            observed_vram_used_mb_ < previous_observed_mb;
                    });
                }
            }
            resizing_models_.erase(candidate);
        }
        cv_.notify_all();
        if (reclaimed && *reclaimed) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (available_vram_locked() >= required) return foundation::Ok();
        }
        if (!reclaimed) return foundation::Err<void>(reclaimed.error().code, reclaimed.error().message);
    }

    if (force_idle_reclaim) return foundation::Err<void>(foundation::ErrorCode::OutOfMemory, "unable to reclaim idle context for " + name);

    while (true) {
        if (control.is_cancelled()) {
            return foundation::Err<void>(foundation::ErrorCode::Cancelled,
                                         "capacity resize cancelled: " + name);
        }
        if (control.is_expired()) {
            return foundation::Err<void>(foundation::ErrorCode::Timeout,
                                         "capacity resize timed out: " + name);
        }
        std::string candidate;
        int next_slots = 0;
        bool had_observation = false;
        int previous_observed_mb = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const int missing = required - available_vram_locked();
            if (missing <= 0) return foundation::Ok();
            int savings = 0;
            for (const auto& [loaded_name, backend] : instances_) {
                const auto active = active_requests_by_model_.find(loaded_name);
                if (loaded_name == name || !backend || !backend->is_loaded() ||
                    (active != active_requests_by_model_.end() && active->second > 0) ||
                    backend->estimate_vram_mb(backend->n_slots()) <= 0 ||
                    backend->info().residency == ResidencyPolicy::Always ||
                    !backend->can_resize_slots() || backend->n_slots() <= backend->min_slots() ||
                    !shrinking_pays(model_costs_[loaded_name], clock::now())) continue;
                const int current = backend->estimate_vram_mb(backend->n_slots());
                savings += current - backend->estimate_vram_mb(backend->min_slots());
                if (!candidate.empty()) continue;
                candidate = loaded_name;
                next_slots = backend->n_slots() - 1;
                while (next_slots > backend->min_slots() &&
                       current - backend->estimate_vram_mb(next_slots) < missing) --next_slots;
            }
            if (candidate.empty() || savings < missing) break;
            resizing_models_.insert(candidate);
            had_observation = live_vram_observation_fresh_locked();
            previous_observed_mb = observed_vram_used_mb_;
        }
        IBackend* backend = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            backend = instances_.at(candidate).get();
        }
        priority_allowed = require_priority_session_allows(name);
        if (!priority_allowed) {
            std::lock_guard<std::mutex> lock(mutex_);
            resizing_models_.erase(candidate);
            return priority_allowed;
        }
        foundation::Result<void> resized;
        try {
            resized = backend->resize_slots(next_slots, control);
        } catch (...) {
            resized = foundation::Err<void>(foundation::ErrorCode::Internal, "resize threw");
        }
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (resized) {
                last_resource_decision_ = "shrunk " + candidate + " to " +
                    std::to_string(next_slots) + " slots for " + name;
                model_costs_[candidate].waited_ms = 0.0;
                invalidate_vram_observation_locked();
                ++resource_generation_;
                if (had_observation) {
                    cv_.wait_until(lock, std::min(control.deadline, clock::now() + std::chrono::milliseconds{1500}), [&] {
                        return live_vram_observation_fresh_locked() && observed_vram_used_mb_ < previous_observed_mb;
                    });
                }
            }
            resizing_models_.erase(candidate);
        }
        cv_.notify_all();
        if (!resized) break;
    }

    while (true) {
        if (control.is_cancelled()) {
            return foundation::Err<void>(foundation::ErrorCode::Cancelled,
                                         "capacity eviction cancelled: " + name);
        }
        if (control.is_expired()) {
            return foundation::Err<void>(foundation::ErrorCode::Timeout,
                                         "capacity eviction timed out: " + name);
        }
        std::string candidate;
        int candidate_vram = 0;
        std::int64_t evictable = 0;
        std::unordered_set<std::string> evictable_names;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (available_vram_locked() >= required) return foundation::Ok();
            for (const auto& [loaded_name, backend] : instances_) {
                const auto active = active_requests_by_model_.find(loaded_name);
                const int estimated = backend && backend->is_loaded()
                    ? backend->estimate_vram_mb(backend->n_slots()) : 0;
                if (loaded_name != name && backend && backend->is_loaded() && estimated > 0 &&
                    backend->info().eviction_eligible &&
                    backend->info().residency != ResidencyPolicy::Always &&
                    (active == active_requests_by_model_.end() || active->second == 0)) {
                    evictable += estimated;
                    evictable_names.insert(loaded_name);
                    if (estimated > candidate_vram) {
                        candidate = loaded_name;
                        candidate_vram = estimated;
                    }
                }
            }
            const std::int64_t estimate_error = evictable / eviction_estimate_error_divisor;
            if (available_vram_locked(evictable_names) + estimate_error < required) candidate.clear();
        }
        if (candidate.empty()) break;
        priority_allowed = require_priority_session_allows(name);
        if (!priority_allowed) return priority_allowed;
        auto unloaded = unload_with_control(candidate, control);
        if (!unloaded) return unloaded;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            last_resource_decision_ = "evicted idle " + candidate + " for " + name;
            model_costs_[candidate].evicted_at = clock::now();
        }
    }

    int available = 0;
    int maximum_available = 0;
    bool blocked_by_active = false;
    std::string blockers;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        available = available_vram_locked();
        for (const auto& [loaded_name, backend] : instances_) {
            const auto active = active_requests_by_model_.find(loaded_name);
            if (!backend || !backend->is_loaded() ||
                backend->estimate_vram_mb(backend->n_slots()) <= 0 ||
                active == active_requests_by_model_.end() || active->second <= 0) {
                continue;
            }
            if (!blockers.empty()) blockers += ",";
            blockers += loaded_name;
            blocked_by_active = true;
        }
        maximum_available = std::max(0, vram_budget_mb_ - vram_safety_margin_mb_);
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
            if (available_vram_locked() >= needed) {
                resizing_models_.insert(name);
                break;
            }
            for (const auto& [other, instance] : instances_) {
                if (other != name && yields_for_growth_locked(other, clock::now())) {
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
            cost.evicted_at = clock::now();
            last_resource_decision_ = "grew " + name + " to " + std::to_string(slots) + " slots";
        } else {
            cost.grow_after = clock::now() + std::chrono::minutes{1};
        }
        invalidate_vram_observation_locked();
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
        for (const auto& [_, session] : priority_sessions_) {
            if (!session.live(now)) continue;
            if (session.model != name) {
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
