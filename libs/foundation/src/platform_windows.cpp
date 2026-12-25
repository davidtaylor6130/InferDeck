#include "foundation/platform.hpp"

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>

namespace inferdeck::foundation {

std::string_view platform_name() { return "Windows"; }

std::filesystem::path executable_dir() {
    char module_path[MAX_PATH]{};
    if (GetModuleFileNameA(nullptr, module_path, static_cast<DWORD>(sizeof(module_path))) > 0) {
        return std::filesystem::path(module_path).parent_path();
    }
    return std::filesystem::current_path();
}

std::optional<SystemMemory> system_memory() {
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (!GlobalMemoryStatusEx(&memory)) return std::nullopt;
    return SystemMemory{memory.ullTotalPhys, memory.ullAvailPhys, static_cast<double>(memory.dwMemoryLoad)};
}

Result<std::vector<unsigned char>> secure_random(std::size_t size) {
    std::vector<unsigned char> bytes(size);
    const NTSTATUS status = BCryptGenRandom(
        nullptr, bytes.data(), static_cast<ULONG>(bytes.size()),
        BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (status < 0) {
        return Err<std::vector<unsigned char>>(
            ErrorCode::Internal, "cannot generate API key material");
    }
    return Ok(std::move(bytes));
}

Result<Sha256Digest> sha256(std::string_view value) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash_handle = nullptr;
    DWORD object_size = 0;
    DWORD hash_size = 0;
    DWORD received = 0;
    if (BCryptOpenAlgorithmProvider(
            &algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0 ||
        BCryptGetProperty(
            algorithm, BCRYPT_OBJECT_LENGTH,
            reinterpret_cast<PUCHAR>(&object_size), sizeof(object_size),
            &received, 0) < 0 ||
        BCryptGetProperty(
            algorithm, BCRYPT_HASH_LENGTH,
            reinterpret_cast<PUCHAR>(&hash_size), sizeof(hash_size),
            &received, 0) < 0 ||
        hash_size != Sha256Digest{}.size()) {
        if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
        return Err<Sha256Digest>(ErrorCode::Internal, "cannot initialize SHA-256");
    }
    std::vector<unsigned char> object(object_size);
    Sha256Digest digest{};
    if (BCryptCreateHash(
            algorithm, &hash_handle, object.data(), object_size,
            nullptr, 0, 0) < 0 ||
        BCryptHashData(
            hash_handle,
            reinterpret_cast<PUCHAR>(const_cast<char*>(value.data())),
            static_cast<ULONG>(value.size()), 0) < 0 ||
        BCryptFinishHash(
            hash_handle, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0) {
        if (hash_handle) BCryptDestroyHash(hash_handle);
        BCryptCloseAlgorithmProvider(algorithm, 0);
        return Err<Sha256Digest>(ErrorCode::Internal, "cannot hash API credential");
    }
    BCryptDestroyHash(hash_handle);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    return Ok(digest);
}

}
