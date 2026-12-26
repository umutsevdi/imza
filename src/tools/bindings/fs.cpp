#include "tools/bindings.h"

#include "common/language_match.h"
#include "common/text_edit.h"
#include "common/ts_query.h"
#include "common/util.h"
#include "workspace/file_ops.h"
#include "workspace/attachments.h"
#include "workspace/files.h"

#include <tree_sitter/api.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <limits>
#include <locale>
#include <memory>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

namespace imza {

#include "language_registry.inc"

namespace {
    // Terminal marker row appended when a hit cap cuts the result set;
    // file/line are nulled so callers can skip it by type-checking one
    // field. `has_line` distinguishes the grep row (file/line/text) from
    // the ts_query row (file/text).
    void push_truncated_row(lua_State* L, lua_Integer next_index, bool has_line)
    {
        lua_newtable(L);
        lua_pushboolean(L, 0);
        lua_setfield(L, -2, "file");
        if (has_line) {
            lua_pushinteger(L, 0);
            lua_setfield(L, -2, "line");
        }
        lua_pushliteral(L, "[truncated]");
        lua_setfield(L, -2, "text");
        lua_pushboolean(L, 1);
        lua_setfield(L, -2, "truncated");
        lua_rawseti(L, -2, next_index);
    }

    // The fs.list marker: same `truncated = true` convention, with the
    // fields a FileEntry has so a row's shape stays uniform.
    void push_list_truncated_row(lua_State* L, lua_Integer next_index)
    {
        lua_newtable(L);
        lua_pushliteral(L, "[truncated]");
        lua_setfield(L, -2, "path");
        lua_pushliteral(L, "file");
        lua_setfield(L, -2, "type");
        lua_pushboolean(L, 1);
        lua_setfield(L, -2, "truncated");
        lua_rawseti(L, -2, next_index);
    }

    namespace fs = std::filesystem;

    constexpr int MAX_LIST_ENTRIES = 2000;
    constexpr int MAX_GREP_ROWS    = 500;
    constexpr int MAX_LIST_DEPTH   = 5;
    // Ceilings for truncate=false: the model's explicit opt-out of the
    // default caps, still bounded so an uncapped walk cannot run away.
    constexpr int MAX_LIST_ENTRIES_UNCAPPED       = 50000;
    constexpr int MAX_GREP_ROWS_UNCAPPED          = 5000;
    constexpr std::size_t MAX_READ_BYTES_UNCAPPED = 1024 * 1024;

    int binding_read(lua_State* L)
    {
        const std::string path                 = luaL_checkstring(L, 1);
        const std::optional<lua_Integer> first = opt_integer(L, 2);
        const std::optional<lua_Integer> last  = opt_integer(L, 3);
        const bool truncate          = opt_boolean(L, 4).value_or(true);
        const lua_Integer first_line = first.value_or(1);
        if (first_line < 1 || (last.has_value() && *last < first_line)) {
            return binding_error(L,
                "read: line range must be 1-based and last_line >= first_line");
        }

        const ReadFileRequest request { path,
            static_cast<std::size_t>(first_line),
            last.has_value()
                ? std::optional<std::size_t>(static_cast<std::size_t>(*last))
                : std::nullopt };
        std::string target;
        if (const int denied = authorize_target(L, request, path, target)) {
            return denied;
        }

        // Sniff before text loading: a PDF is valid text and would
        // otherwise read as gibberish lines.
        std::string media_error;
        if (auto media = load_media_file(target, media_error)) {
            if (first != std::nullopt || last != std::nullopt) {
                return binding_error(L,
                    "read: " + path + " is media (" + media->media_type
                        + ") and has no lines; read it without a line range to "
                          "return it to the model");
            }
            const std::string display
                = utf8_from_path(path_from_utf8(path).filename());
            const std::string type     = media->media_type;
            const std::uintmax_t bytes = std::filesystem::file_size(target);
            run_of(L)->media.push_back(std::move(*media));
            record_call(L, "fs.read", target, true);
            lua_newtable(L);
            lua_pushliteral(L, "media");
            lua_setfield(L, -2, "kind");
            lua_pushlstring(L, display.data(), display.size());
            lua_setfield(L, -2, "path");
            lua_pushlstring(L, type.data(), type.size());
            lua_setfield(L, -2, "media_type");
            lua_pushinteger(L, static_cast<lua_Integer>(bytes));
            lua_setfield(L, -2, "size");
            return 1;
        }
        if (!media_error.empty()) {
            return binding_error(L, "read: " + media_error);
        }

        std::string err;
        std::string content;
        if (!load_text(target, content, err)) {
            return binding_error(
                L, "read: " + err + " (requested " + path + ")");
        }
        const std::vector<std::string> lines = split_lines(content);
        if (lines.empty()) {
            lua_pushlstring(L, "", 0);
            return 1;
        }
        if (static_cast<std::size_t>(first_line) > lines.size()) {
            return binding_error(L,
                "read: first_line " + std::to_string(first_line)
                    + " exceeds file length " + std::to_string(lines.size())
                    + ": " + path);
        }
        const auto first_row
            = lines.begin() + static_cast<std::ptrdiff_t>(first_line - 1);
        const auto last_row = last.has_value() ? lines.begin()
                + static_cast<std::ptrdiff_t>(std::min<std::size_t>(
                    static_cast<std::size_t>(*last), lines.size()))
                                               : lines.end();
        std::string out
            = join_lines(std::vector<std::string>(first_row, last_row), true);
        out = truncate_marked(std::move(out),
            truncate ? MAX_OUTPUT_BYTES : MAX_READ_BYTES_UNCAPPED);
        lua_pushlstring(L, out.data(), out.size());
        return 1;
    }

    std::string format_kb(std::uintmax_t bytes)
    {
        std::ostringstream os;
        os << std::fixed << std::setprecision(1)
           << static_cast<double>(bytes) / 1024.0;
        std::string s = os.str();
        if (s.size() >= 2 && s.compare(s.size() - 2, 2, ".0") == 0) {
            s = s.substr(0, s.size() - 2);
        }
        return s + " KB";
    }

    void push_list_entry(lua_State* L, const fs::directory_entry& entry,
        const fs::path& root, std::error_code& ec)
    {
        lua_newtable(L);
        std::error_code rec;
        const std::string name
            = portable_string(fs::relative(entry.path(), root, rec));
        lua_pushlstring(L, name.data(), name.size());
        lua_setfield(L, -2, "path");
        const bool directory = entry.is_directory(ec);
        if (directory) {
            lua_pushliteral(L, "dir");
        } else {
            lua_pushliteral(L, "file");
        }
        lua_setfield(L, -2, "type");
        if (!directory) {
            const auto size      = entry.file_size(ec);
            const std::string kb = ec ? "-" : format_kb(size);
            lua_pushlstring(L, kb.data(), kb.size());
            lua_setfield(L, -2, "size");
        }
    }

    int list_directory(lua_State* L, const fs::path& root,
        const std::string& target, int depth, bool show_hidden,
        bool apply_ignores, int ceiling, int* count, bool* truncated)
    {
        std::error_code ec;
        fs::directory_iterator it(
            target, fs::directory_options::skip_permission_denied, ec);
        fs::directory_iterator end;
        if (ec) {
            return binding_error(L, "list: cannot read directory: " + target);
        }
        std::vector<fs::directory_entry> entries;
        for (; it != end; it.increment(ec)) {
            if (ec) {
                break;
            }
            entries.push_back(*it);
        }
        std::sort(entries.begin(), entries.end(),
            [](const fs::directory_entry& a, const fs::directory_entry& b) {
                return a.path().filename() < b.path().filename();
            });
        for (const auto& entry : entries) {
            std::error_code sec;
            const std::string name = entry.path().filename().string();
            if (!show_hidden && !name.empty() && name.front() == '.') {
                continue;
            }
            if (*count >= ceiling) {
                *truncated = true;
                return 0;
            }
            ++*count;
            push_list_entry(L, entry, root, sec);
            lua_rawseti(L, -2, static_cast<lua_Integer>(*count));
            if (depth > 1 && entry.is_directory(sec)) {
                if (apply_ignores && ignored_directory(name)) {
                    continue;
                }
                if (const int failed = list_directory(L, root,
                        entry.path().string(), depth - 1, show_hidden,
                        apply_ignores, ceiling, count, truncated)) {
                    return failed;
                }
            }
        }
        return 0;
    }

    int binding_list(lua_State* L)
    {
        const std::string path = opt_string(L, 1).value_or(".");
        const int depth = static_cast<int>(opt_integer(L, 2).value_or(1));
        const bool show_hidden = opt_boolean(L, 3).value_or(false);
        const bool truncate    = opt_boolean(L, 4).value_or(true);
        const int ceiling
            = truncate ? MAX_LIST_ENTRIES : MAX_LIST_ENTRIES_UNCAPPED;
        if (depth < 1 || depth > MAX_LIST_DEPTH) {
            return binding_error(L,
                "list: depth must be between 1 and "
                    + std::to_string(MAX_LIST_DEPTH));
        }

        const ListDirectoryRequest request { path, depth, show_hidden };
        std::string target;
        if (const int denied = authorize_target(L, request, path, target)) {
            return denied;
        }

        std::error_code ec;
        if (!fs::is_directory(fs::path(target), ec)) {
            return binding_error(L,
                "list: no such directory: " + path + " (looked for " + target
                    + ")");
        }

        lua_newtable(L);
        int count      = 0;
        bool truncated = false;
        // A directory the caller named explicitly is listed as given.
        const bool apply_ignores = path == ".";
        if (const int failed
            = list_directory(L, fs::path(target), target, depth, show_hidden,
                apply_ignores, ceiling, &count, &truncated)) {
            return failed;
        }
        if (truncated) {
            push_list_truncated_row(L, count + 1);
        }
        return 1;
    }

    enum class GrepFileResult { COMPLETE, BINARY, UNREADABLE, TIMED_OUT };

    struct GrepState {
        lua_State* lua;
        const std::regex& expression;
        std::chrono::steady_clock::time_point deadline;
        int ceiling    = MAX_GREP_ROWS;
        int rows       = 0;
        bool truncated = false;
    };

    bool grep_timed_out(const GrepState& state)
    {
        return std::chrono::steady_clock::now() >= state.deadline;
    }

    void push_grep_row(GrepState& state, const fs::path& file,
        std::size_t line_number, const std::string& text)
    {
        ++state.rows;
        lua_newtable(state.lua);
        const std::string name = utf8_from_path(file);
        lua_pushlstring(state.lua, name.data(), name.size());
        lua_setfield(state.lua, -2, "file");
        lua_pushinteger(state.lua, static_cast<lua_Integer>(line_number));
        lua_setfield(state.lua, -2, "line");
        lua_pushlstring(state.lua, text.data(), text.size());
        lua_setfield(state.lua, -2, "text");
        lua_rawseti(state.lua, -2, static_cast<lua_Integer>(state.rows));
    }

    GrepFileResult grep_file(GrepState& state, const fs::path& file)
    {
        std::ifstream input(file, std::ios::binary);
        if (!input) {
            return GrepFileResult::UNREADABLE;
        }

        // One pass: probe the first block for NUL, then continue the same
        // stream line by line.
        char probe[8192];
        input.read(probe, sizeof(probe));
        const std::streamsize probed = input.gcount();
        if (std::find(probe, probe + probed, '\0') != probe + probed) {
            return GrepFileResult::BINARY;
        }
        input.clear();
        input.seekg(0);
        if (!input) {
            return GrepFileResult::UNREADABLE;
        }

        std::string line;
        std::size_t line_number = 0;
        while (std::getline(input, line)) {
            if (grep_timed_out(state)) {
                return GrepFileResult::TIMED_OUT;
            }
            ++line_number;
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (!std::regex_search(line, state.expression)) {
                continue;
            }
            if (state.rows >= state.ceiling) {
                state.truncated = true;
                return GrepFileResult::COMPLETE;
            }
            push_grep_row(state, file, line_number, line);
        }
        return input.eof() ? GrepFileResult::COMPLETE
                           : GrepFileResult::UNREADABLE;
    }

    int grep_run(lua_State* L, const std::regex& expression,
        const fs::path& target, bool apply_ignores, int ceiling,
        std::chrono::seconds timeout)
    {
        const std::string timed_out_message = "grep: search timed out after "
            + std::to_string(timeout.count()) + " seconds";
        GrepState state { L, expression,
            std::chrono::steady_clock::now() + timeout, ceiling };
        lua_newtable(L);

        std::error_code ec;
        const fs::file_status target_status = fs::status(target, ec);
        if (ec) {
            return binding_error(
                L, "grep: cannot inspect target: " + utf8_from_path(target));
        }
        if (fs::is_regular_file(target_status)) {
            const GrepFileResult result = grep_file(state, target);
            if (result == GrepFileResult::TIMED_OUT) {
                return binding_error(L, timed_out_message);
            }
            if (result == GrepFileResult::UNREADABLE) {
                return binding_error(
                    L, "grep: cannot read file: " + utf8_from_path(target));
            }
        } else if (fs::is_directory(target_status)) {
            FileWalkOptions options;
            options.root          = fs::path(target);
            options.apply_ignores = apply_ignores;
            options.deadline      = state.deadline;
            bool walk_truncated   = false;
            for_each_file(
                options,
                [&](const fs::path& relative) {
                    if (state.truncated) {
                        return false;
                    }
                    if (grep_timed_out(state)) {
                        return false;
                    }
                    const fs::path file         = options.root / relative;
                    const GrepFileResult result = grep_file(state, file);
                    if (result == GrepFileResult::TIMED_OUT) {
                        return false;
                    }
                    return true;
                },
                walk_truncated);
            if (walk_truncated && !state.truncated) {
                state.truncated = true;
            }
        } else {
            return binding_error(L,
                "grep: target is not a file or directory: "
                    + utf8_from_path(target));
        }

        if (state.truncated) {
            push_truncated_row(L, state.rows + 1, true);
        }
        return 1;
    }

    int binding_grep(lua_State* L)
    {
        const std::string path    = opt_string(L, 1).value_or(".");
        const std::string pattern = luaL_checkstring(L, 2);
        const long timeout        = std::clamp<long>(
            opt_integer(L, 3).value_or(10), 1, MAX_SCRIPT_SECONDS);
        const bool ignore_case = opt_boolean(L, 4).value_or(false);
        const bool truncate    = opt_boolean(L, 5).value_or(true);
        if (pattern.empty()) {
            return binding_error(L, "grep: pattern must be a non-empty string");
        }

        std::regex expression;
        expression.imbue(std::locale::classic());
        try {
            auto flags = std::regex_constants::extended;
            if (ignore_case) {
                flags |= std::regex_constants::icase;
            }
            expression.assign(pattern, flags);
        } catch (const std::regex_error& error) {
            std::string message
                = "grep: invalid POSIX extended regular expression: "
                + std::string(error.what());
            // The common porting slip: Perl-style \s \d \w classes do not
            // exist in POSIX ERE, which spells them [[:space:]] and such.
            for (std::size_t i = 0; i + 1 < pattern.size(); ++i) {
                if (pattern[i] != '\\') {
                    continue;
                }
                if (std::isalpha(static_cast<unsigned char>(pattern[i + 1]))) {
                    message += "; POSIX ERE has no backslash-letter classes "
                               "such as \\s or \\d: use [[:space:]], "
                               "[[:digit:]]";
                    break;
                }
                ++i; // skip the escaped char, so \\s is not a class
            }
            return binding_error(L, message);
        }

        const FindFilesRequest request { path_from_utf8(path), pattern };
        std::string target;
        if (const int denied = authorize_target(L, request, path, target)) {
            return denied;
        }

        // "." means "search the workspace"; a named directory is
        // searched as given.
        return grep_run(L, expression, fs::path(target), path == ".",
            truncate ? MAX_GREP_ROWS : MAX_GREP_ROWS_UNCAPPED,
            std::chrono::seconds(timeout));
    }

    // The run's record for `target`, or nullptr when the file has not been
    // mutated yet this run.
    FileMutation* find_mutation(LuaRunContext* run, const std::string& target)
    {
        for (FileMutation& m : run->mutations) {
            if (m.path == target) {
                return &m;
            }
        }
        return nullptr;
    }

    // Reads the file at `target` (the run's cached latest once touched),
    // applies `transform`, persists, and records the net mutation for the
    // run's final diff. `whole_file` (imza.fs.write) tolerates a missing
    // target: the original is then empty, so a fresh file diffs from blank.
    bool apply_file_mutation(lua_State* L, const std::string& target,
        const std::function<std::optional<std::string>(
            const std::string&, std::string&)>& transform,
        std::string& err, bool whole_file = false)
    {
        LuaRunContext* run     = run_of(L);
        FileMutation* mutation = find_mutation(run, target);
        std::string original;
        std::string content;
        // Content alone cannot say: an existing empty file and a missing
        // one both read as "", but only the missing one is a creation.
        bool existed = false;
        if (mutation != nullptr) {
            original = mutation->original;
            content  = mutation->latest;
            existed  = mutation->existed;
        } else {
            // load_text distinguishes a missing file (whole_file: a fresh
            // write from empty) from unreadable content (always an error).
            if (!load_text(target, content, err)) {
                if (!whole_file || !err.starts_with("no such file")) {
                    return false;
                }
                err.clear();
                content.clear();
            } else {
                existed = true;
            }
            original = content;
        }
        std::optional<std::string> next = transform(content, err);
        if (!next) {
            return false;
        }
        if (!save_text(target, *next, err)) {
            return false;
        }
        // The undo record is per call, before the net mutation collapses.
        const FileChange::Kind kind
            = existed ? FileChange::Kind::MODIFIED : FileChange::Kind::ADDED;
        run->changes.push_back({ target, content, *next, kind });
        if (mutation == nullptr) {
            run->mutations.push_back({ target, original, *next, kind });
            run->mutations.back().existed = existed;
        } else {
            mutation->latest = *next;
        }
        return true;
    }

    int binding_file_insert(lua_State* L)
    {
        const std::string path = luaL_checkstring(L, 1);
        const std::string text = luaL_checkstring(L, 2);
        lua_Integer line       = 0;
        if (const auto given = opt_integer(L, 3)) {
            line = *given;
            if (line < 1) {
                return binding_error(L, "fs.insert: line must be 1-based");
            }
        }

        const InsertFileRequest request { path, text,
            line > 0
                ? std::optional<std::size_t>(static_cast<std::size_t>(line))
                : std::nullopt };
        std::string target;
        if (const int denied = authorize_target(L, request, path, target)) {
            return denied;
        }

        std::string err;
        const std::size_t at = static_cast<std::size_t>(line);
        if (!apply_file_mutation(
                L, target,
                [&](const std::string& content, std::string& error) {
                    return insert_text(content, text, at, error);
                },
                err)) {
            return binding_error(L,
                "fs.insert: " + target + ": " + err
                    + (err.starts_with("no such file")
                            ? " (use fs.write to create it)"
                            : ""));
        }
        return 0;
    }

    int binding_file_edit(lua_State* L)
    {
        const std::string path  = luaL_checkstring(L, 1);
        const std::string old   = luaL_checkstring(L, 2);
        const std::string fresh = luaL_checkstring(L, 3);
        lua_Integer count       = 1;
        if (const auto given = opt_integer(L, 4)) {
            count = *given;
            if (count < 0) {
                return binding_error(L, "fs.edit: count must be 0 or more");
            }
        }
        if (old.empty()) {
            return binding_error(L, "fs.edit: old must be non-empty");
        }

        const EditFileRequest request { path, old, fresh,
            static_cast<std::size_t>(count) };
        std::string target;
        if (const int denied = authorize_target(L, request, path, target)) {
            return denied;
        }

        std::string err;
        if (!apply_file_mutation(
                L, target,
                [&](const std::string& content, std::string& error) {
                    return replace_text(content, old, fresh,
                        static_cast<std::size_t>(count), error);
                },
                err)) {
            return binding_error(L, "fs.edit: " + target + ": " + err);
        }
        return 0;
    }

    int binding_file_write(lua_State* L)
    {
        const std::string path = luaL_checkstring(L, 1);
        const std::string text = luaL_checkstring(L, 2);

        const WriteFileRequest request { path, text };
        std::string target;
        if (const int denied = authorize_target(L, request, path, target)) {
            return denied;
        }

        std::string err;
        if (!apply_file_mutation(
                L, target,
                [&](const std::string&, std::string&) {
                    return std::optional<std::string>(text);
                },
                err, true)) {
            return binding_error(L, "fs.write: " + target + ": " + err);
        }
        return 0;
    }

    int binding_mkdir(lua_State* L)
    {
        const std::string path = luaL_checkstring(L, 1);
        const MakeDirectoryRequest request { path };
        std::string target;
        if (const int denied = authorize_target(L, request, path, target)) {
            return denied;
        }
        std::error_code exists_error;
        const bool existed = std::filesystem::exists(target, exists_error);
        std::string err;
        if (!make_directories(target, err)) {
            return binding_error(L, "fs.mkdir: " + err);
        }
        if (!existed) {
            FileChange change { target, "", "", FileChange::Kind::ADDED };
            change.directory = true;
            run_of(L)->changes.push_back(std::move(change));
        }
        return 0;
    }

    // Shared by fs.copy and fs.move. The destination is the authorized
    // target, so the path checks and any session grant apply where the
    // effect lands.
    int transfer_binding(lua_State* L, bool move)
    {
        const std::string raw_source = luaL_checkstring(L, 1);
        const std::string path       = luaL_checkstring(L, 2);
        const std::string label      = move ? "fs.move" : "fs.copy";

        const CopyFileRequest request { raw_source, path };
        const GateOutcome authorized = authorize_filesystem(L, request);
        if (!authorized.filesystem) {
            return binding_error(L, authorized.denial, true);
        }
        const auto& canonical = std::get<CopyFileRequest>(*authorized.filesystem);
        const std::string source = canonical.source.string();
        const std::string target = canonical.target.string();

        // The destination is a creation; a move also removes the source,
        // so both sides show in the run's diff.
        std::string content;
        std::string read_error;
        const bool have_source = load_text(source, content, read_error);
        // Existence and readability are separate: an unreadable target
        // still existed, so it must never be recorded as a creation.
        std::string overwritten;
        std::error_code exists_error;
        const bool existed = std::filesystem::exists(target, exists_error);
        const bool readable
            = existed && load_text(target, overwritten, read_error);

        std::string err;
        if (!transfer_file(source, target, move, err)) {
            return binding_error(L, label + ": " + err);
        }
        LuaRunContext* run = run_of(L);
        if (have_source) {
            const FileChange::Kind kind = existed ? FileChange::Kind::MODIFIED
                                                  : FileChange::Kind::ADDED;
            if (FileMutation* existing = find_mutation(run, target)) {
                existing->latest = content;
                if (existing->kind == FileChange::Kind::REMOVED) {
                    existing->kind = existing->existed
                        ? FileChange::Kind::MODIFIED
                        : FileChange::Kind::ADDED;
                }
            } else {
                run->mutations.push_back({ target, readable ? overwritten : "",
                    content, kind, existed });
            }
            // An unreadable overwrite cannot be inverted; the diff still
            // shows the write.
            if (!existed || readable) {
                run->changes.push_back({ target, overwritten, content, kind });
            }
            if (move) {
                run->changes.push_back(
                    { source, content, "", FileChange::Kind::REMOVED });
                if (FileMutation* existing = find_mutation(run, source)) {
                    existing->latest.clear();
                    existing->kind = FileChange::Kind::REMOVED;
                } else {
                    run->mutations.push_back(
                        { source, content, "", FileChange::Kind::REMOVED });
                }
                record_call(L, "fs.move", source, true);
            }
        }
        return 0;
    }

    int binding_file_copy(lua_State* L) { return transfer_binding(L, false); }

    int binding_file_move(lua_State* L) { return transfer_binding(L, true); }

    int binding_remove(lua_State* L)
    {
        const std::string path = luaL_checkstring(L, 1);
        const RemoveRequest request { path };
        std::string target;
        if (const int denied = authorize_target(L, request, path, target)) {
            return denied;
        }
        // Read before deleting so the run shows a deletion diff. A
        // directory still needs a record, or the next /undo would skip over
        // it and revert an unrelated earlier file.
        std::string original;
        std::string read_error;
        const bool is_file = load_text(target, original, read_error);
        std::error_code status_error;
        const bool is_directory
            = std::filesystem::is_directory(target, status_error);
        std::string err;
        if (!remove_path(target, err)) {
            return binding_error(L, "fs.remove: " + err);
        }
        LuaRunContext* run = run_of(L);
        if (is_file) {
            run->changes.push_back(
                { target, original, "", FileChange::Kind::REMOVED });
            if (FileMutation* existing = find_mutation(run, target)) {
                existing->latest.clear();
                existing->kind = FileChange::Kind::REMOVED;
            } else {
                run->mutations.push_back(
                    { target, original, "", FileChange::Kind::REMOVED });
            }
        } else if (is_directory) {
            FileChange change { target, "", "", FileChange::Kind::REMOVED };
            change.directory = true;
            run->changes.push_back(std::move(change));
        }
        return 0;
    }

    // Per-node text cap: enough to identify a node without shipping
    // whole translation units back to the model.
    constexpr std::size_t MAX_TS_NODE_TEXT          = 400;
    constexpr std::size_t MAX_TS_NODE_TEXT_UNCAPPED = 16 * 1024;
    constexpr std::size_t MAX_TS_MATCHES            = 200;
    constexpr std::size_t MAX_TS_MATCHES_UNCAPPED   = 5000;

    const TSLanguage* language_for_path(std::string_view path)
    {
        const LanguageEntry* entry
            = match_language_entry<LanguageEntry>(LANGUAGE_ENTRIES, path);
        return entry == nullptr ? nullptr : entry->load_language();
    }

    // One fresh parser per call: a script parses a handful of files, so
    // the UI's cached-parser machinery is not worth its locking here.
    TsParserPtr make_parser(const TSLanguage* language)
    {
        TsParserPtr parser(ts_parser_new());
        if (parser == nullptr
            || !ts_parser_set_language(parser.get(), language)) {
            parser.reset();
        }
        return parser;
    }

    std::string_view ts_node_text(std::string_view code, const TSNode& node)
    {
        return code.substr(ts_node_start_byte(node),
            ts_node_end_byte(node) - ts_node_start_byte(node));
    }

    struct Parsed {
        std::string code;
        TsTreePtr tree;
    };

    // Loads and parses `path`; the caller has already resolved the
    // grammar. Nullopt only after the binding error has been raised.
    std::optional<Parsed> parse_file(
        lua_State* L, const TSLanguage* language, const std::string& path)
    {
        if (language == nullptr) {
            binding_error(L, "ts_query: no grammar registered for: " + path);
            return std::nullopt;
        }
        std::string err;
        std::string code;
        if (!load_text(path, code, err)) {
            binding_error(L, "ts_query: " + err + " (looked for " + path + ")");
            return std::nullopt;
        }
        if (code.size() > std::numeric_limits<std::uint32_t>::max()) {
            binding_error(L, "ts_query: file too large: " + path);
            return std::nullopt;
        }
        const TsParserPtr parser = make_parser(language);
        if (parser == nullptr) {
            binding_error(L, "ts_query: cannot create parser for: " + path);
            return std::nullopt;
        }
        TsTreePtr tree(ts_parser_parse_string(parser.get(), nullptr,
            code.data(), static_cast<uint32_t>(code.size())));
        if (tree == nullptr) {
            binding_error(L, "ts_query: parse failed: " + path);
            return std::nullopt;
        }
        return Parsed { std::move(code), std::move(tree) };
    }

    std::string query_error_message(
        TSQueryError error, std::string_view query, uint32_t offset)
    {
        const char* kind = "syntax error";
        switch (error) {
        case TSQueryErrorSyntax: break;
        case TSQueryErrorNodeType: kind = "unknown node type"; break;
        case TSQueryErrorField: kind = "unknown field"; break;
        case TSQueryErrorCapture: kind = "invalid capture"; break;
        case TSQueryErrorStructure: kind = "pattern structure error"; break;
        case TSQueryErrorLanguage: kind = "language error"; break;
        case TSQueryErrorNone: break;
        }
        // The offset lands at or after the offending token; show the
        // nearby tail of the query so the message identifies it.
        const std::size_t begin = offset > 40 ? offset - 40 : 0;
        std::string_view tail   = query.substr(begin, offset - begin);
        return "ts_query: " + std::string(kind) + " at byte "
            + std::to_string(offset) + " near \""
            + std::string(tail.substr(
                tail.find_first_not_of(" \t\n") == std::string::npos
                    ? 0
                    : tail.find_first_not_of(" \t\n")))
            + "\"";
    }

    // Null only after the binding error has been raised.
    TsQueryPtr compile_query(
        lua_State* L, const TSLanguage* language, const std::string& query)
    {
        uint32_t offset   = 0;
        TSQueryError type = TSQueryErrorNone;
        TsQueryPtr compiled(ts_query_new(language, query.data(),
            static_cast<uint32_t>(query.size()), &offset, &type));
        if (compiled == nullptr) {
            binding_error(L, query_error_message(type, query, offset));
        }
        return compiled;
    }

    void push_match_row(lua_State* L, const std::string& file,
        const TSQuery* query, const TSQueryMatch& match, std::string_view code,
        bool truncate)
    {
        lua_newtable(L);
        lua_pushlstring(L, file.data(), file.size());
        lua_setfield(L, -2, "file");
        lua_newtable(L);
        for (uint16_t i = 0; i < match.capture_count; ++i) {
            const TSNode node = match.captures[i].node;
            uint32_t length   = 0;
            const char* raw   = ts_query_capture_name_for_id(
                query, match.captures[i].index, &length);
            lua_pushlstring(L, raw, length);
            lua_newtable(L);
            const std::string_view kind(ts_node_type(node));
            lua_pushlstring(L, kind.data(), kind.size());
            lua_setfield(L, -2, "kind");
            const std::string body = truncate_marked(ts_node_text(code, node),
                truncate ? MAX_TS_NODE_TEXT : MAX_TS_NODE_TEXT_UNCAPPED);
            lua_pushlstring(L, body.data(), body.size());
            lua_setfield(L, -2, "text");
            lua_pushinteger(L, ts_node_start_point(node).row + 1);
            lua_setfield(L, -2, "start_line");
            lua_pushinteger(L, ts_node_end_point(node).row + 1);
            lua_setfield(L, -2, "end_line");
            lua_settable(L, -3);
        }
        lua_setfield(L, -2, "captures");
    }

    struct TsQueryState {
        lua_State* lua;
        std::size_t ceiling = MAX_TS_MATCHES;
        bool truncate       = true;
        std::size_t rows    = 0;
        bool truncated      = false;
    };

    // Appends one row per match; false once the match cap is hit.
    bool ts_query_run_file(TsQueryState& state, const TSQuery* query,
        const TsPredicateSet& predicates, const Parsed& parsed,
        const std::string& file)
    {
        lua_State* L = state.lua;
        TsQueryCursorPtr cursor(ts_query_cursor_new());
        if (cursor == nullptr) {
            binding_error(L, "ts_query: cannot create query cursor");
        }
        ts_query_cursor_exec(
            cursor.get(), query, ts_tree_root_node(parsed.tree.get()));

        TSQueryMatch match;
        while (ts_query_cursor_next_match(cursor.get(), &match)) {
            if (!ts_predicates_hold(predicates, query, match, parsed.code)) {
                continue;
            }
            if (state.rows >= state.ceiling) {
                state.truncated = true;
                return false;
            }
            ++state.rows;
            push_match_row(L, file, query, match, parsed.code, state.truncate);
            lua_rawseti(L, -2, static_cast<lua_Integer>(state.rows));
        }
        return true;
    }

    // Per-language compiled queries for a directory walk: grammars
    // interleave, and a query is bound to one language.
    struct QueryCache {
        struct Entry {
            const TSLanguage* language;
            TsQueryPtr query;
            TsPredicateSet predicates;
        };
        std::vector<Entry> entries;

        const Entry* get_or_compile(
            lua_State* L, const TSLanguage* language, const std::string& query)
        {
            for (const Entry& entry : entries) {
                if (entry.language == language) {
                    return &entry;
                }
            }
            TsQueryPtr compiled = compile_query(L, language, query);
            if (compiled == nullptr) {
                return nullptr;
            }
            Entry entry { language, std::move(compiled), { } };
            entry.predicates = ts_compile_predicates(entry.query.get());
            entries.push_back(std::move(entry));
            return &entries.back();
        }
    };

    int binding_ts_query(lua_State* L)
    {
        const std::string path  = opt_string(L, 1).value_or(".");
        const std::string query = luaL_checkstring(L, 2);
        const bool truncate     = opt_boolean(L, 3).value_or(true);
        if (query.empty()) {
            return binding_error(
                L, "ts_query: query must be a non-empty string");
        }

        const FindFilesRequest request { path_from_utf8(path), query };
        std::string target;
        if (const int denied = authorize_target(L, request, path, target)) {
            return denied;
        }

        std::error_code ec;
        const fs::file_status status = fs::status(fs::path(target), ec);
        if (ec) {
            return binding_error(
                L, "ts_query: cannot inspect target: " + target);
        }

        lua_newtable(L);
        TsQueryState state { L,
            truncate ? MAX_TS_MATCHES : MAX_TS_MATCHES_UNCAPPED, truncate };
        if (fs::is_regular_file(status)) {
            const TSLanguage* language = language_for_path(target);
            if (language == nullptr) {
                return binding_error(
                    L, "ts_query: no grammar registered for: " + path);
            }
            // Compile first: an invalid pattern is a script bug and
            // should not depend on the target being parseable.
            const TsQueryPtr compiled = compile_query(L, language, query);
            if (compiled == nullptr) {
                return 2;
            }
            const auto parsed = parse_file(L, language, target);
            if (!parsed) {
                return 2;
            }

            ts_query_run_file(state, compiled.get(),
                ts_compile_predicates(compiled.get()), *parsed, target);
        } else if (fs::is_directory(status)) {
            const LuaRunContext& run = *run_of(L);
            QueryCache cache;
            FileWalkOptions options;
            options.root          = fs::path(target);
            options.apply_ignores = path == ".";
            options.deadline      = run.deadline;
            bool walk_truncated   = false;
            for_each_file(
                options,
                [&](const fs::path& relative) {
                    if (state.rows >= state.ceiling) {
                        state.truncated = true;
                        return false;
                    }
                    if (std::chrono::steady_clock::now() > run.deadline) {
                        return false;
                    }
                    const std::string file
                        = utf8_from_path(options.root / relative);
                    const TSLanguage* language = language_for_path(file);
                    if (language == nullptr) {
                        // Unrecognized files are skipped, not errors.
                        return true;
                    }
                    const auto parsed = parse_file(L, language, file);
                    if (!parsed) {
                        return false;
                    }
                    const QueryCache::Entry* compiled
                        = cache.get_or_compile(L, language, query);
                    if (compiled == nullptr) {
                        return false;
                    }
                    return ts_query_run_file(state, compiled->query.get(),
                        compiled->predicates, *parsed, file);
                },
                walk_truncated);
            if (walk_truncated && !state.truncated) {
                state.truncated = true;
            }
        } else {
            return binding_error(
                L, "ts_query: target is not a file or directory: " + path);
        }

        if (state.truncated) {
            push_truncated_row(
                L, static_cast<lua_Integer>(state.rows + 1), false);
        }
        return 1;
    }

    constexpr LuaMethod BINDINGS[] = {
        {
            "read",
            binding_read,
            R"desc((path: string, first_line?: integer=1, last_line?: integer=nil,
truncate?: bool=true) returns string | MediaFile, throws
Read the file at `path` returning its content.
first_line..last_line inclusive omit last_line to read to the end.
Throws on no such file, first_line past the end, last_line < first_line, or a
binary file. Over 64 KB is cut and marked "[truncated]" (1 MB with
`truncate=false`).
A file sniffed as an image (PNG, JPEG, GIF, WebP) or PDF instead returns
a {kind="media", path, media_type, size} descriptor and sends the file
itself to the model as viewable media; call it without a line range
(media files have no lines). Media over 8 MB throws.)desc",
        },
        {
            "list",
            binding_list,
            R"desc((path?: string=".", depth?: integer=1, show_hidden?: bool=false,
truncate?: bool=true) returns FileEntry[], throws
List files and directories in `path`, returning their paths and sizes.
Paths are relative to the requested directory. Filename-sorted listing;
depth (1..5) descends into subdirectories and their entries come back flat.
`size` is absent for directories and "-" when unreadable.
Capped at 2000 entries (50000 with `truncate=false`); a final row has
`truncated = true` and `path = "[truncated]"`, so skip it before reading
fields. Throws when the directory is missing or unreadable.)desc",
        },
        {
            "grep",
            binding_grep,
            R"desc((path: string, pattern: string, timeout?: integer=10,
ignore_case?: bool=false, truncate?: bool=true) returns GrepHit[], throws
Run a POSIX extended regex (not a Lua pattern) over a file or directory tree,
one hit per matching line. POSIX ERE has no `\s`-style classes: spell
them `[[:space:]]`, `[[:digit:]]`, and so on; `ignore_case=true` matches
case-insensitively.
Directory walks skip ignored paths (.git, build output, dependencies), so
searching "." is fast even in a repository with a large build tree; a path
you name explicitly is searched as given.
Capped at 500 hits (5000 with `truncate=false`); a final row with
`truncated = true` marks the cut, so skip it before reading fields.)desc",
        },
        {
            "insert",
            binding_file_insert,
            R"desc((path: string, text: string, line?: integer=nil) throws
Inserts text before the 1-based line, pushing it down; omit line to
append at the end. Throws when the line is past the end of the file or
the file is missing (use fs.write to create it).)desc",
        },
        {
            "edit",
            binding_file_edit,
            R"desc((path: string, old: string, new: string, count?: integer=1) throws
Replaces the first count occurrences of old with new; count=0 replaces all.
Old is an exact literal match, so include enough surrounding text to be unique.
Throws when old is empty or not found; wrap in pcall when not-found is
expected.)desc",
        },
        {
            "write",
            binding_file_write,
            R"desc((path: string, text: string) throws
Replaces the file's entire content, creating it (and missing parent
directories) if absent.
Prefer insert/edit for targeted changes; this discards everything else.)desc",
        },
        {
            "mkdir",
            binding_mkdir,
            R"desc((path: string) throws
Creates the directory at `path` and every missing parent. Relative paths
resolve against the session working directory.
Write-class: automatic inside trusted roots in Build mode, asking outside
them, rejected in Plan mode. Throws when a non-directory file occupies the
path or the nearest existing parent is not a directory.)desc",
        },
        {
            "remove",
            binding_remove,
            R"desc((path: string) throws
Removes a file, or a directory only when it is empty.
Always asks for approval — inside the workspace included — unless a session
grant already covers the path; rejected in Plan mode. Throws when the target
is missing, when the directory is not empty, or when the path is the working
directory, the project root, or an ancestor of either.)desc",
        },
        {
            "copy",
            binding_file_copy,
            R"desc((source: string, target: string) throws
Copies a regular file from `source` to `target`, creating missing parent
directories. Write-class on the destination: automatic inside trusted roots
in Build mode, asking outside them, rejected in Plan mode. Throws when the
source is missing or not a regular file, or the destination cannot be
written.)desc",
        },
        {
            "move",
            binding_file_move,
            R"desc((source: string, target: string) throws
Moves a regular file from `source` to `target`, creating missing parent
directories. Copies first and removes the source only on success, so a
failure never loses the original. Write-class on the destination, with the
same rules as fs.copy.)desc",
        },
        {
            "ts_query",
            binding_ts_query,
            R"desc((path: string, query: string, truncate?: bool=true) returns TsQueryMatch[], throws
Run a tree-sitter query over a file, or over every grammar-recognized
file under a directory. `query` is the standard tree-sitter S-expression
pattern language: node types, fields, captures, quantifiers, alternations,
and the portable predicates (#eq?, #not-eq?, #match?, #not-match?,
#any-of?, #not-any-of?); captures are keyed by name.
A single-file target with no registered grammar throws; a directory skips
files without one. Directory walks also enforce the run's time budget.
Capped at 200 matches (5000 with `truncate=false`, which raises
the 400-character capture text cap to 16 KB), followed by a marker row
whose text is "[truncated]".)desc",
        },
    };

} // namespace

const LuaModule& fs_module()
{
    static constexpr std::string_view types[] = {
        "FileEntry = { path: string, type: \\\"file\\\" | \\\"dir\\\", size?: "
        "string, truncated?: bool }",
        "GrepHit = { file: string, line: integer, text: string }",
        "TsCapture = { kind: string, text: string, start_line: integer, "
        "end_line: integer }",
        "TsQueryMatch = { file: string, captures: { [name]: TsCapture } }",
    };
    static constexpr LuaModule MODULE { true, "fs",
        "Filesystem inspection and mutation.", types, BINDINGS };
    return MODULE;
}

} // namespace imza
