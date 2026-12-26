#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>

#include "common/util.h"
#include "network/json.h"
#include "runtime/bg_process_subsystem.h"
#include "test_fs.h"
#include "test_helpers.h"
#include "test_platform.h"
#include "tools/lua.h"
#include "tools/tool.h"

namespace fs = std::filesystem;

namespace {

imza::ToolOutput run_lua_timeout(
    const std::string& script, long timeout, imza::LuaHost host = { })
{
    auto state            = imza::make_lua_state();
    const imza::Tool tool = imza::make_lua_tool(*state, std::move(host));
    imza::ToolCallRequest req;
    req.name             = "lua";
    imza::JsonValue args = imza::JsonValue::object_t { };
    args.get<imza::JsonValue::object_t>()["script"] = imza::JsonValue(script);
    args.get<imza::JsonValue::object_t>()["timeout"]
        = imza::JsonValue(static_cast<double>(timeout));
    req.args = imza::json_dump(args);
    return imza::dispatch_tool({ &tool, 1 }, req);
}

} // namespace

TEST_CASE("imza.sleep parks in seconds without spending the budget")
{
    // A 1s budget and a 1s park: without deadline credit the next instruction
    // after the sleep would trip the hook. The elapsed floor is what pins the
    // argument down to seconds rather than milliseconds.
    const auto started = std::chrono::steady_clock::now();
    const imza::ToolOutput out
        = run_lua_timeout("imza.sleep(1)\nprint('alive')", 1);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text.find("alive") != std::string::npos);
    CHECK(elapsed >= std::chrono::milliseconds(900));
}

TEST_CASE("imza.sleep rejects a negative duration")
{
    const imza::ToolOutput out = imza::test::run_lua("imza.sleep(-1)");
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(out.text.find("negative") != std::string::npos);
}

TEST_CASE("imza.sleep bails out when the turn is interrupted")
{
    imza::LuaHost host;
    host.interrupted = [] { return true; };
    const imza::ToolOutput out
        = imza::test::run_lua("imza.sleep(60)\nprint('dead')", host);
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(out.text.find("interrupted") != std::string::npos);
    CHECK(out.text.find("dead") == std::string::npos);
}

TEST_CASE("the background timeout is clamped to the ceiling")
{
    // Timeouts clamp rather than fail, so the ceiling shows up as the value
    // the host is handed.
    std::chrono::seconds seen_timeout { 0 };
    imza::LuaHost host;
    host.shell_enabled = true;
    host.spawn_bg
        = [&](const std::string&, std::chrono::seconds timeout,
              const std::string&, const std::string&,
              const std::map<std::string, std::string>&, const std::string&) {
              seen_timeout = timeout;
              return imza::LuaHost::BgHandle { 4242, "" };
          };
    const imza::ToolOutput out
        = imza::test::run_lua("imza.bg.shell('true', 9999)", host);
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(seen_timeout == std::chrono::seconds(600));
}

TEST_CASE("imza.bg.shell fails closed without a background host")
{
    imza::LuaHost host;
    host.shell_enabled = true;
    const imza::ToolOutput out
        = imza::test::run_lua("imza.bg.shell('true')", host);
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(out.text.find("unavailable") != std::string::npos);
}

TEST_CASE("imza.bg.shell rejects chained commands")
{
    imza::LuaHost host;
    host.shell_enabled = true;
    host.spawn_bg
        = [](const std::string&, std::chrono::seconds, const std::string&,
              const std::string&, const std::map<std::string, std::string>&,
              const std::string&) { return imza::LuaHost::BgHandle { 1, "" }; };
    const imza::ToolOutput out
        = imza::test::run_lua("imza.bg.shell('true && true')", host);
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(out.text.find("one command per call") != std::string::npos);
}

TEST_CASE("imza.bg.shell is gated by the shell capability")
{
    imza::LuaHost host;
    host.shell_enabled = false;
    host.spawn_bg
        = [](const std::string&, std::chrono::seconds, const std::string&,
              const std::string&, const std::map<std::string, std::string>&,
              const std::string&) { return imza::LuaHost::BgHandle { 1, "" }; };
    const imza::ToolOutput out
        = imza::test::run_lua("imza.bg.shell('true')", host);
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(out.text.find("shell access is disabled") != std::string::npos);
}

TEST_CASE("imza.bg.shell hands the authorized command to the host")
{
    std::string seen_command;
    std::string seen_workspace;
    imza::LuaHost host;
    host.shell_enabled = true;
    host.spawn_bg
        = [&](const std::string& command, std::chrono::seconds,
              const std::string& workspace, const std::string&,
              const std::map<std::string, std::string>&, const std::string&) {
              seen_command   = command;
              seen_workspace = workspace;
              return imza::LuaHost::BgHandle { 7, "" };
          };
    const imza::ToolOutput out
        = imza::test::run_lua("imza.bg.shell('echo hi', 300)", host);
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(seen_command == "echo hi");
}

TEST_CASE("imza.bg.shell passes the env table to the host")
{
    std::map<std::string, std::string> seen_env;
    imza::LuaHost host;
    host.shell_enabled = true;
    host.spawn_bg
        = [&](const std::string&, std::chrono::seconds, const std::string&,
              const std::string&, const std::map<std::string, std::string>& env,
              const std::string&) {
              seen_env = env;
              return imza::LuaHost::BgHandle { 7, "" };
          };
    const imza::ToolOutput out = imza::test::run_lua(
        "imza.bg.shell('serve', nil, nil, { PORT = '8080', DEBUG = '1' })",
        host);
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(seen_env.size() == 2);
    CHECK(seen_env.at("PORT") == "8080");
    CHECK(seen_env.at("DEBUG") == "1");
}

TEST_CASE("a background process outlives the call that started it")
{
    imza::test::TempDir dir;
    imza::BgProcessSubsystem manager;
    const fs::path marker = dir.path / "done.txt";

    const auto started = std::chrono::steady_clock::now();
    const bool ok
        = manager
              .start(imza::test::shell_and(imza::test::sleep_seconds(1),
                         imza::test::mutating_command(marker)),
                  std::chrono::seconds(10), dir.path)
              .has_value();
    const auto elapsed = std::chrono::steady_clock::now() - started;

    CHECK(ok);
    // Returns as soon as the process is spawned, not when it finishes.
    CHECK(elapsed < std::chrono::milliseconds(500));
    CHECK(!fs::exists(marker));

    for (int i = 0; i < 100 && !fs::exists(marker); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    CHECK(fs::exists(marker));
}

TEST_CASE("stopping the manager kills a long-running background process")
{
    imza::test::TempDir dir;
    auto manager = std::make_unique<imza::BgProcessSubsystem>();
    REQUIRE(manager
            ->start(imza::test::sleep_seconds(60), std::chrono::seconds(120),
                dir.path)
            .has_value());

    const auto started = std::chrono::steady_clock::now();
    manager.reset();
    const auto elapsed = std::chrono::steady_clock::now() - started;

    // Teardown kills the group instead of waiting out its 120s timeout.
    CHECK(elapsed < std::chrono::seconds(5));
}

TEST_CASE("a background command times out on its own")
{
    imza::test::TempDir dir;
    imza::BgProcessSubsystem manager;
    const fs::path marker = dir.path / "after.txt";

    // The command would create the marker after 5s, but its 1s timeout
    // kills it first, so the marker never appears.
    REQUIRE(manager
            .start(imza::test::shell_and(imza::test::sleep_seconds(5),
                       imza::test::mutating_command(marker)),
                std::chrono::seconds(1), dir.path)
            .has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    CHECK(!fs::exists(marker));
}
TEST_CASE("imza.bg.shell returns the pid and a log that fills as it runs")
{
    imza::test::TempDir dir;
    imza::BgProcessSubsystem manager;
    imza::LuaHost host;
    host.shell_enabled = true;
    host.spawn_bg = [&](const std::string& command,
                        std::chrono::seconds timeout, const std::string& ws,
                        const std::string& log,
                        const std::map<std::string, std::string>& env,
                        const std::string& owner) {
        const auto handle = manager.start(command, timeout, ws, log, env);
        return handle ? imza::LuaHost::BgHandle { handle->pid, handle->log }
                      : imza::LuaHost::BgHandle { };
    };
    host.bg_wait = [&](std::uint64_t pid, std::chrono::milliseconds timeout,
                       std::stop_token, const std::string&) {
        return manager.wait(pid, timeout);
    };

    const std::string command = imza::test::fixture_command("tick");
    const imza::ToolOutput out
        = imza::test::run_lua("local h = imza.bg.shell([[" + command
                + "]])\n"
                  "print(h.pid)\n"
                  "print(h.log)\n",
            host);
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    std::istringstream lines(out.text);
    std::string pid_text;
    std::string log;
    std::getline(lines, pid_text);
    std::getline(lines, log);
    REQUIRE(std::stoull(pid_text) > 0);
    REQUIRE(fs::exists(log));

    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const std::string early = imza::test::read_all(log);
    CHECK(early.find("first") != std::string::npos);
    CHECK(early.find("second") == std::string::npos);

    const imza::ToolOutput waited
        = imza::test::run_lua("local s = imza.bg.wait(" + pid_text
                + ")\n"
                  "print(s.status, s.exit_code, s.running)\n",
            host);
    REQUIRE(waited.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(waited.text.find("OK    0    false") != std::string::npos);
    const std::string full = imza::test::read_all(log);
    CHECK(full.find("second") != std::string::npos);
}

TEST_CASE("imza.bg.wait with a timeout leaves the process running")
{
    imza::test::TempDir dir;
    imza::BgProcessSubsystem manager;
    imza::LuaHost host;
    host.shell_enabled = true;
    host.spawn_bg = [&](const std::string& command,
                        std::chrono::seconds timeout, const std::string& ws,
                        const std::string& log,
                        const std::map<std::string, std::string>& env,
                        const std::string& owner) {
        const auto handle = manager.start(command, timeout, ws, log, env);
        return handle ? imza::LuaHost::BgHandle { handle->pid, handle->log }
                      : imza::LuaHost::BgHandle { };
    };
    host.bg_wait = [&](std::uint64_t pid, std::chrono::milliseconds timeout,
                       std::stop_token, const std::string&) {
        return manager.wait(pid, timeout);
    };
    host.bg_stop = [&](std::uint64_t pid, const std::string&) {
        return manager.stop_process(pid);
    };

    const std::string script = "local h = imza.bg.shell([["
        + imza::test::sleep_seconds(5)
        + "]])\n"
          "local s = imza.bg.wait(h.pid, 1)\n"
          "print(s.status, s.running)\n"
          "local ok, d = pcall(imza.bg.stop, h.pid)\n"
          "print(ok, d.status, d.running)\n"
          "local ok2, e = pcall(imza.bg.stop, h.pid)\n"
          "print(ok2, e.status)\n";
    const auto started         = std::chrono::steady_clock::now();
    const imza::ToolOutput out = imza::test::run_lua(script, host);
    const auto elapsed         = std::chrono::steady_clock::now() - started;
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    // print separates with four spaces; pcall's `ok` precedes each status.
    CHECK(out.text.find("RUNNING    true") != std::string::npos);
    // stop returns the killed process's status; a second stop finds the
    // record and returns it unchanged rather than signalling again.
    CHECK(out.text.find("true    TIMEOUT    false") != std::string::npos);
    CHECK(out.text.find("true    TIMEOUT", out.text.find("true    TIMEOUT") + 1)
        != std::string::npos);
    // Well under the 5s the process would have slept.
    CHECK(elapsed < std::chrono::seconds(4));

    // A finished process reports its total run time, even when queried
    // again later rather than at the moment it exited.
    const imza::ToolOutput timed = imza::test::run_lua(
        "local h = imza.bg.shell([[" + imza::test::sleep_seconds(1)
            + "]])\n"
              "local s = imza.bg.wait(h.pid)\n"
              "imza.sleep(1)\n"
              "local again = imza.bg.wait(h.pid)\n"
              "print(s.duration >= 0.5, s.duration < 10, "
              "again.duration <= s.duration + 0.2)",
        host);
    REQUIRE(timed.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(timed.text.find("true    true    true") != std::string::npos);
}

TEST_CASE("imza.bg.wait and imza.bg.stop reject an unknown pid")
{
    imza::LuaHost host;
    host.shell_enabled = true;
    host.bg_wait = [](std::uint64_t, std::chrono::milliseconds, std::stop_token,
                       const std::string&) {
        return std::optional<imza::BackgroundProcessStatus>();
    };
    host.bg_stop = [](std::uint64_t, const std::string&) {
        return std::optional<imza::BackgroundProcessStatus>();
    };
    const imza::ToolOutput wait
        = imza::test::run_lua("imza.bg.wait(99999)", host);
    CHECK(wait.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(wait.text.find("unknown pid") != std::string::npos);
    const imza::ToolOutput stop
        = imza::test::run_lua("imza.bg.stop(99999)", host);
    CHECK(stop.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(stop.text.find("unknown pid") != std::string::npos);
}

TEST_CASE("imza.bg.wait credits the blocked time back to the budget")
{
    // A 1s budget with a process that exits after 1s: without credit the
    // instruction after the wait would trip the hook.
    imza::test::TempDir dir;
    imza::BgProcessSubsystem manager;
    imza::LuaHost host;
    host.shell_enabled = true;
    host.spawn_bg = [&](const std::string& command,
                        std::chrono::seconds timeout, const std::string& ws,
                        const std::string& log,
                        const std::map<std::string, std::string>& env,
                        const std::string& owner) {
        const auto handle = manager.start(command, timeout, ws, log, env);
        return handle ? imza::LuaHost::BgHandle { handle->pid, handle->log }
                      : imza::LuaHost::BgHandle { };
    };
    host.bg_wait = [&](std::uint64_t pid, std::chrono::milliseconds timeout,
                       std::stop_token, const std::string&) {
        return manager.wait(pid, timeout);
    };
    const std::string script = "local h = imza.bg.shell([["
        + imza::test::sleep_seconds(1)
        + "]])\n"
          "imza.bg.wait(h.pid)\n"
          "print('alive')\n";
    const imza::ToolOutput out = run_lua_timeout(script, 1, host);
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text.find("alive") != std::string::npos);
}
