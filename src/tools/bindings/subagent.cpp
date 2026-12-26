#include "tools/bindings.h"

#include "common/util.h"

#include <string>
#include <utility>
#include <vector>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

namespace imza {
namespace {

    // Reads the create() argument: a list of { mode, prompt } tables.
    bool read_tasks(lua_State* L, int index,
        std::vector<std::pair<std::string, std::string>>& out,
        std::string& error)
    {
        if (!lua_istable(L, index)) {
            error = "subagent.create: expected a list of tasks";
            return false;
        }
        const std::size_t count = lua_rawlen(L, index);
        if (count == 0) {
            error = "subagent.create: at least one task is required";
            return false;
        }
        for (std::size_t i = 1; i <= count; ++i) {
            lua_rawgeti(L, index, static_cast<lua_Integer>(i));
            if (!lua_istable(L, -1)) {
                lua_pop(L, 1);
                error = "subagent.create: every task must be a table";
                return false;
            }
            lua_getfield(L, -1, "mode");
            const char* mode = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
            std::string mode_copy = mode;
            lua_pop(L, 1);
            lua_getfield(L, -1, "prompt");
            const char* prompt = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
            std::string prompt_copy = prompt;
            lua_pop(L, 1);
            lua_pop(L, 1);
            if (mode_copy.empty() || prompt_copy.empty()) {
                error = "subagent.create: every task needs a mode and prompt";
                return false;
            }
            out.emplace_back(std::move(mode_copy), std::move(prompt_copy));
        }
        return true;
    }

    void push_report(lua_State* L, const LuaHost::AgentReport& report)
    {
        lua_createtable(L, 0, 3);
        lua_pushinteger(L, static_cast<lua_Integer>(report.id));
        lua_setfield(L, -2, "id");
        lua_pushlstring(L, report.status.data(), report.status.size());
        lua_setfield(L, -2, "status");
        lua_pushlstring(L, report.output.data(), report.output.size());
        lua_setfield(L, -2, "output");
    }

    int binding_create(lua_State* L)
    {
        std::vector<std::pair<std::string, std::string>> tasks;
        std::string error;
        if (!read_tasks(L, 1, tasks, error)) {
            return binding_error(L, error);
        }
        LuaRunContext* run = run_of(L);
        if (!run->host->spawn_subagents) {
            return binding_error(
                L, "subagent.create: delegation is unavailable in this run");
        }
        // The permission evaluator no longer sees this call (it is a Lua
        // binding, not a roster tool), so the delegation policy is enforced
        // here: the task cap, the build-mode rule, and the disabled case.
        if (run->host->permission_context) {
            const PermissionContext context = run->host->permission_context();
            if (context.max_subagents <= 0) {
                return binding_error(
                    L, "subagent.create: delegation is disabled for this run");
            }
            if (static_cast<int>(tasks.size()) > context.max_subagents) {
                return binding_error(L,
                    "subagent.create: " + std::to_string(tasks.size())
                        + " tasks requested but the run is limited to "
                        + std::to_string(context.max_subagents));
            }
            for (const auto& [mode, prompt] : tasks) {
                const std::string resolved = to_lower(mode);
                if (resolved != "research" && resolved != "build") {
                    return binding_error(
                        L, "subagent.create: mode must be research or build");
                }
                if (resolved == "build" && context.mode != SessionMode::BUILD) {
                    return binding_error(L,
                        "subagent.create: build agents require main-agent "
                        "build mode");
                }
            }
        }
        const auto spawned = run->host->spawn_subagents(*run->request, tasks);
        record_call(L, "subagent.create",
            std::to_string(spawned.size()) + " agents", !spawned.empty());
        // A handle is just the agent id; the array of ids is what read
        // and stop take back.
        lua_createtable(L, static_cast<int>(spawned.size()), 0);
        for (std::size_t i = 0; i < spawned.size(); ++i) {
            lua_pushinteger(L, static_cast<lua_Integer>(spawned[i].id));
            lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
        }
        return 1;
    }

    // Reads a handle (an agent id) or a list of them into ids.
    bool read_handles(lua_State* L, int index, std::vector<std::size_t>& ids,
        const std::string& binding, std::string& error)
    {
        const auto read_one = [&](int idx) -> bool {
            if (!lua_isnumber(L, idx)) {
                return false;
            }
            ids.push_back(static_cast<std::size_t>(lua_tointeger(L, idx)));
            return true;
        };
        if (lua_isnumber(L, index)) {
            read_one(index);
            return true;
        }
        if (!lua_istable(L, index)) {
            error = binding + ": expected a handle or a list of handles";
            return false;
        }
        const std::size_t count = lua_rawlen(L, index);
        for (std::size_t i = 1; i <= count; ++i) {
            lua_rawgeti(L, index, static_cast<lua_Integer>(i));
            const bool ok = read_one(-1);
            lua_pop(L, 1);
            if (!ok) {
                error = binding + ": every handle must be an agent id";
                return false;
            }
        }
        if (ids.empty()) {
            error = binding + ": at least one handle is required";
            return false;
        }
        return true;
    }

    int binding_read(lua_State* L)
    {
        std::vector<std::size_t> ids;
        std::string error;
        if (!read_handles(L, 1, ids, "subagent.read", error)) {
            return binding_error(L, error);
        }
        const long timeout = opt_integer(L, 2).value_or(0);
        LuaRunContext* run = run_of(L);
        if (!run->host->collect_subagents) {
            return binding_error(
                L, "subagent.read: delegation is unavailable in this run");
        }
        std::vector<LuaHost::AgentReport> reports;
        {
            ScopedDeadlineCredit credit(*run);
            reports
                = run->host->collect_subagents(*run->request, ids, timeout);
        }
        record_call(L, "subagent.read",
            std::to_string(reports.size()) + " agents", !reports.empty());
        lua_createtable(L, static_cast<int>(reports.size()), 0);
        for (std::size_t i = 0; i < reports.size(); ++i) {
            push_report(L, reports[i]);
            lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
        }
        return 1;
    }

    int binding_stop(lua_State* L)
    {
        std::vector<std::size_t> ids;
        std::string error;
        if (!read_handles(L, 1, ids, "subagent.stop", error)) {
            return binding_error(L, error);
        }
        LuaRunContext* run = run_of(L);
        if (!run->host->stop_subagent) {
            return binding_error(
                L, "subagent.stop: delegation is unavailable in this run");
        }
        lua_createtable(L, static_cast<int>(ids.size()), 0);
        for (std::size_t i = 0; i < ids.size(); ++i) {
            const auto report = run->host->stop_subagent(ids[i]);
            if (!report) {
                lua_pop(L, 1);
                return binding_error(L,
                    "subagent.stop: unknown agent id "
                        + std::to_string(ids[i]));
            }
            push_report(L, *report);
            lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
        }
        record_call(
            L, "subagent.stop", std::to_string(ids.size()) + " agents", true);
        return 1;
    }

    constexpr LuaMethod BINDINGS[] = {
        {
            "create",
            binding_create,
            R"desc((tasks: { mode: 'research' | 'build', prompt: string }[]) returns integer[], throws
Starts one agent per task concurrently and returns immediately with each
agent's id (a handle) in order; use imza.subagent.read to collect the
reports.
`build` agents are available only in Build mode and may edit the workspace;
`research` agents are read-only. At most eight tasks per call. Throws when
delegation is unavailable, a task is malformed, or no model is configured
for the requested role.)desc",
        },
        {
            "read",
            binding_read,
            R"desc((handles: integer | integer[], timeout?: integer=0) returns Report[], throws
Collects the reports for the given handles. By default it polls: it returns
at once with whatever is ready, so a still-running agent reports status
"RUNNING" and its output so far. A positive timeout waits up to that many
seconds; a negative timeout waits until every agent finishes. A Report is
{ id, status, output } where status is "OK", "ERROR", "RUNNING", or
"STOPPED". To let agents run while the script does its own work, call read
with the default and imza.sleep between polls.)desc",
        },
        {
            "stop",
            binding_stop,
            R"desc((handles: integer | integer[]) returns Report[], throws
Cancels the given agents and returns their reports with the last useful
output (status "STOPPED"). Throws for an unknown agent id.)desc",
        },
    };

} // namespace

const LuaModule& subagent_module()
{
    static constexpr std::string_view types[] = {
        "Report = { id: integer, status: string, output: string }",
    };
    static constexpr LuaModule MODULE { false, "subagent",
        "Delegate independent tasks to concurrent research or build agents. "
        "create starts them without waiting, read collects reports, stop "
        "cancels one.",
        types, BINDINGS };
    return MODULE;
}

} // namespace imza
