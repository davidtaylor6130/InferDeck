#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "chat.h"
#include "foundation/logging.hpp"
#include "ggml-backend.h"
#include "gguf.h"
#include "llama.h"
#include "model/fixed_backend.hpp"
#include "model/gpu_device.hpp"
#include "model/imodel.hpp"
#include "foundation/voice_file.hpp"
#include "mtmd-helper.h"
#include "mtmd.h"
#include "speech_audio.hpp"
#include "speech_text.hpp"

namespace inferdeck::native_runtimes {

namespace {

using foundation::Err;
using foundation::ErrorCode;
using foundation::Ok;
using foundation::Result;

constexpr int kContextTokens = 2048;
constexpr std::size_t kPieceBytes = 400;
constexpr std::size_t kMinPieceBytes = 40;
/// Frames after which llama.cpp's ZONOS3 pipeline stops as if the text had ended.
constexpr std::size_t kMaxFrames = 2000;
/// One byte of spelled-out text takes about one frame, so this leaves room below kMaxFrames.
constexpr double kMaxPromptBytes = 1200.0;
constexpr const char* kVoiceSlot = "voice.configured";

struct GgufDeleter
{
    void operator()(gguf_context* value) const { gguf_free(value); }
};
struct GgmlDeleter
{
    void operator()(ggml_context* value) const { ggml_free(value); }
};

/// <summary>Reads single F32 tensors and metadata from a GGUF without loading the rest.</summary>
class GgufFile
{
public:
    explicit GgufFile(const std::string& path) : stream_(path, std::ios::binary)
    {
        ggml_context* tensors = nullptr;
        meta_.reset(gguf_init_from_file(path.c_str(), {true, &tensors}));
        tensors_.reset(tensors);
    }

    bool valid() const { return meta_ && tensors_ && stream_.good(); }

    std::vector<float> tensor(const std::string& name)
    {
        const int64_t index = gguf_find_tensor(meta_.get(), name.c_str());
        const ggml_tensor* info = ggml_get_tensor(tensors_.get(), name.c_str());
        if (index < 0 || !info || info->type != GGML_TYPE_F32) return {};
        std::vector<float> values(static_cast<std::size_t>(ggml_nelements(info)));
        stream_.seekg(static_cast<std::streamoff>(gguf_get_data_offset(meta_.get()) +
                                                  gguf_get_tensor_offset(meta_.get(), index)));
        stream_.read(reinterpret_cast<char*>(values.data()),
                     static_cast<std::streamsize>(values.size() * sizeof(float)));
        return stream_ ? values : std::vector<float>{};
    }

    std::vector<std::string> strings(const char* key) const
    {
        const int64_t id = gguf_find_key(meta_.get(), key);
        if (id < 0 || gguf_get_kv_type(meta_.get(), id) != GGUF_TYPE_ARRAY ||
            gguf_get_arr_type(meta_.get(), id) != GGUF_TYPE_STRING)
        {
            return {};
        }
        std::vector<std::string> values(gguf_get_arr_n(meta_.get(), id));
        for (std::size_t index = 0; index < values.size(); ++index)
        {
            values[index] = gguf_get_arr_str(meta_.get(), id, index);
        }
        return values;
    }

    std::vector<std::int32_t> integers(const char* key) const
    {
        const int64_t id = gguf_find_key(meta_.get(), key);
        if (id < 0 || gguf_get_kv_type(meta_.get(), id) != GGUF_TYPE_ARRAY ||
            gguf_get_arr_type(meta_.get(), id) != GGUF_TYPE_INT32)
        {
            return {};
        }
        const auto* data = static_cast<const std::int32_t*>(gguf_get_arr_data(meta_.get(), id));
        return {data, data + gguf_get_arr_n(meta_.get(), id)};
    }

private:
    std::unique_ptr<gguf_context, GgufDeleter> meta_;
    std::unique_ptr<ggml_context, GgmlDeleter> tensors_;
    std::ifstream stream_;
};

std::string artifact(const model::ModelInfo& info, const std::string& key)
{
    const auto found = info.artifacts.find(key);
    return found == info.artifacts.end() ? std::string{} : found->second;
}

template <typename Number>
std::optional<Number> number(std::string_view text)
{
    Number value{};
#ifndef __cpp_lib_to_chars
    // Apple's libc++ parses only integers with from_chars.
    if constexpr (std::is_floating_point_v<Number>)
    {
        const std::string copy(text);
        if (copy.empty() || copy.find_first_not_of("0123456789.eE-") != std::string::npos) return std::nullopt;
        char* last = nullptr;
        value = std::strtof(copy.c_str(), &last);
        if (*last != '\0') return std::nullopt;
        return value;
    }
    else
#endif
    {
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc{} || end != text.data() + text.size()) return std::nullopt;
        return value;
    }
}

/// <summary>Parses "pitch.pitch_range=1.0,mood.valence=1.5" from the model's artifacts.</summary>
Result<std::map<std::string, float>> parse_controls(const std::string& text)
{
    std::map<std::string, float> controls;
    std::string_view rest = text;
    while (!rest.empty())
    {
        const std::size_t comma = rest.find(',');
        const std::string_view item = rest.substr(0, comma);
        rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
        const std::size_t equals = item.find('=');
        const auto dose = equals == std::string_view::npos ? std::nullopt : number<float>(item.substr(equals + 1));
        if (!dose || !std::isfinite(*dose))
        {
            return Err<std::map<std::string, float>>(
                ErrorCode::InvalidArgument, "zonos3 controls must look like set.name=dose: " + std::string(item));
        }
        controls[std::string(item.substr(0, equals))] = *dose;
    }
    return Ok(std::move(controls));
}

/// <summary>Reads a one-dimensional little-endian float32 .npy file.</summary>
std::vector<float> read_npy(const std::string& path)
{
    std::ifstream stream(path, std::ios::binary);
    std::array<char, 10> preamble{};
    if (!stream.read(preamble.data(), preamble.size()) || std::memcmp(preamble.data(), "\x93NUMPY\x01", 7) != 0)
    {
        return {};
    }
    const std::size_t length = static_cast<unsigned char>(preamble[8]) |
        static_cast<std::size_t>(static_cast<unsigned char>(preamble[9])) << 8;
    std::string header(length, '\0');
    if (!stream.read(header.data(), static_cast<std::streamsize>(length)) ||
        header.find("'<f4'") == std::string::npos)
    {
        return {};
    }
    std::vector<float> values;
    for (float value = 0; stream.read(reinterpret_cast<char*>(&value), sizeof(value));) values.push_back(value);
    return values;
}

model::ModelInfo speech_info(model::ModelInfo info)
{
    info.runtime = "zonos3";
    info.modality = "audio_speech";
    info.capabilities = {"audio_speech"};
    info.n_slots = 1;
    info.min_slots = 1;
    return info;
}

/// <summary>
/// Adds the configured steering delta to one residual source while frames are
/// generated. ggml calls evaluate through llama_context_params::cb_eval.
/// </summary>
struct Steering
{
    std::string node;
    std::vector<float> delta;
    std::vector<float> scratch;
    bool active{false};
    std::size_t applied{0};

    static bool evaluate(ggml_tensor* tensor, bool ask, void* data)
    {
        auto& self = *static_cast<Steering*>(data);
        const bool match = self.active && !self.delta.empty() && self.node == tensor->name;
        if (ask) return match;
        if (match && tensor->type == GGML_TYPE_F32 &&
            ggml_nelements(tensor) == static_cast<int64_t>(self.delta.size()))
        {
            self.scratch.resize(self.delta.size());
            ggml_backend_tensor_get(tensor, self.scratch.data(), 0, ggml_nbytes(tensor));
            for (std::size_t index = 0; index < self.delta.size(); ++index) self.scratch[index] += self.delta[index];
            ggml_backend_tensor_set(tensor, self.scratch.data(), 0, ggml_nbytes(tensor));
            ++self.applied;
        }
        return true;
    }
};

/// <summary>
/// ZONOS3-Mini speech through the bundled llama.cpp and mtmd. The voice, its
/// steering controls, the language and the seed come from the model's artifacts.
/// </summary>
class Zonos3Backend final : public model::FixedBackend, public model::ISpeechBackend
{
public:
    explicit Zonos3Backend(model::ModelInfo info)
        : FixedBackend(speech_info(std::move(info))), voice_(artifact(info_, "voice"))
    {
    }

    ~Zonos3Backend() override { release(); }

    bool execution_healthy() const override { return healthy_.load(); }

    /// <summary>The warm-up allocates everything, so measured use already includes this model.</summary>
    bool live_vram_accounting_complete() const override { return true; }

    Result<void> load() override
    {
        std::lock_guard lock(synthesis_mutex_);
        set_loaded(false);
        release();
        auto loaded = load_locked();
        if (loaded) loaded = warm_up_locked();
        if (!loaded)
        {
            release();
            return loaded;
        }
        healthy_.store(true);
        set_loaded(true);
        return Ok();
    }

    Result<void> unload() override
    {
        std::lock_guard lock(synthesis_mutex_);
        set_loaded(false);
        release();
        return Ok();
    }

    Result<void> validate_speech_request(const model::SpeechRequest& request) override
    {
        if (request.format != "mp3" && request.format != "pcm" && request.format != "wav")
        {
            return Err<void>(ErrorCode::InvalidArgument, "zonos3 supports mp3, wav, and pcm responses");
        }
        if (!configured_voice(request.voice))
        {
            const auto stored = stored_row(request.voice);
            if (!stored) return Err<void>(stored.error().code, stored.error().message);
        }
        if (!std::isfinite(request.speed) || request.speed < 0.25f || request.speed > 4.0f)
        {
            return Err<void>(ErrorCode::InvalidArgument, "speech speed must be finite and between 0.25 and 4");
        }
        const bool speakable = std::ranges::any_of(request.input, [](unsigned char value)
        {
            return std::isalnum(value) || value >= 0x80;
        });
        if (!speakable) return Err<void>(ErrorCode::InvalidArgument, "input has no speakable text");
        return Ok();
    }

    Result<model::AudioResult> synthesize(
        int, const model::SpeechRequest& request,
        const std::function<bool(const std::byte*, std::size_t)>& stream) override
    {
        auto valid = validate_speech_request(request);
        if (!valid) return Err<model::AudioResult>(valid.error().code, valid.error().message);
        std::lock_guard lock(synthesis_mutex_);
        if (!generator_.valid()) return Err<model::AudioResult>(ErrorCode::NotLoaded, "speech model is not loaded");
        try
        {
            auto result = synthesize_locked(request, stream);
            steering_.active = false;
            return result;
        }
        catch (const std::exception& error)
        {
            steering_.active = false;
            healthy_.store(false);
            return Err<model::AudioResult>(ErrorCode::Internal, std::string("zonos3 generation failed: ") + error.what());
        }
    }

private:
    /// <summary>True for the configured voice's own name, "default" and the OpenAI voice names.</summary>
    bool configured_voice(const std::string& voice) const
    {
        const auto same = [&voice](std::string_view name)
        {
            return std::ranges::equal(voice, name, [](unsigned char left, unsigned char right)
            {
                return std::tolower(left) == std::tolower(right);
            });
        };
        return same(voice_) || same("default") || openai_voice_index(voice).has_value();
    }

    /// <summary>The speaker row of an enrolled voice; any unknown name is an invalid argument.</summary>
    Result<std::vector<float>> stored_row(const std::string& voice) const
    {
        const std::string directory = artifact(info_, "voices");
        if (!directory.empty() && foundation::is_voice_id(voice))
        {
            auto row = foundation::read_voice_row(directory, voice);
            if (row || row.error().code != ErrorCode::NotFound) return row;
        }
        return Err<std::vector<float>>(ErrorCode::InvalidArgument,
            "voice must be " + voice_ + (directory.empty() ? "" : " or a stored voice ID"));
    }

    Result<void> load_locked()
    {
        const auto invalid = [](const std::string& message) { return Err<void>(ErrorCode::InvalidArgument, message); };
        const std::string backbone = artifact(info_, "model");
        const std::string projector = artifact(info_, "projector");
        if (voice_.empty() || backbone.empty() || projector.empty())
        {
            return invalid("zonos3 needs voice, model and projector artifacts");
        }
        language_ = artifact(info_, "language");
        const std::string seed = artifact(info_, "seed");
        const auto parsed_seed = seed.empty() ? std::optional<std::uint32_t>{7} : number<std::uint32_t>(seed);
        if (!parsed_seed) return invalid("zonos3 seed must be an unsigned integer");
        seed_ = *parsed_seed;
        auto speaker = configure_speaker(projector);
        if (!speaker) return speaker;

        llama_model_params model_params = llama_model_default_params();
        model_params.n_gpu_layers = info_.vram_required_mb > 0 ? 999 : 0;
        std::array<ggml_backend_dev_t, 2> devices{};
        if (info_.vram_required_mb > 0)
        {
            const auto device = model::find_gpu(info_.device);
            if (!device) return Err<void>(device.error().code, device.error().message);
            devices[0] = *device;
        }
        // An empty list keeps a CPU model off every card; a null one would open them all.
        if (devices[0] || info_.vram_required_mb <= 0) model_params.devices = devices.data();
        model_.reset(llama_model_load_from_file(backbone.c_str(), model_params));
        if (!model_) return Err<void>(ErrorCode::Unavailable, "zonos3 failed to load the backbone: " + backbone);
        if (llama_model_n_embd(model_.get()) != static_cast<int>(speaker_row_.size()) ||
            (!steering_.delta.empty() && steering_.delta.size() != speaker_row_.size()))
        {
            return invalid("zonos3 projector or steering file does not match the backbone");
        }
        llama_context_params context_params = llama_context_default_params();
        context_params.n_ctx = kContextTokens;
        context_params.n_batch = 512;
        context_params.n_ubatch = 512;
        context_params.n_seq_max = 1;
        context_params.embeddings = true;
        context_params.cb_eval = Steering::evaluate;
        context_params.cb_eval_user_data = &steering_;
        context_.reset(llama_init_from_model(model_.get(), context_params));
        if (!context_) return Err<void>(ErrorCode::Unavailable, "zonos3 failed to create its context");

        mtmd_context_params projector_params = mtmd_context_params_default();
        projector_params.use_gpu = info_.vram_required_mb > 0;
        projector_params.device = devices[0];
        projector_.reset(mtmd_init_from_file(projector.c_str(), model_.get(), projector_params));
        if (!projector_) return Err<void>(ErrorCode::Unavailable, "zonos3 failed to load the projector: " + projector);
        if (mtmd_gen_audio_get_info(projector_.get()).type != MTMD_GEN_AUDIO_TYPE_ZONOS3)
        {
            return invalid("projector is not a ZONOS3 audio decoder");
        }
        templates_ = common_chat_templates_init(model_.get(), "");
        generator_.init(context_.get(), projector_.get());
        if (!generator_.valid()) return Err<void>(ErrorCode::Unavailable, "zonos3 pipeline is unavailable");
        return Ok();
    }

    /// <summary>
    /// Speaks once and discards it, then evaluates prompts of other sizes. ggml
    /// compiles separate shaders for each small batch size, so a request would
    /// otherwise wait seconds for them. A broken setup also fails here, at load.
    /// </summary>
    Result<void> warm_up_locked()
    {
        model::SpeechRequest request;
        request.input = "one";
        request.voice = voice_;
        request.format = "pcm";
        try
        {
            auto spoken = synthesize_locked(request, {});
            steering_.active = false;
            if (!spoken) return Err<void>(spoken.error().code, spoken.error().message);
            const auto bitmap = speaker_bitmap(speaker_row_);
            for (const int words : {2, 3, 4, 5, 12, 32, 90})
            {
                std::string text = "one";
                for (int word = 1; word < words; ++word) text += " one";
                const std::string prompt = common_chat_get_tts_prompt(templates_.get(), text, language_, "", {});
                mtmd_helper_gen_audio_inp input = mtmd_helper_gen_audio_inp_default();
                input.prompt = prompt.c_str();
                input.prompt_len = prompt.size();
                input.speaker_ref = bitmap.get();
                int32_t remaining = generator_.set_input(&input) == 0 ? 1 : -1;
                while (remaining > 0) remaining = generator_.step_prompt(512);
                if (remaining < 0) return Err<void>(ErrorCode::Unavailable, "zonos3 warm-up prompt failed");
            }
            return Ok();
        }
        catch (const std::exception& error)
        {
            steering_.active = false;
            return Err<void>(ErrorCode::Internal, std::string("zonos3 warm-up failed: ") + error.what());
        }
    }

    /// <summary>
    /// Resolves the controls as the reference does: speaker-space directions move
    /// the embedding at constant length before projection; hidden directions sum
    /// into one residual source, which must be an attention output.
    /// </summary>
    Result<void> configure_speaker(const std::string& projector)
    {
        const auto invalid = [](const std::string& message) { return Err<void>(ErrorCode::InvalidArgument, message); };
        auto controls = parse_controls(artifact(info_, "controls"));
        if (!controls) return Err<void>(controls.error().code, controls.error().message);
        std::vector<float> speaker = read_npy(artifact(info_, "speaker_embedding"));
        if (speaker.empty()) return invalid("zonos3 speaker_embedding is not a float32 .npy file");

        steering_ = {};
        if (!controls->empty())
        {
            GgufFile file(artifact(info_, "steering"));
            if (!file.valid()) return invalid("zonos3 steering file is unreadable");
            const auto ids = file.strings("zonos3_steer.direction.ids");
            const auto sets = file.strings("zonos3_steer.set.names");
            const auto sources = file.integers("zonos3_steer.set.sources");
            std::vector<float> moved = speaker;
            int hidden_source = -1;
            for (const auto& [id, dose] : *controls)
            {
                const auto direction = std::ranges::find(ids, id);
                const auto set = std::ranges::find(sets, id.substr(0, id.find('.')));
                const auto set_index = static_cast<std::size_t>(set - sets.begin());
                if (direction == ids.end() || set == sets.end() || set_index >= sources.size())
                {
                    return invalid("unknown zonos3 control: " + id);
                }
                const auto vector = file.tensor("steer.dir." + std::to_string(direction - ids.begin()));
                const int source = sources[set_index];
                std::vector<float>& target = source < 0 ? moved : steering_.delta;
                if (source >= 0)
                {
                    if (source % 2 == 0 || (hidden_source >= 0 && hidden_source != source))
                    {
                        return invalid("zonos3 control uses an unsupported steering source: " + id);
                    }
                    hidden_source = source;
                    if (target.empty()) target.resize(vector.size());
                }
                if (vector.empty() || vector.size() != target.size())
                {
                    return invalid("zonos3 control has the wrong size: " + id);
                }
                for (std::size_t index = 0; index < vector.size(); ++index) target[index] += dose * vector[index];
            }
            const auto length = [](const std::vector<float>& values)
            {
                double sum = 0;
                for (const float value : values) sum += static_cast<double>(value) * value;
                return std::sqrt(sum);
            };
            const auto scale = static_cast<float>(length(speaker) / std::max(length(moved), 1e-8));
            for (std::size_t index = 0; index < speaker.size(); ++index) speaker[index] = moved[index] * scale;
            if (hidden_source >= 0) steering_.node = "attn_out-" + std::to_string((hidden_source - 1) / 2);
        }

        GgufFile file(projector);
        if (!file.valid()) return invalid("zonos3 projector is unreadable");
        const auto weight = file.tensor("a.spk.proj.weight");
        speaker_row_ = file.tensor("a.spk.proj.bias");
        if (speaker_row_.empty() || weight.size() != speaker_row_.size() * speaker.size() ||
            file.tensor(kVoiceSlot).size() != speaker_row_.size())
        {
            return invalid("zonos3 projector was not prepared by scripts/pack-zonos3-projector.mjs");
        }
        for (std::size_t row = 0; row < speaker_row_.size(); ++row)
        {
            for (std::size_t column = 0; column < speaker.size(); ++column)
            {
                speaker_row_[row] += weight[row * speaker.size() + column] * speaker[column];
            }
        }
        return Ok();
    }

    /// <summary>A voice bitmap this backend owns, holding the given speaker row.</summary>
    mtmd::bitmap_ptr speaker_bitmap(const std::vector<float>& row) const
    {
        mtmd::bitmap_ptr bitmap(mtmd_gen_audio_get_voice(projector_.get(), std::strchr(kVoiceSlot, '.') + 1));
        const std::size_t bytes = row.size() * sizeof(float);
        if (!bitmap || mtmd_bitmap_get_n_bytes(bitmap.get()) != bytes) return {};
        std::memcpy(const_cast<unsigned char*>(mtmd_bitmap_get_data(bitmap.get())), row.data(), bytes);
        return bitmap;
    }

    Result<model::AudioResult> synthesize_locked(
        const model::SpeechRequest& request,
        const std::function<bool(const std::byte*, std::size_t)>& stream)
    {
        const auto fail = [](ErrorCode code, const std::string& message)
        {
            return Err<model::AudioResult>(code, message);
        };
        const auto started = std::chrono::steady_clock::now();
        const int sample_rate = mtmd_gen_audio_get_info(projector_.get()).sample_rate;
        const bool mp3 = request.format == "mp3";
        const bool wav = request.format == "wav";
        std::optional<speech_audio::Mp3Encoder> encoder;
        if (mp3) encoder.emplace(sample_rate);
        model::AudioResult result;
        std::size_t samples = 0;
        double first_audio_ms = 0;
        const auto deliver = [&](std::vector<std::byte> bytes)
        {
            if (wav || !stream) result.bytes.insert(result.bytes.end(), bytes.begin(), bytes.end());
            return !stream || stream(wav ? nullptr : bytes.data(), wav ? 0 : bytes.size());
        };

        const bool configured = configured_voice(request.voice);
        std::vector<float> cloned_row;
        if (!configured)
        {
            auto stored = stored_row(request.voice);
            if (!stored) return fail(stored.error().code, stored.error().message);
            cloned_row = std::move(*stored);
            if (cloned_row.size() != speaker_row_.size())
            {
                return fail(ErrorCode::InvalidArgument, "stored voice does not match this model");
            }
        }
        const auto bitmap = speaker_bitmap(configured ? speaker_row_ : cloned_row);
        if (!bitmap) return fail(ErrorCode::Internal, "zonos3 voice slot is missing");
        const bool english = language_.starts_with("en");
        std::vector<std::string> pieces = split_speech_text(request.input, kPieceBytes);
        std::ranges::reverse(pieces);
        while (!pieces.empty())
        {
            const std::string piece = std::move(pieces.back());
            pieces.pop_back();
            const std::string prompt = common_chat_get_tts_prompt(
                templates_.get(), english ? spell_english_amounts(piece) : piece, language_, "", {});
            if (prompt.empty()) continue;
            if (prompt.size() / std::min(request.speed, 1.0f) > kMaxPromptBytes && piece.size() > kMinPieceBytes)
            {
                std::vector<std::string> parts = split_speech_text(piece, piece.size() / 2);
                std::ranges::move(parts.rbegin(), parts.rend(), std::back_inserter(pieces));
                continue;
            }
            mtmd_helper_gen_audio_inp input = mtmd_helper_gen_audio_inp_default();
            input.stream = true;
            input.prompt = prompt.c_str();
            input.prompt_len = prompt.size();
            input.speaker_ref = bitmap.get();
            input.seed = seed_;
            input.speed = request.speed;
            input.out_type = MTMD_HELPER_GEN_AUDIO_OUTTYPE_PCM;
            steering_.active = false;
            steering_.applied = 0;
            if (generator_.set_input(&input) != 0) return fail(ErrorCode::Internal, "zonos3 rejected the text");
            int32_t remaining = 0;
            do
            {
                remaining = generator_.step_prompt(512);
                if (remaining < 0) return fail(ErrorCode::Internal, "zonos3 prompt evaluation failed");
                if (stream && !stream(nullptr, 0)) return fail(ErrorCode::Cancelled, "speech generation cancelled");
            } while (remaining > 0);

            // The configured controls are tuned for the configured voice only.
            steering_.active = configured;
            const std::size_t budget = 150 + static_cast<std::size_t>(3.0 * prompt.size() / std::min(request.speed, 1.0f));
            const std::size_t samples_before = samples;
            bool stopped = false;
            for (std::size_t frame = 0; !stopped; ++frame)
            {
                if (frame >= budget) return fail(ErrorCode::Internal, "zonos3 did not finish speaking the text");
                const float* state = nullptr;
                if (generator_.step_gen(0, nullptr, &state, &stopped) != 0 || (stopped && generator_.flush() != 0))
                {
                    healthy_.store(false);
                    return fail(ErrorCode::Internal, "zonos3 audio generation failed");
                }
                if (stopped && (frame + 1 >= kMaxFrames ||
                                llama_memory_seq_pos_max(llama_get_memory(context_.get()), 0) + 1 >= kContextTokens))
                {
                    return fail(ErrorCode::Internal, "zonos3 reached its length limit before the end of the text");
                }
                int32_t rate = 0;
                const char* data = nullptr;
                std::size_t size = 0;
                int64_t count = 0;
                if (generator_.get_output(&rate, &data, &size, &count) != 0)
                {
                    return fail(ErrorCode::Internal, "zonos3 audio output failed");
                }
                if (count == 0)
                {
                    if (stream && !stream(nullptr, 0)) return fail(ErrorCode::Cancelled, "speech generation cancelled");
                    continue;
                }
                const auto* audio = reinterpret_cast<const float*>(data);
                std::vector<std::byte> bytes;
                if (mp3)
                {
                    auto encoded = encoder->append(audio, static_cast<std::size_t>(count));
                    if (!encoded) return fail(encoded.error().code, encoded.error().message);
                    bytes = std::move(*encoded);
                }
                else
                {
                    bytes = speech_audio::pcm16(audio, static_cast<std::size_t>(count));
                }
                if (samples == 0)
                {
                    first_audio_ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - started).count();
                }
                samples += static_cast<std::size_t>(count);
                if (!deliver(std::move(bytes))) return fail(ErrorCode::Cancelled, "speech generation cancelled");
            }
            steering_.active = false;
            if (samples == samples_before) return fail(ErrorCode::Internal, "zonos3 produced no audio for part of the text");
            if (configured && !steering_.delta.empty() && steering_.applied == 0)
            {
                return fail(ErrorCode::Internal, "zonos3 steering was not applied by this llama.cpp build");
            }
        }
        if (samples == 0) return fail(ErrorCode::Internal, "zonos3 produced no audio");
        if (mp3)
        {
            auto tail = encoder->finish();
            if (!tail) return fail(tail.error().code, tail.error().message);
            if (!deliver(std::move(*tail))) return fail(ErrorCode::Cancelled, "speech generation cancelled");
        }
        if (wav) result.bytes = speech_audio::wave(result.bytes, sample_rate);
        result.content_type = mp3 ? "audio/mpeg" : wav ? "audio/wav" : "audio/pcm";
        result.output_audio_seconds = static_cast<double>(samples) / sample_rate;
        result.duration_ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - started).count();
        foundation::LOG_INFO("zonos3_speech", "audio_s={:.2f} first_audio_ms={:.0f} total_ms={:.0f}",
                             result.output_audio_seconds, first_audio_ms, result.duration_ms);
        return Ok(std::move(result));
    }

    void release()
    {
        generator_.ctx.reset();
        templates_.reset();
        projector_.reset();
        context_.reset();
        model_.reset();
    }

    std::string voice_;
    std::string language_;
    std::uint32_t seed_{7};
    std::vector<float> speaker_row_;
    Steering steering_;
    llama_model_ptr model_;
    llama_context_ptr context_;
    mtmd::context_ptr projector_;
    common_chat_templates_ptr templates_;
    mtmd_helper::gen_audio generator_;
    std::mutex synthesis_mutex_;
    std::atomic<bool> healthy_{true};
};

}

std::unique_ptr<model::IBackend> make_zonos3_backend(const model::ModelInfo& info)
{
    return std::make_unique<Zonos3Backend>(info);
}

/// <summary>
/// Turns 16 kHz mono int16 samples into a speaker row with the encoder in the
/// original mmproj, on the CPU. A GGML_ASSERT in mtmd would end the process, so
/// the input is checked first.
/// </summary>
Result<nlohmann::json> zonos3_embed_speaker(const nlohmann::json& request)
{
    constexpr std::size_t min_samples = 400;
    constexpr std::size_t max_samples = 16000 * 60;
    const auto fail = [](ErrorCode code, const std::string& message)
    {
        return Err<nlohmann::json>(code, "zonos3 " + message);
    };
    static std::mutex encode_mutex;
    std::lock_guard lock(encode_mutex);
    const std::string encoder = request.value("encoder", std::string{});
    if (!request.contains("samples") || !request["samples"].is_array() ||
        request["samples"].size() < min_samples || request["samples"].size() > max_samples)
    {
        return fail(ErrorCode::InvalidArgument, "speaker clip must hold 400 to 960000 samples");
    }
    std::vector<float> samples;
    samples.reserve(request["samples"].size());
    for (const nlohmann::json& value : request["samples"])
    {
        if (!value.is_number_integer()) return fail(ErrorCode::InvalidArgument, "speaker samples must be int16");
        samples.push_back(static_cast<float>(std::clamp<std::int64_t>(value.get<std::int64_t>(), -32768, 32767)) /
                          32768.0f);
    }
    GgufFile file(encoder);
    if (!file.valid()) return fail(ErrorCode::Unavailable, "speaker_encoder file is unreadable");
    if (file.tensor("a.spk.proj.bias").size() != foundation::kVoiceRowSize)
    {
        return fail(ErrorCode::Unavailable, "speaker_encoder has no usable speaker projection");
    }
    mtmd_context_params params = mtmd_context_params_default();
    params.use_gpu = false;
    params.warmup = false;
    const mtmd::context_ptr context(mtmd_init_from_file(encoder.c_str(), nullptr, params));
    if (!context || !mtmd_support_audio(context.get()))
    {
        return fail(ErrorCode::Unavailable, "failed to load the speaker encoder");
    }
    const mtmd::bitmap_ptr bitmap(mtmd_bitmap_init_from_audio(samples.size(), samples.data()));
    const std::string marker = mtmd_get_marker(context.get());
    const mtmd_input_text text{marker.c_str(), marker.size(), false, true};
    const mtmd::input_chunks_ptr chunks(mtmd_input_chunks_init());
    const mtmd_bitmap* bitmaps = bitmap.get();
    if (mtmd_tokenize(context.get(), chunks.get(), &text, &bitmaps, 1) != 0)
    {
        return fail(ErrorCode::Internal, "failed to prepare the speaker clip");
    }
    for (std::size_t index = 0; index < mtmd_input_chunks_size(chunks.get()); ++index)
    {
        const mtmd_input_chunk* chunk = mtmd_input_chunks_get(chunks.get(), index);
        if (mtmd_input_chunk_get_type(chunk) != MTMD_INPUT_CHUNK_TYPE_AUDIO) continue;
        if (mtmd_input_chunk_get_n_tokens(chunk) != 1 || mtmd_encode_chunk(context.get(), chunk) != 0) break;
        const float* output = mtmd_get_output_embd(context.get());
        const std::vector<float> row(output, output + foundation::kVoiceRowSize);
        if (!std::ranges::all_of(row, [](float value) { return std::isfinite(value); })) break;
        return Ok(nlohmann::json{{"row", row}});
    }
    return fail(ErrorCode::Internal, "speaker encoding failed");
}

}
