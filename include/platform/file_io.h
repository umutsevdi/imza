#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace imza {

constexpr std::size_t BINARY_PROBE_BYTES = 8192;

bool is_binary_content(std::string_view content);
bool probe_binary_file(const std::filesystem::path& path,
    std::size_t probe_bytes = BINARY_PROBE_BYTES);

// Reads up to `max_bytes` from `path` (0 = unbounded); fails with `error`
// when missing, not a regular file, unreadable, or larger than `max_bytes`.
bool read_file_bytes(const std::filesystem::path& path, std::size_t max_bytes,
    std::string& out, std::string& error);

bool write_file_bytes(const std::filesystem::path& path,
    std::string_view content, bool create_parents, std::string& error);

// Resolves `raw` relative to `base` and returns its weakly_canonical form
// iff it lies within `base`.
std::optional<std::filesystem::path> canonicalize_under(
    const std::filesystem::path& base, const std::filesystem::path& raw);

} // namespace imza
