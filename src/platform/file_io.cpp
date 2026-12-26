#include "platform/file_io.h"

#include "common/util.h"

#include <array>
#include <fstream>
#include <sstream>
#include <system_error>

namespace imza {

bool is_binary_content(std::string_view content)
{
    return content.find('\0') != std::string_view::npos;
}

bool probe_binary_file(
    const std::filesystem::path& path, std::size_t probe_bytes)
{
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return false;
    }
    std::string sample(probe_bytes, '\0');
    file.read(sample.data(), static_cast<std::streamsize>(probe_bytes));
    const auto read = static_cast<std::size_t>(file.gcount());
    return is_binary_content(std::string_view(sample.data(), read));
}

bool read_file_bytes(const std::filesystem::path& path, std::size_t max_bytes,
    std::string& out, std::string& error)
{
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        error = "no such file: " + path.string();
        return false;
    }
    if (!std::filesystem::is_regular_file(path, ec)) {
        error = "not a file: " + path.string();
        return false;
    }
    if (max_bytes > 0) {
        const auto size = std::filesystem::file_size(path, ec);
        if (!ec && size > max_bytes) {
            error = "file too large: " + path.string();
            return false;
        }
    }
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = "cannot open: " + path.string();
        return false;
    }
    std::ostringstream buffer;
    buffer << file.rdbuf();
    if (file.bad() && !file.eof()) {
        error = "cannot read: " + path.string();
        return false;
    }
    out = buffer.str();
    if (max_bytes > 0 && out.size() > max_bytes) {
        out.clear();
        error = "file too large: " + path.string();
        return false;
    }
    return true;
}

bool write_file_bytes(const std::filesystem::path& path,
    std::string_view content, bool create_parents, std::string& error)
{
    if (create_parents) {
        const std::filesystem::path parent = path.parent_path();
        if (!parent.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(parent, ec);
            if (ec) {
                error = "cannot create directory: " + path.string();
                return false;
            }
        }
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        error = "cannot write: " + path.string();
        return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
    if (!out) {
        error = "cannot write: " + path.string();
        return false;
    }
    return true;
}

std::optional<std::filesystem::path> canonicalize_under(
    const std::filesystem::path& base, const std::filesystem::path& raw)
{
    if (base.empty() || raw.empty()) {
        return std::nullopt;
    }
    std::error_code ec;
    const std::filesystem::path canonical_base
        = std::filesystem::weakly_canonical(base, ec);
    if (ec || canonical_base.empty()) {
        return std::nullopt;
    }
    const std::filesystem::path candidate
        = raw.is_relative() ? canonical_base / raw : raw;
    const std::filesystem::path canonical
        = std::filesystem::weakly_canonical(candidate, ec);
    if (ec || !path_within(canonical_base, canonical)) {
        return std::nullopt;
    }
    return canonical;
}

} // namespace imza
