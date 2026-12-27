#include "tools/bindings.h"

#include "common/modal.h"
#include "common/util.h"
#include "common/json.h"
#include "network/json_io.h"
#include "platform/command_runner.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <utility>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

namespace imza {
namespace {

    namespace fs = std::filesystem;

    // Bounds for json.decode: a deeply nested or huge document decodes to
    // nil rather than exhausting the VM.
    constexpr int MAX_JSON_NODES = 100000;
    constexpr int MAX_JSON_DEPTH = 64;

    void push_json_value(
        lua_State* L, const JsonValue& value, int depth, int& nodes)
    {
        if (++nodes > MAX_JSON_NODES) {
            lua_pushnil(L);
            return;
        }
        if (value.is_object()) {
            if (depth >= MAX_JSON_DEPTH) {
                lua_pushnil(L);
                return;
            }
            lua_newtable(L);
            for (const auto& [key, child] : value.get<JsonValue::object_t>()) {
                push_json_value(L, child, depth + 1, nodes);
                lua_setfield(L, -2, key.c_str());
            }
            return;
        }
        if (value.is_array()) {
            if (depth >= MAX_JSON_DEPTH) {
                lua_pushnil(L);
                return;
            }
            lua_newtable(L);
            const auto& array = value.get<JsonValue::array_t>();
            for (std::size_t index = 0; index < array.size(); ++index) {
                push_json_value(L, array[index], depth + 1, nodes);
                lua_rawseti(L, -2, static_cast<lua_Integer>(index + 1));
            }
            return;
        }
        if (value.is_string()) {
            const std::string& text = value.get<std::string>();
            lua_pushlstring(L, text.data(), text.size());
            return;
        }
        if (value.is_number()) {
            lua_pushnumber(L, value.get<double>());
            return;
        }
        if (value.is_boolean()) {
            lua_pushboolean(L, value.get<bool>() ? 1 : 0);
            return;
        }
        lua_pushnil(L);
    }

    int binding_json_decode(lua_State* L)
    {
        const std::string text = luaL_checkstring(L, 1);
        // parse_json yields null for malformed input, which is
        // indistinguishable from a literal `null` document; both decode to
        // nil rather than raising.
        const JsonValue value = parse_json(text);
        int nodes             = 0;
        push_json_value(L, value, 0, nodes);
        record_call(L, "json.decode", "", true);
        return 1;
    }

    int binding_json_encode(lua_State* L)
    {
        luaL_checkany(L, 1);
        JsonValue value;
        std::string error;
        if (!lua_value_to_json(L, 1, value, error)) {
            record_call(L, "json.encode", "", false);
            return binding_error(L, "json.encode: " + error);
        }
        const std::string encoded = json_dump(value);
        record_call(L, "json.encode", "", true);
        lua_pushlstring(L, encoded.data(), encoded.size());
        return 1;
    }

    int binding_todo_get(lua_State* L)
    {
        LuaRunContext* run = run_of(L);
        if (!run->host->todo && run->host->session == nullptr) {
            return binding_error(L, "todo.get: unavailable in this context");
        }
        const TodoList list = run->host->todo
            ? run->host->todo()
            : *run->host->session->todo();
        record_call(L, "todo.get", "", true);
        lua_newtable(L);
        for (std::size_t i = 0; i < list.items.size(); ++i) {
            const TodoItem& item = list.items[i];
            lua_newtable(L);
            lua_pushlstring(L, item.content.data(), item.content.size());
            lua_setfield(L, -2, "content");
            const char* status = item.status == TodoItem::Status::PENDING
                ? "pending"
                : item.status == TodoItem::Status::IN_PROGRESS ? "in_progress"
                : item.status == TodoItem::Status::COMPLETED   ? "completed"
                                                               : "cancelled";
            lua_pushstring(L, status);
            lua_setfield(L, -2, "status");
            lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
        }
        return 1;
    }

    int binding_todo_set(lua_State* L)
    {
        luaL_checktype(L, 1, LUA_TTABLE);
        TodoList list;
        const std::size_t n = lua_rawlen(L, 1);
        for (std::size_t i = 1; i <= n; ++i) {
            lua_rawgeti(L, 1, static_cast<lua_Integer>(i));
            if (!lua_istable(L, -1)) {
                lua_pop(L, 1);
                return binding_error(L,
                    "todo.set: item " + std::to_string(i) + " must be a table");
            }
            lua_getfield(L, -1, "content");
            if (!lua_isstring(L, -1)) {
                lua_pop(L, 2);
                return binding_error(L,
                    "todo.set: item " + std::to_string(i)
                        + " needs a 'content' string");
            }
            const std::string content = lua_tostring(L, -1);
            lua_pop(L, 1);
            lua_getfield(L, -1, "status");
            const std::string_view status
                = lua_isstring(L, -1) ? lua_tostring(L, -1) : "pending";
            lua_pop(L, 1);
            TodoItem item;
            item.content = content;
            if (status == "in_progress") {
                item.status = TodoItem::Status::IN_PROGRESS;
            } else if (status == "completed") {
                item.status = TodoItem::Status::COMPLETED;
            } else if (status == "cancelled") {
                item.status = TodoItem::Status::CANCELLED;
            } else if (status == "pending") {
                item.status = TodoItem::Status::PENDING;
            } else {
                lua_pop(L, 1);
                return binding_error(L,
                    "todo.set: item " + std::to_string(i)
                        + " has unknown status '" + std::string(status) + "'");
            }
            lua_pop(L, 1);
            list.items.push_back(std::move(item));
        }
        LuaRunContext* run = run_of(L);
        if (!run->host->set_todo && run->host->session == nullptr) {
            return binding_error(L, "todo.set: unavailable in this context");
        }
        if (run->host->set_todo) {
            run->host->set_todo(std::move(list));
        } else {
            run->host->session->set_todo(std::move(list));
        }
        record_call(L, "todo.set", "", true);
        return 0;
    }

    int binding_ask(lua_State* L)
    {
        luaL_checktype(L, 1, LUA_TTABLE);
        QuestionForm form;
        const std::size_t n = lua_rawlen(L, 1);
        for (std::size_t i = 1; i <= n; ++i) {
            lua_rawgeti(L, 1, static_cast<lua_Integer>(i));
            if (!lua_istable(L, -1)) {
                lua_pop(L, 1);
                return binding_error(
                    L, "ask: card " + std::to_string(i) + " must be a table");
            }
            lua_getfield(L, -1, "prompt");
            if (!lua_isstring(L, -1)) {
                lua_pop(L, 2);
                return binding_error(L,
                    "ask: card " + std::to_string(i)
                        + " needs a 'prompt' string");
            }
            QuestionCard card;
            card.prompt = lua_tostring(L, -1);
            lua_pop(L, 1);
            lua_getfield(L, -1, "options");
            if (lua_istable(L, -1)) {
                const std::size_t options = lua_rawlen(L, -1);
                for (std::size_t o = 1; o <= options; ++o) {
                    lua_rawgeti(L, -1, static_cast<lua_Integer>(o));
                    if (lua_isstring(L, -1)) {
                        card.options.emplace_back(lua_tostring(L, -1));
                    }
                    lua_pop(L, 1);
                }
            }
            lua_pop(L, 1);
            lua_getfield(L, -1, "multi");
            card.multi = lua_toboolean(L, -1) != 0;
            lua_pop(L, 1);
            lua_getfield(L, -1, "free_text");
            card.free_text = lua_toboolean(L, -1) != 0;
            lua_pop(L, 2);
            form.push_back(std::move(card));
        }
        if (form.empty()) {
            return binding_error(L, "ask: at least one card is required");
        }

        LuaRunContext* run = run_of(L);
        if (!run->host->ask) {
            return binding_error(
                L, "ask: questions are unavailable in unattended runs");
        }
        const ModalResult result
            = ask_with_deadline_credit(*run, std::move(form));
        const auto* answer = std::get_if<ModalAnswer>(&result);
        if (answer == nullptr) {
            record_call(L, "ask", "", false);
            return binding_error(L, "ask: dismissed by the user");
        }
        record_call(L, "ask",
            std::to_string(answer->cards.size())
                + (answer->cards.size() == 1 ? " question" : " questions"),
            true);
        lua_newtable(L);
        for (std::size_t i = 0; i < answer->cards.size(); ++i) {
            const QuestionAnswer& qa = answer->cards[i];
            lua_newtable(L);
            lua_pushlstring(L, qa.prompt.data(), qa.prompt.size());
            lua_setfield(L, -2, "question");
            std::string joined = qa.free_text;
            for (std::size_t c = 0; c < qa.selected.size(); ++c) {
                if (c > 0) {
                    joined += ", ";
                }
                joined += qa.selected[c];
            }
            lua_pushlstring(L, joined.data(), joined.size());
            lua_setfield(L, -2, "answer");
            lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
        }
        return 1;
    }

    int binding_shell(lua_State* L)
    {
        ShellRequestArgs args;
        // Read stdin before the gate: it is authorized and shown with the
        // command, then executed from the authorized request.
        args.stdin = opt_string(L, 5).value_or(std::string { });
        if (const int failed = resolve_shell_request(L, "shell",
                "compose results in Lua instead of chaining with && || ; |", 10,
                MAX_SCRIPT_SECONDS, args);
            failed != 0) {
            return failed;
        }
        const std::string& command = args.command;
        const long timeout         = args.timeout;

        // The command blocks the VM in a C call, during which the
        // instruction hook cannot fire; credit the elapsed wall clock back
        // to the compute budget so a long command does not kill the script.
        const auto started = std::chrono::steady_clock::now();
        CommandResult r    = run_command(command, std::chrono::seconds(timeout),
            fs::path(args.run_dir), args.stdin, StderrCapture::MERGE,
            args.run_env);
        const auto finished = std::chrono::steady_clock::now();
        const double duration
            = std::chrono::duration<double>(finished - started).count();
        credit_deadline(*run_of(L), finished - started);

        const char* status = r.timed_out      ? "TIMEOUT"
            : (r.spawned && r.exit_code == 0) ? "OK"
                                              : "ERROR";
        record_call(L, "shell", command, std::string_view { status } == "OK");
        const std::string output = r.spawned
            ? truncate_marked(std::move(r.output), MAX_OUTPUT_BYTES)
            : std::string { };
        lua_createtable(L, 0, 4);
        lua_pushlstring(L, output.data(), output.size());
        lua_setfield(L, -2, "output");
        lua_pushinteger(L, r.timed_out || !r.spawned ? -1 : r.exit_code);
        lua_setfield(L, -2, "code");
        lua_pushstring(L, status);
        lua_setfield(L, -2, "status");
        lua_pushnumber(L, duration);
        lua_setfield(L, -2, "duration");
        return 1;
    }

    // Parks the VM thread in slices, crediting the paused time back to the
    // compute budget so a poll loop survives past the script's timeout.
    // Interrupt and the hard deadline end it; the hook cannot fire while
    // this blocks in a C call, so both are checked here.
    int binding_sleep(lua_State* L)
    {
        const long given = static_cast<long>(luaL_checkinteger(L, 1));
        if (given < 0) {
            return binding_error(L, "sleep: seconds must not be negative");
        }
        // Clamping keeps the seconds-to-millis conversion away from overflow.
        const long requested = std::min(given, MAX_TASK_SECONDS);
        LuaRunContext* run   = run_of(L);
        const auto started   = std::chrono::steady_clock::now();
        auto remaining       = std::chrono::milliseconds(requested * 1000);
        // Sliced so the checks below stay responsive during a long park.
        constexpr auto SLICE = std::chrono::milliseconds(25);
        while (remaining > std::chrono::milliseconds::zero()) {
            const bool interrupted = run->host->interrupted
                ? run->host->interrupted()
                : (run->host->session != nullptr
                    && run->host->session->interrupt_requested());
            if (interrupted) {
                credit_deadline(
                    *run, std::chrono::steady_clock::now() - started);
                record_call(L, "sleep", "", false);
                return binding_error(L, "sleep: interrupted", true);
            }
            if (std::chrono::steady_clock::now() > run->hard_deadline) {
                credit_deadline(
                    *run, std::chrono::steady_clock::now() - started);
                record_call(L, "sleep", "", false);
                return binding_error(
                    L, "sleep: script exceeded its maximum wall-clock time",
                    true);
            }
            const auto slice = std::min(remaining, SLICE);
            std::this_thread::sleep_for(slice);
            remaining -= slice;
        }
        credit_deadline(*run, std::chrono::steady_clock::now() - started);
        record_call(L, "sleep", "", true);
        return 0;
    }

    constexpr LuaMethod BINDINGS[] = {
        {
            "sleep",
            binding_sleep,
            R"desc((seconds: integer) throws
Parks the script for `seconds` seconds without spending its execution
budget, so a poll loop can wait past the script timeout. Wakes early and throws
when the turn is interrupted or the script exceeds its maximum wall-clock
time.)desc",
        },
        {
            "json.decode",
            binding_json_decode,
            R"desc((text: string) returns value
Parses a JSON document into Lua values: objects and arrays become tables,
strings/numbers/booleans their Lua counterparts, null becomes nil.
Malformed input decodes to nil rather than raising, so test the result.
Bounded by depth and node count; a document exceeding either decodes to
nil.)desc",
        },
        {
            "json.encode",
            binding_json_encode,
            R"desc((value) returns string, throws
Serializes a Lua value to compact JSON: tables become arrays (contiguous
1-based integer keys) or objects (string keys), scalars their JSON
counterparts. Throws on unsupported values, cyclic or mixed-key tables,
and non-finite numbers.)desc",
        },
        {
            "todo.get",
            binding_todo_get,
            R"desc(() returns TodoItem[]
The session task list in display order; empty array when unset.)desc",
        },
        { "todo.set", binding_todo_set,
            R"desc((items: TodoItem[]) throws
Set todo items.
Replaces the entire list: get, modify, set the full array back.
`status` defaults to "pending"; any other value is rejected.)desc" },
        {
            "ask",
            binding_ask,
            R"desc((cards: AskCard[]) returns AskAnswer[], throws
Asks the user one or more questions and returns their answers.
`options` offers a choice list, `multi` allows several picks,
`free_text` allows typed input; a card may combine them, and `answer` is the
typed text plus the selected labels joined with ", ".
Throws when dismissed by the user; unavailable in unattended runs.)desc",
        },
        {
            "shell",
            binding_shell,
            R"desc((command: string, timeout?: integer=10, workspace?: string,
env?: table<string, string>, stdin?: string) returns ShellResult, throws
Runs a single external command and returns a result table:
`output` (captured output, capped at 64 KB), `code` (exit code; -1 on timeout or spawn failure), and `status` (shell result enum).
Check status rather than code, and never branch on nil: a non-zero exit is a normal ERROR result, not a failed call.
Throws on bad arguments, chains or pipelines (compose results in Lua instead), and permission denial.
`workspace` is the directory the command runs in. `env` maps variable
names to values, merged over the inherited environment. `stdin` is written
to the command's standard input before it is closed, so a filter or a
program that reads one line can be driven without a pipe; it is shown in
the approval dialog alongside the command. `duration` is the command's
wall-clock time in seconds.)desc",
            LuaCapability::SHELL,
            "shell: shell access is disabled for this run",
        },
    };

} // namespace

const LuaModule& core_module()
{
    static constexpr std::string_view types[] = {
        "TodoStatus = 'pending' | 'in_progress' | 'completed' | 'cancelled'",
        "TodoItem = { content: string, status: TodoStatus }",
        "AskCard = { prompt: string, options?: string[], multi?: bool, "
        "free_text?: bool }",
        "AskAnswer = { question: string, answer: string }",
        "ShellResult = { output: string, code: integer, "
        "status: 'OK' | 'ERROR' | 'TIMEOUT', duration: number }",
    };
    static constexpr LuaModule MODULE { true, "", "", types, BINDINGS };
    return MODULE;
}

} // namespace imza
