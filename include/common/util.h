#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace imza {

// True when `target` equals `root` or lies underneath it. Both paths are
// expected to be canonical; an empty root contains nothing.
bool path_within(
    const std::filesystem::path& root, const std::filesystem::path& target);

// Paths and JSON strings meet as UTF-8 text; `std::filesystem::path`
// conversions via `string()` use the system code page on Windows and would
// corrupt non-ASCII names.
std::string utf8_from_path(const std::filesystem::path& path);
std::filesystem::path path_from_utf8(std::string_view text);

// UTF-8 text of `path` with forward slashes: the canonical form for
// user-visible and model-visible path strings.
std::string portable_string(const std::filesystem::path& path);

std::string env_or_empty(const char* key);

// Appends '.' unless the text already ends with sentence punctuation.
std::string ensure_sentence_end(std::string text);

template <typename Container>
std::string join(const Container& items, std::string_view sep)
{
    std::string out;
    bool first = true;
    for (const auto& item : items) {
        if (!first) {
            out += sep;
        }
        first = false;
        out += item;
    }
    return out;
}

std::string join_lines(
    const std::vector<std::string>& lines, bool trailing_newline);

std::tm local_tm(std::time_t value);
std::tm utc_tm(std::time_t value);
std::string format_local_time(
    std::chrono::system_clock::time_point point, const char* fmt);
std::string format_local_time(const char* fmt);

// Inverse of format_local_time: parses `text` in the local time zone with
// `fmt` and returns the time point, or nullopt when it does not match.
std::optional<std::chrono::system_clock::time_point> parse_local_time(
    std::string_view text, const char* fmt);

// Expands ${VAR} and ${VAR:-default} from the environment; unmatched
// references expand to empty. Text outside references is copied verbatim.
std::string expand_env_vars(const std::string& text);

std::string_view trim(std::string_view s);

// Longest prefix of `text` that is at most `max_bytes` bytes and does not
// end in the middle of a UTF-8 sequence.
std::string_view truncate_utf8(std::string_view text, std::size_t max_bytes);

// Cap shared by tool outputs; enforced with truncate_marked.
inline constexpr std::size_t MAX_OUTPUT_BYTES = 64 * 1024;
// Cap for tool text that feeds the model directly (web, mcp, docs).
inline constexpr std::size_t MAX_TOOL_TEXT          = 40000;
inline constexpr std::string_view TRUNCATION_MARKER = "\n[truncated]";

// Cut at a UTF-8 boundary and mark when over `cap`.
std::string truncate_marked(std::string_view text, std::size_t cap,
    std::string_view marker = TRUNCATION_MARKER);
// Like truncate_marked, but the marker reports the kept size.
std::string truncate_with_count(std::string_view text, std::size_t cap);

// RFC 3986 unreserved characters; everything else is percent-encoded.
std::string percent_encode(std::string_view value);
// Inverse of percent_encode for query-component values; malformed escapes
// pass through unchanged.
std::string percent_decode(std::string_view value);

// Start index of the whitespace-delimited token ending at `cursor`.
std::size_t word_begin(std::string_view text, std::size_t cursor);
// End index (exclusive) of a `$name` mention body whose '$' sits at `hash`.
std::size_t mention_end(std::string_view text, std::size_t hash);

std::string to_lower(std::string_view s);
// Allocation-free ASCII case-insensitive comparisons.
bool iequal(std::string_view a, std::string_view b);
bool istarts_with(std::string_view text, std::string_view prefix);
bool iends_with(std::string_view text, std::string_view suffix);
bool icontains(std::string_view haystack, std::string_view needle);

// Length in bytes of the UTF-8 sequence whose lead byte is `lead`.
std::size_t utf8_sequence_length(unsigned char lead);
// Byte length of the valid UTF-8 sequence starting at `i`, or 0 when invalid.
std::size_t utf8_valid_sequence_length(std::string_view text, std::size_t i);
// Code points, not display columns.
std::size_t utf8_codepoint_count(std::string_view s);

std::string strip_slash(std::string_view base);
std::size_t count_lines(std::string_view text);
std::string take_lines(std::string_view text, std::size_t max);
std::vector<std::string> split_lines(std::string_view text);

std::string home_dir();
std::filesystem::path xdg_config_dir();
std::filesystem::path xdg_data_dir();
// Expands a leading `~` (alone or followed by a separator) to the home dir.
std::string expand_user_path(std::string_view path);

// Globally unique, sortable session identifier.
std::string unique_session_id();

std::string base64_encode(std::string_view data);
std::optional<std::string> base64_decode(std::string_view input);
// URL-safe alphabet ('-','_'), no padding: JWT segments, PKCE challenges.
std::string base64url_encode(std::string_view data);
// Lenient inverse of base64url_encode: unpadded input, "" on invalid chars.
std::string base64url_decode(std::string_view input);

} // namespace imza
