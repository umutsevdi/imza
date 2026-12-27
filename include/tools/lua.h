#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/modal.h"
#include "common/subsystem.h"
#include "common/types.h"
#include "conversation/session.h"
#include "permissions/policy.h"
extern "C" {
#include <lua.h>
}

namespace imza {

// Foreground script and shell timeout ceiling: the caller-selectable cap.
inline constexpr long MAX_SCRIPT_SECONDS = 240;
// One 10-minute ceiling for everything that may outlive a single call: the
// hard wall-clock cap on a script run, the longest background command, and the
// longest single imza.sleep. Blocking bindings (shell, sleep, ask) credit the
// compute budget back but never this, so a park loop stays bounded.
inline constexpr long MAX_TASK_SECONDS = 600;
// Background command timeout default.
inline constexpr long DEFAULT_BG_SECONDS = 120;

enum class LuaCapability { NONE, SHELL, WEB, MCP };

struct LuaMethod {
    std::string_view name;
    lua_CFunction function;
    std::string_view description;
    LuaCapability capability           = LuaCapability::NONE;
    std::string_view capability_denied = "";
};

struct LuaModule {
    bool autoload = false;
    std::string_view name;
    std::string_view description;
    std::span<const std::string_view> types;
    std::span<const LuaMethod> methods;
};

struct Tool; // defined in tools/tool.h; returned by value from make_lua_tool
class BgProcessSubsystem;
class Environment;
class McpSubsystem;
class PermissionStore;
class ProviderStore;

// Immutable module registry: built once by make_lua_state, read by
// every lua tool call. A value type, not an Subsystem - it
// owns no state that outlives a call and needs no synchronization.
class LuaState {
public:
    LuaState()                           = default;
    LuaState(const LuaState&)            = delete;
    LuaState& operator=(const LuaState&) = delete;
    ~LuaState()                          = default;

    void register_module(const LuaModule& module);
    std::span<const LuaModule> modules() const;

private:
    std::vector<LuaModule> _modules;
};

std::unique_ptr<LuaState> make_lua_state();
std::string render_module_documentation(const LuaModule& module);

// Host handles the lua bindings use to reach the world outside the VM.
// Null subsystem pointers / empty callbacks disable the corresponding
// bindings (isolated unit tests, headless without an environment): an empty
// permission_context means trusted mode (gates auto-allow), empty ask
// auto-rejects ASK verdicts, null session disables todo/plan/build/session.*.
struct LuaHost {
    // ---- Direct subsystems (below imza_tools in the DAG) ----
    Session* session             = nullptr;
    Environment* environment     = nullptr;
    PermissionStore* permissions = nullptr;
    ProviderStore* providers     = nullptr;
    McpSubsystem* mcp            = nullptr;
    BgProcessSubsystem* bg       = nullptr;

    // ---- Upward DAG bridges (above imza_tools: app & turn/delegation) ----
    std::function<PermissionContext()> permission_context;
    std::function<std::future<ModalResult>(ModalPayload)> ask;

    struct SpawnedAgent {
        std::size_t id = 0;
    };
    struct AgentReport {
        std::size_t id     = 0;
        std::string status = { };
        std::string output = { };
    };
    // Empty disables the imza.subagent module (children, headless).
    std::function<std::vector<SpawnedAgent>(const ToolCallRequest&,
        const std::vector<std::pair<std::string, std::string>>&)>
        spawn_subagents;
    // timeout 0 polls; a still-running agent reports status "RUNNING".
    std::function<std::vector<AgentReport>(
        const ToolCallRequest&, const std::vector<std::size_t>&, long)>
        collect_subagents;
    std::function<std::optional<AgentReport>(std::size_t)> stop_subagent;

    // ---- Per-run capabilities & path overrides ----
    bool web_enabled   = false;
    bool shell_enabled = false;
    bool mcp_enabled   = false;
    bool unattended    = false;
    // Optional override for imza.web.fetch download directory (tests); falls
    // back to environment->system()->artifacts_directory or TEMPDIR/imza/artifacts.
    std::filesystem::path artifacts_dir = { };
};

Tool make_lua_tool(LuaState& state, LuaHost host = { });

} // namespace imza
