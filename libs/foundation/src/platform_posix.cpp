#include "foundation/platform.hpp"

#include <openssl/evp.h>
#include <openssl/rand.h>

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

Result<Sha256Digest> sha256(std::string_view value) {
    Sha256Digest digest{};
    if (EVP_Digest(value.data(), value.size(), digest.data(), nullptr, EVP_sha256(), nullptr) != 1) {
        return Err<Sha256Digest>(ErrorCode::Internal, "cannot compute SHA-256");
    }
    return Ok(digest);
}

}
