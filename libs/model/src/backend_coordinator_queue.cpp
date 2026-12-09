#include "model/backend_coordinator.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iostream>
#include <limits>
#include <thread>
#include <utility>

namespace inferdeck::model {

namespace {

bool is_primary_model(const ModelInfo& info) {
    return info.role == ModelRole::Conversation;
}

bool is_priority_media_model(const ModelInfo& info) {
    return info.role == ModelRole::Media &&
        (info.supports("audio_speech") ||
         info.supports("audio_transcription"));
}

bool is_independent_sidecar(const ModelInfo& info) {
    return !is_primary_model(info) && info.compute == ModelCompute::Cpu;
}

}
foundation::Result<int> BackendCoordinator::acquire_slot(
    const std::string& name, const AcquireSlotOptions& opts) {
    std::unique_lock<std::mutex> lock(mutex_);
    const auto deadline = clock::now() + opts.timeout;
    if (shutting_down_.load()) {
        return foundation::Err<int>(foundation::ErrorCode::Unavailable, "gateway is shutting down");
    }
    if (!opts.block) {
        if (draining_models_.contains(name) || resizing_models_.contains(name)) {
            return foundation::Err<int>(foundation::ErrorCode::Unavailable,
                                         (draining_models_.contains(name) ? "model is draining: " : "model is resizing: ") + name);
        }
        auto it = instances_.find(name);
        if (it == instances_.end() || !it->second || !it->second->is_loaded()) {
            return foundation::Err<int>(foundation::ErrorCode::NotFound,
                                         "model not loaded: " + name);
        }
        if (!it->second->execution_healthy()) {
            return foundation::Err<int>(foundation::ErrorCode::Unavailable,
                                         "model requires recovery: " + name);
        }
        if ((continuation_hold_valid_locked(name, clock::now()) &&
             continuation_holds_.at(name).key != opts.reservation_key &&
             opts.priority <= continuation_holds_.at(name).priority) ||
            !waiters_.empty() || resizing_models_.contains(name) ||
            request_waits_for_priority_media_locked(name, opts.reservation_key) ||
            !admission_pool_allows_locked(name)) {
            return foundation::Err<int>(foundation::ErrorCode::Unavailable,
                                         "request queue is busy: " + name);
        }
        auto slot = it->second->acquire_slot();
        if (!slot) return slot;
        auto lease = issue_lease_locked(name, *slot, nullptr, opts.reservation_key, opts.priority, opts.background);
        if (!lease) (void)it->second->release_slot(*slot);
        return lease;
    }
    if (waiters_.size() >= max_queue_size_) {
        return foundation::Err<int>(foundation::ErrorCode::Unavailable,
                                     "request queue is full");
    }
    const std::uint64_t waiter_id = next_waiter_id_++;
    waiters_.push_back({waiter_id, name, std::clamp(opts.priority, -100, 100),
                        clock::now(), deadline, opts.cancelled,
                        opts.reservation_key, false, false,
                        std::nullopt, false, false, false,
                        std::nullopt, 0, 0, opts.background});
    std::optional<time_point> slot_blocked_since;
    while (true) {
        const auto now = clock::now();
        if ((opts.cancelled && opts.cancelled()) || shutting_down_.load()) {
            erase_waiter_locked(waiter_id);
            cv_.notify_all();
            return foundation::Err<int>(foundation::ErrorCode::Cancelled,
                                         "request cancelled while queued: " + name);
        }
        if (now >= deadline) {
            erase_waiter_locked(waiter_id);
            cv_.notify_all();
            return foundation::Err<int>(foundation::ErrorCode::Timeout,
                                         "timeout waiting in request queue: " + name);
        }
        if (draining_models_.contains(name) || resizing_models_.contains(name)) {
            cv_.wait_until(lock, std::min(deadline, now + std::chrono::milliseconds{100}));
            continue;
        }
        auto it = instances_.find(name);
        const bool resident = it != instances_.end() && it->second &&
            it->second->is_loaded();
        auto waiter = std::find_if(waiters_.begin(), waiters_.end(),
            [waiter_id](const SlotWaiter& item) { return item.id == waiter_id; });
        if (waiter != waiters_.end() && resident && opts.demand &&
            !waiter->demand_prepared &&
            (waiter_is_next_locked(waiter_id, now) ||
             (!waiters_.empty() && waiter->id == waiters_.front().id))) {
            waiter->preparing = true;
            lock.unlock();
            auto demand = opts.demand();
            lock.lock();
            waiter = std::find_if(waiters_.begin(), waiters_.end(),
                [waiter_id](const SlotWaiter& item) { return item.id == waiter_id; });
            if (waiter != waiters_.end()) waiter->preparing = false;
            if (!demand) {
                erase_waiter_locked(waiter_id);
                cv_.notify_all();
                return foundation::Err<int>(demand.error().code, demand.error().message);
            }
            if (waiter != waiters_.end()) {
                waiter->demand = *demand;
                waiter->demand_prepared = true;
            }
            continue;
        }
        waiter = std::find_if(waiters_.begin(), waiters_.end(),
            [waiter_id](const SlotWaiter& item) { return item.id == waiter_id; });
        if (waiter != waiters_.end() && resident && opts.prepare_capacity &&
            waiter->demand_prepared && !waiter->capacity_prepared &&
            waiter_is_next_locked(waiter_id, now)) {
            if (waiter->retry_after_generation &&
                *waiter->retry_after_generation == resource_generation_) {
                cv_.wait_until(lock, std::min(
                    deadline, now + std::chrono::milliseconds{100}));
                continue;
            }
            waiter->retry_after_generation.reset();
            waiter->preparing = true;
            waiter->resource_blocked = true;
            std::int64_t queued_context = 0;
            std::int64_t queued_sequences = 0;
            if (reduced_lenders_.contains(name)) {
                for (const auto& other : waiters_) {
                    if (other.id == waiter_id || other.model != name || !other.demand ||
                        !(other.capacity_prepared || other.preparing)) continue;
                    queued_context += other.demand->required_context;
                    queued_sequences += other.demand->required_sequences;
                }
            }
            const auto aggregate_context = static_cast<std::int64_t>(
                active_context_reservation_by_model_[name]) + waiter->demand->required_context +
                queued_context;
            const auto aggregate_sequences = static_cast<std::int64_t>(
                active_sequence_reservation_by_model_[name]) + waiter->demand->required_sequences +
                queued_sequences;
            if (aggregate_context > std::numeric_limits<int>::max() ||
                aggregate_sequences > std::numeric_limits<int>::max()) {
                erase_waiter_locked(waiter_id);
                cv_.notify_all();
                return foundation::Err<int>(foundation::ErrorCode::InvalidArgument,
                    "request demand exceeds supported capacity");
            }
            const bool automatic_pool = it->second->info().concurrency_auto &&
                it->second->info().context_pool_auto;
            waiter->max_aggregate_context = automatic_pool
                ? std::max(waiter->max_aggregate_context, static_cast<int>(aggregate_context))
                : static_cast<int>(aggregate_context);
            waiter->demand->aggregate_context = waiter->max_aggregate_context;
            waiter->max_aggregate_sequences = automatic_pool
                ? std::max(waiter->max_aggregate_sequences, static_cast<int>(aggregate_sequences))
                : static_cast<int>(aggregate_sequences);
            waiter->demand->aggregate_sequences = waiter->max_aggregate_sequences;
            const auto demand = *waiter->demand;
            const auto generation_before = resource_generation_;
            const LifecycleControl control{deadline, opts.cancelled};
            lock.unlock();
            auto prepared = opts.prepare_capacity(demand, control);
            lock.lock();
            waiter = std::find_if(waiters_.begin(), waiters_.end(),
                [waiter_id](const SlotWaiter& item) { return item.id == waiter_id; });
            if (waiter != waiters_.end()) waiter->preparing = false;
            if (!prepared) {
                if (prepared.error().code == foundation::ErrorCode::ResourceBusy) {
                    if (waiter != waiters_.end()) {
                        waiter->resource_blocked = true;
                        if (resource_generation_ == generation_before)
                            waiter->retry_after_generation = generation_before;
                    }
                    continue;
                }
                erase_waiter_locked(waiter_id);
                cv_.notify_all();
                return foundation::Err<int>(prepared.error().code, prepared.error().message);
            }
            if (waiter != waiters_.end()) {
                waiter->capacity_prepared = true;
                waiter->resource_blocked = false;
            }
            continue;
        }
        if (!resident || !it->second->execution_healthy()) {
            if (waiter != waiters_.end() && swap_deferred_locked(*waiter, now)) {
                last_resource_decision_ = "swap to " + name +
                    " deferred while a recently used model stays resident";
            }
            if (opts.prepare && waiter_is_next_locked(waiter_id, now)) {
                auto load_waiter = std::find_if(waiters_.begin(), waiters_.end(),
                    [waiter_id](const SlotWaiter& item) { return item.id == waiter_id; });
                if (load_waiter != waiters_.end() && load_waiter->retry_after_generation &&
                    *load_waiter->retry_after_generation == resource_generation_) {
                    cv_.wait_until(lock, std::min(
                        deadline, now + std::chrono::milliseconds{100}));
                    continue;
                }
                if (load_waiter != waiters_.end() && !load_waiter->preparing) {
                    load_waiter->retry_after_generation.reset();
                    load_waiter->preparing = true;
                    load_waiter->resource_blocked = true;
                    load_waiter->prepared = false;
                    const auto generation_before = resource_generation_;
                    lock.unlock();
                    auto prepared = opts.prepare();
                    lock.lock();
                    load_waiter = std::find_if(waiters_.begin(), waiters_.end(),
                        [waiter_id](const SlotWaiter& item) { return item.id == waiter_id; });
                    if (load_waiter != waiters_.end()) load_waiter->preparing = false;
                    if (!prepared) {
                        if (prepared.error().code == foundation::ErrorCode::ResourceBusy) {
                            if (load_waiter != waiters_.end()) {
                                load_waiter->resource_blocked = true;
                                if (resource_generation_ == generation_before)
                                    load_waiter->retry_after_generation = generation_before;
                            }
                            continue;
                        }
                        erase_waiter_locked(waiter_id);
                        cv_.notify_all();
                        return foundation::Err<int>(prepared.error().code, prepared.error().message);
                    }
                    if (load_waiter != waiters_.end()) {
                        load_waiter->prepared = true;
                        load_waiter->resource_blocked = false;
                    }
                    continue;
                }
            }
            if (opts.prepare) {
                cv_.wait_until(lock, std::min(deadline, now + std::chrono::milliseconds{100}));
                continue;
            }
            erase_waiter_locked(waiter_id);
            cv_.notify_all();
            return foundation::Err<int>(
                resident ? foundation::ErrorCode::Unavailable
                         : foundation::ErrorCode::NotFound,
                (resident ? "model requires recovery: " : "model not loaded: ") + name);
        }
        if (waiter != waiters_.end() && waiter->capacity_prepared &&
            waiter->demand && opts.prepare_capacity) {
            const std::int64_t current_context = static_cast<std::int64_t>(
                active_context_reservation_by_model_[name]) + waiter->demand->required_context;
            const std::int64_t current_sequences = static_cast<std::int64_t>(
                active_sequence_reservation_by_model_[name]) + waiter->demand->required_sequences;
            if (current_context > waiter->demand->aggregate_context ||
                current_sequences > waiter->demand->aggregate_sequences) {
                waiter->capacity_prepared = false;
                continue;
            }
        }
        if (!slot_blocked_since && it->second->n_free_slots() == 0) slot_blocked_since = now;
        if (slot_growth_holds_locked(name, now)) {
            ModelCost& cost = model_costs_[name];
            if (cost.hold_since == time_point{}) cost.hold_since = now;
            const std::chrono::duration<double, std::milli> limit{std::max(10000.0, 2.0 * cost.request_ms)};
            if (now - cost.hold_since > limit) {
                cost.grow_after = now + std::chrono::minutes{1};
                cost.hold_since = {};
                cv_.notify_all();
                continue;
            }
            if (!slot_blocked_since) slot_blocked_since = now;
            cv_.wait_until(lock, std::min(deadline, now + std::chrono::milliseconds{100}));
            continue;
        }
        if (!resizing_models_.contains(name) && admission_pool_allows_locked(name) && waiter_is_next_locked(waiter_id, now)) {
            if (slot_growth_pays_locked(name, now)) {
                lock.unlock();
                grow_slots(name, opts.cancelled);
                lock.lock();
                continue;
            }
            auto slot = it->second->acquire_slot();
            if (slot) {
                const auto waiter_demand = waiter != waiters_.end() && waiter->demand_prepared ? &*waiter->demand : nullptr;
                auto lease = issue_lease_locked(name, *slot, waiter_demand, opts.reservation_key, opts.priority, opts.background);
                if (!lease) {
                    (void)it->second->release_slot(*slot);
                    if (lease.error().code == foundation::ErrorCode::ResourceBusy) {
                        cv_.wait_until(lock, std::min(deadline, now + std::chrono::milliseconds{100}));
                        continue;
                    }
                    erase_waiter_locked(waiter_id);
                    cv_.notify_all();
                    return lease;
                }
                model_costs_[name].hold_since = {};
                if (slot_blocked_since && it->second->n_slots() < it->second->info().n_slots) {
                    add_wait(model_costs_[name],
                             std::chrono::duration<double, std::milli>(now - *slot_blocked_since).count(), now);
                }
                erase_waiter_locked(waiter_id);
                cv_.notify_all();
                return lease;
            }
        }
        cv_.wait_until(lock, std::min(deadline, now + std::chrono::milliseconds{100}));
    }
}

bool BackendCoordinator::slot_growth_pays_locked(const std::string& name, time_point now) const {
    const auto it = instances_.find(name);
    const auto cost = model_costs_.find(name);
    if (it == instances_.end() || !it->second || cost == model_costs_.end() || now < cost->second.grow_after) return false;
    const ModelInfo& info = it->second->info();
    if (info.vram_fixed_mb <= 0 || info.vram_per_slot_mb <= 0 || info.concurrency_auto) return false;
    const auto active = active_requests_by_model_.find(name);
    const auto waiting = std::count_if(waiters_.begin(), waiters_.end(),
                                       [&name](const SlotWaiter& waiter) { return waiter.model == name; });
    const int slots = it->second->n_slots();
    const int requests = static_cast<int>(waiting) + (active == active_requests_by_model_.end() ? 0 : active->second);
    if (!growing_pays(cost->second, slots, info.n_slots, requests)) return false;
    int missing = it->second->estimate_vram_mb(info.n_slots) - it->second->estimate_vram_mb(slots) - available_vram_locked();
    double evict_ms = 0.0;
    for (const auto& [other, instance] : instances_) {
        if (missing <= 0) break;
        if (other == name || !yields_for_growth_locked(other, now)) continue;
        missing -= instance->estimate_vram_mb(instance->n_slots());
        const auto other_cost = model_costs_.find(other);
        if (other_cost != model_costs_.end()) evict_ms += other_cost->second.load_ms;
    }
    return missing <= 0 && growing_pays(cost->second, slots, info.n_slots, requests, evict_ms);
}

bool BackendCoordinator::slot_growth_holds_locked(const std::string& name, time_point now) const {
    const auto active = active_requests_by_model_.find(name);
    return active != active_requests_by_model_.end() && active->second > 0 && slot_growth_pays_locked(name, now);
}

bool BackendCoordinator::yields_for_growth_locked(const std::string& name, time_point now) const {
    const auto it = instances_.find(name);
    if (it == instances_.end() || !it->second || !it->second->is_loaded() || resizing_models_.contains(name) ||
        draining_models_.contains(name) || it->second->estimate_vram_mb(it->second->n_slots()) <= 0 ||
        !it->second->info().eviction_eligible || it->second->info().residency == ResidencyPolicy::Always) return false;
    const auto active = active_requests_by_model_.find(name);
    if (active != active_requests_by_model_.end() && active->second > 0) return false;
    if (std::any_of(waiters_.begin(), waiters_.end(),
                    [&name](const SlotWaiter& waiter) { return waiter.model == name; })) return false;
    const auto use = model_use_.find(name);
    return use == model_use_.end() || now - std::max(use->second.loaded, use->second.last_used) >= swap_hold_;
}

foundation::Result<void> BackendCoordinator::release_slot(
    const std::string& name, int lease_id) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto lease = active_leases_.find(lease_id);
        if (lease == active_leases_.end()) {
            if (lease_id > 0 && lease_id < next_lease_id_) return foundation::Ok();
            return foundation::Err<void>(foundation::ErrorCode::InvalidArgument,
                                          "invalid slot lease");
        }
        if (lease->second.model != name) {
            return foundation::Err<void>(foundation::ErrorCode::InvalidArgument,
                                          "slot lease belongs to another model");
        }
        auto it = instances_.find(name);
        if (it == instances_.end() || !it->second) {
            return foundation::Err<void>(foundation::ErrorCode::NotFound,
                                          "model not loaded: " + name);
        }
        auto r = it->second->release_slot(lease->second.backend_slot);
        if (!r) return r;
        const ActiveLease released_lease = lease->second;
        const int context_reservation = lease->second.context_reservation;
        const int sequence_reservation = lease->second.sequence_reservation;
        active_leases_.erase(lease);
        model_use_[name].last_used = clock::now();
        if (active_requests_ > 0) --active_requests_;
        auto& model_context = active_context_reservation_by_model_[name];
        model_context = std::max(0, model_context - context_reservation);
        auto& model_sequences = active_sequence_reservation_by_model_[name];
        model_sequences = std::max(0, model_sequences - sequence_reservation);
        auto active = active_requests_by_model_.find(name);
        if (active != active_requests_by_model_.end() && active->second > 0) --active->second;
        if (released_lease.background) {
            auto background = background_requests_by_model_.find(name);
            if (background != background_requests_by_model_.end() && background->second > 0) --background->second;
        }
        if (it->second->estimate_vram_mb(it->second->n_slots()) > 0) {
            ++resource_generation_;
        }
        const ModelInfo& info = it->second->info();
        if (!released_lease.continuation && info.runtime == "vllm_radiance" &&
            info.continuation_grace_ms > 0 && it->second->n_slots() == 1 &&
            released_lease.reservation_key.starts_with("openai-cache:") &&
            released_lease.reservation_key.size() > 13 &&
            !draining_models_.contains(name) && !resizing_models_.contains(name)) {
            continuation_holds_[name] = ContinuationHold{
                released_lease.reservation_key, released_lease.priority,
                clock::now() + std::chrono::milliseconds{std::min(2000, info.continuation_grace_ms)},
                resource_generation_};
        }
    }
    cv_.notify_all();
    return foundation::Ok();
}

void BackendCoordinator::set_max_queue_size(std::size_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    max_queue_size_ = std::max<std::size_t>(1, size);
}

void BackendCoordinator::set_swap_hysteresis(std::chrono::milliseconds hold,
                                             std::chrono::milliseconds quantum) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        swap_hold_ = std::max(std::chrono::milliseconds::zero(), hold);
        swap_quantum_ = std::max(swap_hold_, quantum);
    }
    cv_.notify_all();
}

std::size_t BackendCoordinator::queued_request_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return waiters_.size();
}

std::vector<QueueInfo> BackendCoordinator::queue() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = clock::now();
    std::vector<const SlotWaiter*> ordered;
    ordered.reserve(waiters_.size());
    for (const auto& waiter : waiters_) ordered.push_back(&waiter);
    struct QueueOrderKey {
        int category{0};
        bool actionable{false};
        bool barrier{false};
        bool independent{false};
        bool prepared{false};
        std::int64_t score{0};
        std::uint64_t id{0};
    };
    std::unordered_map<std::uint64_t, QueueOrderKey> order_keys;
    order_keys.reserve(waiters_.size());
    std::int64_t highest_barrier_score = std::numeric_limits<std::int64_t>::min();
    for (const auto& waiter : waiters_) {
        const auto age = std::chrono::duration_cast<std::chrono::seconds>(
            now - waiter.enqueued).count();
        QueueOrderKey key;
        key.actionable = waiter_is_actionable_locked(waiter);
        key.barrier = waiter_is_resource_barrier_locked(waiter);
        key.independent = model_is_independent_sidecar_locked(waiter.model);
        key.prepared = key.actionable && waiter.prepared;
        key.score = static_cast<std::int64_t>(waiter.priority) + age;
        key.id = waiter.id;
        if (key.barrier) highest_barrier_score = std::max(highest_barrier_score, key.score);
        order_keys.emplace(waiter.id, key);
    }
    for (auto& [_, key] : order_keys) {
        if (!key.independent && !key.barrier &&
            highest_barrier_score != std::numeric_limits<std::int64_t>::min() &&
            key.score < highest_barrier_score) {
            key.actionable = false;
            key.prepared = false;
        }
        key.category = key.actionable ? 0 : (key.barrier ? 1 : 2);
    }
    std::sort(ordered.begin(), ordered.end(), [&order_keys](const auto* a, const auto* b) {
        const auto& key_a = order_keys.at(a->id);
        const auto& key_b = order_keys.at(b->id);
        if (key_a.category != key_b.category) return key_a.category < key_b.category;
        if (key_a.prepared != key_b.prepared) return key_a.prepared > key_b.prepared;
        if (key_a.score != key_b.score) return key_a.score > key_b.score;
        return key_a.id < key_b.id;
    });
    std::vector<QueueInfo> out;
    out.reserve(ordered.size());
    for (std::size_t i = 0; i < ordered.size(); ++i) {
        const auto* waiter = ordered[i];
        out.push_back({waiter->id, waiter->model, waiter->priority, i + 1,
                       std::chrono::duration_cast<std::chrono::milliseconds>(now - waiter->enqueued).count(),
                       std::max<std::int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(waiter->deadline - now).count())});
    }
    return out;
}

std::uint64_t BackendCoordinator::reserve_priority_session(
    const std::string& key, const std::string& model,
    std::chrono::milliseconds duration) {
    if (key.empty() || model.empty() || duration <= std::chrono::milliseconds::zero()) return 0;
    std::uint64_t token = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto now = clock::now();
        std::erase_if(priority_sessions_, [now](const auto& entry) {
            return !entry.second.retained(now);
        });
        const auto live = priority_sessions_.find(key);
        if (live != priority_sessions_.end() && live->second.model == model &&
            live->second.retained(now)) {
            ++live->second.refs;
            live->second.deadline = std::max(live->second.deadline, now + duration);
            token = live->second.token;
        } else {
            token = next_priority_session_token_++;
            priority_sessions_[key] = PrioritySession{
                model, now + duration, token, 0, 1, false};
        }
    }
    cv_.notify_all();
    return token;
}

bool BackendCoordinator::refresh_priority_session(
    const std::string& key, std::uint64_t token,
    std::chrono::milliseconds duration) {
    bool refreshed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto session = priority_sessions_.find(key);
        if (session != priority_sessions_.end() &&
            session->second.token == token) {
            session->second.deadline = clock::now() + duration;
            if (session->second.refs > 0) --session->second.refs;
            session->second.kept = true;
            refreshed = true;
        }
    }
    if (refreshed) cv_.notify_all();
    return refreshed;
}

std::optional<std::uint64_t> BackendCoordinator::hold_priority_session(
    const std::string& key, const std::string& model) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto session = priority_sessions_.find(key);
    if (session == priority_sessions_.end() ||
        session->second.model != model ||
        !session->second.live(clock::now())) {
        return std::nullopt;
    }
    ++session->second.active_holds;
    return session->second.token;
}

void BackendCoordinator::complete_priority_session_hold(
    const std::string& key, std::uint64_t token,
    std::chrono::milliseconds duration) {
    bool completed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto session = priority_sessions_.find(key);
        if (session != priority_sessions_.end() &&
            session->second.token == token) {
            if (session->second.active_holds > 0) --session->second.active_holds;
            session->second.deadline = clock::now() + duration;
            completed = true;
        }
    }
    if (completed) cv_.notify_all();
}

void BackendCoordinator::release_priority_session(
    const std::string& key, std::uint64_t token, bool end_turn) {
    bool released = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto session = priority_sessions_.find(key);
        if (session != priority_sessions_.end() &&
            session->second.token == token) {
            if (session->second.refs > 0) --session->second.refs;
            if (session->second.refs == 0 && session->second.active_holds == 0 &&
                (!session->second.kept || end_turn)) {
                priority_sessions_.erase(session);
            }
            released = true;
        }
    }
    if (released) cv_.notify_all();
}

bool BackendCoordinator::priority_session_matches(
    const std::string& key, const std::string& model) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto session = priority_sessions_.find(key);
    return session != priority_sessions_.end() &&
        session->second.model == model &&
        session->second.live(clock::now());
}

bool BackendCoordinator::priority_media_active_locked() const {
    for (const auto& [name, active_total] : active_requests_by_model_) {
        const auto background = background_requests_by_model_.find(name);
        const int active = active_total - (background == background_requests_by_model_.end() ? 0 : background->second);
        if (active <= 0) continue;
        const auto backend = instances_.find(name);
        if (backend != instances_.end() && backend->second &&
            is_priority_media_model(backend->second->info())) {
            return true;
        }
    }
    return false;
}

bool BackendCoordinator::model_is_primary_locked(const std::string& name) const {
    const auto backend = instances_.find(name);
    if (backend != instances_.end() && backend->second) {
        return is_primary_model(backend->second->info());
    }
    const auto info = registry_.get_info_result(name);
    return info && is_primary_model(*info);
}

bool BackendCoordinator::model_is_priority_media_locked(const std::string& name) const {
    const auto backend = instances_.find(name);
    if (backend != instances_.end() && backend->second) {
        return is_priority_media_model(backend->second->info());
    }
    const auto info = registry_.get_info_result(name);
    return info && is_priority_media_model(*info);
}

bool BackendCoordinator::model_is_independent_sidecar_locked(
    const std::string& name) const {
    const auto backend = instances_.find(name);
    if (backend != instances_.end() && backend->second) {
        return is_independent_sidecar(backend->second->info());
    }
    const auto info = registry_.get_info_result(name);
    return info && is_independent_sidecar(*info);
}

bool BackendCoordinator::admission_pool_allows_locked(
    const std::string& name) const {
    const auto find_info = [this](const std::string& model_name)
        -> std::optional<ModelInfo> {
        const auto backend = instances_.find(model_name);
        if (backend != instances_.end() && backend->second) {
            return backend->second->info();
        }
        const auto registered = registry_.get_info_result(model_name);
        if (registered) return *registered;
        return std::nullopt;
    };
    const auto target_info = find_info(name);
    if (!target_info) return false;
    if (target_info->concurrency_auto) {
        const auto backend = instances_.find(name);
        if (backend == instances_.end() || !backend->second || !backend->second->is_loaded()) return true;
        const auto active = active_requests_by_model_.find(name);
        return (active == active_requests_by_model_.end() ? 0 : active->second) < backend->second->n_slots();
    }
    int active = 0;
    for (const auto& [model_name, count] : active_requests_by_model_) {
        if (count <= 0) continue;
        const auto info = find_info(model_name);
        if (info && info->admission_pool == target_info->admission_pool) {
            active += count;
        }
    }
    return active < target_info->concurrency_limit;
}

bool BackendCoordinator::request_waits_for_priority_media_locked(
    const std::string& name, const std::string& reservation_key) const {
    const bool primary = model_is_primary_locked(name);
    if (primary) {
        bool any_session = false;
        bool matching_session = false;
        const auto now = clock::now();
        for (const auto& [key, session] : priority_sessions_) {
            if (!session.live(now)) continue;
            any_session = true;
            if (key == reservation_key && session.model == name) {
                matching_session = true;
            }
        }
        if (any_session && !matching_session) return true;
    }
    const bool media_reserved = priority_media_active_locked() ||
        std::any_of(waiters_.begin(), waiters_.end(), [this](const SlotWaiter& waiter) {
            return !waiter.background && model_is_priority_media_locked(waiter.model);
        });
    if (!media_reserved) return false;
    return primary;
}

bool BackendCoordinator::waiter_is_actionable_locked(
    const SlotWaiter& waiter) const {
    if (draining_models_.contains(waiter.model) ||
        resizing_models_.contains(waiter.model) || waiter.preparing ||
        (waiter.retry_after_generation &&
         *waiter.retry_after_generation == resource_generation_)) {
        return false;
    }
    if (request_waits_for_priority_media_locked(
            waiter.model, waiter.reservation_key)) return false;
    if (!admission_pool_allows_locked(waiter.model) && !waiter.demand_prepared) return false;
    const auto backend = instances_.find(waiter.model);
    if (backend == instances_.end() || !backend->second ||
        !backend->second->is_loaded() || !backend->second->execution_healthy()) {
        if (model_is_independent_sidecar_locked(waiter.model)) return true;
        if (swap_deferred_locked(waiter, clock::now())) return false;
        const bool another_prepare = std::any_of(
            waiters_.begin(), waiters_.end(), [this, &waiter](const SlotWaiter& other) {
                return other.id != waiter.id &&
                    (other.preparing ||
                     (other.prepared &&
                      !request_waits_for_priority_media_locked(
                          other.model, other.reservation_key)));
            });
        if (another_prepare) return false;
        return true;
    }
    if (slot_growth_holds_locked(waiter.model, clock::now())) return false;
    return backend->second->n_free_slots() > 0 || waiter.demand_prepared;
}

bool BackendCoordinator::waiter_is_resource_barrier_locked(const SlotWaiter& waiter) const {
    return waiter.resource_blocked && !model_is_independent_sidecar_locked(waiter.model);
}

bool BackendCoordinator::swap_deferred_locked(const SlotWaiter& waiter, time_point now) const
{
    if (swap_hold_ <= std::chrono::milliseconds::zero() ||
        model_is_priority_media_locked(waiter.model)) return false;
    const auto own = instances_.find(waiter.model);
    if (own != instances_.end() && own->second && own->second->is_loaded()) return false;
    const auto info = registry_.get_info_result(waiter.model);
    if (!info || (vram_budget_mb_ > 0 && available_vram_locked() >= info->vram_required_mb)) return false;
    std::int64_t reclaimable_mb = 0;
    for (const auto& [name, backend] : instances_) {
        const auto active = active_requests_by_model_.find(name);
        if (name != waiter.model && !resizing_models_.contains(name) &&
            (active == active_requests_by_model_.end() || active->second == 0) &&
            backend && backend->is_loaded() && backend->execution_healthy() &&
            backend->can_reclaim_idle_context()) reclaimable_mb += backend->reclaimable_idle_context_mb();
    }
    if (vram_budget_mb_ > 0 && reclaimable_mb > 0 && reclaimable_mb >= info->vram_required_mb - available_vram_locked()) return false;
    for (const auto& [name, backend] : instances_) {
        if (!backend || !backend->is_loaded() || !backend->info().eviction_eligible ||
            backend->info().residency == ResidencyPolicy::Always ||
            is_independent_sidecar(backend->info())) continue;
        const auto use = model_use_.find(name);
        if (use == model_use_.end() || waiter.priority > use->second.priority ||
            now - std::max(waiter.enqueued, use->second.loaded) >= swap_quantum_) continue;
        const auto active = active_requests_by_model_.find(name);
        if ((active != active_requests_by_model_.end() && active->second > 0) ||
            now - use->second.last_used < swap_hold_) return true;
    }
    return false;
}

bool BackendCoordinator::continuation_hold_valid_locked(
    const std::string& name, time_point now) const {
    const auto hold = continuation_holds_.find(name);
    if (hold == continuation_holds_.end() || hold->second.deadline <= now ||
        hold->second.generation != resource_generation_ ||
        draining_models_.contains(name) || resizing_models_.contains(name) ||
        priority_media_active_locked()) return false;
    const auto backend = instances_.find(name);
    return backend != instances_.end() && backend->second && backend->second->is_loaded() &&
        backend->second->execution_healthy() && backend->second->n_slots() == 1 &&
        backend->second->info().runtime == "vllm_radiance" &&
        backend->second->info().continuation_grace_ms > 0;
}

bool BackendCoordinator::waiter_is_next_locked(std::uint64_t id, time_point now) const {
    const auto score_for = [now](const SlotWaiter& waiter) {
        const auto age = std::chrono::duration_cast<std::chrono::seconds>(
            now - waiter.enqueued).count();
        return static_cast<std::int64_t>(waiter.priority) + age;
    };
    const bool has_prepared = std::any_of(
        waiters_.begin(), waiters_.end(), [this](const SlotWaiter& waiter) {
            return waiter.prepared && waiter_is_actionable_locked(waiter);
        });
    const SlotWaiter* resource_barrier = nullptr;
    std::int64_t resource_barrier_score = std::numeric_limits<std::int64_t>::min();
    for (const auto& waiter : waiters_) {
        if (!waiter_is_resource_barrier_locked(waiter)) {
            continue;
        }
        const auto score = score_for(waiter);
        if (!resource_barrier || score > resource_barrier_score ||
            (score == resource_barrier_score && waiter.id < resource_barrier->id)) {
            resource_barrier = &waiter;
            resource_barrier_score = score;
        }
    }
    const SlotWaiter* selected = nullptr;
    std::int64_t selected_score = 0;
    for (const auto& waiter : waiters_) {
        if (!waiter_is_actionable_locked(waiter)) continue;
        if (has_prepared && !waiter.prepared &&
            !model_is_independent_sidecar_locked(waiter.model)) continue;
        const auto score = score_for(waiter);
        if (resource_barrier && waiter.id != resource_barrier->id &&
            !model_is_independent_sidecar_locked(waiter.model) &&
            score < resource_barrier_score) continue;
        if (!selected || score > selected_score ||
            (score == selected_score && waiter.id < selected->id)) {
            selected = &waiter;
            selected_score = score;
        }
    }
    if (selected && (!resource_barrier || resource_barrier->model == selected->model) &&
        !model_is_independent_sidecar_locked(selected->model) &&
        !model_is_priority_media_locked(selected->model) &&
        continuation_hold_valid_locked(selected->model, now)) {
        const ContinuationHold& hold = continuation_holds_.at(selected->model);
        const bool higher_priority = std::any_of(waiters_.begin(), waiters_.end(),
            [this, &hold](const SlotWaiter& waiter) {
                return waiter.priority > hold.priority && waiter_is_actionable_locked(waiter);
            });
        if (!higher_priority) {
            const SlotWaiter* continuation = nullptr;
            for (const SlotWaiter& waiter : waiters_) {
                if (waiter.model == selected->model && waiter.reservation_key == hold.key &&
                    waiter_is_actionable_locked(waiter) &&
                    (!continuation || waiter.id < continuation->id)) continuation = &waiter;
            }
            return continuation && continuation->id == id;
        }
    }
    return selected && selected->id == id;
}

void BackendCoordinator::erase_waiter_locked(std::uint64_t id) {
    std::erase_if(waiters_, [this, id](const SlotWaiter& waiter) {
        if (waiter.id != id) return false;
        const auto hold = continuation_holds_.find(waiter.model);
        if (hold != continuation_holds_.end() && hold->second.key == waiter.reservation_key)
            continuation_holds_.erase(hold);
        return true;
    });
}

foundation::Result<int> BackendCoordinator::issue_lease_locked(
    const std::string& name, int backend_slot, const RequestDemand* demand,
    const std::string& reservation_key, int priority, bool background) {
    const auto backend = instances_.find(name);
    if (draining_models_.contains(name) || resizing_models_.contains(name) ||
        backend == instances_.end() || !backend->second ||
        !backend->second->is_loaded() || !backend->second->execution_healthy()) {
        return foundation::Err<int>(foundation::ErrorCode::Unavailable,
                                     "model is not ready: " + name);
    }
    if (!admission_pool_allows_locked(name)) {
        return foundation::Err<int>(
            foundation::ErrorCode::ResourceBusy,
            "admission pool concurrency limit reached: " + name);
    }
    if (next_lease_id_ > std::numeric_limits<int>::max()) {
        return foundation::Err<int>(foundation::ErrorCode::Internal,
                                     "slot lease id space exhausted");
    }
    const auto lease_id = static_cast<int>(next_lease_id_++);
    const int reservation = demand ? std::max(0, demand->required_context) : 0;
    const int sequence_reservation = demand ? std::max(0, demand->required_sequences) : 0;
    const bool continuation = continuation_hold_valid_locked(name, clock::now()) &&
        continuation_holds_.at(name).key == reservation_key;
    continuation_holds_.erase(name);
    active_leases_.emplace(lease_id, ActiveLease{name, backend_slot, reservation,
        sequence_reservation, reservation_key, std::clamp(priority, -100, 100), continuation, background});
    if (background) ++background_requests_by_model_[name];
    auto& use = model_use_[name];
    use.last_used = clock::now();
    use.priority = std::clamp(priority, -100, 100);
    active_context_reservation_by_model_[name] += reservation;
    active_sequence_reservation_by_model_[name] += sequence_reservation;
    ++active_requests_;
    ++active_requests_by_model_[name];
    return foundation::Ok(lease_id);
}

foundation::Result<int> BackendCoordinator::backend_slot_for_lease_locked(
    const std::string& name, int lease_id) const {
    const auto lease = active_leases_.find(lease_id);
    if (lease == active_leases_.end() || lease->second.model != name) {
        return foundation::Err<int>(foundation::ErrorCode::InvalidArgument,
                                     "invalid slot lease");
    }
    return foundation::Ok(lease->second.backend_slot);
}

}
