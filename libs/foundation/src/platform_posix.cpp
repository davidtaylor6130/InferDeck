#include "foundation/platform.hpp"
#include "foundation/sha256.hpp"

#include <openssl/evp.h>
#include <openssl/rand.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <system_error>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <sys/sysctl.h>
#else
#include <fstream>
#endif

namespace inferdeck::foundation {
namespace {

SystemMemory make_system_memory(std::uint64_t total, std::uint64_t available) {
    const double used = static_cast<double>(total - available);
    return {total, available, used * 100.0 / static_cast<double>(total)};
}

}

#ifdef __APPLE__

std::string_view platform_name() { return "macOS"; }

std::filesystem::path executable_dir() {
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    std::error_code error;
    if (_NSGetExecutablePath(path.data(), &size) == 0) {
        const std::filesystem::path resolved = std::filesystem::canonical(path.c_str(), error);
        if (!error) return resolved.parent_path();
    }
    return std::filesystem::current_path();
}

std::optional<SystemMemory> system_memory() {
    std::uint64_t total = 0;
    std::size_t size = sizeof(total);
    if (sysctlbyname("hw.memsize", &total, &size, nullptr, 0) != 0 || total == 0) return std::nullopt;
    vm_statistics64_data_t pages{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64,
                          reinterpret_cast<host_info64_t>(&pages), &count) != KERN_SUCCESS) {
        return std::nullopt;
    }
    const std::uint64_t reclaimable =
        static_cast<std::uint64_t>(pages.free_count) + pages.inactive_count + pages.purgeable_count;
    const std::uint64_t available = reclaimable * vm_kernel_page_size;
    return make_system_memory(total, available < total ? available : total);
}

#else

std::string_view platform_name() { return "Linux"; }

std::filesystem::path executable_dir() {
    std::error_code error;
    const std::filesystem::path executable = std::filesystem::read_symlink("/proc/self/exe", error);
    return error ? std::filesystem::current_path() : executable.parent_path();
}

std::optional<SystemMemory> system_memory() {
    std::ifstream input("/proc/meminfo");
    std::uint64_t total = 0;
    std::uint64_t available = 0;
    std::string key;
    std::uint64_t kilobytes = 0;
    std::string unit;
    while ((total == 0 || available == 0) && input >> key >> kilobytes) {
        std::getline(input, unit);
        if (key == "MemTotal:") total = kilobytes * 1024;
        if (key == "MemAvailable:") available = kilobytes * 1024;
    }
    if (total == 0 || available > total) return std::nullopt;
    return make_system_memory(total, available);
}

#endif

Result<std::vector<unsigned char>> secure_random(std::size_t size) {
    std::vector<unsigned char> bytes(size);
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
        return Err<std::vector<unsigned char>>(ErrorCode::Internal, "cannot generate random bytes");
    }
    return Ok(std::move(bytes));
}

Sha256::Sha256() {
    EVP_MD_CTX* context = EVP_MD_CTX_new();
    hash_ = context;
    ok_ = context && EVP_DigestInit_ex(context, EVP_sha256(), nullptr) == 1;
}

Sha256::~Sha256() { EVP_MD_CTX_free(static_cast<EVP_MD_CTX*>(hash_)); }

void Sha256::update(const void* data, std::size_t size) {
    ok_ = ok_ && EVP_DigestUpdate(static_cast<EVP_MD_CTX*>(hash_), data, size) == 1;
}

Result<Sha256Digest> Sha256::digest() {
    Sha256Digest digest{};
    if (!ok_ || EVP_DigestFinal_ex(static_cast<EVP_MD_CTX*>(hash_), digest.data(), nullptr) != 1) {
        return Err<Sha256Digest>(ErrorCode::Internal, "cannot compute SHA-256");
    }
    ok_ = false;
    return Ok(digest);
}

std::string share_error(unsigned long code) {
    switch (code) {
        case EACCES:
        case EPERM: return "access denied";
        case ENOENT: return "folder not found";
        case EROFS: return "the folder is read only";
        case ENOSPC:
        case EDQUOT: return "the NAS is full";
        case EHOSTDOWN:
        case EHOSTUNREACH:
        case ENETUNREACH: return "network unreachable";
        default: return std::system_category().message(static_cast<int>(code));
    }
}

/// The owner mounts the share, so there is nothing to log on to.
unsigned long connect_share(const std::filesystem::path&, const std::string&, const std::string&, bool) { return 0; }

unsigned long last_system_error() { return static_cast<unsigned long>(errno); }

std::string path_key(std::string path) {
#ifdef __APPLE__
    // macOS drives ignore case unless they were formatted otherwise.
    std::transform(path.begin(), path.end(), path.begin(),
                   [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
#endif
    return path;
}

RawFile::RawFile(const std::filesystem::path& path, Access access) {
    const int flags = access == Access::CreateEmpty ? O_RDWR | O_CREAT | O_TRUNC
        : access == Access::OpenOrCreate ? O_RDWR | O_CREAT : O_RDONLY;
    handle_ = ::open(path.c_str(), flags | O_CLOEXEC, 0644);
    if (!is_open() || access != Access::ReadUncached) return;
#ifdef __APPLE__
    (void)::fcntl(static_cast<int>(handle_), F_NOCACHE, 1);
#else
    (void)::posix_fadvise(static_cast<int>(handle_), 0, 0, POSIX_FADV_DONTNEED);
#endif
}

void RawFile::close() {
    if (is_open()) ::close(static_cast<int>(handle_));
    handle_ = -1;
}

std::optional<std::uint64_t> RawFile::size() const {
    struct stat status{};
    if (::fstat(static_cast<int>(handle_), &status) != 0) return std::nullopt;
    return static_cast<std::uint64_t>(status.st_size);
}

std::optional<std::size_t> RawFile::read(void* data, std::size_t size) {
    std::size_t total = 0;
    while (total < size) {
        const ssize_t count = ::read(static_cast<int>(handle_), static_cast<char*>(data) + total, size - total);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return std::nullopt;
        if (count == 0) break;
        total += static_cast<std::size_t>(count);
    }
    return total;
}

bool RawFile::write(const void* data, std::size_t size) {
    std::size_t total = 0;
    while (total < size) {
        const ssize_t count = ::write(static_cast<int>(handle_), static_cast<const char*>(data) + total, size - total);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        total += static_cast<std::size_t>(count);
    }
    return true;
}

bool RawFile::flush() { return ::fsync(static_cast<int>(handle_)) == 0; }

bool RawFile::seek(std::uint64_t offset) {
    return ::lseek(static_cast<int>(handle_), static_cast<off_t>(offset), SEEK_SET) >= 0;
}

bool RawFile::truncate_at(std::uint64_t offset) {
    return ::ftruncate(static_cast<int>(handle_), static_cast<off_t>(offset)) == 0 && seek(offset);
}

bool move_file(const std::filesystem::path& source, const std::filesystem::path& destination, bool replace) {
    std::error_code error;
    if (!replace && std::filesystem::exists(std::filesystem::symlink_status(destination, error))) {
        errno = EEXIST;
        return false;
    }
    if (::rename(source.c_str(), destination.c_str()) != 0) return false;
    // The new name must reach the disk too, because the original may be deleted next. Some network file
    // systems cannot sync a folder.
    const int folder = ::open(destination.parent_path().c_str(), O_RDONLY | O_CLOEXEC);
    if (folder >= 0) {
        (void)::fsync(folder);
        ::close(folder);
    }
    return true;
}

}
