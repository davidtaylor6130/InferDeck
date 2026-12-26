#include "model/backend_coordinator.hpp"
#include "model/gpu_name.hpp"
#include "model_roles.hpp"
#include "foundation/logging.hpp"

#include <algorithm>
#include <cstdlib>
#include <chrono>
#include <fstream>
#include <iostream>
#include <limits>
#include <thread>
#include <utility>

namespace inferdeck::model {

BackendCoordinator::BackendCoordinator(ModelRegistry& registry)
    : registry_(registry) {}

foundation::Result<void> BackendCoordinator::register_existing(const ModelInfo& info) {
    std::lock_guard<std::mutex> lock(mutex_);
    try {
        registry_.register_model(info);
    } catch (const std::exception& e) {
        return foundation::Err<void>(foundation::ErrorCode::InvalidArgument, e.what());
    }
    return foundation::Ok();
}

foundation::Result<void> BackendCoordinator::unregister(const std::string& name) {
    const auto info = registry_.get_info_result(name);
    std::unique_lock<std::recursive_mutex> swap_lock(swap_mutex_, std::defer_lock);
    std::unique_lock<std::recursive_mutex> sidecar_lock(sidecar_mutex_, std::defer_lock);
    if (info && is_independent_sidecar(*info)) sidecar_lock.lock();
    else swap_lock.lock();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = instances_.find(name);
        if (it != instances_.end() && it->second && it->second->is_loaded()) {
            return foundation::Err<void>(foundation::ErrorCode::AlreadyExists,
                                          "cannot unregister loaded model: " + name);
        }
        instances_.erase(name);
    }
    try {
        registry_.unregister_model(name);
    } catch (const std::exception& error) {
        return foundation::Err<void>(foundation::ErrorCode::AlreadyExists,
                                     error.what());
    }
    return foundation::Ok();
}

foundation::Result<void> BackendCoordinator::run_while_unloaded(
    const std::vector<std::string>& names,
    const std::function<foundation::Result<void>()>& action) {
    std::lock_guard<std::recursive_mutex> swap_lock(swap_mutex_);
    std::lock_guard<std::recursive_mutex> sidecar_lock(sidecar_mutex_);
    for (const std::string& name : names) {
        if (is_loaded(name) || active_request_count(name) > 0) {
            return foundation::Err<void>(foundation::ErrorCode::ResourceBusy,
                                         "model is loaded or in use: " + name);
        }
    }
    return action();
}

foundation::Result<void> BackendCoordinator::run_after_unloading(
    const std::vector<std::string>& names,
    const std::function<foundation::Result<void>()>& action) {
    std::lock_guard<std::recursive_mutex> swap_lock(swap_mutex_);
    std::lock_guard<std::recursive_mutex> sidecar_lock(sidecar_mutex_);
    const auto busy = [](const std::string& name) {
        return foundation::Err<void>(foundation::ErrorCode::ResourceBusy, "model is in use: " + name);
    };
    // Checked for every name first, so one busy model does not cost the others their place in memory.
    for (const std::string& name : names) {
        if (active_request_count(name) > 0) return busy(name);
    }
    for (const std::string& name : names) {
        if (!is_loaded(name)) continue;
        const auto unloaded = unload_with_control(name, {});
        if (!unloaded) {
            return unloaded.error().code == foundation::ErrorCode::Timeout ? busy(name) : unloaded;
        }
    }
    return action();
}

foundation::Result<void> BackendCoordinator::load(const std::string& name) {
    return load_with_lock_deadline(name, clock::time_point::max(), {});
}

foundation::Result<void> BackendCoordinator::load_with_lock_deadline(
    const std::string& name, time_point deadline,
    const std::function<bool()>& cancelled) {
    const auto info = registry_.get_info_result(name);
    if (!info) return foundation::Err<void>(info.error().code, info.error().message);
    std::unique_lock<std::recursive_mutex> swap_lock(swap_mutex_, std::defer_lock);
    std::unique_lock<std::recursive_mutex> sidecar_lock(sidecar_mutex_, std::defer_lock);
    auto* lifecycle_lock = is_independent_sidecar(*info) ? &sidecar_lock : &swap_lock;
    while (true) {
        if (cancelled && cancelled()) {
            return foundation::Err<void>(foundation::ErrorCode::Cancelled,
                                          "model load cancelled: " + name);
        }
        if (clock::now() >= deadline) {
            return foundation::Err<void>(foundation::ErrorCode::Timeout,
                                          "timeout waiting to start model load: " + name);
        }
        if (lifecycle_lock->try_lock()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    const LifecycleControl control{deadline, cancelled};
    std::optional<int> recovery_slots;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto existing = instances_.find(name);
        if (existing != instances_.end() && existing->second &&
            existing->second->is_loaded()) {
            if (existing->second->execution_healthy()) {
                if (is_primary_model(existing->second->info())) {
                    current_loaded_ = name;
                }
                return foundation::Ok();
            }
            recovery_slots = existing->second->n_slots();
        }
    }
    if (recovery_slots) {
        const auto unloaded = unload_with_control(name, control);
        if (!unloaded) return unloaded;
    }
    IBackend* instance = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const GpuPool* gpu = gpu_locked(name);
        placed_[name] = gpu->name;
        auto existing = instances_.find(name);
        // A backend is built for one card, so one left by a failed load is built again.
        if (existing != instances_.end() && gpus_.size() > 1) {
            instances_.erase(existing);
            existing = instances_.end();
        }
        if (existing == instances_.end() || !existing->second) {
            // Without a name the runtime picks the largest card, or its own default when no card is known here.
            const std::string device = gpu->name.empty() || gpu_name_matches(gpu->name, info->device) ? info->device
                : gpu == &gpus_.front() ? std::string{} : gpu->name;
            auto backend = registry_.create_result(name, device);
            if (!backend) {
                placed_.erase(name);
                if (gpu != &gpus_.front()) refused_cards_[name][gpu->name] = clock::now() + std::chrono::minutes{10};
                return foundation::Err<void>(backend.error().code, backend.error().message);
            }
            instances_[name] = std::move(backend.value());
        }
        instance = instances_.at(name).get();
    }
    if (recovery_slots && !instance->info().concurrency_auto && instance->n_slots() != *recovery_slots) {
        const auto resized = instance->resize_slots(*recovery_slots, control);
        if (!resized) return resized;
    }
    const auto load_began = clock::now();
    auto r = instance->load(control);
    if (!r) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (instance->estimate_vram_mb(instance->n_slots()) > 0) {
                invalidate_vram_observation_locked(name);
                ++resource_generation_;
            }
            const GpuPool* gpu = gpu_locked(name);
            if (gpu != &gpus_.front() && r.error().code != foundation::ErrorCode::Cancelled &&
                r.error().code != foundation::ErrorCode::Timeout) {
                refused_cards_[name][gpu->name] = clock::now() + std::chrono::minutes{10};
            }
            placed_.erase(name);
        }
        cv_.notify_all();
        return r;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (is_primary_model(instance->info())) {
            current_loaded_ = name;
        }
        const auto loaded_at = clock::now();
        model_costs_[name].load_ms = std::chrono::duration<double, std::milli>(loaded_at - load_began).count();
        model_costs_[name].waited_ms = 0.0;
        model_use_[name] = ModelUse{loaded_at, loaded_at, 0};
        context_borrowers_.erase(name);
        reduced_lenders_.erase(name);
        restore_wanted_.erase(name);
        if (instance->estimate_vram_mb(instance->n_slots()) > 0) {
            invalidate_vram_observation_locked(name);
            ++resource_generation_;
            if (info->compute != ModelCompute::Cpu) {
                foundation::LOG_INFO("model_placed", "model={} gpu={}", name, gpu_locked(name)->name);
            }
        }
    }
    cv_.notify_all();
    return foundation::Ok();
}

foundation::Result<void> BackendCoordinator::unload_current() {
    std::string name;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!current_loaded_.has_value()) {
            return foundation::Ok();
        }
        name = *current_loaded_;
    }
    return unload(name);
}

foundation::Result<void> BackendCoordinator::unload(
    const std::string& name, const LifecycleControl& control) {
    std::vector<std::string> lenders;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [lender, borrowers] : context_borrowers_) {
            if (borrowers.contains(name)) lenders.push_back(lender);
        }
    }
    auto result = unload_with_control(name, control);
    if (!result) return result;
    for (const auto& lender : lenders) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto active = active_requests_by_model_.find(lender);
            if (!restore_wanted_.contains(lender) ||
                (active != active_requests_by_model_.end() && active->second > 0)) continue;
        }
        const auto restored = prepare_request_capacity(lender, RequestDemand{0, 0, 1, 1, 0, 0},
            LifecycleControl{clock::now() + std::chrono::seconds{5}, {}}, false);
        if (!restored) {
            foundation::LOG_WARN("context_restore_failed", "model={} error={}",
                                 lender, restored.error().message);
        }
    }
    return result;
}

void BackendCoordinator::unload_idle(std::chrono::milliseconds idle) {
    std::vector<std::string> names;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto now = clock::now();
        for (const auto& [name, instance] : instances_) {
            if (!instance || !instance->is_loaded() ||
                instance->info().residency != ResidencyPolicy::OnDemand) continue;
            const auto active = active_requests_by_model_.find(name);
            const auto use = model_use_.find(name);
            if ((active != active_requests_by_model_.end() && active->second > 0) ||
                (use != model_use_.end() && now - std::max(use->second.loaded, use->second.last_used) < idle) ||
                std::ranges::any_of(waiters_, [&](const SlotWaiter& waiter) { return waiter.model == name; })) continue;
            names.push_back(name);
        }
    }
    for (const auto& name : names) {
        // The deadline keeps a request that arrives meanwhile from waiting long; the next pass tries again.
        const auto unloaded = unload(name, {clock::now() + std::chrono::seconds{5}, {}});
        if (unloaded) foundation::LOG_INFO("idle_model_unloaded", "model={}", name);
        else foundation::LOG_WARN("idle_unload_failed", "model={} error={}", name, unloaded.error().message);
    }
}

foundation::Result<void> BackendCoordinator::unload_with_control(
    const std::string& name, const LifecycleControl& control) {
    const auto info = registry_.get_info_result(name);
    std::unique_lock<std::recursive_mutex> swap_lock(swap_mutex_, std::defer_lock);
    std::unique_lock<std::recursive_mutex> sidecar_lock(sidecar_mutex_, std::defer_lock);
    auto* lifecycle_lock = info && is_independent_sidecar(*info)
        ? &sidecar_lock : &swap_lock;
    while (!lifecycle_lock->try_lock()) {
        if (control.is_cancelled()) {
            return foundation::Err<void>(foundation::ErrorCode::Cancelled,
                                         "model unload cancelled: " + name);
        }
        if (control.is_expired()) {
            return foundation::Err<void>(foundation::ErrorCode::Timeout,
                                         "timeout waiting to start model unload: " + name);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    const auto drain_deadline = std::min(
        control.deadline, clock::now() + std::chrono::milliseconds{30000});
    std::unique_ptr<IBackend> instance;
    bool was_primary = false;
    int released_vram = 0;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        draining_models_.insert(name);
        const auto has_active_requests = [&] {
            const auto active = active_requests_by_model_.find(name);
            const auto pins = validation_pins_.find(name);
            return (active != active_requests_by_model_.end() && active->second > 0) ||
                   (pins != validation_pins_.end() && pins->second > 0);
        };
        while (has_active_requests() && clock::now() < drain_deadline &&
               !control.is_cancelled()) {
            cv_.wait_for(lock, std::chrono::milliseconds{100});
        }
        if (control.is_cancelled()) {
            draining_models_.erase(name);
            lock.unlock();
            cv_.notify_all();
            return foundation::Err<void>(foundation::ErrorCode::Cancelled,
                                          "model unload cancelled: " + name);
        }
        if (has_active_requests()) {
            draining_models_.erase(name);
            lock.unlock();
            cv_.notify_all();
            return foundation::Err<void>(foundation::ErrorCode::Timeout,
                                          "timeout draining active requests for: " + name);
        }
        auto it = instances_.find(name);
        if (it != instances_.end() && it->second) {
            released_vram = it->second->estimate_vram_mb(it->second->n_slots());
            instance = std::move(it->second);
            instances_.erase(it);
        }
        was_primary = current_loaded_.has_value() && *current_loaded_ == name;
        if (was_primary) {
            current_loaded_.reset();
            select_primary_locked();
        }
    }

    int used_before_unload = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const GpuPool* gpu = info ? gpu_locked(name) : nullptr;
        used_before_unload = gpu ? gpu->used_mb : 0;
    }
    auto r = instance ? instance->unload(control) : foundation::Ok();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!r && instance) {
            instances_[name] = std::move(instance);
            if (was_primary) current_loaded_ = name;
        }
        if (r) {
            active_requests_by_model_.erase(name);
            model_use_.erase(name);
            background_requests_by_model_.erase(name);
        }
        draining_models_.erase(name);
        if (r) {
            context_borrowers_.erase(name);
            reduced_lenders_.erase(name);
            restore_wanted_.erase(name);
            for (auto& [lender, borrowers] : context_borrowers_) {
                if (borrowers.erase(name) && reduced_lenders_.contains(lender)) restore_wanted_.insert(lender);
            }
            std::erase_if(context_borrowers_, [](const auto& entry) { return entry.second.empty(); });
        }
        if (r && info && released_vram > 0) {
            invalidate_vram_observation_locked(name);
            ++resource_generation_;
        }
    }
    cv_.notify_all();
    if (r && released_vram > 0) {
        std::unique_lock<std::mutex> lock(mutex_);
        const GpuPool* gpu = info ? gpu_locked(name) : nullptr;
        if (gpu && gpu->total_mb > 0 && used_before_unload > 0) {
            const int released_target = used_before_unload - released_vram / 2;
            const auto deadline = std::min(control.deadline, clock::now() + std::chrono::seconds{30});
            auto last_sample = gpu->sampled_at;
            int last_used = -1;
            int stable_samples = 0;
            bool settled = false;
            while (!settled && !shutting_down_.load() && clock::now() < deadline) {
                cv_.wait_for(lock, std::chrono::milliseconds{250});
                gpu = gpu_locked(name);
                if (!live_vram_observation_fresh_locked(gpu) || gpu->sampled_at == last_sample) continue;
                last_sample = gpu->sampled_at;
                stable_samples = last_used >= 0 && std::abs(last_used - gpu->used_mb) < 256
                    ? stable_samples + 1 : 0;
                settled = stable_samples >= 1 &&
                    (gpu->used_mb <= released_target || stable_samples >= 3);
                last_used = gpu->used_mb;
            }
            foundation::LOG_INFO("gpu_release_settled", "model={} settled={} used_before_mb={} used_now_mb={}",
                                 name, settled, used_before_unload, gpu ? gpu->used_mb : 0);
        }
    }
    if (r) {
        std::lock_guard<std::mutex> lock(mutex_);
        placed_.erase(name);
    }
    return r;
}

foundation::Result<void> BackendCoordinator::ensure_loaded(const std::string& name) {
    if (is_ready(name)) return foundation::Ok();
    return load(name);
}

foundation::Result<void> BackendCoordinator::swap_to(const std::string& name) {
  return swap_to_with_control(name, {});
}

foundation::Result<void> BackendCoordinator::swap_to_with_control(
    const std::string& name, const LifecycleControl& control) {
  if (is_ready(name)) return foundation::Ok();
  auto info = registry_.get_info_result(name);
  if (!info) return foundation::Err<void>(info.error().code, info.error().message);
  if (is_independent_sidecar(*info)) {
    return load_with_lock_deadline(name, control.deadline, control.cancelled);
  }
  std::unique_lock<std::recursive_mutex> swap_lock(swap_mutex_, std::defer_lock);
  while (!swap_lock.try_lock()) {
    if (control.is_cancelled()) {
      return foundation::Err<void>(foundation::ErrorCode::Cancelled,
                                   "model swap cancelled: " + name);
    }
    if (control.is_expired()) {
      return foundation::Err<void>(foundation::ErrorCode::Timeout,
                                   "timeout waiting to start model swap: " + name);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
  }
  if (is_ready(name)) return foundation::Ok();
  auto priority_allowed = require_priority_session_allows(name);
  if (!priority_allowed) return priority_allowed;
  if (is_loaded(name)) {
    return load_with_lock_deadline(name, control.deadline, control.cancelled);
  }
  if (!registry_.has_factory(info->runtime)) {
    return foundation::Err<void>(foundation::ErrorCode::Unavailable,
                                 "runtime not registered: " + info->runtime);
  }
  if (vram_budget_mb() <= 0) {
    auto current = get_loaded_model();
    auto drain_r = current ? unload_with_control(*current, control)
                           : foundation::Ok();
    if (!drain_r) return drain_r;
    auto loaded = load_with_lock_deadline(
        name, control.deadline, control.cancelled);
    if (loaded || !current) return loaded;
    const LifecycleControl recovery{
        clock::now() + std::chrono::seconds{30}, {}};
    auto restored = load_with_lock_deadline(
        *current, recovery.deadline, recovery.cancelled);
    if (restored) {
      std::lock_guard<std::mutex> lock(mutex_);
      current_loaded_ = *current;
      last_resource_decision_ =
          "load failed for " + name + "; previous residency restored";
    }
    return loaded;
  }
  struct ForgetPlacement {
    BackendCoordinator* owner;
    const std::string& name;
    ~ForgetPlacement() {
      std::lock_guard<std::mutex> lock(owner->mutex_);
      const auto instance = owner->instances_.find(name);
      if (instance == owner->instances_.end() || !instance->second || !instance->second->is_loaded()) owner->placed_.erase(name);
    }
  } forget_placement{this, name};
  const auto before = residency();
  const auto previous_primary = get_loaded_model();
  auto capacity = prepare_capacity_for(name, control);
  if (!capacity) {
    if (capacity.error().code == foundation::ErrorCode::OutOfMemory) {
      const auto recovery_deadline = clock::now() + std::chrono::seconds{30};
      for (const auto& prior : before) {
        if (!is_loaded(prior.name)) (void)load_with_lock_deadline(prior.name, recovery_deadline, {});
      }
      if (previous_primary && is_loaded(*previous_primary)) {
        std::lock_guard<std::mutex> lock(mutex_);
        current_loaded_ = *previous_primary;
      }
    }
    return capacity;
  }
  priority_allowed = require_priority_session_allows(name);
  if (!priority_allowed) return priority_allowed;
  std::string smaller_card;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const GpuPool* gpu = gpu_locked(name);
    if (gpu != &gpus_.front() && !gpu_name_matches(gpu->name, info->device)) smaller_card = gpu->name;
  }
  auto loaded = load_with_lock_deadline(name, control.deadline, control.cancelled);
  if (loaded) return loaded;
  bool try_next_card = false;
  if (!smaller_card.empty()) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto refused = refused_cards_.find(name);
    // Without this mark the next attempt would choose the same card again.
    try_next_card = refused != refused_cards_.end() && refused->second.contains(smaller_card);
  }
  if (!try_next_card && loaded.error().code == foundation::ErrorCode::OutOfMemory &&
      !control.is_cancelled() && !control.is_expired()) {
    (void)unload_with_control(name, control);
    auto reclaimed = prepare_capacity_for(name, control, true);
    if (reclaimed) {
      loaded = load_with_lock_deadline(name, control.deadline, control.cancelled);
      if (loaded) return loaded;
    } else if (reclaimed.error().code == foundation::ErrorCode::Cancelled ||
               reclaimed.error().code == foundation::ErrorCode::Timeout) {
      return reclaimed;
    }
  }

  // The card that just failed is now avoided for a while, so this tries the next one and ends when none is left.
  if (try_next_card && !control.is_cancelled() && !control.is_expired()) {
    (void)unload_with_control(name, control);
    loaded = swap_to_with_control(name, control);
    if (loaded) return loaded;
  }

  const LifecycleControl recovery{
      clock::now() + std::chrono::seconds{30}, {}};
  (void)unload_with_control(name, recovery);
  for (const auto& prior : before) {
    // The idle unload can destroy a sidecar without swap_mutex_, and backend is a plain pointer.
    std::lock_guard<std::recursive_mutex> sidecar_lock(sidecar_mutex_);
    const auto* backend = get_backend(prior.name);
    if (backend && backend->is_loaded() && backend->n_slots() == prior.slots) continue;
    if (backend && backend->is_loaded()) {
      (void)unload_with_control(prior.name, recovery);
    }
    (void)load_with_lock_deadline(
        prior.name, recovery.deadline, recovery.cancelled);
  }
  if (previous_primary && is_loaded(*previous_primary)) {
    std::lock_guard<std::mutex> lock(mutex_);
    current_loaded_ = *previous_primary;
    last_resource_decision_ = "load failed for " + name + "; previous residency restored";
  }
  return loaded;
}

void BackendCoordinator::request_swap_cancel(const std::string& target) {
  std::lock_guard<std::mutex> lock(swap_tokens_mutex_);
  bool matched = false;
  for (auto& [name, token] : swap_tokens_) {
    if (target.empty() || name == target) {
      token->store(true);
      matched = true;
    }
  }
  if (matched) return;
  if (target.empty()) swap_cancel_.store(true);
  else pending_cancel_ = {target, clock::now() + std::chrono::seconds{5}};
}

foundation::Result<void> BackendCoordinator::swap_to_cancellable(
    const std::string& name, std::chrono::milliseconds timeout,
    std::function<bool()> cancelled) {
  auto token = std::make_shared<std::atomic<bool>>(false);
  {
    std::lock_guard<std::mutex> lock(swap_tokens_mutex_);
    bool cancelled_early = swap_cancel_.exchange(false);
    if (pending_cancel_) {
      cancelled_early = cancelled_early ||
          (pending_cancel_->first == name && clock::now() < pending_cancel_->second);
      if (cancelled_early || clock::now() >= pending_cancel_->second) pending_cancel_.reset();
    }
    if (cancelled_early) token->store(true);
    swap_tokens_.emplace_back(name, token);
  }
  struct TokenGuard {
    BackendCoordinator& self;
    std::shared_ptr<std::atomic<bool>> token;
    ~TokenGuard() {
      std::lock_guard<std::mutex> lock(self.swap_tokens_mutex_);
      std::erase_if(self.swap_tokens_, [&](const auto& e) { return e.second == token; });
    }
  } guard{*this, token};
  const LifecycleControl control{
      clock::now() + timeout,
      [this, token, cancelled = std::move(cancelled)] {
        return token->load() || shutting_down_.load() || (cancelled && cancelled());
      }};
  auto info = registry_.get_info_result(name);
  if (!info) return foundation::Err<void>(info.error().code, info.error().message);
  if (is_independent_sidecar(*info)) {
    if (token->load()) {
      return foundation::Err(foundation::ErrorCode::Cancelled,
                             "swap cancelled before sidecar load");
    }
    return load_with_lock_deadline(name, control.deadline, control.cancelled);
  }
  if (is_ready(name)) return foundation::Ok();
  if (token->load()) {
    return foundation::Err(foundation::ErrorCode::Cancelled, "swap cancelled before start");
  }
  swaps_in_progress_.fetch_add(1);
  foundation::Result<void> result;
  try {
    result = swap_to_with_control(name, control);
  } catch (...) {
    result = foundation::Err(foundation::ErrorCode::Internal, "swap threw");
  }
  swaps_in_progress_.fetch_sub(1);
  return result;
}

}
