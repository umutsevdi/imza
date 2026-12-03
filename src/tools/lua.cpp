#include "tools/bindings.h"

#include "tools/lua.h"
#include "tools/tool.h"

#include "common/text_edit.h"
#include "common/util.h"
#include "network/json.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

namespace imza {

namespace {

    constexpr std::size_t MAX_MEMORY_BYTES         = 256UL * 1024 * 1024;
    constexpr std::size_t MAX_RETURN_DEPTH         = 16;
    constexpr std::size_t MAX_RETURN_NODES         = 10'000;
    constexpr std::size_t MAX_RETURN_TABLE_ENTRIES = 5'000;
    // Hook fires every N VM instructions to check the wall-clock deadline;
    // short scripts pay one clock read per interval.
    constexpr int HOOK_INTERVAL = 1000 * 1000;

    void* lua_alloc(void* ud, void* ptr, std::size_t osize, std::size_t nsize)
    {
        auto* run = static_cast<LuaRunContext*>(ud);
        if (nsize == 0) {
            std::free(ptr);
            run->memory_used -= osize;
            return nullptr;
        }
        const std::size_t held = ptr == nullptr ? 0 : osize;
        if (run->memory_used - held + nsize > MAX_MEMORY_BYTES) {
            return nullptr;
        }
        void* next = std::realloc(ptr, nsize);
        if (next != nullptr) {
            run->memory_used += nsize - held;
        }
        return next;
    }

    int lua_print(lua_State* L)
    {
        auto* run = static_cast<LuaRunContext*>(
            lua_touserdata(L, lua_upvalueindex(1)));
        if (run->truncated) {
            return 0;
        }
        constexpr std::size_t payload_limit
            = MAX_OUTPUT_BYTES - TRUNCATION_MARKER.size();
        const auto append = [&](std::string_view text) {
            const std::size_t available = payload_limit - run->output.size();
            // Cut on a UTF-8 boundary so a capped print never leaves a
            // truncated sequence in the transcript.
            run->output.append(truncate_utf8(text, available));
            if (text.size() > available) {
                run->truncated = true;
            }
        };
        const int n = lua_gettop(L);
        for (int i = 1; i <= n && !run->truncated; ++i) {
            if (i > 1) {
                append("    ");
            }
            std::size_t len = 0;
            const char* s   = luaL_tolstring(L, i, &len);
            append(std::string_view(s, len));
            lua_pop(L, 1);
        }
        if (!run->truncated) {
            append("\n");
        }
        return 0;
    }

    void deadline_hook(lua_State* L, lua_Debug*)
    {
        auto* run      = *static_cast<LuaRunContext**>(lua_getextraspace(L));
        const auto now = std::chrono::steady_clock::now();
        if (now > run->hard_deadline) {
            luaL_error(L, "script exceeded its maximum wall-clock time");
        }
        if (now > run->deadline) {
            luaL_error(L, "execution time limit exceeded");
        }
    }

    // Text-only load: mode is the 3rd argument; force it to "t" so a
    // precompiled binary chunk cannot smuggle in code the source sandbox
    // never saw. The original loader is fetched from the registry because
    // luaB_load is static inside the amalgamation build.
    constexpr int LOAD_KEY = 'l';

    int text_only_load(lua_State* L)
    {
        lua_rawgeti(L, LUA_REGISTRYINDEX, LOAD_KEY);
        const auto* load
            = reinterpret_cast<lua_CFunction*>(lua_touserdata(L, -1));
        lua_pop(L, 1);
        const int top = lua_gettop(L);
        if (top >= 3) {
            lua_pushliteral(L, "t");
            lua_replace(L, 3);
        } else {
            while (lua_gettop(L) < 2) {
                lua_pushnil(L);
            }
            lua_pushliteral(L, "t");
        }
        return (*load)(L);
    }

    // Only sandbox-safe base libraries; tool access is via the bindings on
    // the `tool` table, each of which re-runs the filesystem permission
    // evaluation before touching the disk.
    void open_sandbox(lua_State* L, LuaRunContext& run)
    {
        static const luaL_Reg loadedlibs[] = {
            { LUA_GNAME, luaopen_base },
            { LUA_COLIBNAME, luaopen_coroutine },
            { LUA_TABLIBNAME, luaopen_table },
            { LUA_STRLIBNAME, luaopen_string },
            { LUA_MATHLIBNAME, luaopen_math },
            { LUA_UTF8LIBNAME, luaopen_utf8 },
            { nullptr, nullptr },
        };
        for (const luaL_Reg* lib = loadedlibs; lib->func != nullptr; ++lib) {
            luaL_requiref(L, lib->name, lib->func, 1);
            lua_pop(L, 1);
        }
        lua_getglobal(L, LUA_GNAME);
        lua_pushnil(L);
        lua_setfield(L, -2, "dofile");
        lua_pushnil(L);
        lua_setfield(L, -2, "loadfile");
        lua_pushnil(L);
        lua_setfield(L, -2, "print");
        lua_pop(L, 1);
        lua_getglobal(L, LUA_STRLIBNAME);
        lua_pushnil(L);
        lua_setfield(L, -2, "dump");
        lua_pop(L, 1);

        lua_getglobal(L, "load");
        auto* slot = static_cast<lua_CFunction*>(
            lua_newuserdatauv(L, sizeof(lua_CFunction), 0));
        *slot = lua_tocfunction(L, -2);
        lua_rawseti(L, LUA_REGISTRYINDEX, LOAD_KEY);
        lua_pop(L, 1);
        lua_pushcfunction(L, text_only_load);
        lua_setglobal(L, "load");

        *static_cast<LuaRunContext**>(lua_getextraspace(L)) = &run;
        lua_pushlightuserdata(L, &run);
        lua_pushcclosure(L, lua_print, 1);
        lua_setglobal(L, "print");
    }
    bool capability_allowed(const LuaHost& host, LuaCapability capability)
    {
        switch (capability) {
        case LuaCapability::SHELL: return host.shell_enabled;
        case LuaCapability::WEB: return host.web_enabled;
        case LuaCapability::MCP: return host.mcp_enabled;
        case LuaCapability::NONE: return true;
        }
        std::unreachable();
    }

    // A method's namespace is always derived from its containing module.
    std::string method_path(std::string_view module, std::string_view method)
    {
        if (module.empty()) {
            return std::string(method);
        }
        return std::string(module) + "." + std::string(method);
    }

    int binding_trampoline(lua_State* L)
    {
        const auto* method = static_cast<const LuaMethod*>(
            lua_touserdata(L, lua_upvalueindex(1)));
        const auto* module = lua_tostring(L, lua_upvalueindex(2));
        LuaRunContext* run = run_of(L);
        run->current_binding
            = method_path(module == nullptr ? "" : module, method->name);
        if (!capability_allowed(*run->host, method->capability)) {
            return binding_error(L, std::string(method->capability_denied));
        }
        return method->function(L);
    }

    void register_method(lua_State* L, int root, const LuaModule& module,
        const LuaMethod& method)
    {
        const std::string path = method_path(module.name, method.name);
        int parent             = root;
        std::size_t begin      = 0;
        while (true) {
            const std::size_t dot = path.find('.', begin);
            if (dot == std::string::npos) {
                break;
            }
            const std::string segment(path.substr(begin, dot - begin));
            lua_getfield(L, parent, segment.c_str());
            if (lua_isnil(L, -1)) {
                lua_pop(L, 1);
                lua_newtable(L);
                lua_pushvalue(L, -1);
                lua_setfield(L, parent, segment.c_str());
            }
            parent = lua_gettop(L);
            begin  = dot + 1;
        }
        const std::string leaf(path.substr(begin));
        lua_getfield(L, parent, leaf.c_str());
        const bool duplicate = !lua_isnil(L, -1);
        lua_pop(L, 1);
        if (duplicate) {
            luaL_error(L, "binding catalog: duplicate path '%s'", path.c_str());
            return;
        }
        lua_pushlightuserdata(L, const_cast<LuaMethod*>(&method));
        lua_pushlstring(L, module.name.data(), module.name.size());
        lua_pushcclosure(L, binding_trampoline, 2);
        lua_setfield(L, parent, leaf.c_str());
        lua_settop(L, root);
    }

    void register_bindings(lua_State* L, std::span<const LuaModule> modules)
    {
        lua_newtable(L);
        const int root = lua_gettop(L);
        for (const LuaModule& module : modules) {
            for (const LuaMethod& method : module.methods) {
                register_method(L, root, module, method);
            }
        }
        lua_pushvalue(L, root);
        lua_setglobal(L, "imza");
        lua_pop(L, 1);
    }

    std::string render_method_description(
        std::string_view module, const LuaMethod& method)
    {
        std::string out = "imza." + method_path(module, method.name);
        out += method.description;
        return out;
    }

    void append_types(std::string& out, std::span<const LuaModule> modules,
        bool autoload_only)
    {
        for (const LuaModule& module : modules) {
            if (!autoload_only || module.autoload) {
                for (const std::string_view type : module.types) {
                    out += "\n";
                    out += type;
                }
            }
        }
    }

    void append_methods(std::string& out, std::span<const LuaModule> modules,
        bool autoload_only)
    {
        for (const LuaModule& module : modules) {
            if (!autoload_only || module.autoload) {
                for (const LuaMethod& method : module.methods) {
                    out += "\n";
                    out += render_method_description(module.name, method);
                }
            }
        }
    }

    std::string render_description(std::span<const LuaModule> modules)
    {
        std::string out
            = R"desc(Executes a sandboxed Lua script and captures printed output,
the return value, and modified files. Prefer one script for multiple related
operations when this reduces tool calls or intermediate steps.
Standard libraries available: `utf8` (full) plus base, coroutine, table,
string, and math. `os`, `io`, `debug`, and `require` are not available;
use the imza bindings for any effect.
OUTPUT
- return is the primary structured result.
- print is for useful human-readable output, diagnostics, progress, or intermediate findings.
- Use both when appropriate; neither substitutes for the other.
- Avoid duplicating the same information through both channels.
- Side-effect-only scripts may omit return.
Returned values are rendered as follows: scalars and scalar lists directly, record lists as Markdown tables, and other structures as JSON.

LEGEND
imza.<name>(args...) returns Value, throws
- `returns` names the value(s) on success; `throws` marks a binding that
aborts the script with an error on any failure. The error becomes the tool
result. Wrap the call in `pcall` when a failure is expected and tolerated.
- ? marks an optional argument; defaults are shown when applicable.
- Paths may be relative to the requested working directory.

TYPES)desc";
        append_types(out, modules, true);
        out += "\n\nMETHODS";
        append_methods(out, modules, true);
        out += "\n\n<modules>\n";
        for (const LuaModule& module : modules) {
            if (!module.autoload) {
                out += std::string(module.name) + ": "
                    + std::string(module.description) + "\n";
            }
        }
        out += "</modules>";
        // The generated description ends at the last binding's prose: no
        // trailing newline, so the tool spec reads as a single block.
        while (!out.empty() && out.back() == '\n') {
            out.pop_back();
        }
        return out;
    }

    bool lua_value_json(lua_State* L, int index, JsonValue& out,
        std::size_t depth, std::size_t& nodes,
        std::unordered_set<const void*>& tables, std::string& error)
    {
        if (depth > MAX_RETURN_DEPTH) {
            error = "nesting exceeds " + std::to_string(MAX_RETURN_DEPTH);
            return false;
        }
        if (++nodes > MAX_RETURN_NODES) {
            error = "value exceeds " + std::to_string(MAX_RETURN_NODES)
                + " nodes";
            return false;
        }

        index = lua_absindex(L, index);
        switch (lua_type(L, index)) {
        case LUA_TNIL: out = JsonValue(nullptr); return true;
        case LUA_TBOOLEAN:
            out = JsonValue(lua_toboolean(L, index) != 0);
            return true;
        case LUA_TNUMBER:
            if (lua_isinteger(L, index)) {
                out = JsonValue(static_cast<double>(lua_tointeger(L, index)));
                return true;
            }
            if (const lua_Number value = lua_tonumber(L, index);
                std::isfinite(value)) {
                out = JsonValue(static_cast<double>(value));
                return true;
            }
            error = "numbers must be finite";
            return false;
        case LUA_TSTRING: {
            std::size_t size  = 0;
            const char* value = lua_tolstring(L, index, &size);
            out               = JsonValue(std::string(value, size));
            return true;
        }
        case LUA_TTABLE: break;
        default:
            error = std::string("unsupported ") + luaL_typename(L, index)
                + " value";
            return false;
        }

        const void* identity = lua_topointer(L, index);
        if (!tables.insert(identity).second) {
            error = "cyclic or repeated table reference";
            return false;
        }

        enum class TableKind { EMPTY, ARRAY, OBJECT };
        TableKind kind          = TableKind::EMPTY;
        std::size_t entries     = 0;
        lua_Integer largest_key = 0;
        JsonValue value         = JsonValue::object_t { };
        lua_pushnil(L);
        while (lua_next(L, index) != 0) {
            if (++entries > MAX_RETURN_TABLE_ENTRIES) {
                lua_pop(L, 2);
                error = "table exceeds "
                    + std::to_string(MAX_RETURN_TABLE_ENTRIES) + " entries";
                return false;
            }

            JsonValue child;
            if (!lua_value_json(
                    L, -1, child, depth + 1, nodes, tables, error)) {
                lua_pop(L, 2);
                return false;
            }
            if (lua_isinteger(L, -2)) {
                if (kind == TableKind::OBJECT) {
                    lua_pop(L, 2);
                    error = "tables cannot mix array and object keys";
                    return false;
                }
                const lua_Integer key = lua_tointeger(L, -2);
                if (key < 1
                    || key
                        > static_cast<lua_Integer>(MAX_RETURN_TABLE_ENTRIES)) {
                    lua_pop(L, 2);
                    error = "array keys must be between 1 and "
                        + std::to_string(MAX_RETURN_TABLE_ENTRIES);
                    return false;
                }
                kind = TableKind::ARRAY;
                if (!value.is_array()) {
                    value = JsonValue::array_t { };
                }
                auto& array = value.get<JsonValue::array_t>();
                if (static_cast<std::size_t>(key) > array.size()) {
                    array.resize(static_cast<std::size_t>(key));
                }
                array[static_cast<std::size_t>(key - 1)] = std::move(child);
                largest_key = std::max(largest_key, key);
            } else if (lua_type(L, -2) == LUA_TSTRING) {
                if (kind == TableKind::ARRAY) {
                    lua_pop(L, 2);
                    error = "tables cannot mix array and object keys";
                    return false;
                }
                std::size_t size = 0;
                const char* key  = lua_tolstring(L, -2, &size);
                kind             = TableKind::OBJECT;
                value.get<JsonValue::object_t>()[std::string(key, size)]
                    = std::move(child);
            } else {
                lua_pop(L, 2);
                error = "table keys must be strings or positive integers";
                return false;
            }
            lua_pop(L, 1);
        }
        if (kind == TableKind::ARRAY
            && largest_key != static_cast<lua_Integer>(entries)) {
            error = "array keys must be contiguous from 1";
            return false;
        }
        out = std::move(value);
        return true;
    }

    std::optional<JsonValue> lua_return_value(
        lua_State* L, int first, std::string& error)
    {
        const int count = lua_gettop(L) - first + 1;
        if (count <= 0) {
            return std::nullopt;
        }

        std::size_t nodes = 0;
        std::unordered_set<const void*> tables;
        JsonValue value;
        if (count == 1) {
            if (!lua_value_json(L, first, value, 0, nodes, tables, error)) {
                return std::nullopt;
            }
        } else {
            value       = JsonValue::array_t { };
            auto& array = value.get<JsonValue::array_t>();
            for (int i = 0; i < count; ++i) {
                JsonValue entry;
                if (!lua_value_json(
                        L, first + i, entry, 0, nodes, tables, error)) {
                    return std::nullopt;
                }
                array.push_back(std::move(entry));
            }
        }
        if (imza::json_dump(value).size() > MAX_OUTPUT_BYTES) {
            error = "encoded value exceeds 64 KiB";
            return std::nullopt;
        }
        return value;
    }

    ToolOutput lua_run(const ToolCallRequest& req, const LuaHost& host,
        std::span<const LuaModule> modules)
    {
        LuaToolArgs args;
        if (json_parse_checked(req.args, args) || args.script.empty()) {
            return tool_error(std::string(LUA_ARGS_ERROR));
        }
        const std::string script = args.script;
        long timeout             = 10;
        if (args.timeout) {
            timeout = std::clamp(
                static_cast<long>(*args.timeout), 1L, MAX_SCRIPT_SECONDS);
        }

        LuaRunContext run;
        const auto started = std::chrono::steady_clock::now();
        run.deadline       = started + std::chrono::seconds(timeout);
        run.hard_deadline  = started + std::chrono::seconds(MAX_TASK_SECONDS);
        run.host           = &host;
        run.request        = &req;

        lua_State* L = lua_newstate(lua_alloc, &run);
        if (L == nullptr) {
            return tool_error("lua: cannot create VM");
        }
        open_sandbox(L, run);
        register_bindings(L, modules);
        lua_sethook(L, deadline_hook, LUA_MASKCOUNT, HOOK_INTERVAL);

        const auto finish = [&](ToolOutput out) {
            // Read before the log moves out.
            const bool shell_ran = std::any_of(
                run.log.begin(), run.log.end(), [](const LuaBindingCall& call) {
                    return call.binding == "shell"
                        || call.binding == "bg.shell";
                });
            out.dispatch_log       = std::move(run.log);
            out.blocked_permission = run.blocked_permission;
            out.canvases           = std::move(run.canvases);
            out.media              = std::move(run.media);
            out.changes            = std::move(run.changes);
            for (FileChange& change : out.changes) {
                change.shell_side_effects = shell_ran;
            }
            // An edit that changes nothing is not a step; keeping it would
            // make /undo a no-op that still consumes a press.
            std::erase_if(out.changes, [](const FileChange& change) {
                return change.kind == FileChange::Kind::MODIFIED
                    && change.before == change.after;
            });
            for (const FileMutation& m : run.mutations) {
                // A creation or deletion has one empty side, so the
                // content comparison would skip it; the kind decides
                // whether the diff is shown at all.
                const bool created = m.kind == FileChange::Kind::ADDED;
                const bool removed = m.kind == FileChange::Kind::REMOVED;
                if (!created && !removed && m.original == m.latest) {
                    continue;
                }
                out.diffs.push_back(make_diff_view(
                    m.path, split_lines(m.original), split_lines(m.latest)));
            }
            lua_close(L);
            return out;
        };

        const int first_result = lua_gettop(L) + 1;
        const int loaded
            = luaL_loadbufferx(L, script.data(), script.size(), "script", "t");
        if (loaded != LUA_OK) {
            return finish(
                tool_error("lua: " + std::string(lua_tostring(L, -1))));
        }
        if (lua_pcall(L, 0, LUA_MULTRET, 0) != LUA_OK) {
            return finish(
                tool_error("lua: " + std::string(lua_tostring(L, -1))));
        }

        std::string return_error;
        std::optional<JsonValue> return_value
            = lua_return_value(L, first_result, return_error);
        if (!return_error.empty()) {
            return finish(tool_error("lua: return value: " + return_error));
        }

        std::string output = std::move(run.output);
        if (run.truncated) {
            output += TRUNCATION_MARKER;
        }
        ToolOutput result   = tool_output(std::move(output));
        result.return_value = std::move(return_value);
        return finish(std::move(result));
    }

} // namespace

std::string render_module_documentation(const LuaModule& module)
{
    std::string out = "TYPES";
    append_types(out, { &module, 1 }, false);
    out += "\n\nMETHODS";
    append_methods(out, { &module, 1 }, false);
    return out;
}

Tool make_lua_tool(LuaState& state, LuaHost host)
{
    ToolSpec spec;
    spec.name        = "lua";
    spec.description = render_description(state.modules());
    spec.parameters
        = R"json({"type":"object","properties":{"script":{"type":"string","description":"Lua source code to execute"},"timeout":{"type":"integer","description":"maximum script execution time in seconds, excluding pauses for permission prompts and imza.sleep (default 10, max 240)"}},"required":["script"]})json";
    return { std::move(spec),
        [&state, host = std::move(host)](const ToolCallRequest& req) {
            return lua_run(req, host, state.modules());
        } };
}

void LuaState::register_module(const LuaModule& module)
{
    if (std::ranges::any_of(_modules, [&module](const LuaModule& existing) {
            return existing.name == module.name;
        })) {
        throw std::invalid_argument("LuaState: duplicate module");
    }
    _modules.push_back(module);
}

std::span<const LuaModule> LuaState::modules() const { return _modules; }

std::unique_ptr<LuaState> make_lua_state()
{
    auto state = std::make_unique<LuaState>();
    for (const LuaModule& module : { core_module(), fs_module(), web_module(),
             canvas_module(), plan_module(), build_module(), mcp_module(),
             bg_module(), subagent_module(), session_module() }) {
        state->register_module(module);
    }
    return state;
}

bool lua_value_to_json(
    lua_State* L, int index, JsonValue& out, std::string& error)
{
    std::size_t nodes = 0;
    std::unordered_set<const void*> tables;
    return lua_value_json(L, index, out, 0, nodes, tables, error);
}

} // namespace imza
