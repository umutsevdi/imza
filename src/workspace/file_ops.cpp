#include "workspace/file_ops.h"

#include "platform/file_io.h"

#include <filesystem>
#include <system_error>

namespace imza {

bool load_text(const std::string& path, std::string& out, std::string& err)
{
    std::string content;
    if (!read_file_bytes(std::filesystem::path(path), 0, content, err)) {
        return false;
    }
    if (is_binary_content(content)) {
        err = "binary file: " + path;
        return false;
    }
    out = std::move(content);
    return true;
}

bool save_text(
    const std::string& path, const std::string& content, std::string& err)
{
    return write_file_bytes(std::filesystem::path(path), content, true, err);
}

bool transfer_file(const std::string& source, const std::string& target,
    bool move, std::string& err)
{
    std::error_code ec;
    const std::filesystem::path src(source);
    const std::filesystem::path dst(target);
    if (!std::filesystem::exists(src, ec)) {
        err = "no such file: " + source;
        return false;
    }
    if (!std::filesystem::is_regular_file(src, ec)) {
        err = "not a file: " + source;
        return false;
    }
    const std::filesystem::path parent = dst.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            err = "cannot create directory: " + target;
            return false;
        }
    }
    // Copy-then-remove for a move: binary-safe and leaves the original in
    // place if the write fails across filesystems.
    std::filesystem::copy_file(
        src, dst, std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        err = "cannot write: " + target;
        return false;
    }
    if (move && !remove_path(source, err)) {
        return false;
    }
    return true;
}

bool make_directories(const std::string& path, std::string& err)
{
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path), ec);
    if (ec) {
        err = "cannot create directory: " + path;
        return false;
    }
    return true;
}

bool remove_path(const std::string& path, std::string& err)
{
    std::error_code ec;
    const std::filesystem::path target(path);
    if (std::filesystem::is_directory(target, ec) && !ec) {
        // rmdir semantics: only an empty directory can be removed.
        if (!std::filesystem::is_empty(target, ec)) {
            err = ec ? "cannot inspect directory: " + path
                     : "directory is not empty: " + path;
            return false;
        }
        std::filesystem::remove(target, ec);
    } else {
        std::filesystem::remove(target, ec);
    }
    if (ec) {
        err = "cannot remove: " + path;
        return false;
    }
    return true;
}

} // namespace imza
