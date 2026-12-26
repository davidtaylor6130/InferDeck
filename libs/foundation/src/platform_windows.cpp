#include "foundation/platform.hpp"
#include "foundation/sha256.hpp"

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <winnetwk.h>

#include <algorithm>
#include <cctype>
#include <system_error>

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

Sha256::Sha256() {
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
}

Sha256::~Sha256() {
    if (hash_) BCryptDestroyHash(static_cast<BCRYPT_HASH_HANDLE>(hash_));
    if (algorithm_) BCryptCloseAlgorithmProvider(static_cast<BCRYPT_ALG_HANDLE>(algorithm_), 0);
}

void Sha256::update(const void* data, std::size_t size) {
    if (ok_ && BCryptHashData(static_cast<BCRYPT_HASH_HANDLE>(hash_),
                              static_cast<PUCHAR>(const_cast<void*>(data)),
                              static_cast<ULONG>(size), 0) < 0) {
        ok_ = false;
    }
}

Result<Sha256Digest> Sha256::digest() {
    Sha256Digest digest{};
    if (!ok_ || BCryptFinishHash(static_cast<BCRYPT_HASH_HANDLE>(hash_), digest.data(),
                                 static_cast<ULONG>(digest.size()), 0) < 0) {
        return Err<Sha256Digest>(ErrorCode::Internal, "cannot compute SHA-256");
    }
    ok_ = false;
    return Ok(digest);
}

namespace {

std::wstring widen_utf8(const std::string& text) {
    if (text.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), size);
    return wide;
}

/// <summary>Returns \\server\share of a UNC folder, or nothing for a drive letter path.</summary>
std::wstring unc_share(const std::filesystem::path& root) {
    std::wstring text = root.wstring();
    std::ranges::replace(text, L'/', L'\\');
    if (!text.starts_with(L"\\\\")) return {};
    const std::size_t server_end = text.find(L'\\', 2);
    if (server_end == std::wstring::npos) return {};
    return text.substr(0, text.find(L'\\', server_end + 1));
}

HANDLE file_handle(std::intptr_t handle) { return reinterpret_cast<HANDLE>(handle); }

}

std::string share_error(unsigned long code) {
    switch (code) {
        case ERROR_ACCESS_DENIED: return "access denied";
        case ERROR_LOGON_FAILURE:
        case ERROR_INVALID_PASSWORD:
        case ERROR_BAD_USERNAME: return "wrong user name or password";
        case ERROR_BAD_NETPATH: return "server not found, check the name and that it is switched on";
        case ERROR_BAD_NET_NAME: return "share not found on the server";
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND: return "folder not found";
        case ERROR_NO_NET_OR_BAD_PATH: return "server name not resolved";
        case ERROR_NETWORK_UNREACHABLE:
        case ERROR_HOST_UNREACHABLE: return "network unreachable";
        case ERROR_SESSION_CREDENTIAL_CONFLICT: return "already connected to this server as another user";
        case ERROR_INVALID_NAME: return "the folder name is not valid";
        case ERROR_WRITE_PROTECT: return "the folder is read only";
        case ERROR_DISK_FULL: return "the NAS is full";
        default: return std::system_category().message(static_cast<int>(code));
    }
}

unsigned long connect_share(const std::filesystem::path& root, const std::string& username,
                            const std::string& password, bool replace) {
    std::wstring share = unc_share(root);
    if (username.empty() || share.empty()) return NO_ERROR;
    const std::wstring user = widen_utf8(username);
    const std::wstring secret = widen_utf8(password);
    NETRESOURCEW resource{};
    resource.dwType = RESOURCETYPE_DISK;
    resource.lpRemoteName = share.data();
    DWORD code = WNetAddConnection2W(&resource, secret.c_str(), user.c_str(), 0);
    if (code == ERROR_SESSION_CREDENTIAL_CONFLICT && replace &&
        WNetCancelConnection2W(share.c_str(), 0, FALSE) == NO_ERROR) {
        code = WNetAddConnection2W(&resource, secret.c_str(), user.c_str(), 0);
    }
    return code;
}

unsigned long last_system_error() { return GetLastError(); }

std::string path_key(std::string path) {
    std::transform(path.begin(), path.end(), path.begin(),
                   [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
    return path;
}

RawFile::RawFile(const std::filesystem::path& path, Access access) {
    const bool writes = access == Access::CreateEmpty || access == Access::OpenOrCreate;
    const DWORD flags = access == Access::ReadUncached ? FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN
        : access == Access::Read ? FILE_FLAG_SEQUENTIAL_SCAN : FILE_ATTRIBUTE_NORMAL;
    handle_ = reinterpret_cast<std::intptr_t>(CreateFileW(
        path.c_str(), writes ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ, writes ? 0 : FILE_SHARE_READ, nullptr,
        access == Access::CreateEmpty ? CREATE_ALWAYS : writes ? OPEN_ALWAYS : OPEN_EXISTING, flags, nullptr));
}

void RawFile::close() {
    if (is_open()) CloseHandle(file_handle(handle_));
    handle_ = -1;
}

std::optional<std::uint64_t> RawFile::size() const {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file_handle(handle_), &size)) return std::nullopt;
    return static_cast<std::uint64_t>(size.QuadPart);
}

std::optional<std::size_t> RawFile::read(void* data, std::size_t size) {
    DWORD read = 0;
    if (!ReadFile(file_handle(handle_), data, static_cast<DWORD>(size), &read, nullptr)) return std::nullopt;
    return read;
}

bool RawFile::write(const void* data, std::size_t size) {
    DWORD written = 0;
    return WriteFile(file_handle(handle_), data, static_cast<DWORD>(size), &written, nullptr) && written == size;
}

bool RawFile::flush() { return FlushFileBuffers(file_handle(handle_)) != 0; }

bool RawFile::seek(std::uint64_t offset) {
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(offset);
    return SetFilePointerEx(file_handle(handle_), position, nullptr, FILE_BEGIN) != 0;
}

bool RawFile::truncate_at(std::uint64_t offset) {
    return seek(offset) && SetEndOfFile(file_handle(handle_));
}

bool move_file(const std::filesystem::path& source, const std::filesystem::path& destination, bool replace) {
    return MoveFileExW(source.c_str(), destination.c_str(),
                       MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0)) != 0;
}

}
