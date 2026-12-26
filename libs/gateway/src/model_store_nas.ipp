namespace {

#ifdef _WIN32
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

std::string nas_reason(unsigned long code) {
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

/// <summary>Logs on to the folder's share with the given account. Returns a Windows error, 0 when
/// there is nothing to do or it worked. replace drops a session made with another account.</summary>
unsigned long connect_share(const std::filesystem::path& root, const std::string& username,
                            const std::string& password, bool replace = false) {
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
#else
unsigned long connect_share(const std::filesystem::path&, const std::string&, const std::string&, bool = false) {
    return 0;
}

std::string nas_reason(unsigned long code) {
    return std::system_category().message(static_cast<int>(code));
}
#endif

/// <summary>Writes text and waits until it is on the disk, because local model files are deleted right after.</summary>
bool write_flushed(const std::filesystem::path& path, const std::string& text) {
#ifdef _WIN32
    const FileHandle output{CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                        FILE_ATTRIBUTE_NORMAL, nullptr)};
    DWORD written = 0;
    return output.value != INVALID_HANDLE_VALUE &&
           WriteFile(output.value, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) &&
           written == text.size() && FlushFileBuffers(output.value);
#else
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << text;
    output.flush();
    return output.good();
#endif
}

unsigned long last_system_error() {
#ifdef _WIN32
    return GetLastError();
#else
    return static_cast<unsigned long>(errno);
#endif
}

}

Result<void> check_nas_folder(const std::filesystem::path& root, const std::string& username,
                              const std::string& password) {
    const auto failed = [](unsigned long code) { return Err<void>(ErrorCode::Unavailable, nas_reason(code)); };
    const unsigned long connected = connect_share(root, username, password, true);
    if (connected != 0) return failed(connected);
    std::error_code error;
    std::filesystem::create_directories(root, error);
    if (error) return failed(static_cast<unsigned long>(error.value()));
    std::random_device random;
    const std::string content = std::to_string(random()) + std::to_string(random());
    const std::filesystem::path probe = root / (".inferdeck-probe-" + content);
    std::filesystem::path renamed = probe;
    renamed += ".renamed";
    const auto discard = [&](const Result<void>& result) {
        std::error_code ignored;
        std::filesystem::remove(probe, ignored);
        std::filesystem::remove(renamed, ignored);
        return result;
    };
    if (!write_flushed(probe, content)) return discard(failed(last_system_error()));
    std::string read;
    {
        std::ifstream input(probe, std::ios::binary);
        read.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    }
    if (read != content) {
        return discard(Err<void>(ErrorCode::Unavailable, "a test file could not be read back"));
    }
    std::filesystem::rename(probe, renamed, error);
    if (error) return discard(failed(static_cast<unsigned long>(error.value())));
    if (!std::filesystem::remove(renamed, error) || error) {
        return discard(Err<void>(ErrorCode::Unavailable, "a test file could not be deleted"));
    }
    return Ok();
}
