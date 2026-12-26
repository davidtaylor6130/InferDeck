#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "foundation/result.hpp"

/// Operating system services that the standard library lacks. platform_windows.cpp
/// and platform_posix.cpp implement them; other code should not call the OS for these.
namespace inferdeck::foundation {

struct SystemMemory {
    std::uint64_t total_bytes{};
    std::uint64_t available_bytes{};
    double used_percent{};
};

/// Display name of the operating system, for example "Windows" or "Linux".
std::string_view platform_name();

/// Folder that holds the running executable, or the current folder when it is unknown.
std::filesystem::path executable_dir();

/// Physical memory of the host, or nothing when the OS does not report it.
std::optional<SystemMemory> system_memory();

/// Cryptographically secure random bytes from the operating system.
Result<std::vector<unsigned char>> secure_random(std::size_t size);

/// Error code of the last failed RawFile or move_file call on this thread.
unsigned long last_system_error();

/// The path as a map key: lower case where the system's file names ignore case.
std::string path_key(std::string path);

/// Logs on to the network share of a folder and returns a system error, or 0 when there is nothing to do or
/// it worked. replace drops a session made with another account. Only Windows logs on to shares itself.
unsigned long connect_share(const std::filesystem::path& root, const std::string& username,
                            const std::string& password, bool replace = false);

/// A plain reason for a system error on a network folder.
std::string share_error(unsigned long code);

/// Renames within one drive and returns once the change is on the disk. Without replace it fails when
/// destination exists.
bool move_file(const std::filesystem::path& source, const std::filesystem::path& destination, bool replace = false);

/// A file for verified copies, with explicit flushes and reads that skip the system cache.
class RawFile {
public:
    enum class Access {
        Read,
        /// Reads from the device. Buffers must be aligned to buffer_alignment and be a multiple of it.
        ReadUncached,
        /// Reads and writes; an existing file is emptied.
        CreateEmpty,
        /// Reads and writes; an existing file is kept.
        OpenOrCreate,
    };
    static constexpr std::size_t buffer_alignment = 4096;

    RawFile(const std::filesystem::path& path, Access access);
    ~RawFile() { close(); }
    RawFile(const RawFile&) = delete;
    RawFile& operator=(const RawFile&) = delete;

    bool is_open() const { return handle_ != -1; }
    void close();
    std::optional<std::uint64_t> size() const;
    /// Bytes read, fewer than size only at the end of the file. Nothing on an error.
    std::optional<std::size_t> read(void* data, std::size_t size);
    bool write(const void* data, std::size_t size);
    /// Returns once everything written is on the disk.
    bool flush();
    bool seek(std::uint64_t offset);
    /// Cuts the file at offset and continues there.
    bool truncate_at(std::uint64_t offset);

private:
    std::intptr_t handle_{-1};
};

}
