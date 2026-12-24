#pragma once

#include <algorithm>

#include "model/gpu_name.hpp"
#include "model/model_info.hpp"
#include "observability/gpu_telemetry.hpp"

namespace inferdeck::gateway {

/// <summary>
/// Narrows readings to the card a model runs on, for profile analysis and benchmarks. A model without a
/// device keeps the largest card. The result is unavailable when the named card is not fitted.
/// </summary>
inline observability::GpuStats gpu_for_model(observability::GpuStats stats, const model::ModelInfo& info)
{
    if (info.device.empty()) return stats;
    const auto card = std::ranges::find_if(stats.cards, [&info](const observability::GpuCard& candidate)
    {
        return model::gpu_name_matches(candidate.name, info.device);
    });
    if (card == stats.cards.end())
    {
        stats.available = false;
        stats.vram_total_mb = 0.0;
        return stats;
    }
    stats.gpu_name = card->name;
    stats.utilization_pct = card->utilization_pct;
    stats.vram_mb = card->vram_mb;
    stats.vram_total_mb = card->vram_total_mb;
    stats.process_vram_mb = card->process_vram_mb;
    stats.vram_usage_valid = card->vram_usage_valid;
    return stats;
}

}
