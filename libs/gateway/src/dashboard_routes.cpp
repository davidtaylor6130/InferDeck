#include "gateway/dashboard_routes.hpp"

#include "audio_decoder.hpp"
#include "gateway/api_key_routes.hpp"
#include "gateway/api_key_store.hpp"
#include "gateway/background_lease_routes.hpp"
#include "gateway/config_repository.hpp"
#include "gateway/config_secrets.hpp"
#include "gateway/gpu_backend.hpp"
#include "gateway/model_gpu.hpp"

#include "foundation/logging.hpp"
#include "model/provider.hpp"
#include "foundation/voice_file.hpp"
#include "optimize/profile_optimizer.hpp"
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace inferdeck::gateway {

using namespace inferdeck::foundation;

namespace {

namespace model = inferdeck::model;
namespace observability = inferdeck::observability;
namespace optimize = inferdeck::optimize;

// Each stream holds a server worker, and the pool can be as small as 32.
constexpr std::size_t max_dashboard_streams = 8;
std::atomic<std::size_t> dashboard_streams{0};

#include "dashboard_config_yaml.ipp"

struct DashboardStreamLease {
    std::atomic<bool> held{false};

    bool acquire() {
        auto count = dashboard_streams.load();
        while (count < max_dashboard_streams) {
            if (dashboard_streams.compare_exchange_weak(count, count + 1)) {
                held.store(true);
                return true;
            }
        }
        return false;
    }

    void release() {
        bool expected = true;
        if (held.compare_exchange_strong(expected, false)) {
            dashboard_streams.fetch_sub(1);
        }
    }

    ~DashboardStreamLease() {
        release();
    }
};

std::string read_text(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return {};
    std::ostringstream output;
    output << input.rdbuf();
    return output.str();
}

std::vector<std::string> bounded_log_tail(const std::filesystem::path& path,
                                          std::size_t limit) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return {};
    input.seekg(0, std::ios::end);
    auto cursor = input.tellg();
    constexpr std::streamoff block_size = 64 * 1024;
    constexpr std::streamoff maximum_bytes = 4 * 1024 * 1024;
    std::string data;
    std::size_t newlines = 0;
    while (cursor > 0 && static_cast<std::streamoff>(data.size()) < maximum_bytes &&
           newlines <= limit) {
        const auto read_size = std::min(
            block_size, static_cast<std::streamoff>(cursor));
        cursor -= read_size;
        std::string block(static_cast<std::size_t>(read_size), '\0');
        input.seekg(cursor);
        input.read(block.data(), read_size);
        newlines += static_cast<std::size_t>(std::count(
            block.begin(), block.end(), '\n'));
        data.insert(0, std::move(block));
    }
    std::deque<std::string> tail;
    std::istringstream lines(data);
    std::string line;
    while (std::getline(lines, line)) {
        tail.push_back(std::move(line));
        if (tail.size() > limit) tail.pop_front();
    }
    return {std::make_move_iterator(tail.begin()),
            std::make_move_iterator(tail.end())};
}

nlohmann::json gpu_hardware_json(const observability::GpuStats& gpu) {
    const double total_mb = gpu.vram_total_mb;
    const double memory_percent = total_mb > 0.0 ? std::clamp((gpu.vram_mb / total_mb) * 100.0, 0.0, 100.0) : 0.0;
    nlohmann::json gpu_json = {
        {"name", gpu.gpu_name.empty() ? "Windows GPU" : gpu.gpu_name},
        {"backend", gpu.provider},
        {"utilization", gpu.utilization_pct},
        {"usage", gpu.utilization_pct},
        {"memoryUsed", gpu.vram_mb * 1024.0 * 1024.0},
        {"memoryPercent", memory_percent},
        {"vramUsed", gpu.vram_mb * 1024.0 * 1024.0},
        {"vramPercent", memory_percent},
        {"temperature", gpu.temperature_c},
        {"power", gpu.power_w}
    };
    if (total_mb > 0.0) {
        gpu_json["memoryTotal"] = total_mb * 1024.0 * 1024.0;
        gpu_json["vramTotal"] = total_mb * 1024.0 * 1024.0;
    } else {
        gpu_json["memoryTotal"] = nullptr;
        gpu_json["vramTotal"] = nullptr;
    }
    nlohmann::json cards = nlohmann::json::array();
    for (const auto& card : gpu.cards) {
        cards.push_back({{"name", card.name},
                         {"utilization", card.utilization_pct},
                         {"vramUsed", card.vram_mb * 1024.0 * 1024.0},
                         {"vramTotal", card.vram_total_mb * 1024.0 * 1024.0}});
    }
    return {
        {"gpus", std::move(cards)},
        {"available", gpu.available},
        {"provider", gpu.provider},
        {"reason", gpu.reason},
        {"timestamp_unix_ms", gpu.timestamp_unix_ms},
        {"gpu", gpu_json}
    };
}

nlohmann::json system_hardware_json() {
    nlohmann::json out = nlohmann::json::object();
#ifdef _WIN32
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem)) {
        const auto used = mem.ullTotalPhys - mem.ullAvailPhys;
        out["memory"] = {
            {"used", static_cast<double>(used)},
            {"total", static_cast<double>(mem.ullTotalPhys)},
            {"percentage", static_cast<double>(mem.dwMemoryLoad)}
        };
    }
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    out["cpu"] = {
        {"name", "Windows host CPU"},
        {"logicalProcessors", static_cast<unsigned int>(info.dwNumberOfProcessors)}
    };
#endif
    return out;
}

/// <summary>
/// Configured token limits for one concrete model, shared by model and alias
/// discovery entries so an alias always reports its current target's limits.
/// </summary>
/// <remarks>
/// <c>context_tokens</c> is the per-request window (prompt plus output).
/// <c>max_input_tokens</c> and <c>max_output_tokens</c> are hard ceilings; a
/// request's real output ceiling is the context left after its prompt.
/// <c>default_output_tokens</c> is applied when a request omits a limit; null
/// means generation may fill the remaining context.
/// </remarks>
nlohmann::json model_limits_json(const model::ModelInfo& info) {
    const int context = std::max(0, info.context_size);
    const int ceiling = std::max(0, context - 1);
    return {
        {"context_tokens", context},
        {"max_input_tokens", ceiling},
        {"max_output_tokens", ceiling},
        {"default_output_tokens", info.default_max_output_tokens > 0
            ? nlohmann::json(info.default_max_output_tokens)
            : nlohmann::json(nullptr)},
    };
}

nlohmann::json reasoning_json(const model::ReasoningConfig& reasoning) {
    return {
        {"supported", reasoning.supported},
        {"efforts", reasoning.efforts},
        {"default", reasoning.default_effort},
        {"none_disables", reasoning.none_disables},
        {"aliases", reasoning.aliases},
    };
}

void keep_shared_reasoning(model::ReasoningConfig& shared, const model::ReasoningConfig& other) {
    if (!shared.supported || !other.supported) {
        shared = {};
        return;
    }
    const auto accepts = [](const model::ReasoningConfig& reasoning, const std::string& effort) {
        return reasoning.aliases.contains(effort) ||
               std::find(reasoning.efforts.begin(), reasoning.efforts.end(), effort) !=
                   reasoning.efforts.end();
    };
    std::erase_if(shared.efforts, [&](const std::string& effort) { return !accepts(other, effort); });
    std::erase_if(shared.aliases, [&](const auto& alias) { return !accepts(other, alias.first); });
    shared.none_disables = shared.none_disables && other.none_disables;
    if (!accepts(shared, shared.default_effort) &&
        !(shared.default_effort == "none" && shared.none_disables)) {
        shared.default_effort.clear();
    }
}

nlohmann::json alias_discovery_json(model::BackendCoordinator& coordinator,
                                    const model::ModelAlias& alias) {
    auto& registry = coordinator.registry();
    const auto resolved = registry.resolve(
        alias.name, [&coordinator](const std::string& name) { return coordinator.is_ready(name); });
    std::optional<model::ModelInfo> limiting;
    std::vector<std::string> capabilities;
    model::ReasoningConfig reasoning;
    bool has_vision = true;
    std::vector<std::string> candidates{alias.target};
    candidates.insert(candidates.end(), alias.fallbacks.begin(), alias.fallbacks.end());
    for (const auto& name : candidates) {
        const auto info = registry.get_info_result(name);
        if (!info) continue;
        if (!limiting) {
            capabilities = info->capabilities;
            reasoning = info->reasoning;
        } else {
            keep_shared_reasoning(reasoning, info->reasoning);
            std::erase_if(capabilities, [&](const std::string& capability) {
                return !info->supports(capability);
            });
        }
        if (!limiting || info->context_size < limiting->context_size) limiting = *info;
        has_vision = has_vision && info->has_vision;
    }
    return {
        {"resolved_model", resolved ? *resolved : alias.target},
        {"limits", limiting ? model_limits_json(*limiting) : nlohmann::json::object()},
        {"context_size", limiting ? limiting->context_size : 0},
        {"capabilities", capabilities},
        {"has_vision", limiting && has_vision},
        {"reasoning", reasoning_json(reasoning)},
    };
}

nlohmann::json optional_price_json(const std::optional<double>& price) {
    return price ? nlohmann::json(*price) : nlohmann::json(nullptr);
}

/// <summary>
/// Builds the discovery fields shared by a concrete model and any alias that
/// targets it. <paramref name="id"/> is the client-facing identifier.
/// </summary>
nlohmann::json dashboard_model_entry(
    const std::string& id, const model::ModelInfo& info,
    const model::ResidencyInfo* resident, bool runtime_available) {
    return {
        {"id", id},
        {"name", id},
        {"family", info.family},
        {"runtime", info.runtime},
        {"runtime_available", runtime_available},
        {"modality", info.modality},
        {"role", model::to_string(info.role)},
        {"compute", model::to_string(info.compute)},
        {"device", info.device},
        {"residency_policy", model::to_string(info.residency)},
        {"admission_pool", info.admission_pool},
        {"concurrency_limit", resident ? resident->concurrency_limit : info.concurrency_limit},
        {"memory_required_mb", info.memory_required_mb},
        {"eviction_eligible", info.eviction_eligible},
        {"capabilities", info.capabilities},
        {"prompt_price_per_million", optional_price_json(info.prompt_price_per_million)},
        {"cached_prompt_price_per_million", optional_price_json(info.cached_prompt_price_per_million)},
        {"completion_price_per_million", optional_price_json(info.completion_price_per_million)},
        {"loaded", resident != nullptr},
        {"primary", resident && resident->primary},
        {"context_size", info.context_size},
        {"limits", model_limits_json(info)},
        {"concurrency_auto", info.concurrency_auto},
        {"context_pool_capacity", resident ? resident->context_pool_capacity : 0},
        {"vram_required_mb", info.vram_required_mb},
        {"n_slots", resident ? resident->slots : info.n_slots},
        {"free_slots", resident ? resident->free_slots : 0},
        {"active_requests", resident ? resident->active_requests : 0},
        {"resizing", resident && resident->resizing},
        {"has_vision", info.has_vision},
        {"reasoning", reasoning_json(info.reasoning)},
    };
}

nlohmann::json build_dashboard_models(
    model::BackendCoordinator& coordinator,
    const std::map<std::string, std::string>& media_defaults) {
    nlohmann::json models = nlohmann::json::array();
    auto loaded = coordinator.get_loaded_model();
    std::unordered_map<std::string, model::ResidencyInfo> residency;
    for (const auto& resident : coordinator.residency()) residency.emplace(resident.name, resident);
    const auto find_resident = [&](const std::string& name) -> const model::ResidencyInfo* {
        const auto found = residency.find(name);
        return found == residency.end() ? nullptr : &found->second;
    };
    for (const auto& name : coordinator.registry().list()) {
        const auto& info = coordinator.registry().get_info(name);
        std::string default_key;
        if (info.supports("image_generation")) default_key = "image";
        else if (info.supports("audio_generation")) default_key = "music";
        else if (info.supports("video_generation")) default_key = "video";
        const auto default_model = media_defaults.find(default_key);
        auto entry = dashboard_model_entry(
            name, info, find_resident(name),
            coordinator.registry().has_factory(info.runtime));
        entry["personal_default"] = default_model != media_defaults.end() &&
                                    default_model->second == name;
        entry["optimization"] = {
            {"status", info.optimization.status},
            {"measured_at", info.optimization.measured_at},
            {"quality_passes", info.optimization.quality_passes},
            {"quality_total", info.optimization.quality_total},
            {"single_tokens_per_second", info.optimization.single_tokens_per_second},
            {"parallel_tokens_per_second", info.optimization.parallel_tokens_per_second},
        };
        models.push_back(std::move(entry));
    }
    for (const auto& alias : coordinator.registry().aliases()) {
        const auto info = coordinator.registry().get_info_result(alias.target);
        if (!info) continue;
        auto entry = dashboard_model_entry(
            alias.name, *info, find_resident(alias.target),
            coordinator.registry().has_factory(info->runtime));
        entry.update(alias_discovery_json(coordinator, alias));
        entry["alias"] = true;
        entry["alias_target"] = alias.target;
        entry["alias_fallbacks"] = alias.fallbacks;
        entry["required_context_size"] = alias.required_context_size;
        entry["required_capabilities"] = alias.required_capabilities;
        entry["alias_contract"] = {
            {"required_context_tokens", alias.required_context_size},
            {"required_capabilities", alias.required_capabilities},
        };
        models.push_back(std::move(entry));
    }
    nlohmann::json running = nlohmann::json::array();
    for (const auto& resident : coordinator.residency()) {
        const auto& info = coordinator.registry().get_info(resident.name);
        running.push_back({
            {"id", resident.name},
            {"name", resident.name},
            {"loaded", true},
            {"primary", resident.primary},
            {"context_size", info.context_size},
            {"concurrency_auto", info.concurrency_auto},
            {"context_pool_capacity", resident.context_pool_capacity},
            {"vram_required_mb", resident.estimated_vram_mb},
        });
    }
    return {{"models", models}, {"running", running}, {"current", loaded.value_or("")}};
}

nlohmann::json build_dashboard_jobs(const observability::StatsDb& stats_db,
                                    int limit = 100,
                                    const std::string& protocol_profile = {},
                                    const std::string& endpoint = {}) {
    nlohmann::json jobs = nlohmann::json::array();
    int index = 0;
    for (const auto& row : stats_db.recent_requests(
             limit, protocol_profile, endpoint)) {
        std::time_t seconds = static_cast<std::time_t>(row.timestamp_unix_ms / 1000);
        std::tm tm{};
#ifdef _WIN32
        gmtime_s(&tm, &seconds);
#else
        gmtime_r(&seconds, &tm);
#endif
        char timestamp[32]{};
        std::strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &tm);
        jobs.push_back({
            {"id", row.request_id.empty()
                ? "request-" + std::to_string(row.timestamp_unix_ms) + "-" + std::to_string(index++)
                : row.request_id},
            {"type", row.endpoint.empty() ? "legacy" : row.endpoint},
            {"status", row.status_code >= 200 && row.status_code < 300 ? "succeeded" : "failed"},
            {"model", row.model},
            {"resolvedModel", row.resolved_model},
            {"principalClass", row.principal_class},
            {"apiKeyId", row.api_key_id},
            {"apiKeyName", row.api_key_name},
            {"endpoint", row.endpoint},
            {"protocolProfile", row.protocol_profile},
            {"modality", row.modality},
            {"stream", row.stream},
            {"finishCode", row.finish_code},
            {"errorCode", row.error_code},
            {"createdAt", timestamp},
            {"timestampUnixMs", row.timestamp_unix_ms},
            {"promptTokens", row.prompt_tokens},
            {"cachedPromptTokens", row.cached_prompt_tokens},
            {"cacheWriteTokens", row.cache_write_tokens},
            {"completionTokens", row.completion_tokens},
            {"reasoningTokens", row.reasoning_tokens},
            {"totalTokens", row.prompt_tokens + row.completion_tokens},
            {"tokensPerSecond", row.tokens_per_second},
            {"promptTokensPerSecond", row.prompt_tokens_per_second},
            {"generationDurationMs", row.generation_duration_ms},
            {"promptDurationMs", row.prompt_duration_ms},
            {"promptDecodeDurationMs", row.prompt_decode_duration_ms},
            {"promptDecodeTokens", row.prompt_decode_tokens},
            {"queueDurationMs", row.queue_duration_ms},
            {"swapLoadDurationMs", row.swap_load_duration_ms},
            {"firstTokenDurationMs", row.first_token_duration_ms},
            {"durationMs", row.duration_ms},
            {"httpStatus", row.status_code},
            {"slotId", row.slot_id},
            {"inputAudioSeconds", row.input_audio_seconds},
            {"outputAudioSeconds", row.output_audio_seconds},
            {"inputCharacters", row.input_characters},
            {"inputImageCount", row.input_image_count},
            {"outputImageCount", row.output_image_count}
        });
    }
    return {{"jobs", jobs}};
}

nlohmann::json profile_candidate_json(
    const optimize::ProfileCandidate& candidate) {
    return {
        {"contextPerSlot", candidate.context_per_slot},
        {"slots", candidate.slots},
        {"nBatch", candidate.n_batch},
        {"nUbatch", candidate.n_ubatch},
        {"cacheTypeK", candidate.cache_type_k},
        {"cacheTypeV", candidate.cache_type_v},
        {"flashAttention", candidate.flash_attention},
        {"mtpMaxActiveRequests", candidate.mtp_max_active_requests},
        {"estimatedVramMb", candidate.estimated_vram_mb},
        {"reserveVramMb", candidate.reserve_vram_mb},
        {"qualityScore", candidate.quality_score},
        {"speedScore", candidate.speed_score},
        {"parallelismScore", candidate.parallelism_score},
        {"headroomScore", candidate.headroom_score},
        {"overallScore", candidate.overall_score},
        {"fits", candidate.fits},
        {"reasons", candidate.reasons},
    };
}

nlohmann::json profile_benchmark_snapshot_json(
    const ProfileBenchmarkSnapshot& snapshot) {
    const auto trial_json = [](const ProfileBenchmarkTrial& trial) {
        auto value = profile_candidate_json(trial.candidate);
        value["completed"] = trial.completed;
        value["error"] = trial.error;
        value["loadMs"] = trial.metrics.load_ms;
        value["promptTokensPerSecond"] = trial.metrics.prompt_tokens_per_second;
        value["averageTokensPerSecond"] = trial.metrics.average_tokens_per_second;
        value["parallelTokensPerSecond"] = trial.metrics.parallel_tokens_per_second;
        value["averageTimeToFirstTokenMs"] = trial.metrics.average_time_to_first_token_ms;
        value["peakVramMb"] = trial.metrics.peak_vram_mb;
        value["qualityPasses"] = trial.metrics.quality_passes;
        value["qualityTotal"] = trial.metrics.quality_total;
        value["performanceIndex"] = trial.metrics.performance_index;
        value["promptTokens"] = trial.metrics.prompt_tokens;
        value["completionTokens"] = trial.metrics.completion_tokens;
        value["concurrency"] = nlohmann::json::array();
        for (const auto& measured : trial.metrics.concurrency) {
            value["concurrency"].push_back({
                {"requests", measured.requests},
                {"aggregateTokensPerSecond",
                 measured.aggregate_tokens_per_second},
                {"averageRequestTokensPerSecond",
                 measured.average_request_tokens_per_second},
                {"mtpRequests", measured.mtp_requests},
                {"mtpDraftedTokens", measured.mtp_drafted_tokens},
                {"mtpAcceptedTokens", measured.mtp_accepted_tokens},
            });
        }
        value["outputSamples"] = trial.metrics.output_samples;
        return value;
    };
    nlohmann::json trials = nlohmann::json::array();
    for (const auto& trial : snapshot.trials) {
        trials.push_back(trial_json(trial));
    }
    nlohmann::json result = {
        {"id", snapshot.id},
        {"state", snapshot.state},
        {"stage", snapshot.stage},
        {"message", snapshot.message},
        {"model", snapshot.model},
        {"completedCandidates", snapshot.completed_candidates},
        {"totalCandidates", snapshot.total_candidates},
        {"progressPct", snapshot.progress_pct},
        {"startedUnixMs", snapshot.started_unix_ms},
        {"finishedUnixMs", snapshot.finished_unix_ms},
        {"measured", snapshot.measured},
        {"cancelRequested", snapshot.cancel_requested},
        {"restored", snapshot.restored},
        {"baseline", snapshot.has_baseline
            ? trial_json(snapshot.baseline) : nlohmann::json(nullptr)},
        {"weights", {
            {"promptProcessing", 0.50},
            {"generation", 0.50},
        }},
        {"candidates", std::move(trials)},
    };
    result["recommended"] = snapshot.has_recommendation
        ? profile_candidate_json(snapshot.recommended)
        : nlohmann::json(nullptr);
    return result;
}

double artifact_size_mb(const std::string& path) {
    if (path.empty()) return 0.0;
    std::error_code error;
    const auto bytes = std::filesystem::file_size(path, error);
    return error ? 0.0
                 : static_cast<double>(bytes) / (1024.0 * 1024.0);
}

double percentile(std::vector<double>& sorted_values, double p) {
    if (sorted_values.empty()) return 0.0;
    const double rank = p * (static_cast<double>(sorted_values.size()) - 1.0);
    const auto lo = static_cast<std::size_t>(std::floor(rank));
    const auto hi = static_cast<std::size_t>(std::ceil(rank));
    if (hi >= sorted_values.size()) return sorted_values.back();
    const double frac = rank - static_cast<double>(lo);
    return sorted_values[lo] + (sorted_values[hi] - sorted_values[lo]) * frac;
}

nlohmann::json usage_bucket_json(
    const std::vector<observability::UsageBucketRow>& rows) {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& row : rows) {
        out.push_back({
            {"bucket", row.bucket},
            {"model", row.model},
            {"promptTokens", row.prompt_tokens},
            {"cachedPromptTokens", row.cached_prompt_tokens},
            {"completionTokens", row.completion_tokens},
            {"measuredCompletionTokens", row.measured_completion_tokens},
            {"measuredPromptTokens", row.measured_prompt_tokens},
            {"totalTokens", row.total_tokens},
            {"requests", row.requests},
            {"successfulRequests", row.successful_requests},
            {"generationDurationMs", row.generation_duration_ms},
            {"promptDurationMs", row.prompt_duration_ms},
            {"peakTokensPerSecond", row.peak_tokens_per_second},
            {"peakPromptTokensPerSecond", row.peak_prompt_tokens_per_second},
            {"inputAudioSeconds", row.input_audio_seconds},
            {"inputCharacters", row.input_characters},
            {"outputAudioSeconds", row.output_audio_seconds},
            {"inputImageCount", row.input_image_count},
            {"outputImageCount", row.output_image_count}
        });
    }
    return out;
}

nlohmann::json build_dashboard_status(const DashboardDeps& deps) {
    auto& coordinator = deps.gw.coordinator;
    const auto& metrics = *deps.gw.metrics;
    const auto& stats_db = *deps.gw.stats_db;

    auto hardware = gpu_hardware_json(deps.gpu.latest());
    auto system = system_hardware_json();
    for (auto it = system.begin(); it != system.end(); ++it) hardware[it.key()] = it.value();

    nlohmann::json usage = nlohmann::json::array();
    const std::shared_ptr<const observability::DashboardStatsSnapshot> snapshot = stats_db.dashboard_snapshot();
    std::int64_t prompt_tokens = 0;
    std::int64_t completion_tokens = 0;
    std::int64_t requests = 0;
    for (const auto& row : snapshot->models) {
        prompt_tokens += row.prompt_tokens;
        completion_tokens += row.completion_tokens;
        requests += row.requests;
        const double avg_tps = row.total_generation_duration_ms > 0.0
            ? static_cast<double>(row.measured_completion_tokens) / (row.total_generation_duration_ms / 1000.0)
            : 0.0;
        const double avg_prompt_tps = row.total_prompt_duration_ms > 0.0
            ? static_cast<double>(row.measured_prompt_tokens) /
                (row.total_prompt_duration_ms / 1000.0)
            : 0.0;
        usage.push_back({
            {"model", row.model},
            {"requests", row.requests},
            {"successfulRequests", row.successful_requests},
            {"promptTokens", row.prompt_tokens},
            {"cachedPromptTokens", row.cached_prompt_tokens},
            {"completionTokens", row.completion_tokens},
            {"measuredCompletionTokens", row.measured_completion_tokens},
            {"measuredPromptTokens", row.measured_prompt_tokens},
            {"totalTokens", row.prompt_tokens + row.completion_tokens},
            {"peakTokensPerSecond", row.peak_tokens_per_second},
            {"avgTokensPerSecond", avg_tps},
            {"peakPromptTokensPerSecond", row.peak_prompt_tokens_per_second},
            {"avgPromptTokensPerSecond", avg_prompt_tps},
            {"generationDurationMs", row.total_generation_duration_ms},
            {"lastTimestampUnixMs", row.last_timestamp_unix_ms},
            {"inputAudioSeconds", row.input_audio_seconds},
            {"inputCharacters", row.input_characters},
            {"outputAudioSeconds", row.output_audio_seconds},
            {"inputImageCount", row.input_image_count},
            {"outputImageCount", row.output_image_count}
        });
    }

    nlohmann::json alias_usage = nlohmann::json::array();
    for (const auto& row : snapshot->aliases) {
        alias_usage.push_back({
            {"alias", row.alias},
            {"model", row.model},
            {"requests", row.requests},
            {"promptTokens", row.prompt_tokens},
            {"cachedPromptTokens", row.cached_prompt_tokens},
            {"completionTokens", row.completion_tokens},
            {"totalTokens", row.prompt_tokens + row.completion_tokens},
            {"lastTimestampUnixMs", row.last_timestamp_unix_ms}
        });
    }

    auto monthly = usage_bucket_json(snapshot->monthly);
    auto daily = usage_bucket_json(snapshot->daily);
    auto hourly = usage_bucket_json(snapshot->hourly);

    std::vector<double> latencies;
    for (const auto& row : snapshot->recent) {
        if (row.status_code >= 200 && row.status_code < 300 && row.duration_ms > 0.0) {
            latencies.push_back(row.duration_ms);
        }
    }
    std::sort(latencies.begin(), latencies.end());

    const auto swap = deps.gw.swap_tracker ? deps.gw.swap_tracker->snapshot() : SwapSnapshot{};
    bool gpu_locked = false;
    std::string gpu_lock_owner;
    for (const auto& item : coordinator.residency()) {
        if (item.active_requests <= 0 || item.estimated_vram_mb <= 0) continue;
        gpu_locked = true;
        if (gpu_lock_owner.empty() || item.primary) gpu_lock_owner = item.name;
    }
    auto model_json = build_dashboard_models(
        coordinator, deps.gw.media_default_models);
    nlohmann::json live_requests = nlohmann::json::array();
    for (const auto& request : metrics.live_requests()) {
        const auto& progress = *request->progress;
        const int phase = progress.phase.load();
        const int processed = progress.processed_tokens.load();
        const int cached = progress.cached_tokens.load();
        const double prompt_ms = progress.prompt_ms.load();
        const double generation_ms = progress.generation_ms.load();
        live_requests.push_back({
            {"id", request->request_id}, {"model", request->model},
            {"requestedModel", request->requested_model}, {"apiKeyId", request->api_key_id},
            {"apiKeyName", request->api_key_name}, {"endpoint", request->endpoint},
            {"priority", request->priority}, {"slotId", progress.slot.load()},
            {"startedUnixMs", request->started_unix_ms},
            {"elapsedMs", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - request->started).count()},
            {"phase", phase == 0 ? "waiting" : phase == 1 ? "loading" : phase == 2 ? "prefill" : "generating"},
            {"promptTokens", progress.prompt_tokens.load()}, {"processedTokens", processed},
            {"cachedTokens", cached}, {"completionTokens", progress.output_tokens.load()},
            {"promptTokensPerSecond", prompt_ms > 0 ? nlohmann::json(std::max(0, processed - cached) * 1000.0 / prompt_ms) : nlohmann::json(nullptr)},
            {"tokensPerSecond", generation_ms > 0 ? nlohmann::json(progress.output_tokens.load() * 1000.0 / generation_ms) : nlohmann::json(nullptr)},
        });
    }
    nlohmann::json queued_requests = nlohmann::json::array();
    for (const auto& item : coordinator.queue()) {
        queued_requests.push_back({
            {"id", item.id},
            {"model", item.model},
            {"priority", item.priority},
            {"position", item.position},
            {"queuedMs", item.queued_ms},
            {"remainingMs", item.remaining_ms},
        });
    }
    return {
        {"status", "ok"},
        {"queue", {
            {"running", coordinator.active_request_count()},
            {"queued", coordinator.queued_request_count()},
            {"requests", queued_requests},
            {"liveRequests", live_requests},
            {"gpuLocked", gpu_locked},
            {"lockOwner", gpu_lock_owner},
            {"vramBudgetMb", coordinator.vram_budget_mb()},
            {"vramAvailableMb", coordinator.vram_available_mb()},
            {"resourceDecision", coordinator.last_resource_decision()},
        }},
        {"swap", {
            {"swapping", swap.swapping},
            {"target", swap.target},
            {"from", swap.from},
            {"startedUnixMs", swap.started_unix_ms},
            {"lastError", swap.last_deferred ? std::string{} : swap.last_error}
        }},
        {"hardware", hardware},
        {"gpuBackend", gpu_backend_diagnostics()},
        {"summary", {
            {"totalRequests", requests},
            {"totalTokens", prompt_tokens + completion_tokens},
            {"promptTokens", prompt_tokens},
            {"completionTokens", completion_tokens},
            {"avgLatencyMs", metrics.total_requests() > 0 ? metrics.total_duration_ms() / static_cast<double>(metrics.total_requests()) : 0.0},
            {"p50LatencyMs", percentile(latencies, 0.50)},
            {"p95LatencyMs", percentile(latencies, 0.95)}
        }},
        {"metrics", {
            {"total_requests", metrics.total_requests()},
            {"total_swaps", metrics.total_swaps()},
            {"total_tokens", prompt_tokens + completion_tokens},
            {"avg_tokens_per_second", metrics.avg_tokens_per_second()}
        }},
        {"tokenUsage", usage},
        {"aliasUsage", alias_usage},
        {"monthlyTokenUsage", monthly},
        {"dailyTokenUsage", daily},
        {"dailyTokenUsageAllTime", false},
        {"hourlyTokenUsage", hourly},
        {"models", model_json["models"]},
        {"current", model_json["current"]},
        {"uptime", deps.uptime_seconds ? deps.uptime_seconds() : 0}
    };
}

} // namespace

void register_dashboard_routes(httplib::Server& server, const DashboardDeps& deps,
                               const RouteWrapper& wrap) {
#include "dashboard_api_key_routes.ipp"
#include "dashboard_api_settings_routes.ipp"
#include "dashboard_background_lease_routes.ipp"
#include "dashboard_optimize_routes.ipp"
#include "dashboard_post_training_routes.ipp"

#include "dashboard_model_store_routes.ipp"
#include "dashboard_alias_routes.ipp"
#include "dashboard_config_routes.ipp"
#include "dashboard_status_routes.ipp"
#include "dashboard_observability_routes.ipp"
#include "dashboard_voice_routes.ipp"
}

} // namespace inferdeck::gateway
