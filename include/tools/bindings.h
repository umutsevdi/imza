#pragma once

#include <chrono>
#include <cstddef>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/json.h"
#include "common/modal.h"
#include "common/permission_request.h"
#include "common/tool_call.h"
#include "permissions/policy.h"
#include "tools/lua.h"

extern "C" {
#include <lua.h>
}

namespace imza {

struct FileMutation {
    std::string path;
    std::string original;
    std::string latest;
    FileChange::Kind kind = FileChange::Kind::MODIFIED;
    // Distinguishes an existing empty file from a newly created one.
    bool existed = true;
};

struct LuaRunContext {
    std::string output;
    std::size_t memory_used = 0;
    std::chrono::steady_clock::time_point deadline;
    // Never credited by blocking bindings so sleep/poll loops still time out.
    std::chrono::steady_clock::time_point hard_deadline;
    bool truncated = false;
    std::vector<LuaBindingCall> log;
    std::vector<FileMutation> mutations;
    std::vector<FileChange> changes;
    std::vector<CanvasView> canvases;
    std::vector<Attachment> media;
    const LuaHost* host            = nullptr;
    const ToolCallRequest* request = nullptr;
    std::string current_binding;
    bool blocked_permission = false;
};

LuaRunContext* run_of(lua_State* L);

// Raises a Lua error (longjmp); logs a failed dispatch unless already_logged.
int binding_error(
    lua_State* L, const std::string& message, bool already_logged = false);

void record_call(
    lua_State* L, std::string_view binding, std::string target, bool ok);

template <typename Request> struct GateOutcome {
    std::optional<Request> request = std::nullopt;
    std::string denial             = { };

    explicit operator bool() const { return denial.empty(); }
};

ModalResult ask_with_deadline_credit(LuaRunContext& run, ModalPayload payload);

// Credits blocking wall-clock time back to `deadline` (never `hard_deadline`).
void credit_deadline(
    LuaRunContext& run, std::chrono::steady_clock::duration paused);

struct ScopedDeadlineCredit {
    LuaRunContext& run;
    std::chrono::steady_clock::time_point started
        = std::chrono::steady_clock::now();

    explicit ScopedDeadlineCredit(LuaRunContext& target)
        : run(target)
    {
    }
    ~ScopedDeadlineCredit()
    {
        credit_deadline(run, std::chrono::steady_clock::now() - started);
    }
    ScopedDeadlineCredit(const ScopedDeadlineCredit&)            = delete;
    ScopedDeadlineCredit& operator=(const ScopedDeadlineCredit&) = delete;
};

int resolve_workspace(lua_State* L, const std::optional<std::string>& given,
    std::string& workspace);

bool resolve_ask(LuaRunContext& run, const std::string& label,
    const std::string& target, PermissionStore::Grants session_grants,
    PermissionPrompt prompt, const std::function<bool()>& recheck,
    std::string& denial);

// Bindings must execute against the canonicalized request returned here.
GateOutcome<FilesystemRequest> authorize_filesystem(
    lua_State* L, FilesystemRequest request);
GateOutcome<ShellRequest> authorize_shell(
    lua_State* L, const ShellRequest& request);
GateOutcome<WebRequest> authorize_web(lua_State* L, const WebRequest& request);

struct ShellRequestArgs {
    std::string command;
    long timeout = 0;
    std::string workspace;
    std::map<std::string, std::string> env;
    std::string stdin_data;
    std::string run_dir;
    std::map<std::string, std::string> run_env;
};

int resolve_shell_request(lua_State* L, std::string_view label,
    std::string_view chained_help, long default_timeout, long max_timeout,
    ShellRequestArgs& out);
std::string gate_denied(
    lua_State* L, const std::string& denial, const std::string& path);

std::optional<std::string> opt_string(lua_State* L, int index);
std::optional<lua_Integer> opt_integer(lua_State* L, int index);
std::optional<bool> opt_boolean(lua_State* L, int index);
std::optional<std::map<std::string, std::string>> opt_env_table(
    lua_State* L, int index);

bool lua_value_to_json(
    lua_State* L, int index, JsonValue& out, std::string& error);

int authorize_target(lua_State* L, const FilesystemRequest& request,
    const std::string& path, std::string& target);

const LuaModule& core_module();
const LuaModule& fs_module();
const LuaModule& web_module();
const LuaModule& canvas_module();
const LuaModule& plan_module();
const LuaModule& build_module();
const LuaModule& mcp_module();
const LuaModule& bg_module();
const LuaModule& subagent_module();
const LuaModule& session_module();

} // namespace imza
