#include "foundation/sha256.hpp"

#include <fstream>
#include <iomanip>
#include <sstream>
#include <vector>

namespace inferdeck::foundation {

Result<std::string> Sha256::finish() {
    const auto bytes = digest();
    if (!bytes) return Err<std::string>(bytes.error().code, bytes.error().message);
    std::ostringstream output;
    output << std::hex << std::setfill('0');
    for (unsigned char byte : *bytes) output << std::setw(2) << static_cast<int>(byte);
    return Ok(output.str());
}

Result<Sha256Digest> sha256(std::string_view value) {
    Sha256 hash;
    hash.update(value.data(), value.size());
    return hash.digest();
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
