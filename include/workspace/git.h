#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "platform/command_runner.h"

namespace imza {

struct ChangedFile {
    enum class Kind {
        MODIFIED,
        ADDED,
        UNTRACKED,
        DELETED,
        RENAMED,
        COPIED,
        CONFLICTED,
        UNKNOWN,
    };

    enum class Area { UNSTAGED, STAGED, BOTH };

    std::string path;
    Kind kind = Kind::UNKNOWN;
    Area area = Area::UNSTAGED;

    bool operator==(const ChangedFile&) const = default;
};

inline bool is_staged(const ChangedFile& file)
{
    return file.area != ChangedFile::Area::UNSTAGED;
}

struct GitActionResult {
    bool ok { false };
    std::string output;
    bool up_to_date { false };
};

GitActionResult git_stage(
    const std::filesystem::path& root, std::span<const std::string> paths);
// Uncommitted files fall back to `rm --cached` because `restore --staged` needs HEAD.
GitActionResult git_unstage(
    const std::filesystem::path& root, std::span<const std::string> paths);
std::string git_command(
    const std::filesystem::path& root, std::string_view arguments);

GitActionResult git_commit(
    const std::filesystem::path& root, std::string_view message);
GitActionResult git_push(const std::filesystem::path& root);
std::optional<std::string> git_remote_origin(const std::filesystem::path& root);

struct StagedStat {
    std::size_t files     = 0;
    std::size_t additions = 0;
    std::size_t deletions = 0;
};

StagedStat git_staged_stat(const std::filesystem::path& root);

std::optional<std::vector<ChangedFile>> git_changed_files(
    const std::filesystem::path& root,
    std::chrono::seconds timeout = std::chrono::seconds { 15 });
std::vector<ChangedFile> parse_git_status(std::string_view status);
std::optional<std::string> git_current_branch(const std::filesystem::path& root,
    std::chrono::seconds timeout = std::chrono::seconds { 15 });
std::string normalize_git_branch(std::string_view branch);

// Resolves `.git` pointer files (worktrees/submodules) before stat'ing index & HEAD.
std::optional<std::uint64_t> git_metadata_stamp(
    const std::filesystem::path& root);

// Ignores lock files older than `max_age` so a stale lock never disables polling.
bool git_index_locked(const std::filesystem::path& root,
    std::chrono::seconds max_age = std::chrono::seconds { 10 });

struct ChangeSummary {
    std::size_t additions   = 0;
    std::size_t deletions   = 0;
    std::uint64_t signature = 0;

    bool operator==(const ChangeSummary&) const = default;
};

ChangeSummary summarize_git_diff(std::string_view diff);
void summarize_untracked_files(const std::filesystem::path& root,
    const std::vector<ChangedFile>& files, ChangeSummary& summary);

struct UntrackedFileContent {
    bool readable      = false;
    bool binary        = false;
    std::size_t lines  = 0;
    std::uint64_t hash = 0;
    std::vector<std::string> line_contents;
};

UntrackedFileContent read_untracked_file(
    const std::filesystem::path& path, bool keep_lines);

std::optional<std::uint64_t> git_refresh_stamp(
    const std::filesystem::path& root);

struct GitDiffOptions {
    bool renames           = false;
    bool numstat           = false;
    bool patch             = false;
    bool ignore_submodules = false;
};

std::optional<std::string> git_working_diff(
    const std::filesystem::path& root, const GitDiffOptions& options);

struct RepositoryState {
    std::string branch;
    std::vector<ChangedFile> changed_files;
    ChangeSummary changes;
};

struct ReviewLine {
    enum class Kind { CONTEXT, ADDITION, DELETION, META };

    Kind kind = Kind::CONTEXT;
    std::optional<std::size_t> old_line;
    std::optional<std::size_t> new_line;
    std::string content;
};

struct ReviewHunk {
    std::string header;
    std::vector<ReviewLine> lines;
    std::size_t old_start = 0;
    std::size_t old_count = 0;
    std::size_t new_start = 0;
    std::size_t new_count = 0;
};

struct ReviewFile {
    enum class Kind {
        MODIFIED,
        ADDED,
        DELETED,
        RENAMED,
        COPIED,
        UNTRACKED,
        BINARY,
    };

    std::string old_path;
    std::string new_path;
    Kind kind             = Kind::MODIFIED;
    std::size_t additions = 0;
    std::size_t deletions = 0;
    std::vector<ReviewHunk> hunks;
};

struct RepositoryReview {
    std::vector<ReviewFile> files;
};

using ReviewLoadResult = std::variant<RepositoryReview, std::string>;

ReviewLoadResult parse_git_diff(std::string_view patch);

} // namespace imza
