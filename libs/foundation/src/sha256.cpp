#include "foundation/sha256.hpp"

#include <array>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#endif

namespace inferdeck::foundation {

Sha256::Sha256() {
#ifdef _WIN32
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    DWORD object_size = 0;
    DWORD received = 0;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return;
    algorithm_ = algorithm;
    if (BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH,
                          reinterpret_cast<PUCHAR>(&object_size), sizeof(object_size), &received, 0) < 0) return;
    object_.resize(object_size);
    if (BCryptCreateHash(algorithm, &hash, object_.data(), object_size, nullptr, 0, 0) < 0) return;
    hash_ = hash;
    ok_ = true;
#endif
}

Sha256::~Sha256() {
#ifdef _WIN32
    if (hash_) BCryptDestroyHash(static_cast<BCRYPT_HASH_HANDLE>(hash_));
    if (algorithm_) BCryptCloseAlgorithmProvider(static_cast<BCRYPT_ALG_HANDLE>(algorithm_), 0);
#endif
}

void Sha256::update(const void* data, std::size_t size) {
#ifdef _WIN32
    if (ok_ && BCryptHashData(static_cast<BCRYPT_HASH_HANDLE>(hash_),
                              static_cast<PUCHAR>(const_cast<void*>(data)),
                              static_cast<ULONG>(size), 0) < 0) {
        ok_ = false;
    }
#else
    (void)data;
    (void)size;
#endif
}

Result<std::string> Sha256::finish() {
#ifdef _WIN32
    std::array<unsigned char, 32> digest{};
    if (!ok_ || BCryptFinishHash(static_cast<BCRYPT_HASH_HANDLE>(hash_), digest.data(),
                                 static_cast<ULONG>(digest.size()), 0) < 0) {
        return Err<std::string>(ErrorCode::Internal, "cannot compute SHA-256");
    }
    ok_ = false;
    std::ostringstream output;
    output << std::hex << std::setfill('0');
    for (unsigned char byte : digest) output << std::setw(2) << static_cast<int>(byte);
    return Ok(output.str());
#else
    return Err<std::string>(ErrorCode::Unavailable, "SHA-256 validation requires the Windows build");
#endif
}

Result<std::string> sha256_file(
    const std::filesystem::path& path,
    const std::shared_ptr<std::atomic<bool>>& cancelled) {
    Sha256 hash;
    std::ifstream input(path, std::ios::binary);
    std::vector<char> buffer(1024 * 1024);
    while (input) {
        if (cancelled && cancelled->load()) {
            return Err<std::string>(ErrorCode::Cancelled, "cancelled during checksum validation");
        }
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (count > 0) hash.update(buffer.data(), static_cast<std::size_t>(count));
    }
    if (!input.eof()) {
        return Err<std::string>(ErrorCode::IoError, "cannot read " + path.string() + " for checksum validation");
    }
    return hash.finish();
}

}
