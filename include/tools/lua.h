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
#include "permissions/filesystem.h"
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

// Callbacks the lua bindings use to reach the world outside the VM.
// Empty members mean the corresponding binding is unavailable (tests,
// headless without an environment): an empty permission_context means
// trusted mode (the gate auto-allows every request), ask empty = ASK
// auto-rejects, todo empty = binding returns an error.
struct LuaHost {
    // Direct subsystem handles used by production runs; the std::function
    // callbacks below remain optional overrides for isolated unit tests.
    Session* session               = nullptr;
    Environment* environment       = nullptr;
    PermissionStore* permissions   = nullptr;
    ProviderStore* providers       = nullptr;
    McpSubsystem* mcp_subsystem    = nullptr;
    BgProcessSubsystem* bg_manager = nullptr;

    std::function<PermissionContext()> permission_context;
    std::function<std::future<ModalResult>(ModalPayload)> ask;
    std::function<TodoList()> todo;
    std::function<void(TodoList)> set_todo;
    std::function<std::string()> plan_doc;
    std::function<std::string(std::string)> create_plan;
    std::function<std::string(
        const std::string&, const std::string&, std::size_t)>
        edit_plan;
    std::function<void()> mark_plan_seen;
    std::function<bool()> plan_frozen;
    // Appends one markdown entry to the session's current build log;
    // empty means the binding is unavailable in this context.
    std::function<std::string(std::string)> append_build_decision;
    // True when the session is in Build mode; gates imza.build.decision.
    std::function<bool()> build_mode;
    std::function<bool(PermissionStore::Grants)> install_grants;
    // MCP server sessions; empty accessor means the bindings are
    // unavailable (no manager in this run).
    std::function<McpSubsystem*()> mcp;
    // True when the run's session has an interrupt pending; imza.sleep
    // bails out on it. Empty means never interrupted (tests).
    std::function<bool()> interrupted;
    // Empty means the platform temporary directory.
    std::function<std::filesystem::path()> bg_log_directory;
    // Quarantined directory for imza.web.fetch downloads (TEMPDIR/imza/artifacts).
    std::function<std::filesystem::path()> artifacts_directory;
    // The session id owning background processes; wait/stop reject a pid
    // another run started.
    std::function<std::string()> bg_owner;
    // Read-only session introspection for imza.session.*; empty accessors
    // make the bindings unavailable (no session in this run).
    struct SessionInfo {
        std::string workspace;
        std::string mode;
        std::string title;
        std::uint64_t prompt_tokens     = 0;
        std::uint64_t completion_tokens = 0;
        std::uint64_t total_tokens      = 0;
        double cost                     = 0.0;
        std::uint64_t context_used      = 0;
        std::uint64_t context_limit     = 0;
    };
    std::function<SessionInfo()> session_info;
    // Returns a copy of the conversation items so the binding can scan
    // them outside the session lock.
    std::function<std::vector<ConversationItem>()> search_transcript;
    // Empty disables the imza.subagent module (children, headless).
    struct SpawnedAgent {
        std::size_t id = 0;
    };
    struct AgentReport {
        std::size_t id = 0;
        std::string status;
        std::string output;
    };
    // Starts the agents without waiting; the request is the lua call the
    // cards attach to.
    std::function<std::vector<SpawnedAgent>(const ToolCallRequest&,
        const std::vector<std::pair<std::string, std::string>>&)>
        spawn_subagents;
    // timeout 0 polls; a still-running agent reports status "RUNNING".
    std::function<std::vector<AgentReport>(
        const ToolCallRequest&, const std::vector<std::size_t>&, long)>
        collect_subagents;
    std::function<std::optional<AgentReport>(std::size_t)> stop_subagent;
    struct BgHandle {
        std::uint64_t pid = 0;
        std::string log;
    };
    // Empty pid means the spawn failed; an empty function disables bg.*.
    std::function<BgHandle(const std::string&, std::chrono::seconds,
        const std::string&, const std::string&,
        const std::map<std::string, std::string>&, const std::string&)>
        spawn_bg;
    // nullopt for a pid this run does not own; both empty disables bg.*.
    std::function<std::optional<BackgroundProcessStatus>(std::uint64_t,
        std::chrono::milliseconds, std::stop_token, const std::string&)>
        bg_wait;
    std::function<std::optional<BackgroundProcessStatus>(
        std::uint64_t, const std::string&)>
        bg_stop;
    bool web_enabled   = false;
    bool shell_enabled = false;
    bool mcp_enabled   = false;
    // Live approval-skipping switch; read at each gated call so a
    // runtime /auto toggle reaches the sandbox without a restart. Empty
    // means false (tests).
    std::function<bool()> skip_permissions;
    bool unattended = false;
};

Tool make_lua_tool(LuaState& state, LuaHost host = { });

} // namespace imza
