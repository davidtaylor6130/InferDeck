namespace {

/// <summary>Writes text and waits until it is on the disk, because local model files are deleted right after.</summary>
bool write_flushed(const std::filesystem::path& path, const std::string& text) {
    foundation::RawFile output(path, foundation::RawFile::Access::CreateEmpty);
    return output.is_open() && output.write(text.data(), text.size()) && output.flush();
}

}

Result<void> check_nas_folder(const std::filesystem::path& root, const std::string& username,
                              const std::string& password) {
    const auto failed = [](unsigned long code) { return Err<void>(ErrorCode::Unavailable, foundation::share_error(code)); };
    const unsigned long connected = foundation::connect_share(root, username, password, true);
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
    if (!write_flushed(probe, content)) return discard(failed(foundation::last_system_error()));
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
