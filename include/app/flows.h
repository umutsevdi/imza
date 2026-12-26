#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/application_state.h"
#include "common/modal.h"
#include "permissions/permission_store.h"
#include "turn/turn_runner.h"
#include "workspace/review_subsystem.h"

namespace imza {

class MainThreadQueue;

struct OneShotRequest {
    enum class Mode { ASK, EXEC };
    Mode mode;
    std::string query;
    // When set, finish_one_shot writes a JSON result record here after
    // the run.
    std::optional<std::filesystem::path> output_json_path;
};

struct OneShotResult {
    enum class Kind {
        SUCCESS,
        BLOCKED_PERMISSION,
        INTERRUPTED,
        PROVIDER_FAILURE,
        TOOL_FAILURE
    };
    Kind kind = Kind::SUCCESS;
    std::string output;
    std::string error;
    // Set when the run's session was persisted under unattended_dir().
    std::optional<std::filesystem::path> session_file;
};

struct CliResult {
    bool continue_as_interactive = true;
    int exit_code                = 0;
    std::optional<std::filesystem::path> working_directory;
    std::optional<std::filesystem::path> session_path;
    std::optional<std::string> model;
    std::optional<std::string> variant;
    std::optional<bool> web;
    std::optional<bool> shell;
    std::optional<int> max_subagents;
    std::optional<OneShotRequest> one_shot;
    // Set instead of running the update inline, so the caller owns
    // presentation.
    bool update_requested = false;
    // Serve the Agent Client Protocol over stdio; main() runs the ACP
    // loop instead of the REPL.
    bool acp_requested = false;
    std::vector<std::filesystem::path> allowed_directories;
    std::vector<ShellCommandGrant> allowed_commands;
    // Ids and names, not grants: main.cpp resolves them once the manager
    // and skill catalogue exist, and fails startup on an unknown one.
    std::vector<std::string> allowed_mcp;
    std::vector<std::string> allowed_skills;
    bool skip_permissions = false;
};

CliResult run_cli(int argc, char** argv);
// Update flow split where the terminal changes hands: check + download
// run under a spinner, the install after it releases the terminal.
struct PreparedUpdate {
    enum class Kind { READY, NONE, FAILED };
    Kind kind = Kind::NONE;
    std::string version;
    std::filesystem::path installer;
};

PreparedUpdate prepare_update(const std::function<void(std::string)>& progress);
int run_prepared_update(const PreparedUpdate& update,
    const std::function<void(std::string)>& progress);
int run_update_command(const std::function<void(std::string)>& progress);
// One context for every agent-facing gate: grants, mode, skill
// directories, MCP inventory.
PermissionContext permission_context_for(
    ApplicationState& state, Session::Mode mode);
// Full authorization of a tool call against the current context.
PermissionEvaluation evaluate_permission(ApplicationState& state,
    const ToolCallRequest& request, Session::Mode mode);
std::string format_session_list(const std::vector<SavedSession>& sessions);
// Installs a loaded snapshot as the active conversation: restore, then
// clear the workspace-scoped grants and the conversation-scoped runner
// and subagent state. Guarded on subagents so child states without a
// manager (ACP sessions) share the same protocol.
void install_session(ApplicationState& state, SessionSnapshot snapshot);
// Blocks up to timeout_ms for the asynchronous workspace scan to publish
// the skill catalogue, draining the main-thread queue so the posted
// publishes land instead of accumulating.
void wait_for_environment_ready(ApplicationState& state, int timeout_ms);
// Starts the background sweep of sessions older than the configured
// retention age (preferences.trim_frequency); a no-op when set to `never`.
// The newest TRIM_KEEP_MIN sessions always survive the sweep.
// Call once the startup session, if any, has been restored, so the sweep
// sees it as active and skips it.
void start_session_trim(ApplicationState& state);
// The current skill catalogue as the Skills tab renders it, bundled
// entries flagged.
std::vector<SkillsEntry> skills_entries(const ApplicationState& state);
RuntimeFlag runtime_flags_for(const CliResult& result);
// Serve ACP over stdio until the client disconnects or stdin closes;
// saves the active session on the way out.
int run_acp(std::shared_ptr<ApplicationState> state);
OneShotResult run_one_shot(
    ApplicationState& state, const OneShotRequest& request);
int one_shot_exit_code(OneShotResult::Kind kind);
// Persists the finished run's session under unattended_dir() and, when
// `request.output_json_path` is set, writes the JSON result record
// (kind, error, output, session file path). Save failures never change
// the result; a record write failure surfaces in `error`.
void finish_one_shot(ApplicationState& state, const OneShotRequest& request,
    OneShotResult& result);
void submit(ApplicationState& state, std::string text,
    std::vector<Attachment> attachments = { });
void resolve_modal(ApplicationState& state, ModalResult result);
void close_modal(ApplicationState& state);
void enqueue_user_modal(ApplicationState& state, ModalPayload payload);

// Persistent `allow` grants: validate-then-commit through the locked
// config read-modify-write, installing accepted additions into the live
// permission store right away. Returns false with `error` set when the
// request was refused; the messages match the --allow-cmd refusals.
bool allow_add_directory(
    ApplicationState& state, const std::string& path, std::string& error);
bool allow_add_command(
    ApplicationState& state, const std::string& command, std::string& error);
// Removes one persisted grant by section index; stays active for the
// current session (session grants are additive), effective next start.
// False when the index is out of range or nothing was committed.
bool allow_remove_directory(ApplicationState& state, std::size_t index);
bool allow_remove_command(ApplicationState& state, std::size_t index);
// Persists one change from the Settings modal's Preferences tab. False
// only when the write failed. The mutator runs under the config store's
// lock: it must not take a config snapshot inside.
bool save_preferences(
    ApplicationState& state, const std::function<bool(Config&)>& mutate);

// MCP server persistence: validate-then-commit through the locked config
// read-modify-write, then apply to the live manager (reload, and connect
// for a newly added server). The remove/autoload forms return false when
// nothing was committed (id missing, unchanged value).
void mcp_add_server(ApplicationState& state, const McpServerConfig& server);
bool mcp_remove_server(ApplicationState& state, const std::string& id);
bool mcp_set_server_autoload(
    ApplicationState& state, const std::string& id, bool autoload);
// Adds a browser sign-in server (disabled; the flow enables it on
// success) and starts the manager's OAuth flow. False when the entry
// could not be committed.
bool mcp_begin_server_sign_in(
    ApplicationState& state, const McpServerConfig& server);
std::future<ModalResult> request_modal(
    ApplicationState& state, ModalPayload payload);
void present_front(ApplicationState& state);
void drain_queued(ApplicationState& state);
void on_turn_finished(ApplicationState& state, std::string error);
void run_slash(ApplicationState& state, std::string_view command);
// A hidden, cancellable review pass over the loaded diff: AI findings or
// the handoff report. The caller supplies the prompt and consumes the raw
// reply; everything else (model selection, the loaded-review and size
// guards, the subagent options, the transcript, the running state) is
// shared. Each pass owns its own running slot, so the two may run at the
// same time; only a repeat of the same pass is refused. `complete` runs on
// the subagent worker with the reply and returns "" when the reply had the
// expected shape, or a parse error otherwise; a non-empty result reruns the
// pass once with reasoning off before the error surfaces (unless `retry` is
// false). Returns the task id, or nullopt when the pass was rejected
// (`error` explains).
struct ReviewPassRequest {
    ReviewPass pass = ReviewPass::FINDINGS;
    std::string prompt;
    std::string label;
    std::function<std::string(std::string output)> complete;
    bool retry = true;
};

std::optional<std::size_t> run_review_pass(
    ApplicationState& state, ReviewPassRequest request, std::string& error);
// Cancels a running pass. False when nothing was running.
bool cancel_review_pass(ApplicationState& state, ReviewPass pass);
// Opens the commit dialog over the staged files; refused with an error
// when the workspace has no Git repository or nothing is staged.
void open_commit_modal(ApplicationState& state);
// Runs git off the UI thread and reports the outcome as a toast: the
// commit on completion, then the push when it finishes, since a push can
// fail after the dialog is gone and is reported separately. The caller
// closes the dialog; `on_committed` fires through the state's PostFn once
// the commit landed or failed, so a dialog that stays open can react.
void commit_and_notify(ApplicationState& state, std::string message, bool push,
    std::function<void(bool)> on_committed = { });
// Pushes the current branch and reports the outcome as a toast; used by the
// sidebar, where there is no commit dialog to close.
void push_and_notify(ApplicationState& state);
// Generate the handoff report: reconcile the plan, the user's messages, the
// build log, and the final diff into one document stored on the session.
// Reachable from any workflow phase; runs alongside an AI review pass, and
// is refused (with `error` surfaced) only while another handoff runs.
void run_handoff(ApplicationState& state);
// Write a viewer's content to <workspace-root>/.imza/<timestamp>-<name>.md
// and open it with the platform file opener. Returns the path, or an empty
// string with `error` set when the export was refused or failed.
std::string export_viewer_content(
    ApplicationState& state, const ViewerModal& payload, std::string& error);
void compact_session(ApplicationState& state, TurnSettings settings);
void interrupt(ApplicationState& state);
// Reverts the newest recorded file change. The inverse is a typed request
// evaluated by the permission layer, so Plan mode refuses it and an
// out-of-workspace target asks first.
void undo_last(ApplicationState& state);
void delete_saved_session(
    ApplicationState& state, const std::filesystem::path& path);
// Load `path` as the active conversation: pending-work guard, save the
// current session, lock and validate the target, restore, clear runtime
// state. On failure the active conversation stays and a session error is set.
void switch_session(ApplicationState& state, const std::filesystem::path& path);
// Startup restore: validate, lock, and install `path` as the first
// conversation, moving to its workspace. False when the file is locked,
// unreadable, or its workspace is unreachable; the caller presents the
// error. The lock is released on failure.
bool restore_session_at_startup(ApplicationState& state,
    const std::filesystem::path& path,
    std::optional<std::filesystem::path> workspace_override = std::nullopt);
// Show the Sidechat pane; its context loads lazily on the first prompt.
void open_sidechat(ApplicationState& state);
// Hide the Sidechat pane. An in-flight turn is interrupted; the session
// persists.
void close_sidechat(ApplicationState& state);
// Load the sidechat's leading snapshot of the active conversation, once.
void ensure_sidechat_seeded(ApplicationState& state);
// Clear the sidechat's context; the next prompt reloads it. Errors when no
// sidechat exists.
void refresh_sidechat(ApplicationState& state);

} // namespace imza
