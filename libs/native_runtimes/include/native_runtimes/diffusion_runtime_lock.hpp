#pragma once

#include <mutex>
#include <string>
#include <string_view>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>
#include <filesystem>
#endif

#include <stable-diffusion.h>

#include "foundation/logging.hpp"

namespace inferdeck::native_runtimes {

#ifdef _WIN32
class DiffusionRuntimeMutex {
public:
    DiffusionRuntimeMutex()
        : handle_(CreateMutexW(nullptr, FALSE,
                               (L"Local\\InferDeck.diffusion." + std::to_wstring(GetCurrentProcessId())).c_str())) {}
    DiffusionRuntimeMutex(const DiffusionRuntimeMutex&) = delete;
    DiffusionRuntimeMutex& operator=(const DiffusionRuntimeMutex&) = delete;
    ~DiffusionRuntimeMutex() { if (handle_) CloseHandle(handle_); }
    void lock() { if (handle_) WaitForSingleObject(handle_, INFINITE); }
    void unlock() { if (handle_) ReleaseMutex(handle_); }

private:
    HANDLE handle_;
};
#else
/// The image and video providers share no symbols, so a lock file of this process keeps them apart.
/// The system releases it when the process ends for any reason.
class DiffusionRuntimeMutex {
public:
    DiffusionRuntimeMutex() {
        std::error_code error;
        const std::filesystem::path path = std::filesystem::temp_directory_path(error) /
            ("inferdeck-diffusion-" + std::to_string(getpid()) + ".lock");
        file_ = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (file_ < 0) foundation::LOG_WARN("diffusion_lock_unavailable", "path={}", path.string());
    }
    DiffusionRuntimeMutex(const DiffusionRuntimeMutex&) = delete;
    DiffusionRuntimeMutex& operator=(const DiffusionRuntimeMutex&) = delete;
    ~DiffusionRuntimeMutex() { if (file_ >= 0) ::close(file_); }
    void lock() {
        threads_.lock();
        while (file_ >= 0 && ::flock(file_, LOCK_EX) != 0 && errno == EINTR) {}
    }
    void unlock() {
        if (file_ >= 0) ::flock(file_, LOCK_UN);
        threads_.unlock();
    }

private:
    std::mutex threads_;
    int file_{-1};
};
#endif

inline DiffusionRuntimeMutex& diffusion_runtime_mutex() {
    static DiffusionRuntimeMutex mutex;
    return mutex;
}

/// <summary>
/// Routes stable-diffusion.cpp messages into the gateway log. Warnings and
/// errors keep their level; everything else is logged at debug. Without this
/// the runtime's own failure reasons are discarded. Call before creating a
/// context; repeat calls are harmless.
/// </summary>
inline void install_diffusion_logging() {
    sd_set_log_callback([](sd_log_level_t level, const char* text, void*) {
        std::string_view message = text ? text : "";
        while (!message.empty() && (message.back() == '\n' || message.back() == '\r')) {
            message.remove_suffix(1);
        }
        if (level == SD_LOG_ERROR) foundation::LOG_ERROR("diffusion_runtime", "{}", message);
        else if (level == SD_LOG_WARN) foundation::LOG_WARN("diffusion_runtime", "{}", message);
        else foundation::LOG_DEBUG("diffusion_runtime", "{}", message);
    }, nullptr);
}

}
