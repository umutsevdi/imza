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

    // Which side of the index the change sits on, from the porcelain XY
    // pair: X (index) and Y (worktree). `??` is UNSTAGED.
    enum class Area { UNSTAGED, STAGED, BOTH };

    std::string path;
    Kind kind = Kind::UNKNOWN;
    Area area = Area::UNSTAGED;

    bool operator==(const ChangedFile&) const = default;
};

// Both sides of the index count as staged: a BOTH row is in the next
// commit and its worktree half can still be restaged.
inline bool is_staged(const ChangedFile& file)
{
    return file.area != ChangedFile::Area::UNSTAGED;
}

struct GitActionResult {
    bool ok { false };
    // Combined stdout/stderr as git reported it; the first line is what the
    // user sees.
    std::string output;
    // git_push only: the upstream already held every commit, so nothing
    // ran and `output` is empty.
    bool up_to_date { false };
};

// Adds `paths` to the index. A path deleted from the worktree is staged as
// a deletion.
GitActionResult git_stage(
    const std::filesystem::path& root, std::span<const std::string> paths);
// Removes `paths` from the index without touching the worktree. Files
// never committed fall back to `rm --cached`, since `restore --staged`
// needs a HEAD.
GitActionResult git_unstage(
    const std::filesystem::path& root, std::span<const std::string> paths);
// Shell command running git with `arguments` anchored to `root`.
std::string git_command(
    const std::filesystem::path& root, std::string_view arguments);

GitActionResult git_commit(
    const std::filesystem::path& root, std::string_view message);
// Quiet push, or `-u origin <branch>` when the branch has no upstream; on
// success the output is the published branch's name. When the upstream
// already has every commit, no push runs and the result is `up_to_date`.
GitActionResult git_push(const std::filesystem::path& root);
std::optional<std::string> git_remote_origin(const std::filesystem::path& root);

struct StagedStat {
    std::size_t files     = 0;
    std::size_t additions = 0;
    std::size_t deletions = 0;
};

// Numstat of the index against HEAD: what the next commit will contain.
StagedStat git_staged_stat(const std::filesystem::path& root);

// Untracked files listed individually, submodules not descended into: the
// status the environment poller and the workspace refresh both consume.
// Nullopt when git did not run cleanly.
std::optional<std::vector<ChangedFile>> git_changed_files(
    const std::filesystem::path& root,
    std::chrono::seconds timeout = std::chrono::seconds { 15 });
std::vector<ChangedFile> parse_git_status(std::string_view status);
// Branch name, empty on a detached HEAD. Nullopt when git did not run
// cleanly.
std::optional<std::string> git_current_branch(const std::filesystem::path& root,
    std::chrono::seconds timeout = std::chrono::seconds { 15 });
std::string normalize_git_branch(std::string_view branch);

// Cheap fingerprint of the repository metadata that changes when the user
// stages work or moves the branch: the `(mtime, size)` of the git directory's
// `index` and `HEAD`. Resolves a `.git` pointer file (worktree, submodule) to
// its real git directory. Nullopt when no repository or neither file exists;
// the caller then falls back to a full refresh.
std::optional<std::uint64_t> git_metadata_stamp(
    const std::filesystem::path& root);

// True while a git process holds the index lock. Only a lock younger than
// `max_age` counts, so a stale one cannot disable polling forever.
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
    // Populated when `keep_lines` is set: '\n'-split lines with one
    // trailing '\r' stripped. Empty for binary or unreadable files.
    std::vector<std::string> line_contents;
};

// Shared untracked-file reader: hashes the raw bytes, counts lines ('\n'
// split plus a final unterminated line), and flags NUL-containing files
// binary. Unreadable files report `readable == false`.
UntrackedFileContent read_untracked_file(
    const std::filesystem::path& path, bool keep_lines);

// Fingerprint covering everything a repository refresh observes: the git
// metadata stamp plus the `(mtime, size, path)` of every file outside
// `.git`, so unstaged edits and new untracked files are detected without
// spawning git. Nullopt when the metadata or the tree walk fails; the
// caller then refreshes unconditionally.
std::optional<std::uint64_t> git_refresh_stamp(
    const std::filesystem::path& root);

struct GitDiffOptions {
    bool renames = false;
    bool numstat = false;
    // The change signature hashes the patch body, so dropping it would miss
    // an edit that leaves the counts unchanged.
    bool patch = false;
    // Recursing into submodules spawns one git status each and dominates the
    // cost on a repo with many.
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
