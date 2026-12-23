#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace inferdeck::model {

/// <summary>Measured costs of one model, used to decide whether a reload pays for itself.</summary>
struct ModelCost {
    using clock = std::chrono::steady_clock;

    double load_ms{0.0};
    double request_ms{0.0};
    double prompt_tokens{0.0};
    double prompt_ms_per_token{0.0};
    double waited_ms{0.0};
    clock::time_point waited_at{};
    clock::time_point grow_after{};
    clock::time_point hold_since{};
};

inline constexpr double k_wait_fade_ms = 10.0 * 60.0 * 1000.0;

inline void add_wait(ModelCost& cost, double waited_ms, ModelCost::clock::time_point now)
{
    const double age = std::chrono::duration<double, std::milli>(now - cost.waited_at).count();
    cost.waited_ms = cost.waited_ms * std::exp(-age / k_wait_fade_ms) + waited_ms;
    cost.waited_at = now;
}

inline void track_average(double& average, double value)
{
    average = average <= 0.0 ? value : average * 0.7 + value * 0.3;
}

/// <summary>An idle loaded model that can give up memory. `smaller` lists its lower slot counts in
/// descending order with the memory each one needs.</summary>
struct CapacityOption {
    std::string name;
    ModelCost::clock::time_point last_used{};
    int vram_mb{0};
    bool can_unload{false};
    std::vector<std::pair<int, int>> smaller;
};

/// <summary>One action that frees memory. Zero slots means unload.</summary>
struct CapacityStep {
    std::string name;
    int slots{0};
    int freed_mb{0};
};

/// <summary>Memory estimates may be short by this fraction (1/n) before a plan is rejected.</summary>
inline constexpr int k_capacity_error_divisor = 8;

/// <summary>Plans how to free `missing_mb`, least recently used model first. A model keeps as many slots
/// as possible when shrinking it is enough; otherwise it is unloaded and the next one is considered.
/// Returns nothing when the memory cannot be freed, so no model is disturbed for a load that would fail.</summary>
inline std::vector<CapacityStep> plan_capacity(std::vector<CapacityOption> options, int missing_mb)
{
    std::ranges::sort(options, [](const CapacityOption& left, const CapacityOption& right)
    {
        return std::pair{left.last_used, left.name} < std::pair{right.last_used, right.name};
    });
    std::vector<CapacityStep> steps;
    std::int64_t freed = 0;
    for (const CapacityOption& option : options)
    {
        if (freed >= missing_mb) break;
        CapacityStep step{option.name, 0, option.can_unload ? option.vram_mb : 0};
        for (const auto& [slots, vram_mb] : option.smaller)
        {
            const int saved = option.vram_mb - vram_mb;
            if (freed + saved < missing_mb && (option.can_unload || saved <= step.freed_mb)) continue;
            step.slots = slots;
            step.freed_mb = saved;
            if (freed + saved >= missing_mb) break;
        }
        if (step.freed_mb <= 0) continue;
        freed += step.freed_mb;
        steps.push_back(step);
    }
    if (freed + freed / k_capacity_error_divisor < missing_mb) return {};
    std::erase_if(steps, [&freed, missing_mb](const CapacityStep& step)
    {
        if (freed - step.freed_mb < missing_mb) return false;
        freed -= step.freed_mb;
        return true;
    });
    return steps;
}

/// <summary>True when running `requests` at full capacity saves more time than the reload and the lost
/// prompt cache cost, plus `evict_ms` for reloading models that must make room. Time already lost waiting for slots counts towards the saving.</summary>
inline bool growing_pays(const ModelCost& cost, int slots, int full_slots, int requests, double evict_ms = 0.0)
{
    if (slots < 1 || slots >= full_slots || requests <= slots || cost.request_ms <= 0.0) return false;
    const auto batches = [requests](int capacity)
    {
        return std::ceil(static_cast<double>(requests) / capacity) * std::pow(std::min(requests, capacity), 0.4);
    };
    const double saved = cost.request_ms * (batches(slots) - batches(full_slots));
    const double reload = cost.load_ms + evict_ms + cost.prompt_ms_per_token * cost.prompt_tokens * requests;
    return saved > 0.0 && saved + cost.waited_ms > reload;
}

}
