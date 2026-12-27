#include "tools/bindings.h"

#include "platform/bg_process_subsystem.h"
#include "workspace/environment.h"

#include <chrono>
#include <filesystem>
#include <string>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

namespace fs = std::filesystem;

namespace imza {
namespace {

    // Named by timestamp: the pid is unknown until after the fork.
    std::string new_log_path(const LuaHost& host)
    {
        fs::path dir
            = host.bg_log_directory ? host.bg_log_directory() : fs::path { };
        if (dir.empty() && host.environment != nullptr) {
            if (const auto sys = host.environment->system()) {
                dir = sys->temporary_directory / "bg";
            }
        }
        if (dir.empty()) {
            dir = fs::temp_directory_path() / "imza" / "bg";
        }
        std::error_code ec;
        fs::create_directories(dir, ec);
        const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
                               .count();
        return (dir / (std::to_string(nanos) + ".log")).string();
    }

    std::string owner_of(const LuaHost& host)
    {
        if (host.bg_owner) {
            return host.bg_owner();
        }
        return host.session != nullptr ? host.session->session_id()
                                       : std::string { };
    }

    int binding_bg_shell(lua_State* L)
    {
        ShellRequestArgs args;
        if (const int failed = resolve_shell_request(L, "bg.shell",
                "compose results in Lua instead of chaining with && || ; |",
                DEFAULT_BG_SECONDS, MAX_TASK_SECONDS, args);
            failed != 0) {
            return failed;
        }

        LuaRunContext* run = run_of(L);
        if (!run->host->spawn_bg && run->host->bg_manager == nullptr) {
            return binding_error(L, "bg.shell: unavailable in this context");
        }
        const std::string log   = new_log_path(*run->host);
        const std::string owner = owner_of(*run->host);
        LuaHost::BgHandle handle;
        if (run->host->spawn_bg) {
            handle = run->host->spawn_bg(args.command,
                std::chrono::seconds(args.timeout), args.run_dir, log,
                args.run_env, owner);
        } else if (const auto started = run->host->bg_manager->start(
                       args.command, std::chrono::seconds(args.timeout),
                       args.run_dir, log, args.run_env, owner)) {
            handle = { started->pid, started->log };
        }
        if (handle.pid == 0) {
            record_call(L, "bg.shell", args.command, false);
            return binding_error(L, "bg.shell: failed to start command", true);
        }
        record_call(L, "bg.shell", args.command, true);
        lua_createtable(L, 0, 2);
        lua_pushinteger(L, static_cast<lua_Integer>(handle.pid));
        lua_setfield(L, -2, "pid");
        lua_pushlstring(L, handle.log.data(), handle.log.size());
        lua_setfield(L, -2, "log");
        return 1;
    }

    std::uint64_t check_pid(lua_State* L, const char* binding)
    {
        const lua_Integer pid = luaL_checkinteger(L, 1);
        if (pid <= 0) {
            binding_error(L, std::string(binding) + ": pid must be positive");
        }
        return static_cast<std::uint64_t>(pid);
    }

    void push_status(lua_State* L, const BackgroundProcessStatus& status)
    {
        lua_createtable(L, 0, 4);
        lua_pushinteger(L, status.exit_code);
        lua_setfield(L, -2, "exit_code");
        lua_pushnumber(L, status.duration);
        lua_setfield(L, -2, "duration");
        const char* result = status.running ? "RUNNING"
            : status.timed_out              ? "TIMEOUT"
            : status.exit_code == 0         ? "OK"
                                            : "ERROR";
        lua_pushstring(L, result);
        lua_setfield(L, -2, "status");
        lua_pushboolean(L, status.running ? 1 : 0);
        lua_setfield(L, -2, "running");
    }

    int binding_bg_wait(lua_State* L)
    {
        const std::uint64_t pid = check_pid(L, "bg.wait");
        const long timeout      = opt_integer(L, 2).value_or(0);
        if (timeout < 0) {
            return binding_error(L, "bg.wait: timeout must not be negative");
        }
        LuaRunContext* run = run_of(L);
        if (!run->host->bg_wait && run->host->bg_manager == nullptr) {
            return binding_error(L, "bg.wait: unavailable in this context");
        }
        const std::string owner = owner_of(*run->host);
        std::optional<BackgroundProcessStatus> status;
        {
            ScopedDeadlineCredit credit(*run);
            status = run->host->bg_wait
                ? run->host->bg_wait(pid,
                      std::chrono::milliseconds(timeout * 1000),
                      std::stop_token { }, owner)
                : run->host->bg_manager->wait(pid,
                      std::chrono::milliseconds(timeout * 1000),
                      std::stop_token { }, owner);
        }
        if (!status) {
            record_call(L, "bg.wait", std::to_string(pid), false);
            return binding_error(L,
                "bg.wait: unknown pid " + std::to_string(pid)
                    + ": not started by imza.bg.shell, or its record was "
                      "already cleaned up",
                true);
        }
        record_call(L, "bg.wait", std::to_string(pid), !status->timed_out);
        push_status(L, *status);
        return 1;
    }

    int binding_bg_stop(lua_State* L)
    {
        const std::uint64_t pid = check_pid(L, "bg.stop");
        LuaRunContext* run      = run_of(L);
        if (!run->host->bg_stop && run->host->bg_manager == nullptr) {
            return binding_error(L, "bg.stop: unavailable in this context");
        }
        const std::string owner = owner_of(*run->host);
        std::optional<BackgroundProcessStatus> status;
        {
            ScopedDeadlineCredit credit(*run);
            status = run->host->bg_stop
                ? run->host->bg_stop(pid, owner)
                : run->host->bg_manager->stop_process(pid, owner);
        }
        if (!status) {
            record_call(L, "bg.stop", std::to_string(pid), false);
            return binding_error(L,
                "bg.stop: unknown pid " + std::to_string(pid)
                    + ": not started by imza.bg.shell, or its record was "
                      "already cleaned up",
                true);
        }
        record_call(L, "bg.stop", std::to_string(pid), true);
        push_status(L, *status);
        return 1;
    }

    constexpr LuaMethod BINDINGS[] = {
        {
            "shell",
            binding_bg_shell,
            R"desc((command: string, timeout?: integer=120, workspace?: string,
env?: table<string, string>) returns { pid: integer, log: string }, throws
Starts a command in the background and returns as soon as it is running, so
it outlives this script and a later script can interact with it (e.g. start
a server, then test it with imza.web.fetch). The command's output goes to the returned `log`
file, which exists from spawn on: read it with imza.fs.read for partial
output while it runs and the full output after it exits. `pid` is the
handle for imza.bg.wait and imza.bg.stop.
The process ends on its own exit, after `timeout` seconds (1..600), when
stopped, or when the application exits. Throws when the command could not
start or was denied. Chains and pipelines are rejected, like imza.shell.
`env` maps variable names to values, merged over the inherited
environment.)desc",
            LuaCapability::SHELL,
            "bg.shell: shell access is disabled for this run",
        },
        {
            "wait",
            binding_bg_wait,
            R"desc((pid: integer, timeout?: integer=0) returns BgStatus, throws
Blocks until the background process `pid` exits. With a positive `timeout`
(seconds) it returns after that long even if the process is still running;
without one it waits until exit. Time spent waiting does not consume the
script's execution budget. Returns `{ exit_code, status, running,
duration }` in the imza.shell result shape; a timeout leaves the process
running, and `duration` is the wall-clock seconds since it was spawned.
Throws for a pid imza did not start, or one this run does not own.)desc",
            LuaCapability::SHELL,
            "bg.wait: shell access is disabled for this run",
        },
        {
            "stop",
            binding_bg_stop,
            R"desc((pid: integer) returns BgStatus, throws
Terminates the background process `pid` (its whole process group) and
returns its final status, `duration` being its total run time in seconds.
A process that already exited is left alone and its exit status is
returned. Throws for a pid imza did not start, or one this run does not
own.)desc",
            LuaCapability::SHELL,
            "bg.stop: shell access is disabled for this run",
        },
    };

} // namespace

const LuaModule& bg_module()
{
    static constexpr std::string_view types[] = {
        "BgStatus = { exit_code: integer, status: 'OK' | 'ERROR' | 'TIMEOUT' "
        "| 'RUNNING', running: boolean, duration: number }",
    };
    static constexpr LuaModule MODULE { true, "bg",
        "Start, wait on, and stop background processes. Output goes to a "
        "log file readable with imza.fs.read; the pid is the handle.",
        types, BINDINGS };
    return MODULE;
}

} // namespace imza
