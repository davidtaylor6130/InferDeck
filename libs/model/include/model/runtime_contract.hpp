#pragma once

#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace inferdeck::model {

enum class RuntimeArtifactPolicy {
    Gguf,
    ArtifactMap,
    None,
};

struct RuntimeContract {
    std::string name;
    std::unordered_map<std::string, std::unordered_set<std::string>>
        modality_capabilities;
    RuntimeArtifactPolicy artifact_policy{RuntimeArtifactPolicy::ArtifactMap};
    bool vision{false};
    bool reasoning{false};
    bool speculative{false};
    std::unordered_set<std::string> speculative_types;
};

class RuntimeContractRegistry {
public:
    void register_runtime(RuntimeContract contract) {
        contracts_.insert_or_assign(contract.name, std::move(contract));
    }

    const RuntimeContract* find(const std::string& name) const {
        const auto found = contracts_.find(name);
        return found == contracts_.end() ? nullptr : &found->second;
    }

    std::optional<std::string> validate(
        const std::string& runtime, const std::string& modality,
        const std::vector<std::string>& capabilities) const {
        const auto* contract = find(runtime);
        if (!contract) return "runtime is not registered: " + runtime;
        const auto supported = contract->modality_capabilities.find(modality);
        if (supported == contract->modality_capabilities.end()) {
            return "runtime " + runtime + " does not support modality " + modality;
        }
        for (const auto& capability : capabilities) {
            if (!supported->second.contains(capability)) {
                return "runtime " + runtime + " modality " + modality +
                    " does not support capability " + capability;
            }
        }
        return std::nullopt;
    }

private:
    std::unordered_map<std::string, RuntimeContract> contracts_;
};

/// <summary>
/// True for runtimes that can be loaded on any card. The others use the largest one: Radiance needs its AMD
/// card, and all ACE-Step models share one backend.
/// </summary>
inline bool runtime_runs_on_any_gpu(std::string_view runtime) {
    return runtime == "llama_cpp" || runtime == "jev_style" || runtime == "zonos3" || runtime == "whisper_cpp" ||
           runtime == "stable_diffusion_cpp" || runtime == "ltx_video_cpp";
}

inline RuntimeContractRegistry standard_runtime_contracts() {
    RuntimeContractRegistry registry;
    registry.register_runtime(RuntimeContract{
        "llama_cpp",
        {
            {"text", {"chat_completions", "responses"}},
            {"embedding", {"embeddings"}},
        },
        RuntimeArtifactPolicy::Gguf,
        true,
        true,
        true,
        {"mtp", "dflash", "dflash2"},
    });
    registry.register_runtime(RuntimeContract{
        "radiance",
        {{"text", {"chat_completions", "responses"}}},
        RuntimeArtifactPolicy::ArtifactMap,
        true,
        true,
        true,
        {"mtp", "dflash2"},
    });
    registry.register_runtime(RuntimeContract{
        "jev_style",
        {{"decision", {"decisions"}}},
        RuntimeArtifactPolicy::Gguf,
    });
    registry.register_runtime(RuntimeContract{
        "stable_diffusion_cpp",
        {{"image", {"image_generation", "image_editing"}}},
        RuntimeArtifactPolicy::ArtifactMap,
    });
    registry.register_runtime(RuntimeContract{
        "ace_step_cpp",
        {{"audio_generation", {"audio_generation"}}},
        RuntimeArtifactPolicy::ArtifactMap,
    });
    registry.register_runtime(RuntimeContract{
        "ltx_video_cpp",
        {{"video", {"video_generation"}}},
        RuntimeArtifactPolicy::ArtifactMap,
    });
    registry.register_runtime(RuntimeContract{
        "whisper_cpp",
        {{"audio_transcription", {"audio_transcription"}}},
        RuntimeArtifactPolicy::ArtifactMap,
    });
    registry.register_runtime(RuntimeContract{
        "sherpa_onnx",
        {
            {"audio_speech", {"audio_speech"}},
            {"audio_transcription", {"audio_transcription"}},
        },
        RuntimeArtifactPolicy::ArtifactMap,
    });
    registry.register_runtime(RuntimeContract{
        "zonos3",
        {{"audio_speech", {"audio_speech"}}},
        RuntimeArtifactPolicy::ArtifactMap,
    });
    registry.register_runtime(RuntimeContract{
        "windows_sapi",
        {{"audio_speech", {"audio_speech"}}},
        RuntimeArtifactPolicy::None,
    });
    return registry;
}

/// <summary>
/// Process-wide contract registry: the standard runtimes plus any provider
/// registered at startup. Config validation reads it.
/// </summary>
/// <remarks>
/// Register contracts before the HTTP server starts. Later access is read-only
/// and therefore unsynchronised.
/// </remarks>
inline RuntimeContractRegistry& runtime_contracts() {
    static RuntimeContractRegistry registry = standard_runtime_contracts();
    return registry;
}

}
