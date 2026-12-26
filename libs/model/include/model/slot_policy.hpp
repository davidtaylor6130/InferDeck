#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <unordered_map>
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

/// <summary>Slot counts models would have; zero means unloaded.</summary>
using PlannedSlots = std::unordered_map<std::string, int>;

/// <summary>One action that frees memory. Zero slots means unload.</summary>
struct CapacityStep {
    std::string name;
    int slots{0};
};

/// <summary>Memory estimates may be short by this fraction (1/n) before a plan is rejected.</summary>
inline constexpr int k_capacity_error_divisor = 8;

/// <summary>Plans how to make `required_mb` available, least recently used model first. A model keeps as
/// many slots as possible when shrinking it is enough; otherwise it is unloaded and the next one is
/// considered. `available` returns the free memory for planned slot counts, so the plan uses the same
/// accounting as the load check. Returns nothing when the memory cannot be freed, so no model is disturbed
/// for a load that would fail.</summary>
template <typename Available>
std::vector<CapacityStep> plan_capacity(std::vector<CapacityOption> options, int required_mb,
                                        const Available& available)
{
    std::ranges::sort(options, [](const CapacityOption& left, const CapacityOption& right)
    {
        return std::pair{left.last_used, left.name} < std::pair{right.last_used, right.name};
    });
    std::vector<CapacityStep> steps;
    PlannedSlots planned;
    std::int64_t freed_mb = 0;
    for (const CapacityOption& option : options)
    {
        if (available(planned) >= required_mb) break;
        const auto fits = std::ranges::find_if(option.smaller, [&](const std::pair<int, int>& smaller)
        {
            planned[option.name] = smaller.first;
            return available(planned) >= required_mb;
        });
        const std::pair<int, int> target = fits != option.smaller.end() ? *fits
            : option.can_unload ? std::pair{0, 0}
            : option.smaller.empty() ? std::pair{0, option.vram_mb} : option.smaller.back();
        if (target.second >= option.vram_mb)
        {
            planned.erase(option.name);
            continue;
        }
        planned[option.name] = target.first;
        freed_mb += option.vram_mb - target.second;
        steps.push_back({option.name, target.first});
    }
    if (available(planned) + freed_mb / k_capacity_error_divisor < required_mb) return {};
    std::erase_if(steps, [&](const CapacityStep& step)
    {
        planned.erase(step.name);
        if (available(planned) >= required_mb) return true;
        planned[step.name] = step.slots;
        return false;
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
