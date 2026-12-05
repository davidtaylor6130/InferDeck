#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>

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
    clock::time_point evicted_at{};
    clock::time_point grow_after{};
    clock::time_point hold_since{};
};

inline constexpr double k_cheap_reload_ms = 5000.0;
inline constexpr std::chrono::minutes k_cost_memory{30};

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

/// <summary>True when shrinking a model to keep it loaded is better than evicting it. Both cost one
/// reload, so an expensive reload is only spent on a model that was already evicted recently.</summary>
inline bool shrinking_pays(const ModelCost& cost, ModelCost::clock::time_point now)
{
    return cost.load_ms < k_cheap_reload_ms ||
           (cost.evicted_at != ModelCost::clock::time_point{} && now - cost.evicted_at < k_cost_memory);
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
