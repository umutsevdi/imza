#pragma once

#include <ftxui/component/screen_interactive.hpp>

#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "permissions/permission_store.h"
#include "frontends/tui/keys.h"
#include "frontends/tui/theme.h"
#include "frontends/tui/widgets.h"
#include "workspace/skills.h"

namespace imza {

class MainThreadQueue;
struct RepositoryState;

ftxui::Element render_item(const ConversationItem& item, const LayoutCtx& ctx);
ftxui::Element render_todo(const TodoList& todo, const LayoutCtx& ctx);

// Sidebar runtime & permission views
struct ContextSkill {
    std::string name;
    bool loaded = false;
};

struct PermissionView {
    bool web_disabled        = false;
    WebAccessMode web_access = WebAccessMode::RELAXED;
    bool shell_disabled      = false;
    int subagent_limit       = MAX_SUBAGENT_TASKS;
    bool approvals_skipped   = false;
    std::vector<std::string> folders;
    std::vector<std::string> commands;
    std::vector<std::string> domains;
    std::vector<std::string> mcp_servers;
    std::vector<std::string> skills;
};

PermissionView make_permission_view(RuntimeFlag flags, bool approvals_skipped,
    const PermissionStore::Grants& grants,
    int max_subagents = MAX_SUBAGENT_TASKS,
    WebAccessMode web_access = WebAccessMode::RELAXED);
bool has_custom_permissions(const PermissionView& view);

struct RuntimeEntry {
    std::string label;
    std::string detail;
    bool operator==(const RuntimeEntry&) const = default;
};

enum class RuntimeRow { FILES, SKILLS, MCP, PERMISSIONS };

struct RuntimeView {
    std::optional<std::string> rules;
    std::vector<std::string> attachments;
    std::vector<ContextSkill> skills;
    std::vector<RuntimeEntry> mcp_connected;
    std::size_t mcp_total = 0;
    PermissionView permissions;
};

bool has_runtime_content(const RuntimeView& view);
std::string runtime_permissions_markdown(const RuntimeView& view);
using RuntimeRowLink = std::function<ftxui::Component(
    RuntimeRow row, std::string_view label, std::string_view value)>;
ftxui::Element render_runtime_box(const RuntimeView& view,
    const std::set<RuntimeRow>& expanded, const RuntimeRowLink& link);

// Main panes & modal factories
struct ChatHints {
    std::function<int(const LayoutCtx&)> content_width;
    std::string scroll_line = "Ctrl+↑↓ input history · ↑↓ scroll";
    std::string phase_line
        = "Tab next phase · Shift+Tab previous phase · Ctrl+E Sidechat";
    std::function<std::string()> phase_line_fn;
    std::string placeholder = "Ask anything - type / for commands";
    std::string input_hint;
    bool empty_state_banner = true;
};

ftxui::Component make_chat(std::shared_ptr<ApplicationState> state,
    LayoutFn layout, struct ChatHints hints = { });
ftxui::Component make_plan_tab(std::shared_ptr<ApplicationState> state,
    LayoutFn layout, ftxui::Component chat);
ftxui::Component make_plan_doc(std::shared_ptr<ApplicationState> state,
    LayoutFn layout, const bool* focused);
ftxui::Component make_review(std::shared_ptr<ApplicationState> state,
    LayoutFn layout, WorkflowNavigateFn navigate);

struct SidePanelStatus {
    std::function<bool()> is_empty;
    std::function<void()> restore_focus;
};

ftxui::Component make_side_panel(std::shared_ptr<ApplicationState> state,
    LayoutFn layout, WorkflowFn workflow, WorkflowNavigateFn navigate,
    SidePanelStatus* status = nullptr);
ftxui::Component make_status_line(std::shared_ptr<ApplicationState> state,
    LayoutFn layout, WorkflowFn workflow);

struct SubscriptionSigninView {
    enum class Phase { IDLE, STARTING, WAITING, FAILED };
    Phase phase = Phase::IDLE;
    std::string code;
    std::string url;
    std::string error;
};
ftxui::Element subscription_signin_element(const SubscriptionSigninView& view);
ftxui::Component make_subscription_signin(
    std::shared_ptr<ApplicationState> state, std::string connection_id,
    std::function<std::string()> label = { });
ftxui::Component make_sessions(std::shared_ptr<ApplicationState> state);
ftxui::Component make_usage(std::shared_ptr<ApplicationState> state);
ftxui::Component make_commit(std::shared_ptr<ApplicationState> state);
ftxui::Component make_settings(std::shared_ptr<ApplicationState> state);
ftxui::Component make_model_picker(std::shared_ptr<ApplicationState> state);
ftxui::Component make_migrate(
    std::shared_ptr<ApplicationState> state, const MigrateModal& modal);
ftxui::Component make_modal(std::shared_ptr<ApplicationState> state);

struct SidechatStatus {
    bool focused = false;
    ftxui::Component modal;
    std::function<bool()> has_modal;
};

ftxui::Component make_sidechat_component(
    std::shared_ptr<ApplicationState> state, std::function<void()> on_focus,
    SidechatStatus& status);
ftxui::Component make_repl_root(
    std::shared_ptr<ApplicationState> state, ftxui::ScreenInteractive* screen);

// Top-level TUI / CLI display entry points
int run_repl(std::shared_ptr<ApplicationState> state);
std::string render_markdown_to_text(std::string_view md, int width);
void print_markdown_output(std::string_view md);
int run_update_display();

} // namespace imza
