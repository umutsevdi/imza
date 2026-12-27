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
#include "providers/migration.h"
#include "turn/turn_runner.h"
#include "workspace/review_subsystem.h"

namespace imza {

class MainThreadQueue;

struct OneShotRequest {
    enum class Mode { ASK, EXEC };
    Mode mode;
    std::string query;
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
    std::optional<std::filesystem::path> session_file;
};

struct CliResult {
    bool continue_as_interactive = true;
    int exit_code                = 0;
    std::optional<std::filesystem::path> working_directory;
    std::optional<std::filesystem::path> session_path;
    std::optional<std::string> model;
    std::optional<std::string> variant;
    std::optional<WebAccessMode> web;
    std::optional<bool> shell;
    std::optional<int> max_subagents;
    std::optional<OneShotRequest> one_shot;
    bool update_requested = false;
    bool acp_requested    = false;
    std::vector<std::filesystem::path> allowed_directories;
    std::vector<ShellCommandGrant> allowed_commands;
    std::vector<std::string> allowed_domains;
    // Names/ids resolved in main.cpp once the MCP manager and skill catalog exist.
    std::vector<std::string> allowed_mcp;
    std::vector<std::string> allowed_skills;
    bool skip_permissions = false;
};

CliResult run_cli(int argc, char** argv);

// Split where the terminal changes hands: check/download run under a spinner,
// install runs after the spinner releases the terminal (sudo may prompt).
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

PermissionContext permission_context_for(
    ApplicationState& state, Session::Mode mode);
PermissionEvaluation evaluate_permission(ApplicationState& state,
    const ToolCallRequest& request, Session::Mode mode);
std::string format_session_list(const std::vector<SavedSession>& sessions);
void install_session(ApplicationState& state, SessionSnapshot snapshot);
void wait_for_environment_ready(ApplicationState& state, int timeout_ms);
// Call after startup session restore so the sweep skips the active session.
void start_session_trim(ApplicationState& state);
std::vector<SkillsEntry> skills_entries(const ApplicationState& state);
RuntimeFlag runtime_flags_for(const CliResult& result);

OneShotResult run_one_shot(
    ApplicationState& state, const OneShotRequest& request);
int one_shot_exit_code(OneShotResult::Kind kind);
void finish_one_shot(ApplicationState& state, const OneShotRequest& request,
    OneShotResult& result);

void submit(ApplicationState& state, std::string text,
    std::vector<Attachment> attachments = { });
void resolve_modal(ApplicationState& state, ModalResult result);
void close_modal(ApplicationState& state);
void enqueue_user_modal(ApplicationState& state, ModalPayload payload);

bool allow_add_directory(
    ApplicationState& state, const std::string& path, std::string& error);
bool allow_add_command(
    ApplicationState& state, const std::string& command, std::string& error);
bool allow_add_domain(
    ApplicationState& state, const std::string& domain, std::string& error);
// Removals persist for next start; live session grants remain additive.
bool allow_remove_directory(ApplicationState& state, std::size_t index);
bool allow_remove_command(ApplicationState& state, std::size_t index);
bool allow_remove_domain(ApplicationState& state, std::size_t index);
// `mutate` runs under ConfigStore's lock; do not call snapshot() inside it.
bool save_preferences(
    ApplicationState& state, const std::function<bool(Config&)>& mutate);

void mcp_add_server(ApplicationState& state, const McpServerConfig& server);
bool mcp_remove_server(ApplicationState& state, const std::string& id);
bool mcp_set_server_autoload(
    ApplicationState& state, const std::string& id, bool autoload);
bool mcp_begin_server_sign_in(
    ApplicationState& state, const McpServerConfig& server);
void mcp_connect(ApplicationState& state, const std::string& id);
void mcp_disconnect(ApplicationState& state, const std::string& id);
void mcp_sign_in(ApplicationState& state, const std::string& id);
void mcp_cancel_sign_in(ApplicationState& state, const std::string& id);
bool save_skill_policies(
    ApplicationState& state, const SkillPolicyChanges& changes);
MigrationApplied import_migration(
    ApplicationState& state, const std::string& source_id, std::string& error);

std::future<ModalResult> request_modal(
    ApplicationState& state, ModalPayload payload);
void present_front(ApplicationState& state);
void drain_queued(ApplicationState& state);
void on_turn_finished(ApplicationState& state, std::string error);
void run_slash(ApplicationState& state, std::string_view command);

// `complete` runs on the subagent worker and returns "" on valid output or a
// parse error that triggers one retry with reasoning off when `retry` is true.
struct ReviewPassRequest {
    ReviewPass pass = ReviewPass::FINDINGS;
    std::string prompt;
    std::string label;
    std::function<std::string(std::string output)> complete;
    bool retry = true;
};

std::optional<std::size_t> run_review_pass(
    ApplicationState& state, ReviewPassRequest request, std::string& error);
bool cancel_review_pass(ApplicationState& state, ReviewPass pass);
void open_commit_modal(ApplicationState& state);
void stage_file(ApplicationState& state, std::string path, bool staged,
    std::function<void()> on_failed = { });
void stage_many_files(ApplicationState& state, std::vector<std::string> paths,
    bool staged, std::function<void()> on_failed = { });
void commit_and_notify(ApplicationState& state, std::string message, bool push,
    std::function<void(bool)> on_committed = { });
void push_and_notify(ApplicationState& state);
void run_handoff(ApplicationState& state);
void open_subagent_viewer(
    ApplicationState& state, std::size_t id, std::string label);
void jump_to_review_file(ApplicationState& state, std::string path);
void jump_to_review_comment(ApplicationState& state, std::size_t id);
std::string export_viewer_content(
    ApplicationState& state, const ViewerModal& payload, std::string& error);
void export_viewer_and_notify(
    ApplicationState& state, const ViewerModal& payload);
void compact_session(ApplicationState& state, TurnSettings settings);
void interrupt(ApplicationState& state);
void undo_last(ApplicationState& state);
void delete_saved_session(
    ApplicationState& state, const std::filesystem::path& path);
void switch_session(ApplicationState& state, const std::filesystem::path& path);
bool restore_session_at_startup(ApplicationState& state,
    const std::filesystem::path& path,
    std::optional<std::filesystem::path> workspace_override = std::nullopt);
void open_sidechat(ApplicationState& state);
void close_sidechat(ApplicationState& state);
void ensure_sidechat_seeded(ApplicationState& state);
void refresh_sidechat(ApplicationState& state);

} // namespace imza
