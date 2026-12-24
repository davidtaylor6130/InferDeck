#include "radiance_wrapper/radiance_model.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "foundation/logging.hpp"
#include "foundation/path_utils.hpp"
#include "foundation/sha256.hpp"
#include "radiance_embed.h"
#include "radiance_wrapper/radiance_request.hpp"

#include <nlohmann/json.hpp>

namespace inferdeck::radiance_wrapper {

namespace {

using foundation::Err;
using foundation::ErrorCode;

struct Engine {
    decltype(&radiance_embed_abi) abi{};
    decltype(&radiance_embed_open) open{};
    decltype(&radiance_embed_request) request{};
    decltype(&radiance_embed_serving) serving{};
    decltype(&radiance_embed_close) close{};
};

std::filesystem::path module_directory(HMODULE module)
{
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size())));
    return std::filesystem::path(path).parent_path();
}

std::filesystem::path provider_directory()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&provider_directory), &self);
    return module_directory(self);
}

/// <summary>
/// Resolves artifacts.engine. A folder name such as radiance-2.9.0-25c624c2 is looked up in the
/// engines folder beside radiance.provider.dll (providers/radiance/engines); an absolute path is used as is.
/// </summary>
foundation::Result<std::filesystem::path> engine_root(const model::ModelInfo& info)
{
    const std::filesystem::path engines = provider_directory() / "engines";
    const auto folder = info.artifacts.find("engine");
    if (folder == info.artifacts.end() || folder->second.empty())
    {
        return Err<std::filesystem::path>(ErrorCode::InvalidArgument,
            "radiance needs artifacts.engine: the name of an engine folder in " + engines.string());
    }
    const std::filesystem::path chosen(folder->second);
    return std::filesystem::weakly_canonical(chosen.is_absolute() ? chosen : engines / chosen);
}

foundation::Result<std::string> verify_engine(const std::filesystem::path& root)
{
    const std::filesystem::path path = root / "engine.json";
    std::ifstream input(path);
    if (!input)
    {
        foundation::LOG_WARN("radiance_engine_unverified", "radiance engine {} has no engine.json; its files are not verified", root.string());
        return std::string("unverified");
    }
    const nlohmann::json manifest = nlohmann::json::parse(input, nullptr, false);
    if (!manifest.is_object() || !manifest.contains("files") || !manifest["files"].is_object() || manifest["files"].empty())
        return Err<std::string>(ErrorCode::InvalidArgument, path.string() + " is not a valid engine manifest");
    const nlohmann::json abi = manifest.contains("embed_abi") ? manifest["embed_abi"] : nlohmann::json();
    if (!abi.is_number_unsigned() || abi.get<std::uint64_t>() != RADIANCE_EMBED_ABI)
    {
        return Err<std::string>(ErrorCode::Unavailable, path.string() + " is built for embed ABI " +
            abi.dump() + "; this provider needs " + std::to_string(RADIANCE_EMBED_ABI));
    }
    const nlohmann::json& files = manifest["files"];
    if (!files.contains("bin/radiance_embed.dll"))
        return Err<std::string>(ErrorCode::InvalidArgument, path.string() + " does not list bin/radiance_embed.dll");
    std::error_code error;
    for (std::filesystem::recursive_directory_iterator it(root, error), end; !error && it != end; it.increment(error))
    {
        const std::u8string relative = it->path().lexically_relative(root).generic_u8string();
        const std::string name(relative.begin(), relative.end());
        if (it->is_regular_file(error) && name != "engine.json" && !files.contains(name))
            return Err<std::string>(ErrorCode::InvalidArgument, it->path().string() + " is not listed in " + path.string());
    }
    if (error)
        return Err<std::string>(ErrorCode::Internal, "cannot list radiance engine " + root.string() + ": " + error.message());
    for (const auto& [name, expected] : files.items())
    {
        const std::filesystem::path file = (root / std::filesystem::path(name)).lexically_normal();
        if (!expected.is_string() || !foundation::is_path_within(root, file))
            return Err<std::string>(ErrorCode::InvalidArgument, path.string() + " has an invalid entry for " + name);
        auto actual = foundation::sha256_file(file);
        if (!actual) return Err<std::string>(ErrorCode::NotFound, "radiance engine file " + file.string() + ": " + actual.error().message);
        if (*actual != expected.get<std::string>())
            return Err<std::string>(ErrorCode::Unavailable, file.string() + " does not match " + path.string());
    }
    const auto text = [&](const char* key)
    { return manifest.contains(key) && manifest[key].is_string() ? manifest[key].get<std::string>() : std::string("?"); };
    return text("version") + " (" + text("based_on") + ", " + text("commit") + ")";
}

foundation::Result<const Engine*> load_engine(const std::filesystem::path& root)
{
    static std::mutex mutex;
    static std::filesystem::path loaded_from;
    static Engine engine;
    std::lock_guard lock(mutex);
    if (!loaded_from.empty() && loaded_from == root) return &engine;
    auto identity = verify_engine(root);
    if (!identity) return std::unexpected(identity.error());
    if (!loaded_from.empty())
    {
        return Err<const Engine*>(ErrorCode::InvalidArgument,
            "radiance is already loaded from " + loaded_from.string() + "; restart the gateway to use another engine folder");
    }
    const std::filesystem::path bin = root / "bin";
    if (const HMODULE hip = GetModuleHandleW(L"amdhip64_7.dll"); hip && module_directory(hip) != bin)
    {
        return Err<const Engine*>(ErrorCode::Unavailable,
            "amdhip64_7.dll is already loaded from " + module_directory(hip).string() + ", not from " +
                bin.string() + "; another module loaded HIP first. Restart the gateway and check which provider loads HIP");
    }
    const std::filesystem::path dll = bin / "radiance_embed.dll";
    const HMODULE module = LoadLibraryExW(dll.c_str(), nullptr,
                                          LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module)
    {
        return Err<const Engine*>(ErrorCode::NotFound,
            "cannot load " + dll.string() + " (Windows error " + std::to_string(GetLastError()) + ")");
    }
    const auto bind = [&](auto& target, const char* name)
    {
        target = reinterpret_cast<std::remove_reference_t<decltype(target)>>(
            reinterpret_cast<void*>(GetProcAddress(module, name)));
        return target != nullptr;
    };
    Engine found;
    if (!bind(found.abi, "radiance_embed_abi") || found.abi() != RADIANCE_EMBED_ABI ||
        !bind(found.open, "radiance_embed_open") || !bind(found.request, "radiance_embed_request") ||
        !bind(found.serving, "radiance_embed_serving") || !bind(found.close, "radiance_embed_close"))
    {
        FreeLibrary(module);
        return Err<const Engine*>(ErrorCode::Unavailable, dll.string() + " is not the engine version this provider needs");
    }
    engine = found;
    loaded_from = root;
    foundation::LOG_INFO("radiance_engine_loaded", "radiance engine {} loaded from {}", *identity, root.string());
    return &engine;
}

}

struct RadianceModel::State {
    explicit State(model::ModelInfo value) : info(std::move(value)), slots(static_cast<std::size_t>(std::max(info.n_slots, 0)), false) {}

    model::ModelInfo info;
    std::mutex lifecycle;
    mutable std::mutex mutex;
    std::condition_variable released;
    std::vector<bool> slots;
    const Engine* engine{nullptr};
    radiance_embed* handle{nullptr};
    bool unloading{false};
    std::atomic<bool> cancel{false};

    bool calibrated() const { return info.vram_fixed_mb > 0 && info.vram_per_slot_mb > 0; }
    int busy() const { return static_cast<int>(std::count(slots.begin(), slots.end(), true)); }
};

RadianceModel::RadianceModel(model::ModelInfo info) : state_(std::make_unique<State>(std::move(info))) {}

RadianceModel::~RadianceModel()
{
    (void)unload();
}

const model::ModelInfo& RadianceModel::info() const { return state_->info; }

foundation::Result<void> RadianceModel::load()
{
    std::lock_guard lifecycle(state_->lifecycle);
    return open_engine();
}

foundation::Result<void> RadianceModel::open_engine()
{
    if (state_->handle) return foundation::Ok();
    model::ModelInfo sized = state_->info;
    sized.n_slots = n_slots();
    auto options = engine_options(sized);
    if (!options) return std::unexpected(options.error());

    auto located = engine_root(state_->info);
    if (!located) return std::unexpected(located.error());
    const std::filesystem::path root = *located;
    std::error_code temp_error;
    const std::filesystem::path temp = std::filesystem::temp_directory_path(temp_error);
    if (temp_error)
    {
        // The engine's GPU runtime ends the whole process when it cannot use this folder.
        return Err<void>(ErrorCode::Unavailable,
            "radiance needs a temporary folder: TEMP and TMP must name an existing folder (" + temp.string() + ")");
    }
    auto engine = load_engine(root);
    if (!engine) return std::unexpected(engine.error());

    if (std::find(options->begin(), options->end(), "--radiance-home") == options->end())
    {
        options->insert(options->end(), {"--radiance-home", (root / "home").string()});
    }
    std::vector<const char*> arguments;
    for (const std::string& option : *options) arguments.push_back(option.c_str());
    char error[512] = "";
    radiance_embed* handle = (*engine)->open(static_cast<int>(arguments.size()), arguments.data(), error, sizeof error);
    if (!handle) return Err<void>(ErrorCode::Unavailable, std::string("radiance could not load the model: ") + error);

    std::lock_guard lock(state_->mutex);
    state_->engine = *engine;
    state_->handle = handle;
    state_->unloading = false;
    state_->cancel.store(false);
    std::fill(state_->slots.begin(), state_->slots.end(), false);
    return foundation::Ok();
}

foundation::Result<void> RadianceModel::unload()
{
    return unload(model::LifecycleControl{});
}

foundation::Result<void> RadianceModel::unload(const model::LifecycleControl& control)
{
    std::lock_guard lifecycle(state_->lifecycle);
    return close_engine(control);
}

foundation::Result<void> RadianceModel::close_engine(const model::LifecycleControl& control)
{
    std::unique_lock lock(state_->mutex);
    if (!state_->handle) return foundation::Ok();
    state_->unloading = true;
    state_->cancel.store(true);
    const auto deadline = std::min(control.deadline, model::LifecycleControl::clock::now() + std::chrono::seconds(30));
    while (state_->busy() != 0)
    {
        const bool cancelled = control.is_cancelled();
        if (cancelled || model::LifecycleControl::clock::now() >= deadline)
        {
            state_->unloading = false;
            state_->cancel.store(false);
            return cancelled ? Err<void>(ErrorCode::Cancelled, "backend unload cancelled")
                             : Err<void>(ErrorCode::Timeout, "radiance unload timed out waiting for active requests");
        }
        state_->released.wait_for(lock, std::chrono::milliseconds(25));
    }
    radiance_embed* handle = std::exchange(state_->handle, nullptr);
    lock.unlock();
    state_->engine->close(handle, 5000);
    return foundation::Ok();
}

bool RadianceModel::is_loaded() const
{
    std::lock_guard lock(state_->mutex);
    return state_->handle != nullptr;
}

bool RadianceModel::execution_healthy() const
{
    std::lock_guard lock(state_->mutex);
    return !state_->handle || state_->engine->serving(state_->handle) != 0;
}

int RadianceModel::vram_usage_mb() const { return is_loaded() ? estimate_vram_mb(n_slots()) : 0; }

int RadianceModel::n_slots() const
{
    std::lock_guard lock(state_->mutex);
    return static_cast<int>(state_->slots.size());
}

int RadianceModel::min_slots() const { return state_->calibrated() ? state_->info.min_slots : state_->info.n_slots; }
bool RadianceModel::can_resize_slots() const { return state_->calibrated() && n_slots() > min_slots(); }

int RadianceModel::estimate_vram_mb(int slots) const
{
    return state_->calibrated() ? state_->info.vram_fixed_mb + state_->info.vram_per_slot_mb * slots : state_->info.vram_required_mb;
}

int RadianceModel::additional_vram_reserve_mb() const { return state_->calibrated() && is_loaded() ? 256 : 0; }
bool RadianceModel::live_vram_accounting_complete() const { return state_->calibrated(); }

foundation::Result<void> RadianceModel::resize_slots(int slots)
{
    std::lock_guard lifecycle(state_->lifecycle);
    if (slots < min_slots() || slots > state_->info.n_slots)
    {
        return Err<void>(ErrorCode::InvalidArgument, "invalid radiance slot count: " + std::to_string(slots));
    }
    const int previous = n_slots();
    if (slots == previous) return foundation::Ok();
    const bool loaded = is_loaded();
    if (loaded)
    {
        {
            std::lock_guard lock(state_->mutex);
            if (state_->busy() != 0) return Err<void>(ErrorCode::ResourceBusy, "cannot resize while requests are active");
        }
        if (auto closed = close_engine({}); !closed) return closed;
    }
    const auto set_slots = [this](int count)
    {
        std::lock_guard lock(state_->mutex);
        state_->slots.assign(static_cast<std::size_t>(count), false);
    };
    set_slots(slots);
    if (!loaded) return foundation::Ok();
    auto opened = open_engine();
    if (opened) return opened;
    set_slots(previous);
    if (auto restored = open_engine(); !restored) return restored;
    return opened;
}

int RadianceModel::n_free_slots() const
{
    std::lock_guard lock(state_->mutex);
    return state_->handle && !state_->unloading ? static_cast<int>(state_->slots.size()) - state_->busy() : 0;
}

foundation::Result<int> RadianceModel::acquire_slot()
{
    std::lock_guard lock(state_->mutex);
    if (!state_->handle) return Err<int>(ErrorCode::NotLoaded, "radiance model is not loaded");
    if (!state_->unloading)
    {
        for (std::size_t slot = 0; slot < state_->slots.size(); ++slot)
        {
            if (!state_->slots[slot])
            {
                state_->slots[slot] = true;
                return static_cast<int>(slot);
            }
        }
    }
    return Err<int>(ErrorCode::ResourceBusy, "no free radiance slot");
}

foundation::Result<void> RadianceModel::release_slot(int slot_id)
{
    {
        std::lock_guard lock(state_->mutex);
        if (slot_id < 0 || slot_id >= static_cast<int>(state_->slots.size()) || !state_->slots[static_cast<std::size_t>(slot_id)])
        {
            return Err<void>(ErrorCode::InvalidArgument, "invalid radiance slot");
        }
        state_->slots[static_cast<std::size_t>(slot_id)] = false;
    }
    state_->released.notify_all();
    return foundation::Ok();
}

bool RadianceModel::slot_busy(int slot_id) const
{
    std::lock_guard lock(state_->mutex);
    return slot_id >= 0 && slot_id < static_cast<int>(state_->slots.size()) && state_->slots[static_cast<std::size_t>(slot_id)];
}

void RadianceModel::request_cancel() { state_->cancel.store(true); }

foundation::Result<model::InferenceResult> RadianceModel::predict(int slot_id, const model::InferenceRequest& request)
{
    return predict_cancellable(slot_id, request, nullptr);
}

foundation::Result<model::InferenceResult> RadianceModel::predict_cancellable(
    int slot_id, const model::InferenceRequest& request, const std::atomic<bool>* cancel)
{
    return predict_stream(slot_id, request, [](const model::InferenceDelta&) { return true; }, cancel);
}

foundation::Result<model::InferenceResult> RadianceModel::predict_stream(
    int slot_id, const model::InferenceRequest& request, const TokenCallback& callback, const std::atomic<bool>* cancel)
{
    if (!slot_busy(slot_id) || !is_loaded())
    {
        return Err<model::InferenceResult>(ErrorCode::InvalidArgument, "inactive radiance slot");
    }
    const auto wire = to_wire(state_->info, request);
    if (!wire) return std::unexpected(wire.error());

    using clock = std::chrono::steady_clock;
    struct Call {
        StreamReader reader;
        const TokenCallback& callback;
        inference::RequestProgress* progress;
        const std::atomic<bool>& stop;
        const std::atomic<bool>* cancel;
        clock::time_point began;
        float first_token_ms{0.0f};
        std::string failure;
    } call{{}, callback, request.progress.get(), state_->cancel, cancel, clock::now(), 0.0f, {}};

    const auto write = [](const char* data, std::size_t size, void* user) -> int
    {
        Call& c = *static_cast<Call*>(user);
        if (c.stop.load() || (c.cancel && c.cancel->load())) return 0;
        if (size == 0) return 1;
        try
        {
            const auto timed = [&c](const model::InferenceDelta& delta)
            {
                if (c.first_token_ms == 0.0f)
                {
                    c.first_token_ms = std::chrono::duration<float, std::milli>(clock::now() - c.began).count();
                }
                return c.callback(delta);
            };
            return c.reader.feed({data, size}, timed, c.progress) ? 1 : 0;
        }
        catch (const std::exception& error)
        {
            c.failure = error.what();
        }
        return 0;
    };
    const int status = state_->engine->request(state_->handle, "POST", wire->path.c_str(), wire->body.data(),
                                               wire->body.size(), write, &call);
    if (!call.failure.empty()) return Err<model::InferenceResult>(ErrorCode::Internal, call.failure);
    if (status < 0) return Err<model::InferenceResult>(ErrorCode::Cancelled, "request cancelled");
    auto result = call.reader.finish(status);
    if (result)
    {
        result->duration_ms = std::chrono::duration<float, std::milli>(clock::now() - call.began).count();
        result->first_token_duration_ms = call.first_token_ms;
    }
    return result;
}

}
