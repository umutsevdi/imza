#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <stop_token>
#include <string>
#include <string_view>

namespace imza {

struct CommandResult {
    std::string output;
    int exit_code  = 0;
    bool timed_out = false;
    bool spawned   = false;
};

inline bool command_ok(const CommandResult& result)
{
    return result.spawned && !result.timed_out && result.exit_code == 0;
}

// MERGE keeps run_command's usual behavior of folding stderr into `output`
// (a shell command's diagnostics are part of what the user asked to see).
// STDOUT_ONLY discards stderr: for commands whose stdout is parsed - git
// emits CRLF-conversion warnings on stderr that would corrupt the parse -
// and a discarded stream can never fill a pipe and block the child.
enum class StderrCapture { MERGE, STDOUT_ONLY };

// POSIX single-quotes `text` for /bin/sh; Windows wraps it in double quotes.
std::string shell_quote(std::string_view text);
// `env` entries are merged over the inherited environment; empty
// inherits unchanged.
CommandResult run_command(const std::string& command,
    std::chrono::seconds timeout,
    const std::filesystem::path& working_directory = { },
    std::string_view stdin_data                    = { },
    StderrCapture stderr_capture                   = StderrCapture::MERGE,
    const std::map<std::string, std::string>& env  = { });
CommandResult run_attached_command(const std::string& command);
// Launches `command` detached: returns as soon as the child is spawned, so
// the caller keeps its terminal. Used to hand a file to the user's editor
// from inside the TUI.
bool spawn_detached_command(const std::string& command);

// The reaped result of a background process. `exit_code` is 128 + signal
// when a signal killed it.
struct BackgroundExit {
    int exit_code  = -1;
    bool timed_out = false;
};

// Launches `command` detached in its own process group, its stdout and
// stderr written to `output_path` (or /dev/null when empty). Blocks until
// the process exits, `timeout` elapses, or `stop` is requested; returns
// false only when the child could not be spawned. `on_spawned` fires with
// the child's pid right after the fork; `on_exit` fires once with the
// reaped result.
bool spawn_background_command(const std::string& command,
    std::chrono::seconds timeout,
    const std::filesystem::path& working_directory, std::stop_token stop = { },
    const std::function<void(std::uint64_t pid)>& on_spawned  = { },
    const std::map<std::string, std::string>& env             = { },
    const std::filesystem::path& output_path                  = { },
    const std::function<void(const BackgroundExit&)>& on_exit = { });
bool open_browser(std::string_view url);

} // namespace imza
