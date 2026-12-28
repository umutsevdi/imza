#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "common/imza_signal.h"
#include "common/main_thread_queue.h"
#include "common/notification_store.h"
#include "common/subsystem.h"
#include "common/types.h"
#include "conversation/input_history.h"
#include "conversation/session.h"
#include "conversation/session_store.h"
#include "network/network.h"
#include "platform/bg_process_subsystem.h"
#include "platform/config.h"
#include "platform/config_store.h"
#include "platform/credential_subsystem.h"
#include "providers/provider_store.h"
#include "tools/lua.h"
#include "tools/tool.h"
#include "turn/callbacks.h"
#include "turn/subagent_subsystem.h"
#include "workspace/environment.h"
#include "workspace/skill_subsystem.h"

namespace imza {

class Delegation;
class McpSubsystem;
class PermissionStore;
class PromptStore;
class ReviewSubsystem;
class SkillSubsystem;
class TurnRunner;

// Central composition hub owning the process-wide and session-scoped systems.
// Frontends read snapshots, subscribe to signals, and dispatch actions in
// `app/flows.h` (split by domain under `src/app/*_flow.cpp`).
struct ApplicationState {
    // ---- Session & conversation ----
    std::shared_ptr<Session> session;
    std::shared_ptr<SessionStore> sessions;
    std::shared_ptr<InputHistoryStore> input_history;

    // ---- Configuration & providers ----
    std::shared_ptr<ConfigStore> config;
    std::shared_ptr<CredentialSubsystem> credentials;
    std::shared_ptr<ProviderStore> providers;

    // ---- Workspace, git, review, & skills ----
    std::shared_ptr<Environment> environment;
    std::shared_ptr<ReviewSubsystem> review;
    std::shared_ptr<SkillSubsystem> skill_subsystem;

    // ---- MCP, background processes, & app-wide queues ----
    std::shared_ptr<McpSubsystem> mcp;
    std::shared_ptr<BgProcessSubsystem> bg_processes;
    std::shared_ptr<NotificationStore> notifications;
    std::shared_ptr<MainThreadQueue> main_thread;

    // ---- Permissions & agent engine ----
    std::shared_ptr<PermissionStore> permissions;
    std::shared_ptr<PromptStore> prompts;
    std::shared_ptr<SubagentSubsystem> subagents;
    std::unique_ptr<LuaState> lua_state;
    std::unique_ptr<TurnRunner> runner;
    std::unique_ptr<Delegation> delegation;
    bool can_delegate = false;

    // ---- Companion sidechat & child routing (declared after shared owners) ----
    std::shared_ptr<ApplicationState> sidechat;
    bool sidechat_open             = false;
    bool sidechat_context_seeded   = false;
    ApplicationState* parent_state = nullptr;
    bool is_sidechat               = false;

    // ---- Runtime options, callbacks, & lifecycle ----
    PostFn post;
    std::function<void()> on_exit;
    ModalRequestFn parent_routing;
    std::string agent_label;
    RuntimeFlag runtime_flags         = interactive_runtime_flags();
    WebAccessMode web_access          = WebAccessMode::RELAXED;
    Preferences::StartMode start_mode = Preferences::StartMode::PLAN;
    int max_subagents                 = MAX_SUBAGENT_TASKS;
    std::atomic<bool> alive { true };

    Signal<>::Subscription env_subscription;
    Signal<>::Subscription system_subscription;
    Signal<>::Subscription provider_subscription;
    Signal<>::Subscription update_subscription;
    Signal<>::Subscription credential_subscription;
    Signal<const std::string&>::Subscription error_subscription;

    // Worker-bearing components stopped in reverse order by ~ApplicationState.
    std::vector<Subsystem*> stoppable;

    ~ApplicationState();

    ApplicationState(const ApplicationState&)            = delete;
    ApplicationState& operator=(const ApplicationState&) = delete;

private:
    ApplicationState() = default;
    friend std::shared_ptr<ApplicationState> make_application_state(
        PostFn, Config, StreamFn, RuntimeFlag);
    friend std::shared_ptr<ApplicationState> make_child_application_state(
        ApplicationState&, PostFn, StreamFn, ModalRequestFn, std::string);
    friend std::shared_ptr<ApplicationState> make_acp_session_state(
        ApplicationState&, PostFn, StreamFn, ModalRequestFn);
    friend std::shared_ptr<ApplicationState> make_sidechat_application_state(
        ApplicationState&);
};

std::shared_ptr<ApplicationState> make_application_state(PostFn post,
    Config config, StreamFn stream_fn = { },
    RuntimeFlag runtime_flags = interactive_runtime_flags());

std::shared_ptr<ApplicationState> make_child_application_state(
    ApplicationState& parent, PostFn post, StreamFn stream_fn = { },
    ModalRequestFn parent_routing = { }, std::string agent_label = { });

// Isolated per-protocol session sharing process-wide services from `root`
// but owning its own PermissionStore and SubagentSubsystem.
std::shared_ptr<ApplicationState> make_acp_session_state(
    ApplicationState& root, PostFn post, StreamFn stream_fn = { },
    ModalRequestFn parent_routing = { });

std::shared_ptr<ApplicationState> make_sidechat_application_state(
    ApplicationState& parent);

} // namespace imza
