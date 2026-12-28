#include "tools/bindings.h"

#include "permissions/verdict.h"

#include "permissions/filesystem_gate.h"
#include "permissions/shell_gate.h"
#include "permissions/shell_analysis.h"
#include "permissions/web_gate.h"
#include "workspace/environment.h"

#include <chrono>
#include <filesystem>
#include <map>
#include <string>
#include <utility>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

namespace imza {

namespace fs = std::filesystem;

LuaRunContext* run_of(lua_State* L)
{
    return *static_cast<LuaRunContext**>(lua_getextraspace(L));
}

void record_call(
    lua_State* L, std::string_view binding, std::string target, bool ok)
{
    run_of(L)->log.push_back({ std::string(binding), std::move(target), ok });
}

int binding_error(
    lua_State* L, const std::string& message, const bool already_logged)
{
    // Fatal convention: any binding failure raises and aborts the script;
    // tolerating one is the script's explicit pcall. Log the failed call so
    // the dispatch record shows it despite the abort (gate denials already
    // log themselves with the target).
    if (!already_logged) {
        record_call(L, run_of(L)->current_binding, "", false);
    }
    return luaL_error(L, "%s", message.c_str());
}

std::string gate_denied(
    lua_State* L, const std::string& denial, const std::string& path)
{
    std::string text(run_of(L)->current_binding);
    text += ": denied: " + path;
    // The gate's own reason is authoritative; "permission denied" is only
    // the fallback when a denial carries no reason (e.g. a dismissed ask).
    if (!denial.empty()) {
        text += " (" + denial + ")";
    } else {
        text += " (permission denied)";
    }
    return text;
}

std::optional<std::string> opt_string(lua_State* L, int index)
{
    if (lua_gettop(L) < index || lua_isnil(L, index)) {
        return std::nullopt;
    }
    const char* value = luaL_checkstring(L, index);
    return std::string(value);
}

std::optional<lua_Integer> opt_integer(lua_State* L, int index)
{
    if (lua_gettop(L) < index || lua_isnil(L, index)) {
        return std::nullopt;
    }
    return luaL_checkinteger(L, index);
}

std::optional<bool> opt_boolean(lua_State* L, int index)
{
    if (lua_gettop(L) < index || lua_isnil(L, index)) {
        return std::nullopt;
    }
    return lua_toboolean(L, index) != 0;
}

std::optional<std::map<std::string, std::string>> opt_env_table(
    lua_State* L, int index)
{
    if (lua_gettop(L) < index || lua_isnil(L, index)) {
        return std::nullopt;
    }
    luaL_checktype(L, index, LUA_TTABLE);
    std::map<std::string, std::string> env;
    lua_pushnil(L);
    while (lua_next(L, index) != 0) {
        // Key and value are at the top two slots; checklstring raises on a
        // non-string either side, keeping the walk consistent (value first).
        const char* value = luaL_checkstring(L, -1);
        const char* name  = luaL_checkstring(L, -2);
        env.emplace(name, value);
        lua_pop(L, 1);
    }
    return env;
}

int authorize_target(lua_State* L, const FilesystemRequest& request,
    const std::string& path, std::string& target)
{
    const GateOutcome<FilesystemRequest> gate
        = authorize_filesystem(L, request);
    if (!gate) {
        // authorize_filesystem already logged the denied call with its
        // target; skip the duplicate entry in binding_error.
        return binding_error(L, gate_denied(L, gate.denial, path), true);
    }
    target = filesystem_target(*gate.request).string();
    return 0;
}

void credit_deadline(
    LuaRunContext& run, std::chrono::steady_clock::duration paused)
{
    run.deadline += paused;
}

ModalResult ask_with_deadline_credit(LuaRunContext& run, ModalPayload payload)
{
    // Human think-time is free: shift the compute deadline by the paused
    // duration so a slow approval does not consume the script's budget.
    const auto paused_at     = std::chrono::steady_clock::now();
    const ModalResult result = run.host->ask(std::move(payload)).get();
    credit_deadline(run, std::chrono::steady_clock::now() - paused_at);
    return result;
}

int resolve_workspace(lua_State* L, const std::optional<std::string>& given,
    std::string& workspace)
{
    if (!given.has_value()) {
        return 0;
    }
    const std::string label = std::string(run_of(L)->current_binding);
    const std::string raw   = *given;
    if (raw.empty()) {
        return binding_error(L, label + ": workspace must not be empty");
    }
    std::filesystem::path dir(raw);
    if (dir.is_relative()) {
        // The session working directory lives in the workspace snapshot;
        // the process cwd already tracks it (Environment chdirs the
        // process), so this is plain path joining.
        LuaRunContext* run              = run_of(L);
        const PermissionContext context = run->host->permission_context
            ? run->host->permission_context()
            : PermissionContext { };
        dir = (context.workspace ? context.workspace->working_directory
                                 : std::filesystem::current_path())
            / dir;
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        return binding_error(
            L, label + ": workspace is not a directory: " + raw);
    }
    workspace = dir.string();
    return 0;
}

int resolve_shell_request(lua_State* L, std::string_view label,
    std::string_view chained_help, long default_timeout, long max_timeout,
    ShellRequestArgs& out)
{
    out.command = luaL_checkstring(L, 1);
    out.timeout = std::clamp<long>(
        opt_integer(L, 2).value_or(default_timeout), 1, max_timeout);

    if (const auto given = opt_string(L, 3)) {
        if (const int failed = resolve_workspace(L, given, out.workspace);
            failed != 0) {
            return failed;
        }
    }
    out.env
        = opt_env_table(L, 4).value_or(std::map<std::string, std::string> { });

    const ShellAnalysis analysis = analyze_shell(out.command);
    if (analysis.invocations.size() > 1) {
        return binding_error(L,
            std::string(label) + ": one command per call; "
                + std::string(chained_help));
    }
    if (analysis.invocations.empty()) {
        return binding_error(L, std::string(label) + ": empty command");
    }

    const GateOutcome<ShellRequest> gate = authorize_shell(L,
        ShellRequest { out.command, std::chrono::seconds(out.timeout),
            fs::path(out.workspace), out.env, out.stdin_data });
    if (!gate) {
        return binding_error(L, gate.denial);
    }
    // Execution uses the authorized request's env, never the raw input.
    out.run_env    = gate.request ? gate.request->env : out.env;
    out.run_dir    = gate.request ? gate.request->workspace.string() : out.workspace;
    out.stdin_data = gate.request ? gate.request->stdin_data : out.stdin_data;
    return 0;
}
namespace {

    PermissionPrompt gate_prompt(std::string name, std::string reason,
        std::string target, bool allow_for_session,
        PermissionPromptRequest request)
    {
        PermissionPrompt prompt;
        prompt.name              = std::move(name);
        prompt.description       = prompt.name;
        prompt.reason            = std::move(reason);
        prompt.target            = std::move(target);
        prompt.allow_for_session = allow_for_session;
        prompt.request           = std::move(request);
        return prompt;
    }

} // namespace

bool resolve_ask(LuaRunContext& run, const std::string& label,
    const std::string& target, PermissionStore::Grants session_grants,
    PermissionPrompt prompt, const std::function<bool()>& recheck,
    std::string& denial)
{
    const auto deny = [&](std::string reason) {
        run.log.push_back({ label, target, false });
        denial = std::move(reason);
        return false;
    };
    if (run.host->permissions != nullptr
        && run.host->permissions->skip_permissions()) {
        return true;
    }
    if (run.host->unattended) {
        run.blocked_permission = true;
        return deny(label + ": permission requires approval in attended runs");
    }
    if (!run.host->ask) {
        return deny(label + ": permission approval unavailable");
    }
    const ModalResult result = ask_with_deadline_credit(run, std::move(prompt));
    const auto* verdict      = std::get_if<ToolVerdict>(&result);
    if (verdict == nullptr) {
        return deny(label + ": permission dismissed");
    }
    if (verdict->decision == ToolDecision::REJECT) {
        return deny(label + ": "
            + (verdict->reason.empty() ? "rejected" : verdict->reason));
    }
    std::function<bool(PermissionStore::Grants)> installer;
    if (run.host->permissions != nullptr) {
        installer = [store = run.host->permissions](
                        PermissionStore::Grants g) {
            return store->install(std::move(g));
        };
    }
    const SessionGrantOutcome granted
        = resolve_session_grant(*verdict, std::move(session_grants),
            std::move(installer));
    if (!granted.ok) {
        return deny(label + ": " + granted.reason);
    }
    if (verdict->decision == ToolDecision::ACCEPT_FOR_SESSION && !recheck()) {
        // The installed grant may turn the request into an auto-accept;
        // execution only continues on the re-evaluated verdict.
        return deny(label + ": permission target changed before execution");
    }
    return true;
}

namespace {

    template <typename Request, typename EvalFn, typename TargetFn,
        typename PromptNameFn, typename PromptTargetFn>
    GateOutcome<Request> authorize_gate(lua_State* L, const Request& request,
        EvalFn&& evaluate, TargetFn&& log_target, PromptNameFn&& prompt_name,
        PromptTargetFn&& prompt_target, bool log_allow, bool strict_recheck)
    {
        GateOutcome<Request> outcome;
        LuaRunContext* run = run_of(L);
        const std::string label(run->current_binding);
        const auto allow = [&](const Request& allowed) {
            if (log_allow) {
                run->log.push_back({ label, log_target(allowed), true });
            }
            outcome.request = allowed;
            return outcome;
        };
        if (!run->host->permission_context) {
            // Trusted mode: no provider (tests, SKIP_PERMISSIONS paths).
            return allow(request);
        }
        const GateEvaluation<Request> evaluation
            = evaluate(request, run->host->permission_context());
        if (evaluation.decision.kind == PermissionDecision::Kind::REJECT
            || !evaluation.request) {
            run->log.push_back({ label, log_target(request), false });
            outcome.denial = label + ": " + evaluation.decision.reason;
            return outcome;
        }
        if (evaluation.decision.kind == PermissionDecision::Kind::ACCEPT) {
            return allow(*evaluation.request);
        }
        const bool allowed = resolve_ask(
            *run, label, log_target(*evaluation.request),
            evaluation.session_grants,
            gate_prompt(prompt_name(*evaluation.request),
                evaluation.decision.reason, prompt_target(*evaluation.request),
                !evaluation.session_grants.empty(), *evaluation.request),
            [&] {
                const GateEvaluation<Request> current
                    = evaluate(request, run->host->permission_context());
                const bool verdict_ok = strict_recheck
                    ? current.decision.kind == PermissionDecision::Kind::ACCEPT
                    : current.decision.kind != PermissionDecision::Kind::REJECT;
                return verdict_ok && current.request
                    && *current.request == *evaluation.request;
            },
            outcome.denial);
        return allowed ? allow(*evaluation.request) : outcome;
    }

} // namespace

GateOutcome<FilesystemRequest> authorize_filesystem(
    lua_State* L, FilesystemRequest request)
{
    return authorize_gate<FilesystemRequest>(
        L, request, evaluate_filesystem_request,
        [](const FilesystemRequest& r) {
            return filesystem_target(r).string();
        },
        // The modal keys off the gate operation name ("edit", "write");
        // the dispatch log records the binding's catalog path.
        [](const FilesystemRequest& r) {
            return std::string(filesystem_request_name(r));
        },
        [](const FilesystemRequest& r) {
            return filesystem_target(r).string();
        },
        /*log_allow=*/true, /*strict_recheck=*/true);
}

GateOutcome<ShellRequest> authorize_shell(
    lua_State* L, const ShellRequest& request)
{
    const std::string label(run_of(L)->current_binding);
    // No allow-path log entry: the binding records the execution outcome
    // (exit status / failure), which is what the dispatch log shows for
    // shell. resolve_ask logs denials.
    return authorize_gate<ShellRequest>(
        L, request, evaluate_shell_request,
        [](const ShellRequest& r) { return r.command; },
        [&](const ShellRequest&) { return label; },
        [](const ShellRequest& r) { return r.workspace.string(); },
        /*log_allow=*/false, /*strict_recheck=*/false);
}

GateOutcome<WebRequest> authorize_web(lua_State* L, const WebRequest& request)
{
    const std::string label(run_of(L)->current_binding);
    return authorize_gate<WebRequest>(
        L, request, evaluate_web_request,
        [](const WebRequest& r) { return r.url; },
        [&](const WebRequest&) { return label; },
        [](const WebRequest& r) { return r.url; },
        /*log_allow=*/false, /*strict_recheck=*/false);
}

} // namespace imza
