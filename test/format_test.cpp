#include <string>

#include "conversation/format.h"
#include "conversation/tool_format.h"
#include "network/json_io.h"
#include <doctest/doctest.h>

namespace {

imza::ToolCall lua_call(std::string_view script,
    imza::ToolCall::Result::Kind kind = imza::ToolCall::Result::Kind::OUTPUT,
    std::string text                  = "")
{
    imza::ToolCall call;
    call.name   = "lua";
    call.args   = "{\"script\":\"" + std::string(script) + "\"}";
    call.result = imza::ToolCall::Result { kind, std::move(text) };
    return call;
}

} // namespace

TEST_CASE("lua dispatch log formats as counts and grouped summary")
{
    imza::ToolCall call;
    call.name   = "lua";
    call.result = imza::ToolCall::Result { imza::ToolCall::Result::Kind::OUTPUT,
        "done\n" };
    call.result->dispatch_log = {
        { "read", "a.cpp", true },
        { "list", "src", true },
        { "read", "b.cpp", true },
        { "list", "test", false },
        { "list", "include", true },
    };
    CHECK(imza::lua_dispatch_counts(call) == "5 tools (1 failed)");
    CHECK(imza::lua_dispatch_summary(call) == "2 read · 3 list (1 failed)");

    call.result->dispatch_log = { { "read", "a.cpp", true } };
    CHECK(imza::lua_dispatch_counts(call) == "1 tool");
}

TEST_CASE("lua card breakdown folds the dispatch log into labeled buckets")
{
    imza::ToolCall call;
    call.result
        = imza::ToolCall::Result { imza::ToolCall::Result::Kind::OUTPUT, "" };

    call.result->dispatch_log = {
        { "fs.read", "a.cpp", true },
        { "fs.read", "b.cpp", false },
        { "fs.edit", "a.cpp", true },
        { "web.search", "q", true },
        { "shell", "ls", true },
    };
    CHECK(imza::lua_dispatch_breakdown(call)
        == "1 search · 2 reads · 1 edit · 1 command");

    call.result->dispatch_log = {
        { "plan.get", "", true },
        { "mcp.call", "s/t", true },
        { "mcp.call", "s/u", true },
        { "canvas.line", "CPU", true },
        { "ask", "", true },
        { "fs.read", "a.cpp", true },
    };
    CHECK(imza::lua_dispatch_breakdown(call)
        == "1 read · 2 mcp calls · 1 plan · 1 ask · 1 canvas");

    // Waiting (sleep, bg.wait) is its own bucket, and a delegation read
    // counts as a read.
    call.result->dispatch_log = {
        { "sleep", "", true },
        { "bg.wait", "123", true },
        { "subagent.read", "1", true },
        { "subagent.create", "2 agents", true },
        { "bg.shell", "serve", true },
    };
    CHECK(imza::lua_dispatch_breakdown(call)
        == "1 read · 1 command · 2 waits · 1 delegation");
}

TEST_CASE("lua viewer report fences script and output safely")
{
    imza::ToolCall call = lua_call(
        "print('```')", imza::ToolCall::Result::Kind::OUTPUT, "ok\n");
    const std::string report = imza::lua_viewer_content(call);
    // A script containing a triple backtick forces a longer fence.
    CHECK(report.find("````lua") != std::string::npos);
    CHECK(report.find("print('```')") != std::string::npos);
    CHECK(report.find("ok") != std::string::npos);
}
TEST_CASE("lua viewer appends a rendered return-value block")
{
    imza::ToolCall call = lua_call(
        "return {a = 1}", imza::ToolCall::Result::Kind::OUTPUT, "log\n");
    call.result->return_value = imza::parse_json(R"json({"a":1})json");
    const std::string report  = imza::lua_viewer_content(call);
    CHECK(report.find("```lua\nreturn {a = 1}\n```") != std::string::npos);
    CHECK(report.find("```txt\nlog\n\n```") != std::string::npos);
    // JSON returns are fenced with the json language for highlighting; the
    // exact fence content is pinned by the format_lua_result tests.
    CHECK(report.find("```json") != std::string::npos);

    // The return-value block is the last section.
    const std::size_t json_at = report.find("```json");
    const std::size_t txt_at  = report.find("```txt");
    CHECK(json_at > txt_at);

    // A string return is fenced as plain text, not rendered as markdown.
    imza::ToolCall string_call = lua_call("return '## not a heading'");
    string_call.result->return_value
        = imza::parse_json(R"json("## not a heading")json");
    CHECK(imza::lua_viewer_content(string_call)
              .find("```txt\n## not a heading\n```")
        != std::string::npos);
}

TEST_CASE("lua viewer appends a quoted error block after the return value")
{
    imza::ToolCall call = lua_call(
        "return 1", imza::ToolCall::Result::Kind::ERROR, "script:1: boom\n");
    call.result->return_value = imza::parse_json(R"json({"a":1})json");
    const std::string report  = imza::lua_viewer_content(call);
    CHECK(report.find("**Error**") != std::string::npos);
    CHECK(report.find("> [!ERROR]") != std::string::npos);
    CHECK(report.find("> script:1: boom") != std::string::npos);
    // The error text is carried only by the quoted block, not echoed as
    // a plain output section.
    CHECK(report.find("```txt\nscript:1: boom") == std::string::npos);
    // The error follows the return-value block, ahead of any diffs.
    const std::size_t err_at  = report.find("**Error**");
    const std::size_t json_at = report.find("```json");
    CHECK(err_at > json_at);
}

TEST_CASE("lua viewer omits empty sections")
{
    imza::ToolCall call      = lua_call("print('x')");
    const std::string report = imza::lua_viewer_content(call);
    CHECK(report.find("```json") == std::string::npos);
    CHECK(report.find("|path|") == std::string::npos);

    // A return value with nothing printed carries no output block.
    imza::ToolCall silent       = lua_call("return 42");
    silent.result->return_value = imza::parse_json("42");
    const std::string quiet     = imza::lua_viewer_content(silent);
    CHECK(quiet.find("```txt") == std::string::npos);
    CHECK(quiet.find("(no output)") == std::string::npos);
    CHECK(quiet.find("42") != std::string::npos);
}

TEST_CASE("lua viewer renders table returns as markdown, not JSON")
{
    imza::ToolCall call       = lua_call("return imza.fs.list()");
    call.result->return_value = imza::parse_json(
        R"json([{"path":"src/a.cpp","type":"file","size":"1.2 KB"}])json");
    const std::string report = imza::lua_viewer_content(call);
    // The table must appear bare so the markdown renderer renders it.
    CHECK(report.find("\n|path|size|type|\n") != std::string::npos);
    CHECK(report.find("```json") == std::string::npos);
}

TEST_CASE("format_lua_result appends returned values to the transcript")
{
    CHECK(imza::format_lua_result("done\n", std::nullopt) == "done\n");

    // Non-array objects fall back to fenced JSON.
    const imza::JsonValue value = imza::parse_json(R"json({"a":1})json");
    const std::string with      = imza::format_lua_result("done\n", value);
    CHECK(with.find("done\n") == 0);
    CHECK(with.find("```json") != std::string::npos);
    CHECK(with.find("\"a\": 1") != std::string::npos);

    // No printed output: the JSON block starts the result.
    const std::string only = imza::format_lua_result("", value);
    CHECK(only.find("```json") == 0);

    // A returned JSON fallback containing backticks gets a larger fence.
    const imza::JsonValue tricky = imza::parse_json(R"json({"a":"```"})json");
    const std::string fenced     = imza::format_lua_result("", tricky);
    CHECK(fenced.find("````json") != std::string::npos);
}

TEST_CASE("format_lua_result prints scalars and scalar lists directly")
{
    const imza::JsonValue number = imza::parse_json("42");
    CHECK(imza::format_lua_result("", number) == "42");

    // Strings are free-form: fenced so markdown does not eat them.
    const imza::JsonValue text = imza::parse_json(R"json("hello world")json");
    CHECK(imza::format_lua_result("log\n", text)
        == "log\n\n```\nhello world\n```");

    const imza::JsonValue flag = imza::parse_json("true");
    CHECK(imza::format_lua_result("", flag) == "true");

    const imza::JsonValue list = imza::parse_json(R"json([1,2,3])json");
    CHECK(imza::format_lua_result("", list) == "1\n2\n3");

    const imza::JsonValue mixed
        = imza::parse_json(R"json([{"path":"src"},"done"])json");
    const std::string mixed_result = imza::format_lua_result("", mixed);
    CHECK(mixed_result.find("```json\n[") == 0);
    CHECK(mixed_result.find("\"done\"") != std::string::npos);

    // A scalar string that merely starts with "[" must not be JSON-fenced.
    const imza::JsonValue bracketed = imza::parse_json(R"json("[a]")json");
    CHECK(imza::format_lua_result("", bracketed) == "```\n[a]\n```");
}

TEST_CASE("format_lua_return renders record lists as markdown tables")
{
    const imza::JsonValue records = imza::parse_json(
        R"json([
            {"path":"src/a.cpp","type":"file","size":"1.2 KB"},
            {"path":"src","type":"dir"},
            {"path":"note|a\nb","type":"file","size":"3 KB"}
        ])json");
    const std::string table = imza::format_lua_return(records);
    CHECK(table.find("|path|") != std::string::npos);
    CHECK(table.find("src/a.cpp") != std::string::npos);
    CHECK(table.find("1.2 KB") != std::string::npos);
    // A pipe inside a cell is escaped and a newline softened, so the row
    // stays one line.
    CHECK(table.find("note\\|a<br>b") != std::string::npos);

    // Nested values demote the list to JSON.
    const imza::JsonValue nested = imza::parse_json(R"json([{"a":[1]}])json");
    CHECK(imza::format_lua_return(nested).find("|") == std::string::npos);
}

TEST_CASE("tool_args_summary formats object and non-object args")
{
    CHECK(imza::tool_args_summary(R"({"path":"notes.txt","n":3})")
        == "n=3 path=notes.txt");
    CHECK(imza::tool_args_summary(R"({"flag":true})") == "flag=true");
    CHECK(imza::tool_args_summary(R"({"path":null})") == "path=null");
    CHECK(imza::tool_args_summary("ls -la") == "ls -la");
    CHECK(imza::tool_args_summary("{}") == "{}");
}

TEST_CASE("tool_call_head special-cases roster tools, args otherwise")
{
    imza::ToolCall skill { 1, "", "load_skill",
        R"({"name":"code-review","scope":"project"})", { } };
    CHECK(imza::tool_call_head(skill) == "Load Skill code-review");
    CHECK(imza::tool_header_args(skill) == "code-review");

    // Pre-rename records keep their loader labels instead of falling
    // through to key=value.
    imza::ToolCall legacy_skill { 1, "", "skill",
        R"({"name":"code-review","scope":"project"})", { } };
    CHECK(imza::tool_call_head(legacy_skill) == "Load Skill code-review");

    imza::ToolCall module { 1, "", "load_module", R"({"name":"plan"})", { } };
    CHECK(imza::tool_call_head(module) == "Load Module plan");
    CHECK(imza::tool_header_args(module) == "plan");

    imza::ToolCall legacy_module { 1, "", "load", R"({"name":"canvas"})", { } };
    CHECK(imza::tool_call_head(legacy_module) == "Load Module canvas");

    imza::ToolCall mcp { 1, "", "load_mcp", R"({"server":"cloudflare"})", { } };
    CHECK(imza::tool_call_head(mcp) == "Load MCP cloudflare");
    CHECK(imza::tool_header_args(mcp) == "cloudflare");

    // Names the roster no longer offers (pre-0.4 sessions) fall through to
    // the generic display-name + argument summary.
    imza::ToolCall read { 1, "", "read",
        R"({"path":"src/a.cpp","line_begin":1})", { } };
    CHECK(imza::tool_call_head(read) == "Read line_begin=1 path=src/a.cpp");

    imza::ToolCall other { 1, "", "bash", "git status", { } };
    CHECK(imza::tool_call_head(other) == "Bash git status");
}

TEST_CASE("lua headers summarize bindings and never echo the script")
{
    const std::string script = R"json({"script":"local x = 1\nprint(x)"})json";

    imza::ToolCall pending { 1, "", "lua", script, { } };
    CHECK(imza::tool_call_head(pending) == "Lua execution");
    CHECK(imza::tool_header_args(pending).empty());

    imza::ToolCall done { 1, "", "lua", script, { } };
    done.result = imza::ToolCall::Result { imza::ToolCall::Result::Kind::OUTPUT,
        "1\n" };
    done.result->dispatch_log
        = { { "read", "a.cpp", true }, { "shell", "ls", false } };
    CHECK(imza::tool_call_head(done) == "Lua · 2 tools (1 failed)");
    CHECK(imza::tool_header_args(done) == "2 tools (1 failed)");
    CHECK(imza::tool_header_args(done).find("print") == std::string::npos);

    CHECK(imza::lua_viewer_content(done).find(
              "Bindings: 1 read · 1 shell (1 failed)")
        != std::string::npos);
}

TEST_CASE("shell status text hides success and preserves arbitrary timeout")
{
    CHECK(imza::shell_status_text(imza::ShellExit { 0 }).empty());
    CHECK(
        imza::shell_status_text(imza::ShellExit { 7 }) == "exited with code 7");
    CHECK(imza::shell_status_text(
              imza::ShellTimeout { std::chrono::seconds { 47 } })
        == "timed out after 47s");
}
