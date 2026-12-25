#include "gateway/model_store.hpp"

#include "foundation/logging.hpp"
#include "foundation/path_utils.hpp"
#include "foundation/sha256.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <random>
#include <regex>
#include <stdexcept>
#include <sstream>
#include <unordered_set>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winnetwk.h>
#pragma comment(lib, "mpr.lib")
#include <winhttp.h>
#include <bcrypt.h>
#endif

namespace inferdeck::gateway {

using foundation::ErrorCode;
using foundation::Err;
using foundation::Ok;
using foundation::Result;
using foundation::sha256_file;

namespace {

constexpr std::string_view sherpa_bundle_name = "__inferdeck_sherpa_bundle__";
constexpr std::string_view ace_step_bundle_prefix =
    "__inferdeck_ace_step_bundle__:";

std::string encode(const std::string& value) {
    std::ostringstream output;
    output << std::hex << std::uppercase;
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') output << c;
        else output << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(c);
    }
    return output.str();
}

std::string encode_path(const std::string& value) {
    std::string output;
    std::size_t start = 0;
    while (start <= value.size()) {
        const auto slash = value.find('/', start);
        if (!output.empty()) output += '/';
        output += encode(value.substr(start, slash == std::string::npos
            ? std::string::npos : slash - start));
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return output;
}

std::string safe_name(const std::string& value) {
    std::string output;
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.') output += static_cast<char>(c);
        else output += '_';
    }
    while (!output.empty() && output.front() == '.') output.erase(output.begin());
    return output.empty() ? "model" : output;
}

bool valid_model_name(const std::string& name) {
    return !name.empty() && name.size() <= 160 && name.back() != '.' &&
           safe_name(name) == name;
}

bool valid_repo(const std::string& repo) {
    const auto slash = repo.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 >= repo.size()) return false;
    if (repo.find("..") != std::string::npos || repo.find('/', slash + 1) != std::string::npos) return false;
    return std::all_of(repo.begin(), repo.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '/';
    });
}

bool valid_artifact_path(const std::string& name) {
    const auto path = std::filesystem::path(name).lexically_normal();
    if (path.empty() || path.is_absolute()) return false;
    return std::none_of(path.begin(), path.end(), [](const auto& component) {
        return component == "..";
    });
}

std::string artifact_key(const std::string& name) {
    auto lower_name = std::filesystem::path(name).filename().string();
    std::transform(lower_name.begin(), lower_name.end(), lower_name.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower_name == "tts.json") return "tts_json";
    if (lower_name.find("voice_styles") != std::string::npos) return "voice_style";
    if (lower_name.find("qwen3-embedding") != std::string::npos) {
        return "text_encoder";
    }
    if (lower_name.starts_with("acestep-5hz-lm") &&
        std::filesystem::path(lower_name).extension() == ".gguf") {
        return "language_model";
    }
    if (lower_name.starts_with("acestep-v15") &&
        std::filesystem::path(lower_name).extension() == ".gguf") {
        return "dit";
    }
    if (lower_name.find("vae") != std::string::npos &&
        std::filesystem::path(lower_name).extension() == ".gguf") {
        return "vae";
    }
    for (const char* key : {"duration_predictor", "text_encoder", "vector_estimator",
                            "unicode_indexer", "voice_style", "tts_json", "encoder",
                            "decoder", "joiner", "tokens", "vocab", "voices",
                            "lexicon", "vocoder", "model"}) {
        if (lower_name.find(key) != std::string::npos) return key;
    }
    return safe_name(std::filesystem::path(name).stem().string());
}

std::string ltx_artifact_key(const std::string& name) {
    auto lower_name = std::filesystem::path(name).filename().string();
    std::transform(lower_name.begin(), lower_name.end(), lower_name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower_name == "ltx-2.3-22b-dev-ud-q4_k_m.gguf") return "diffusion_model";
    if (lower_name == "ltx-2.3-22b-dev_embeddings_connectors.safetensors") return "embeddings_connectors";
    if (lower_name == "ltx-2.3-22b-dev_video_vae.safetensors") return "vae";
    if (lower_name == "ltx-2.3-22b-dev_audio_vae.safetensors") return "audio_vae";
    if (lower_name == "gemma-3-12b-it-qat-ud-q4_k_xl.gguf") return "llm";
    return {};
}
std::string lower_filename(const std::string& name) {
    auto filename = std::filesystem::path(name).generic_string();
    std::transform(filename.begin(), filename.end(), filename.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return filename;
}

bool compatible_extension(const std::string& filename, const std::string& runtime) {
    std::string extension = std::filesystem::path(filename).extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (runtime == "llama_cpp") return extension == ".gguf";
    if (runtime == "ltx_video_cpp") return extension == ".gguf" || extension == ".safetensors";
    if (runtime == "stable_diffusion_cpp") return extension == ".safetensors" || extension == ".gguf" ||
                                                     extension == ".ckpt" || extension == ".pth" || extension == ".pt";
    if (runtime == "ace_step_cpp") return extension == ".gguf";
    if (runtime == "jev_style") return extension == ".gguf" || lower_filename(filename) == "readout_config.json";
    if (runtime == "whisper_cpp") return extension == ".bin" || extension == ".gguf";
    if (runtime == "sherpa_onnx") {
        return extension == ".onnx" || extension == ".ort" || extension == ".bin" ||
               extension == ".txt" || extension == ".json";
    }
    return false;
}

std::vector<std::string> capabilities_for(const std::string& runtime,
                                           const std::string& modality) {
    if (modality == "embedding") return {"embeddings"};
    if (runtime == "stable_diffusion_cpp") return {"image_generation"};
    if (runtime == "ltx_video_cpp") return {"video_generation"};
    if (runtime == "ace_step_cpp") return {"audio_generation"};
    if (runtime == "jev_style") return {"decisions"};
    if (runtime == "whisper_cpp") return {"audio_transcription"};
    if (runtime == "sherpa_onnx") {
        return {modality == "audio_transcription" ? "audio_transcription" : "audio_speech"};
    }
    return {"chat_completions", "responses"};
}

std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

std::string infer_runtime(const std::string& filename, const std::string& pipeline,
                          const std::string& context = {}) {
    const std::string name = lower(filename);
    const std::string tag = lower(pipeline);
    const std::string searchable = lower(filename + " " + pipeline + " " + context);
    if (name.ends_with(".rad")) return "radiance";
    if (searchable.find("jev-style") != std::string::npos) return "jev_style";
    if (searchable.find("ltx-2.3") != std::string::npos || searchable.find("ltx2.3") != std::string::npos) return "ltx_video_cpp";
    if (searchable.find("ace-step") != std::string::npos ||
        searchable.find("acestep") != std::string::npos) {
        return "ace_step_cpp";
    }
    if (name.ends_with(".onnx") || name.ends_with(".ort")) return "sherpa_onnx";
    if (tag.find("text-to-image") != std::string::npos || name.ends_with(".safetensors")) return "stable_diffusion_cpp";
    if (tag.find("automatic-speech-recognition") != std::string::npos) return "whisper_cpp";
    if (tag.find("text-to-speech") != std::string::npos) return "sherpa_onnx";
    return "llama_cpp";
}

std::string infer_modality(const std::string& runtime, const std::string& pipeline) {
    if (runtime == "ltx_video_cpp") return "video";
    if (runtime == "stable_diffusion_cpp") return "image";
    if (runtime == "ace_step_cpp") return "audio_generation";
    if (runtime == "jev_style") return "decision";
    if (runtime == "whisper_cpp") return "audio_transcription";
    if (runtime == "sherpa_onnx") {
        return lower(pipeline).find("automatic-speech-recognition") != std::string::npos
            ? "audio_transcription"
            : "audio_speech";
    }
    if (lower(pipeline).find("feature-extraction") != std::string::npos) return "embedding";
    return "text";
}

struct CatalogueCompatibility {
    std::size_t artifacts{0};
    std::string format;
};

std::string catalogue_string(const nlohmann::json& item, const char* key) {
    if (!item.is_object()) return {};
    const auto value = item.find(key);
    return value != item.end() && value->is_string()
        ? value->get<std::string>() : std::string{};
}

std::int64_t catalogue_integer(const nlohmann::json& item, const char* key) {
    if (!item.is_object()) return 0;
    const auto value = item.find(key);
    if (value == item.end() ||
        (!value->is_number_integer() && !value->is_number_unsigned())) {
        return 0;
    }
    try {
        return value->get<std::int64_t>();
    } catch (...) {
        return 0;
    }
}

std::uint64_t catalogue_unsigned(const nlohmann::json& item, const char* key) {
    if (!item.is_object()) return 0;
    const auto value = item.find(key);
    if (value == item.end() ||
        (!value->is_number_integer() && !value->is_number_unsigned())) {
        return 0;
    }
    try {
        if (value->is_number_unsigned()) return value->get<std::uint64_t>();
        const auto signed_value = value->get<std::int64_t>();
        return signed_value > 0 ? static_cast<std::uint64_t>(signed_value) : 0;
    } catch (...) {
        return 0;
    }
}

double catalogue_number(const nlohmann::json& item, const char* key) {
    if (!item.is_object()) return 0.0;
    const auto value = item.find(key);
    if (value == item.end() || !value->is_number()) return 0.0;
    try {
        return value->get<double>();
    } catch (...) {
        return 0.0;
    }
}

bool catalogue_boolean(const nlohmann::json& item, const char* key) {
    if (!item.is_object()) return false;
    const auto value = item.find(key);
    return value != item.end() && value->is_boolean() && value->get<bool>();
}

bool catalogue_item_is_gated(const nlohmann::json& item) {
    const auto gated = item.find("gated");
    if (gated == item.end() || gated->is_null()) return false;
    if (gated->is_boolean()) return gated->get<bool>();
    if (gated->is_string()) {
        const std::string value = lower(gated->get<std::string>());
        return !value.empty() && value != "false" && value != "none";
    }
    return true;
}

bool is_split_gguf(const std::string& name) {
    const std::string filename = lower(
        std::filesystem::path(name).filename().string());
    return filename.ends_with(".gguf") &&
           filename.find("-of-") != std::string::npos;
}

bool is_primary_llama_artifact(const std::string& name) {
    if (!valid_artifact_path(name) || !compatible_extension(name, "llama_cpp") ||
        is_split_gguf(name)) {
        return false;
    }
    const std::string normalized = lower(name);
    const std::string filename = lower(
        std::filesystem::path(name).filename().string());
    return !filename.starts_with("mmproj") &&
           filename.find("-mmproj") == std::string::npos &&
           normalized.find("/mtp/") == std::string::npos &&
           filename.find("-mtp-") == std::string::npos;
}

bool is_primary_image_artifact(const std::string& name) {
    if (!valid_artifact_path(name) ||
        !compatible_extension(name, "stable_diffusion_cpp")) {
        return false;
    }
    const std::string normalized = lower(name);
    const std::string rooted = "/" + normalized;
    const std::string filename = lower(
        std::filesystem::path(name).filename().string());
    for (const std::string_view component : {
             "/vae/", "/text_encoder/", "/text_encoder_2/", "/clip/",
             "/controlnet/", "/lora/", "/unet/", "/transformer/"}) {
        if (rooted.find(component) != std::string::npos) return false;
    }
    return !filename.starts_with("vae") && !filename.starts_with("ae.") &&
           !filename.starts_with("clip") &&
           !filename.starts_with("text_encoder") &&
           !filename.starts_with("pytorch_model") &&
           !filename.starts_with("diffusion_pytorch_model");
}

bool is_primary_whisper_artifact(const std::string& name) {
    if (!valid_artifact_path(name) ||
        !compatible_extension(name, "whisper_cpp") || is_split_gguf(name)) {
        return false;
    }
    const std::string filename = lower(
        std::filesystem::path(name).filename().string());
    const std::string extension = lower(
        std::filesystem::path(filename).extension().string());
    return extension == ".gguf" ||
           (extension == ".bin" && filename.starts_with("ggml-"));
}

std::optional<CatalogueCompatibility> catalogue_compatibility(
    const nlohmann::json& siblings, const std::string& runtime,
    const std::string& modality) {
    if (!siblings.is_array()) return std::nullopt;
    std::size_t standalone_count = 0;
    std::unordered_set<std::string> bundle_keys;
    bool has_readout_config = false;
    for (const auto& sibling : siblings) {
        const std::string name = catalogue_string(sibling, "rfilename");
        if (name.empty()) continue;
        if ((runtime == "llama_cpp" || runtime == "jev_style") &&
            is_primary_llama_artifact(name)) {
            ++standalone_count;
        } else if (runtime == "jev_style" && lower_filename(name) == "readout_config.json") {
            has_readout_config = true;
        } else if (runtime == "stable_diffusion_cpp" &&
                   is_primary_image_artifact(name)) {
            ++standalone_count;
        } else if (runtime == "whisper_cpp" &&
                   is_primary_whisper_artifact(name)) {
            ++standalone_count;
        } else if (runtime == "ltx_video_cpp" && valid_artifact_path(name) && compatible_extension(name, runtime)) {
            bundle_keys.insert(ltx_artifact_key(name));
        } else if ((runtime == "sherpa_onnx" || runtime == "ace_step_cpp") &&
                   valid_artifact_path(name) &&
                   compatible_extension(name, runtime)) {
            bundle_keys.insert(artifact_key(name));
        }
    }
    if (runtime == "ltx_video_cpp") {
        const bool complete = bundle_keys.contains("diffusion_model") && bundle_keys.contains("embeddings_connectors") && bundle_keys.contains("vae") && bundle_keys.contains("audio_vae") && bundle_keys.contains("llm");
        if (!complete) return std::nullopt;
        return CatalogueCompatibility{bundle_keys.size(), "bundle"};
    }
    if (runtime == "ace_step_cpp") {
        if (bundle_keys.contains("text_encoder") &&
            bundle_keys.contains("dit") && bundle_keys.contains("vae")) {
            return CatalogueCompatibility{3, "bundle"};
        }
        return std::nullopt;
    }
    if (runtime == "sherpa_onnx") {
        const auto contains_all = [&bundle_keys](
                                      std::initializer_list<const char*> keys) {
            return std::all_of(keys.begin(), keys.end(),
                               [&bundle_keys](const char* key) {
                                   return bundle_keys.contains(key);
                               });
        };
        const bool complete_asr =
            contains_all({"encoder", "decoder", "joiner", "tokens"});
        const bool supertonic = bundle_keys.contains("duration_predictor") ||
            bundle_keys.contains("text_encoder") ||
            bundle_keys.contains("vector_estimator");
        const bool complete_tts = supertonic
            ? contains_all({"duration_predictor", "text_encoder",
                            "vector_estimator", "vocoder", "tts_json",
                            "unicode_indexer", "voice_style"})
            : contains_all({"model", "tokens"});
        const bool complete = modality == "audio_transcription"
            ? complete_asr : complete_tts;
        if (complete) {
            return CatalogueCompatibility{bundle_keys.size(), "bundle"};
        }
        return std::nullopt;
    }
    if (standalone_count == 0) return std::nullopt;
    if (runtime == "jev_style" && !has_readout_config) return std::nullopt;
    const std::string format = runtime == "stable_diffusion_cpp"
        ? "checkpoint" : runtime == "whisper_cpp" ? "whisper" : "GGUF";
    return CatalogueCompatibility{standalone_count, format};
}

std::string catalogue_license(const nlohmann::json& tags) {
    if (!tags.is_array()) return {};
    for (const auto& tag : tags) {
        if (!tag.is_string()) continue;
        const std::string value = tag.get<std::string>();
        if (lower(value).starts_with("license:")) return value.substr(8);
    }
    return {};
}

std::string infer_quantization(const std::string& filename) {
    const std::string name = lower(filename);
    for (const std::string& quantization : {
             "q2_k", "q3_k_s", "q3_k_m", "q3_k_l", "q4_0", "q4_1", "q4_k_s",
             "q4_k_m", "q5_0", "q5_1", "q5_k_s", "q5_k_m", "q6_k", "q8_0",
             "iq2_xxs", "iq2_xs", "iq3_xxs", "iq3_s", "iq4_xs", "f16", "bf16"}) {
        if (name.find(quantization) != std::string::npos) return quantization;
    }
    return "unknown";
}

bool is_ace_step_bundle(const std::string& name) {
    return name.rfind(ace_step_bundle_prefix, 0) == 0;
}

std::string ace_step_bundle_name(const std::string& dit_name) {
    return std::string(ace_step_bundle_prefix) + dit_name;
}

std::optional<std::string> ace_step_bundle_dit(const std::string& name) {
    if (!is_ace_step_bundle(name)) return std::nullopt;
    const std::string dit_name = name.substr(ace_step_bundle_prefix.size());
    if (!valid_artifact_path(dit_name) || artifact_key(dit_name) != "dit") {
        return std::nullopt;
    }
    return dit_name;
}

constexpr std::string_view jev_bundle_prefix = "__inferdeck_jev_bundle__:";
constexpr std::uint64_t max_unhashed_sidecar_bytes = 1024 * 1024;

bool is_jev_bundle(const std::string& name) {
    return name.rfind(jev_bundle_prefix, 0) == 0;
}

std::string jev_bundle_name(const std::string& gguf_name) {
    return std::string(jev_bundle_prefix) + gguf_name;
}

/// Returns the GGUF a Jev-Style bundle name selects, or nothing for any other name.
std::optional<std::string> jev_bundle_gguf(const std::string& name) {
    if (!is_jev_bundle(name)) return std::nullopt;
    const std::string gguf_name = name.substr(jev_bundle_prefix.size());
    if (!is_primary_llama_artifact(gguf_name)) return std::nullopt;
    return gguf_name;
}

/// True when a Jev-Style readout_config.json without a published SHA-256 may
/// still be installed: it is fetched at an immutable 40-hex commit and is small.
// ponytail: readout_config.json is a plain git file, so Hugging Face publishes no
// SHA-256 for it and the store checks only its size at a pinned commit. Ceiling:
// trusts the source to serve that commit; upgrade by checking the git blob SHA-1.
bool trusted_unhashed_sidecar(const std::string& revision, std::uint64_t size) {
    return revision.size() == 40 &&
           std::all_of(revision.begin(), revision.end(),
                       [](unsigned char c) { return std::isxdigit(c) != 0; }) &&
           size > 0 && size <= max_unhashed_sidecar_bytes;
}

bool trusted_unhashed_sidecar(const StoreFile& artifact) {
    return artifact.runtime == "jev_style" && artifact.artifact_key == "readout_config" &&
           artifact.sha256.empty() && trusted_unhashed_sidecar(artifact.revision, artifact.size);
}

/// True when a readout_config.json selects a layout the jev_style runtime can load.
/// Mirrors JevStyleBackend::read_readout_config in
/// libs/decision_runtime/src/jev_style_backend.cpp; keep the two in sync.
/// Reads with the type-checked catalogue_* helpers: a field of the wrong type counts
/// as missing, so a malformed config from the source is unsupported, never a throw.
bool jev_readout_supported(const nlohmann::json& config) {
    if (catalogue_string(config, "readout") != "verdict") return false;
    const std::string format = catalogue_string(config, "format");
    const std::string layout = catalogue_string(config, "template");
    if (format == "macjev-readout-v1") return layout == "macjev-render-v1";
    return format == "macjev-readout-v2" && layout == "macjev-render-v2-long-options" &&
           catalogue_string(config, "layout") == "sb" &&
           catalogue_integer(config, "block_size") == 2048 &&
           catalogue_integer(config, "total_context_limit") == 32768;
}

/// Reads a Jev-Style repository's readout_config.json at one revision and returns
/// why the jev_style runtime cannot load it, or an empty string when it can.
std::string jev_readout_problem(IModelStoreTransport& transport, const std::string& token,
                                const std::string& repo, const std::string& revision) {
    const auto config = transport.get_json(
        "https://huggingface.co/" + repo + "/resolve/" + encode(revision) +
            "/readout_config.json", token);
    if (!config) return "readout_config.json could not be read: " + config.error().message;
    if (!jev_readout_supported(*config)) {
        const auto limit = catalogue_integer(*config, "total_context_limit");
        return "unsupported decision layout \"" + catalogue_string(*config, "template") + "\"" +
               (limit > 0 ? " with a " + std::to_string(limit) + " token limit" : std::string{}) +
               "; InferDeck supports the Jev-Style 0.8B v3 and 2B v4 layouts";
    }
    return {};
}

/// Bundle installs record artifacts only; runtimes that load from gguf_path get it here.
void apply_bundle_paths(model::ModelInfo& info) {
    const auto gguf = info.artifacts.find("model");
    if (info.runtime == "jev_style" && info.gguf_path.empty() && gguf != info.artifacts.end()) {
        info.gguf_path = gguf->second;
    }
}

std::optional<std::string> preferred_ace_artifact(
    const nlohmann::json& files, const std::string_view artifact) {
    std::optional<std::string> selected;
    int selected_priority = 0;
    std::uint64_t selected_size = 0;
    for (const auto& file : files) {
        const std::string name = file.value("name", "");
        if (file.value("runtime", "") != "ace_step_cpp" ||
            artifact_key(name) != artifact || !valid_artifact_path(name) ||
            !file.value("compatible", false)) {
            continue;
        }
        const std::string normalized = lower(name);
        int priority = 1;
        if (artifact == "text_encoder" &&
            normalized.find("q8_0") != std::string::npos) {
            priority = 0;
        } else if (artifact == "vae" &&
                   normalized.find("bf16") != std::string::npos) {
            priority = 0;
        }
        const std::uint64_t size = file.value("size", std::uint64_t{0});
        if (!selected || priority < selected_priority ||
            (priority == selected_priority &&
             (size < selected_size ||
              (size == selected_size && name < *selected)))) {
            selected = name;
            selected_priority = priority;
            selected_size = size;
        }
    }
    return selected;
}

std::uint64_t local_file_size(const std::filesystem::path& path) {
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    return error ? 0 : size;
}

Result<void> replace_file(const std::filesystem::path& source,
                          const std::filesystem::path& destination) {
#ifdef _WIN32
    if (!MoveFileExA(source.string().c_str(), destination.string().c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return Err<void>(ErrorCode::IoError, "cannot finalize model artifact");
    }
#else
    std::error_code error;
    std::filesystem::rename(source, destination, error);
    if (error) return Err<void>(ErrorCode::IoError, error.message());
#endif
    return Ok();
}

Result<void> install_new_file(const std::filesystem::path& source,
                              const std::filesystem::path& destination) {
    std::error_code exists_error;
    if (std::filesystem::exists(destination, exists_error)) {
        return Err<void>(ErrorCode::AlreadyExists,
                         "quantized model artifact already exists");
    }
#ifdef _WIN32
    if (!MoveFileExW(source.c_str(), destination.c_str(),
                     MOVEFILE_WRITE_THROUGH)) {
        const DWORD code = GetLastError();
        return Err<void>(
            code == ERROR_ALREADY_EXISTS || code == ERROR_FILE_EXISTS
                ? ErrorCode::AlreadyExists : ErrorCode::IoError,
            code == ERROR_ALREADY_EXISTS || code == ERROR_FILE_EXISTS
                ? "quantized model artifact already exists"
                : "cannot finalize quantized model artifact");
    }
#else
    std::error_code error;
    std::filesystem::rename(source, destination, error);
    if (error) return Err<void>(ErrorCode::IoError, error.message());
#endif
    return Ok();
}

/// True when a failed rename needs a copy instead. Windows reports a folder on
/// another drive as access denied, so the drives are compared as well.
bool rename_needs_copy(const std::error_code& error,
                       const std::filesystem::path& source,
                       const std::filesystem::path& destination) {
    if (!error) return false;
#ifdef _WIN32
    if (error.category() == std::system_category() && error.value() == ERROR_NOT_SAME_DEVICE) return true;
    if (source.root_name() != destination.root_name()) return true;
#else
    (void)source;
    (void)destination;
#endif
    return error == std::errc::cross_device_link;
}

#ifdef _WIN32
struct FileHandle {
    HANDLE value;
    ~FileHandle() { close(); }
    void close() {
        if (value != INVALID_HANDLE_VALUE) CloseHandle(value);
        value = INVALID_HANDLE_VALUE;
    }
};

constexpr DWORD kCopyChunk = 4 * 1024 * 1024;
/// <summary>How much a copy writes between flushes, and so the most that a lost connection can leave unwritten.</summary>
constexpr std::uint64_t kFlushInterval = 64ULL * 1024 * 1024;

/// <summary>Adds up to limit bytes of input to hash, writing each chunk to output when there is one.
/// Output is flushed every kFlushInterval. Returns the bytes read.</summary>
Result<std::uint64_t> pump_handle(HANDLE input, HANDLE output,
                                  const std::filesystem::path& name,
                                  const std::shared_ptr<std::atomic<bool>>& cancelled,
                                  const std::function<void(std::uint64_t)>& progress,
                                  foundation::Sha256& hash,
                                  std::uint64_t limit = std::numeric_limits<std::uint64_t>::max()) {
    // VirtualAlloc memory is page aligned, which unbuffered reads require.
    const std::unique_ptr<void, void (*)(void*)> buffer(
        VirtualAlloc(nullptr, kCopyChunk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE),
        [](void* memory) { VirtualFree(memory, 0, MEM_RELEASE); });
    if (!buffer) return Err<std::uint64_t>(ErrorCode::Internal, "cannot allocate the copy buffer");
    std::uint64_t total = 0;
    while (total < limit) {
        if (cancelled && cancelled->load()) return Err<std::uint64_t>(ErrorCode::Cancelled, "cancelled");
        const DWORD wanted = static_cast<DWORD>(std::min<std::uint64_t>(kCopyChunk, limit - total));
        DWORD read = 0;
        if (!ReadFile(input, buffer.get(), wanted, &read, nullptr)) {
            return Err<std::uint64_t>(ErrorCode::IoError, "cannot read " + name.string() +
                                      " (Windows error " + std::to_string(GetLastError()) + ")");
        }
        if (read == 0) break;
        hash.update(buffer.get(), read);
        DWORD written = 0;
        if (output != INVALID_HANDLE_VALUE &&
            (!WriteFile(output, buffer.get(), read, &written, nullptr) || written != read ||
             ((total + read) % kFlushInterval == 0 && !FlushFileBuffers(output)))) {
            return Err<std::uint64_t>(ErrorCode::IoError, "cannot write the copy of " + name.string() +
                                      " (Windows error " + std::to_string(GetLastError()) + ")");
        }
        total += read;
        if (progress) progress(read);
        // A short read is the end; an unbuffered handle rejects a read from an unaligned offset.
        if (read < wanted) break;
    }
    return Ok(total);
}

/// <summary>SHA-256 of everything input still holds.</summary>
Result<std::string> hash_handle(HANDLE input, const std::filesystem::path& name,
                                const std::shared_ptr<std::atomic<bool>>& cancelled,
                                const std::function<void(std::uint64_t)>& progress) {
    foundation::Sha256 hash;
    const auto read = pump_handle(input, INVALID_HANDLE_VALUE, name, cancelled, progress, hash);
    if (!read) return Err<std::string>(read.error().code, read.error().message);
    return hash.finish();
}

bool seek_to(HANDLE file, std::uint64_t offset) {
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(offset);
    return SetFilePointerEx(file, position, nullptr, FILE_BEGIN) != 0;
}

/// <summary>Where a copy continues: the last whole chunk that fits, stepped back by what may not have been flushed.</summary>
std::uint64_t resume_offset(std::uint64_t size) {
    const std::uint64_t whole = size / kCopyChunk * kCopyChunk;
    return whole > kFlushInterval ? whole - kFlushInterval : 0;
}
#endif

/// <summary>SHA-256 read from the device, so a copy on a share is not answered by the local cache.</summary>
Result<std::string> hash_file_uncached(const std::filesystem::path& path,
                                       const std::shared_ptr<std::atomic<bool>>& cancelled,
                                       const std::function<void(std::uint64_t)>& progress) {
#ifdef _WIN32
    const FileHandle input{CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                       FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
    if (input.value == INVALID_HANDLE_VALUE) {
        return Err<std::string>(ErrorCode::IoError, "cannot open " + path.string());
    }
    return hash_handle(input.value, path, cancelled, progress);
#else
    (void)progress;
    return sha256_file(path, cancelled);
#endif
}

Result<void> create_confined_directory(
    const std::filesystem::path& canonical_root,
    const std::filesystem::path& directory) {
    std::error_code error;
    std::filesystem::create_directories(directory.parent_path(), error);
    const auto parent = std::filesystem::weakly_canonical(
        directory.parent_path(), error);
    if (error || !std::filesystem::is_directory(parent, error) ||
        !foundation::is_path_within(canonical_root, parent)) {
        return Err<void>(ErrorCode::InvalidArgument,
                         "quantization output parent escapes the model store");
    }
    if (!std::filesystem::create_directory(directory, error)) {
        return Err<void>(
            error ? ErrorCode::IoError : ErrorCode::AlreadyExists,
            error ? error.message() : "quantization output path already exists");
    }
    const auto resolved = std::filesystem::weakly_canonical(directory, error);
    if (error || !std::filesystem::is_directory(resolved, error) ||
        !foundation::is_path_within(canonical_root, resolved)) {
        std::error_code ignored;
        std::filesystem::remove(directory, ignored);
        return Err<void>(ErrorCode::InvalidArgument,
                         "quantization output path escapes the model store");
    }
    return Ok();
}

}

Result<std::string> copy_verified(const std::filesystem::path& source,
                                  const std::filesystem::path& destination,
                                  const std::string& expected_sha256,
                                  const std::shared_ptr<std::atomic<bool>>& cancelled,
                                  const std::function<void(std::uint64_t)>& progress,
                                  CopyResume resume,
                                  const std::function<void(std::uint64_t)>& resumed) {
#ifdef _WIN32
    auto partial = destination;
    partial += ".partial";
    std::error_code error;
    if (std::filesystem::exists(destination, error)) {
        return Err<std::string>(ErrorCode::AlreadyExists, "destination already exists: " + destination.string());
    }
    const bool keep = resume != CopyResume::None;
    const auto remove_partial = [&partial] {
        std::error_code ignored;
        std::filesystem::remove(partial, ignored);
    };
    // A resumable copy keeps its partial when something fails, so the next attempt continues from it.
    const auto fail = [&](ErrorCode code, const std::string& message) {
        if (!keep) remove_partial();
        return Err<std::string>(code, message);
    };
    // A prefix read back from the partial proves nothing without a hash to compare the result with.
    bool from_zero = !keep || (resume == CopyResume::FromPartial && expected_sha256.empty());
    while (true) {
        FileHandle input{CreateFileW(source.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                     FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
        LARGE_INTEGER source_size{};
        if (input.value == INVALID_HANDLE_VALUE || !GetFileSizeEx(input.value, &source_size)) {
            return Err<std::string>(ErrorCode::IoError, "cannot open " + source.string());
        }
        // Not written through: many NAS drives then commit every write to disk, which takes about a second each.
        // The regular flush keeps a cancel or shutdown from waiting for gigabytes of cached data.
        FileHandle output{CreateFileW(partial.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                      from_zero ? CREATE_ALWAYS : OPEN_ALWAYS,
                                      FILE_ATTRIBUTE_NORMAL, nullptr)};
        LARGE_INTEGER partial_size{};
        if (output.value == INVALID_HANDLE_VALUE || !GetFileSizeEx(output.value, &partial_size)) {
            return Err<std::string>(ErrorCode::IoError, "cannot create " + partial.string());
        }
        const std::uint64_t offset = from_zero ? 0 : resume_offset(std::min(
            static_cast<std::uint64_t>(partial_size.QuadPart), static_cast<std::uint64_t>(source_size.QuadPart)));
        if (!seek_to(output.value, offset) || !SetEndOfFile(output.value)) {
            return fail(ErrorCode::IoError, "cannot continue " + partial.string());
        }
        foundation::Sha256 hash;
        if (offset > 0) {
            if (resumed) resumed(offset);
            // Only the local side is read again: the source on the way out, the partial on the way back.
            const bool from_partial = resume == CopyResume::FromPartial;
            const HANDLE local = from_partial ? output.value : input.value;
            if (from_partial && !seek_to(local, 0)) return fail(ErrorCode::IoError, "cannot read " + partial.string());
            const auto prefix = pump_handle(local, INVALID_HANDLE_VALUE, from_partial ? partial : source,
                                            cancelled, {}, hash, offset);
            if (!prefix) return fail(prefix.error().code, prefix.error().message);
            if (*prefix != offset || !seek_to(input.value, offset) || !seek_to(output.value, offset)) {
                return fail(ErrorCode::IoError, "cannot continue " + partial.string());
            }
        }
        const auto written = pump_handle(input.value, output.value, source, cancelled, progress, hash);
        const bool flushed = written && FlushFileBuffers(output.value);
        output.close();
        if (!written) return fail(written.error().code, written.error().message);
        if (!flushed) return fail(ErrorCode::IoError, "cannot finish writing " + partial.string());
        const auto digest = hash.finish();
        if (!digest) return fail(digest.error().code, digest.error().message);
        const std::string copied = *digest;
        std::string mismatch;
        if (!expected_sha256.empty() && copied != expected_sha256) {
            mismatch = "checksum mismatch, the stored file is damaged: " + source.string();
        } else {
            const auto stored = hash_file_uncached(partial, cancelled, progress);
            if (!stored) return fail(stored.error().code, stored.error().message);
            if (*stored != copied) mismatch = "copy checksum mismatch for " + source.string();
        }
        if (!mismatch.empty()) {
            remove_partial();
            // The resumed part may be what is wrong, so the file is copied once more from the start.
            if (offset == 0) return Err<std::string>(ErrorCode::ParseError, mismatch);
            from_zero = true;
            continue;
        }
        if (!MoveFileExW(partial.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) {
            return fail(ErrorCode::IoError, "cannot finalize " + destination.string());
        }
        return Ok(copied);
    }
#else
    (void)source;
    (void)destination;
    (void)expected_sha256;
    (void)cancelled;
    (void)progress;
    (void)resume;
    (void)resumed;
    return Err<std::string>(ErrorCode::Unavailable, "verified copies require the Windows build");
#endif
}

Result<void> move_artifact_by_copy(const std::filesystem::path& source,
                                   const std::filesystem::path& destination) {
    auto partial = destination;
    partial += ".partial";
    std::error_code error;
    if (std::filesystem::exists(destination, error) || error) {
        return Err<void>(error ? ErrorCode::IoError : ErrorCode::AlreadyExists,
                         error ? error.message()
                               : "archive destination already exists: " + destination.string());
    }
    // Left by a copy that was interrupted; its source is still complete.
    std::filesystem::remove_all(partial, error);
    if (error) return Err<void>(ErrorCode::IoError, "cannot clear an unfinished archive copy: " + error.message());
    const auto discard_copy = [&partial](const std::string& message) {
        std::error_code ignored;
        std::filesystem::remove_all(partial, ignored);
        return Err<void>(ErrorCode::IoError, message);
    };
    if (std::filesystem::is_directory(source, error)) {
        std::filesystem::create_directory(partial, error);
        if (error) return discard_copy("cannot copy the model to the archive drive: " + error.message());
        std::filesystem::recursive_directory_iterator iterator(source, error);
        const std::filesystem::recursive_directory_iterator end;
        for (; !error && iterator != end; iterator.increment(error)) {
            const auto target = partial / iterator->path().lexically_relative(source);
            const auto type = iterator->symlink_status(error).type();
            if (error) break;
            if (type != std::filesystem::file_type::directory && type != std::filesystem::file_type::regular) {
                return discard_copy("model folder contains a link and cannot be archived to another drive");
            }
            if (type == std::filesystem::file_type::directory) {
                std::filesystem::create_directories(target, error);
                continue;
            }
            const auto copied = copy_verified(iterator->path(), target);
            if (!copied) return discard_copy(copied.error().message);
        }
        if (error) return discard_copy("cannot copy the model to the archive drive: " + error.message());
        std::filesystem::rename(partial, destination, error);
        if (error) return discard_copy("cannot finalize the archive copy: " + error.message());
    } else {
        const auto copied = copy_verified(source, destination);
        if (!copied) return Err<void>(copied.error().code, copied.error().message);
    }
    std::filesystem::remove_all(source, error);
    if (error) {
        // The archive is complete, so a locked source file only costs disk space.
        foundation::LOG_WARN("model_archive_source_not_removed", "path={} error={}",
                             source.string(), error.message());
    }
    return Ok();
}

Result<void> move_artifact(const std::filesystem::path& source,
                           const std::filesystem::path& destination) {
    std::error_code error;
    std::filesystem::rename(source, destination, error);
    if (rename_needs_copy(error, source, destination)) return move_artifact_by_copy(source, destination);
    if (error) return Err<void>(ErrorCode::IoError, error.message());
    return Ok();
}

nlohmann::json to_json(const StoreDownload& download) {
    return {
        {"id", download.id}, {"repo", download.file.repo},
        {"revision", download.file.revision}, {"filename", download.file.name},
        {"modelName", download.model_name}, {"runtime", download.file.runtime},
        {"modality", download.file.modality}, {"state", download.state},
        {"error", download.error}, {"bytesDownloaded", download.bytes_downloaded},
        {"bytesTotal", download.bytes_total}, {"installedPath", download.installed_path},
        {"artifactCount", download.artifacts.empty() ? 1 : download.artifacts.size()},
        {"bundle", download.bundle ? download.bundle->id : std::string{}}
    };
}

nlohmann::json to_json(const StoreQuantization& quantization) {
    return {
        {"id", quantization.id},
        {"sourceModel", quantization.source_model},
        {"outputModel", quantization.output_model},
        {"quantization", quantization.quantization},
        {"threads", quantization.threads},
        {"state", quantization.state},
        {"error", quantization.error},
        {"outputPath", quantization.state == "installed"
                           ? quantization.output_path : std::string{}},
        {"outputSize", quantization.output_size},
        {"outputSha256", quantization.output_sha256},
        {"cancellable", false}
    };
}

ModelStore::ModelStore(std::filesystem::path root, std::filesystem::path archive_root,
                       std::string token,
                       model::BackendCoordinator& coordinator,
                       std::unique_ptr<IModelStoreTransport> transport,
                       std::unique_ptr<IModelQuantizer> quantizer,
                       std::atomic<ComputeResource>* maintenance_resource)
    : root_(std::move(root)), archive_root_(std::move(archive_root)),
      token_(std::move(token)), coordinator_(coordinator),
      transport_(transport ? std::move(transport) : make_native_model_store_transport()),
      quantizer_(quantizer ? std::move(quantizer) : make_native_model_quantizer()),
      maintenance_resource_(maintenance_resource) {
    std::filesystem::create_directories(root_);
    std::error_code archive_error;
    std::filesystem::create_directories(archive_root_, archive_error);
    if (archive_error) {
        foundation::LOG_WARN("model_archive_unavailable", "path={} error={}",
                             archive_root_.string(), archive_error.message());
    }
    load_ledger();
    load_manifest();
    load_queue();
}

ModelStore::ModelStore(std::filesystem::path root, std::string token,
                       model::BackendCoordinator& coordinator,
                       std::unique_ptr<IModelStoreTransport> transport,
                       std::unique_ptr<IModelQuantizer> quantizer,
                       std::atomic<ComputeResource>* maintenance_resource)
    : ModelStore(root, root.parent_path() / "archive", std::move(token),
                 coordinator, std::move(transport), std::move(quantizer),
                 maintenance_resource) {}

ModelStore::~ModelStore() {
    std::vector<std::thread> workers;
    {
        std::lock_guard lock(mutex_);
        for (auto& [_, cancel] : cancellations_) cancel->store(true);
        for (auto& [_, worker] : workers_) workers.push_back(std::move(worker));
        stopping_ = true;
        // Only cancelled is set, so each transfer stays in the saved queue with its partial copy.
        for (auto& transfer : transfers_) transfer.cancelled->store(true);
        transfer_ready_.notify_all();
    }
    if (transfer_worker_.joinable()) transfer_worker_.join();
    for (auto& worker : workers) if (worker.joinable()) worker.join();
    release_quantization_resource();
}

void ModelStore::release_quantization_resource() noexcept {
    if (!quantization_resource_reserved_.exchange(
            false, std::memory_order_acq_rel)) {
        return;
    }
    if (!maintenance_resource_) return;
    ComputeResource expected = ComputeResource::Cpu;
    (void)maintenance_resource_->compare_exchange_strong(
        expected, ComputeResource::None);
}

#include "model_store_discovery.ipp"

#include "model_store_downloads.ipp"

#include "model_store_bundles.ipp"

#include "model_store_quantization.ipp"

#include "model_store_library.ipp"

#include "model_store_nas.ipp"

#include "model_store_offload.ipp"

#include "model_store_transport.ipp"

}
