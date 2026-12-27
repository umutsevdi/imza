#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>

namespace imza {

bool is_binary_content(std::string_view content);

// Reads up to `max_bytes` from `path` (0 = unbounded); fails with `error`
// when missing, not a regular file, unreadable, or larger than `max_bytes`.
bool read_file_bytes(const std::filesystem::path& path, std::size_t max_bytes,
    std::string& out, std::string& error);

bool write_file_bytes(const std::filesystem::path& path,
    std::string_view content, bool create_parents, std::string& error);

} // namespace imza
