#include "app/application_state.h"

#include "network/network.h"

#include "app/flows.h"
#include "permissions/evaluator.h"
#include "permissions/filesystem.h"
#include "permissions/permission_store.h"
#include "platform/command_runner.h"
#include "platform/credential_subsystem.h"
#include "runtime/mcp_subsystem.h"
#include "runtime/skill_subsystem.h"
#include "workspace/skills.h"
#include "turn/delegation.h"
#include "turn/prompt_store.h"
#include "turn/turn_runner.h"
#include "workspace/review_subsystem.h"

#include <memory>
#include <utility>

namespace imza {

namespace {

    PostFn guarded_post(ApplicationState* state, PostFn post)
    {
        return [state, post = std::move(post)](std::function<void()> f) {
            if (state->alive.load()) {
                post(std::move(f));
            }
        };
    }

    // Lua tool bindings reach session state and the modal queue through
    // this host; the ask routes into the modal queue only in attended mode.
    LuaHost lua_host(ApplicationState* state)
    {
        return LuaHost {
            .permission_context =
                [state] {
                    std::vector<std::string> denied_domains;
                    if (state->config) {
                        denied_domains = state->config->snapshot()->deny.domains;
                    }
                    return state->environment && state->permissions
                        ? make_permission_context(*state->environment,
                              *state->permissions, state->session->mode(),
                              state->session->loaded_skill_directories(),
                              state->mcp.get(), state->max_subagents,
                              state->web_access, std::move(denied_domains))
                        : PermissionContext { };
                },
            .ask = [state](ModalPayload payload) -> std::future<ModalResult> {
                if ((state->runtime_flags & RuntimeFlag::ATTENDED)
                    == RuntimeFlag::NONE) {
                    std::promise<ModalResult> denied;
                    denied.set_value(
                        ToolVerdict { ToolDecision::REJECT, "unattended run" });
                    return denied.get_future();
                }
                return request_modal(*state, std::move(payload));
            },
            .todo = [state] { return *state->session->todo(); },
            .set_todo
            = [state](
                  TodoList todo) { state->session->set_todo(std::move(todo)); },
            .plan_doc = [state] { return state->session->plan_doc(); },
            .create_plan =
                [state](std::string content) {
                    return state->session->create_plan(std::move(content));
                },
            .edit_plan =
                [state](const std::string& old, const std::string& fresh,
                    std::size_t count) {
                    return state->session->edit_plan(old, fresh, count);
                },
            .mark_plan_seen = [state] { state->session->mark_plan_seen(); },
            .plan_frozen =
                [state] {
                    return state->session->mode() == Session::Mode::BUILD;
                },
            .append_build_decision =
                [state](std::string entry) {
                    return state->session->append_build_decision(
                        std::move(entry));
                },
            .build_mode =
                [state] {
                    return state->session->mode() == Session::Mode::BUILD;
                },
            .install_grants =
                [state](PermissionStore::Grants grants) {
                    return state->permissions->install(std::move(grants));
                },
            .mcp = [state] -> McpSubsystem* { return state->mcp.get(); },
            .interrupted
            = [state] { return state->session->interrupt_requested(); },
            .bg_log_directory = [state] -> std::filesystem::path {
                const auto system = state->environment
                    ? state->environment->system()
                    : nullptr;
                return system ? system->temporary_directory / "bg"
                              : std::filesystem::path { };
            },
            .artifacts_directory = [state] -> std::filesystem::path {
                const auto system = state->environment
                    ? state->environment->system()
                    : nullptr;
                return system ? system->artifacts_directory
                              : std::filesystem::path { };
            },
            .bg_owner = [state] { return state->session->session_id(); },
            .session_info = [state]() -> LuaHost::SessionInfo {
                LuaHost::SessionInfo info;
                const auto workspace = state->environment
                    ? state->environment->workspace()
                    : nullptr;
                if (workspace) {
                    info.workspace = workspace->working_directory.string();
                }
                const Session::StatusView view = state->session->status_view();
                switch (view.mode) {
                case Session::Mode::BUILD: info.mode = "build"; break;
                case Session::Mode::PLAN: info.mode = "plan"; break;
                }
                info.title             = state->session->title();
                info.prompt_tokens     = view.totals.prompt;
                info.completion_tokens = view.totals.completion;
                info.total_tokens      = view.totals.total;
                info.cost              = view.total_cost;
                info.context_used      = view.last.prompt;
                if (state->providers) {
                    const auto selection = state->providers->active_selection();
                    if (selection) {
                        info.context_limit
                            = state->providers->context_limit_for(
                                selection->model, selection->connection_id);
                    }
                }
                return info;
            },
            .search_transcript =
                [state]() {
                    const auto items = state->session->items();
                    return *items;
                },
            .spawn_subagents =
                [state](const ToolCallRequest& req,
                    const std::vector<std::pair<std::string, std::string>>&
                        tasks) {
                    std::vector<LuaHost::SpawnedAgent> out;
                    if (!state->can_delegate || state->delegation == nullptr) {
                        return out;
                    }
                    std::vector<SubagentTaskRequest> requests;
                    requests.reserve(tasks.size());
                    for (const auto& [mode, prompt] : tasks) {
                        requests.push_back({ mode, prompt });
                    }
                    for (const SubagentHandle& handle :
                        state->delegation->spawn_subagents(requests, req)) {
                        out.push_back({ handle.id });
                    }
                    return out;
                },
            .collect_subagents =
                [state](const ToolCallRequest& req,
                    const std::vector<std::size_t>& ids, long timeout) {
                    std::vector<LuaHost::AgentReport> out;
                    if (!state->can_delegate || state->delegation == nullptr) {
                        return out;
                    }
                    std::vector<SubagentHandle> handles;
                    for (const std::size_t id : ids) {
                        const auto task = state->subagents->task(id);
                        if (task == nullptr) {
                            continue;
                        }
                        handles.push_back({ id, task->completion });
                    }
                    for (const SubagentReport& report :
                        state->delegation->collect_subagents(
                            req, handles, timeout)) {
                        out.push_back(
                            { report.id, report.status, report.output });
                    }
                    return out;
                },
            .stop_subagent
            = [state](std::size_t id) -> std::optional<LuaHost::AgentReport> {
                if (!state->can_delegate || state->delegation == nullptr) {
                    return std::nullopt;
                }
                const auto report = state->delegation->stop_subagent(id);
                if (!report) {
                    return std::nullopt;
                }
                return LuaHost::AgentReport { report->id, report->status,
                    report->output };
            },
            .spawn_bg
            = [state](const std::string& command, std::chrono::seconds timeout,
                  const std::string& workspace, const std::string& log,
                  const std::map<std::string, std::string>& env,
                  const std::string& owner) -> LuaHost::BgHandle {
                auto& manager = state->bg_processes;
                if (manager == nullptr) {
                    return { };
                }
                const auto handle = manager->start(
                    command, timeout, workspace, log, env, owner);
                if (!handle) {
                    return { };
                }
                return { handle->pid, handle->log };
            },
            .bg_wait
            = [state](std::uint64_t pid, std::chrono::milliseconds timeout,
                  std::stop_token stop, const std::string& owner)
                -> std::optional<BackgroundProcessStatus> {
                auto& manager = state->bg_processes;
                return manager == nullptr
                    ? std::nullopt
                    : manager->wait(pid, timeout, stop, owner);
            },
            .bg_stop = [state](std::uint64_t pid, const std::string& owner)
                -> std::optional<BackgroundProcessStatus> {
                auto& manager = state->bg_processes;
                return manager == nullptr ? std::nullopt
                                          : manager->stop_process(pid, owner);
            },
            .web_enabled
            = (state->runtime_flags & RuntimeFlag::WEB) != RuntimeFlag::NONE
                && web_access_enabled(state->web_access),
            .shell_enabled
            = (state->runtime_flags & RuntimeFlag::SHELL) != RuntimeFlag::NONE,
            .mcp_enabled
            = (state->runtime_flags & RuntimeFlag::MCP) != RuntimeFlag::NONE,
            .skip_permissions =
                [state] {
                    return state->permissions != nullptr
                        && state->permissions->skip_permissions();
                },
            .unattended = (state->runtime_flags & RuntimeFlag::ATTENDED)
                == RuntimeFlag::NONE,
        };
    }

    // Session errors become app-wide notifications; the ~40 set_error call
    // sites stay untouched. Reads state->notifications at call time, so the
    // sink may be installed before the store is created.
    void wire_error_sink(ApplicationState& state)
    {
        ApplicationState* raw  = &state;
        state.error_subscription
            = state.session->subscribe_to_error([raw](const std::string& message) {
                  if (raw->notifications) {
                      raw->notifications->publish(true, message);
                  }
              });
    }

    // Lazy so the roster can be built before the session exists.
    SkillToolDeps skill_deps(ApplicationState* state)
    {
        return SkillToolDeps {
            [state] { return state->environment->skills(); },
            [state] -> Session& { return *state->session; },
        };
    }

    McpToolDocsDeps mcp_docs(ApplicationState* state)
    {
        return McpToolDocsDeps {
            [state] -> McpSubsystem* { return state->mcp.get(); },
        };
    }

    // Registered once every component exists. The destructor stops them
    // in reverse registration order.
    void register_stoppable(ApplicationState& state)
    {
        // Process-wide and shared by children, so only the root stops
        // it. Registered first so teardown stops it last, after
        // everything that may still stage or commit; its git-action
        // workers post through the state.
        if (state.environment != nullptr && state.parent_state == nullptr) {
            state.stoppable.push_back(state.environment.get());
        }
        // Both bear workers and are shared with children, so only the root
        // stops them. Registered here so their joins happen while the
        // runner, environment, and notification store they hook into are
        // still alive.
        if (state.mcp != nullptr && state.parent_state == nullptr) {
            state.stoppable.push_back(state.mcp.get());
        }
        if (state.skill_subsystem != nullptr && state.parent_state == nullptr) {
            state.stoppable.push_back(state.skill_subsystem.get());
        }
        if (state.runner != nullptr) {
            state.stoppable.push_back(state.runner.get());
        }
        if (state.review != nullptr) {
            state.stoppable.push_back(state.review.get());
        }
        if (state.bg_processes != nullptr && state.parent_state == nullptr) {
            state.stoppable.push_back(state.bg_processes.get());
        }
        if (state.subagents != nullptr) {
            state.stoppable.push_back(state.subagents.get());
        }
        if (state.sessions != nullptr && state.parent_state == nullptr) {
            state.stoppable.push_back(state.sessions.get());
        }
    }

    void wire(std::shared_ptr<ApplicationState> state, StreamFn stream_fn,
        std::vector<Tool> tools)
    {
        ApplicationState* raw = state.get();
        TurnDeps turn_deps {
            .session       = state->session,
            .providers     = state->providers,
            .prompts       = state->prompts,
            .environment   = state->environment,
            .permissions   = state->permissions,
            .notifications = state->notifications,
            .mcp           = state->mcp,
            .runtime_flags = state->runtime_flags,
            .is_sidechat   = state->is_sidechat,
            .max_subagents = state->max_subagents,
        };
        state->runner = std::make_unique<TurnRunner>(
            std::move(turn_deps), state->post, std::move(tools),
            std::move(stream_fn),
            [raw](ModalPayload payload) {
                return request_modal(*raw, std::move(payload));
            },
            [raw](std::string error) {
                on_turn_finished(*raw, std::move(error));
            });
        DelegationDeps delegation_deps {
            .session     = state->session,
            .providers   = state->providers,
            .prompts     = state->prompts,
            .environment = state->environment,
            .subagents   = state->subagents,
            .mcp         = state->mcp,
            .spawn_child = [raw](PostFn post, StreamFn child_stream,
                               ModalRequestFn routing, std::string label) {
                auto child = make_child_application_state(*raw, std::move(post),
                    std::move(child_stream), std::move(routing),
                    std::move(label));
                auto child_session = child->session;
                auto submit        = [child](std::string text,
                                  const ProviderSelection& selection,
                                  Session::Mode mode) {
                    child->delegation->submit_delegated(
                        std::move(text), selection, mode);
                };
                return DelegatedChild { std::move(child_session),
                    std::move(submit), std::move(child) };
            },
        };
        state->delegation = std::make_unique<Delegation>(
            std::move(delegation_deps), state->post,
            [raw](ModalPayload payload) {
                return request_modal(*raw, std::move(payload));
            },
            *state->runner);
        const auto resume_when_ready = [raw] {
            raw->post([raw] {
                present_front(*raw);
                if (raw->session->phase() == Session::Phase::IDLE
                    && !raw->session->queued()->empty()) {
                    drain_queued(*raw);
                }
            });
        };
        state->env_subscription
            = state->environment->subscribe_to_workspace_change(
                resume_when_ready);
        state->system_subscription
            = state->environment->subscribe_to_system_change(resume_when_ready);
        state->provider_subscription = state->providers->subscribe_to_change(
            [raw] { raw->post([raw] { raw->session->bump_modal_serial(); }); });
        state->post([raw] { raw->providers->start_model_fetches(); });
        register_stoppable(*state);
    }

} // namespace

namespace {

    std::shared_ptr<ApplicationState> initialize_root(
        std::shared_ptr<ApplicationState> state, PostFn post, Config config,
        StreamFn stream_fn, std::vector<Tool> tools, RuntimeFlag runtime_flags,
        bool use_default_tools)
    {
        // The state owns the queue; an empty `post` posts into it, so the
        // interactive loop and the headless drain reach the same queue
        // through the state instead of a separately threaded reference.
        state->main_thread = std::make_shared<MainThreadQueue>();
        if (!post) {
            std::shared_ptr<MainThreadQueue> queue = state->main_thread;
            post = [queue](std::function<void()> task) {
                queue->post(std::move(task));
            };
        }
        state->lua_state = make_lua_state();
        state->prompts   = std::make_shared<PromptStore>(prompts_dir());
        state->session   = std::make_shared<Session>();
        // Created before the managers that publish into it, so a worker that
        // fires during construction still finds the store.
        state->notifications = std::make_shared<NotificationStore>();
        wire_error_sink(*state);
        state->sessions = std::make_shared<SessionStore>();
        state->input_history
            = std::make_shared<InputHistoryStore>(input_history_path());
        std::map<std::string, McpServerConfig> mcp_servers
            = std::move(config.mcp_servers);
        // Taken before the config moves into the config store.
        std::vector<std::string> instructions = std::move(config.instructions);
        const int max_subagents               = config.capabilities.subagents;
        const WebAccessMode config_web        = config.capabilities.web;
        // Resolves the providers off the startup path; ConfigStore overlays
        // what it finds.
        const std::filesystem::path cfg_path = config_path();
        state->credentials = std::make_shared<CredentialSubsystem>(
            config.preferences.credentials
                    == Preferences::Credentials::PLAINTEXT
                ? CredentialSubsystem::Mode::PLAINTEXT
                : CredentialSubsystem::Mode::OS,
            credential_prefetch_keys(config.providers),
            [cfg_path](CredentialSubsystem& store) {
                adopt_config_credentials(cfg_path, store);
            });
        state->config = std::make_shared<ConfigStore>(
            std::move(config), cfg_path, state->credentials.get());
        // Published from the credential worker, once per distinct reason, so
        // a store that degrades after startup is still announced.
        auto last_notice               = std::make_shared<std::string>();
        const auto publish_degradation = [raw = state.get(), last_notice] {
            const std::string reason = raw->credentials->unavailable_reason();
            if (reason.empty() || *last_notice == reason) {
                return;
            }
            *last_notice = reason;
            if (raw->notifications) {
                raw->notifications->publish(true,
                    "Credentials will be stored as plaintext because " + reason
                        + ".");
            }
        };
        state->credential_subscription
            = state->credentials->subscribe_to_change(publish_degradation);
        // A probe that already finished may have published before the
        // subscription existed; the latch keeps it to one notice.
        if (state->credentials->probed()) {
            publish_degradation();
        }
        // Fetch workers wait for the credential worker before snapshotting,
        // so a startup fetch never sends un-resolved keys.
        state->providers = std::make_shared<ProviderStore>(state->config,
            ModelsFn { }, TermsFn { }, RefreshFn { }, state->credentials.get());
        McpSubsystemHooks mcp_hooks;
        // Sign-ins and background token refreshes write straight through
        // the shared locked config RMW; no manager reload follows because
        // the manager already applied the same values to its entry.
        mcp_hooks.persist_server
            = [config = state->config](const McpServerConfig& server) {
                  config->update([&server](Config& cfg) {
                      cfg.mcp_servers.insert_or_assign(server.id, server);
                      return true;
                  });
              };
        mcp_hooks.open_browser
            = [](const std::string& url) { return open_browser(url); };
        mcp_hooks.notify = [notifications = state->notifications](
                               bool error, std::string message) {
            if (notifications) {
                notifications->publish(error, std::move(message));
            }
        };
        state->mcp = std::make_shared<McpSubsystem>(
            std::move(mcp_servers), std::move(mcp_hooks));
        state->mcp->autoload();
        state->subagents    = std::make_shared<SubagentSubsystem>();
        state->bg_processes = std::make_shared<BgProcessSubsystem>();
        state->environment
            = std::make_shared<Environment>(std::move(instructions));
        state->review = std::make_shared<ReviewSubsystem>();
        // The found-update notice rides the overlay alongside the sidebar
        // banner.
        auto update_notified = std::make_shared<std::atomic<bool>>(false);
        state->update_subscription
            = state->environment->subscribe_to_update_change(
                [raw = state.get(), update_notified] {
                    if (update_notified->exchange(true)) {
                        return;
                    }
                    const std::optional<std::string> version
                        = raw->environment->update_available();
                    if (raw->notifications && version) {
                        raw->notifications->publish(false,
                            "Imza v" + *version
                                + " is available - run imza --update.");
                    }
                });
        state->permissions = std::make_shared<PermissionStore>();
        state->permissions->set_skip_permissions(
            (runtime_flags & RuntimeFlag::SKIP_PERMISSIONS)
            != RuntimeFlag::NONE);
        SkillSubsystemHooks registry_hooks;
        registry_hooks.install_root = global_skills_directory();
        // Self-hosted mirrors and tests override the skills.sh endpoint.
        if (const std::string url = env_or_empty("IMZA_SKILLS_URL");
            !url.empty()) {
            registry_hooks.base_url = url;
        }
        // Installs and removals land outside the workspace scan; refresh
        // the catalogue so the new skill appears without a restart.
        registry_hooks.on_mutated = [environment = state->environment] {
            environment->rescan_skills();
        };
        state->skill_subsystem
            = std::make_shared<SkillSubsystem>(std::move(registry_hooks));
        state->post          = guarded_post(state.get(), std::move(post));
        state->on_exit       = [] { };
        state->runtime_flags = runtime_flags;
        state->web_access
            = (runtime_flags & RuntimeFlag::WEB) == RuntimeFlag::NONE
            ? WebAccessMode::OFF
            : config_web;
        state->max_subagents = max_subagents;
        state->can_delegate  = true;
        if (use_default_tools) {
            ApplicationState* captured = state.get();
            tools = default_tools(lua_host(captured), skill_deps(captured),
                *state->lua_state, mcp_docs(captured));
        }
        wire(state, std::move(stream_fn), std::move(tools));
        // The store is process-wide and children share it, so only the root
        // stops it. Registered last so teardown stops it first: connect and
        // catalog workers call into the session and post through the state,
        // which must still be alive while they join.
        state->stoppable.push_back(state->providers.get());
        // Registered last: the credential worker rewrites the config during
        // its legacy migration, so it must stop before the store does.
        state->stoppable.push_back(state->credentials.get());
        return state;
    }

    std::shared_ptr<ApplicationState> initialize_child(
        std::shared_ptr<ApplicationState> state, ApplicationState& parent,
        PostFn post, StreamFn stream_fn, ModalRequestFn parent_routing,
        std::string agent_label, std::vector<Tool> tools)
    {
        state->session         = std::make_shared<Session>();
        state->sessions        = parent.sessions;
        state->input_history   = parent.input_history;
        state->config          = parent.config;
        state->credentials     = parent.credentials;
        state->providers       = parent.providers;
        state->mcp             = parent.mcp;
        state->environment     = parent.environment;
        state->skill_subsystem = parent.skill_subsystem;
        state->permissions     = parent.permissions;
        state->prompts         = parent.prompts;
        state->notifications   = parent.notifications;
        // Background processes are app-wide, so a child shares the root's
        // manager: imza.bg.shell works inside a subagent, and teardown
        // kills every process this process started.
        state->bg_processes = parent.bg_processes;
        // Marks every component above as shared: register_stoppable skips
        // them, so a child dying mid-run cannot stop process-wide state.
        state->parent_state = &parent;
        // A child owns no review pane and spawns no subagents of its own:
        // delegation is stripped from its roster and the review tab is
        // root-only. Both stay null here rather than allocating a
        // component nothing reads.
        state->post = guarded_post(state.get(), std::move(post));
        wire_error_sink(*state);
        state->on_exit        = [] { };
        state->parent_routing = std::move(parent_routing);
        state->agent_label    = std::move(agent_label);
        state->runtime_flags  = parent.runtime_flags;
        state->web_access     = parent.web_access;
        state->max_subagents  = parent.max_subagents;
        state->can_delegate   = false;
        wire(state, std::move(stream_fn), std::move(tools));
        return state;
    }

    std::vector<Tool> sidechat_roster(
        ApplicationState& parent, ApplicationState& child)
    {
        return default_tools(lua_host(&child), skill_deps(&child),
            *child.lua_state, mcp_docs(&parent));
    }

} // namespace

ApplicationState::~ApplicationState()
{
    alive.store(false);
    // A child holds no transfer of its own: its turn worker has exited by
    // the time the run lambda destroys the state, so aborting here would
    // only kill the root's in-flight requests.
    if (parent_state == nullptr) {
        // In-flight network requests would otherwise hold their full
        // transfer timeout while the components stopped below join their
        // workers.
        imza::abort_all_transfers();
    }
    // The turn worker blocks on modal futures that only a queue resolve
    // settles, so settle them here; ~Session abandons an already-empty
    // queue when the shared_ptr releases below.
    if (session) {
        session->queue.abandon();
    }
    // Subscriptions disconnect through their own RAII; the explicit
    // disconnects here only order them before workers stop.
    provider_subscription.disconnect();
    update_subscription.disconnect();
    credential_subscription.disconnect();
    error_subscription.disconnect();
    env_subscription.disconnect();
    system_subscription.disconnect();
    for (auto component = stoppable.rbegin(); component != stoppable.rend();
        ++component) {
        (*component)->stop();
    }
}

std::shared_ptr<ApplicationState> make_application_state(
    PostFn post, Config config, StreamFn stream_fn, RuntimeFlag runtime_flags)
{
    std::shared_ptr<ApplicationState> state(new ApplicationState());
    return initialize_root(std::move(state), std::move(post), std::move(config),
        std::move(stream_fn), { }, runtime_flags, true);
}

std::shared_ptr<ApplicationState> make_child_application_state(
    ApplicationState& parent, PostFn post, StreamFn stream_fn,
    ModalRequestFn parent_routing, std::string agent_label)
{
    std::shared_ptr<ApplicationState> state(new ApplicationState());
    state->lua_state = make_lua_state();
    std::vector<Tool> tools = default_tools(lua_host(state.get()),
        skill_deps(state.get()), *state->lua_state, mcp_docs(&parent));
    return initialize_child(std::move(state), parent, std::move(post),
        std::move(stream_fn), std::move(parent_routing), std::move(agent_label),
        std::move(tools));
}

std::shared_ptr<ApplicationState> make_acp_session_state(
    ApplicationState& root, PostFn post, StreamFn stream_fn,
    ModalRequestFn parent_routing)
{
    std::shared_ptr<ApplicationState> state(new ApplicationState());
    state->lua_state   = make_lua_state();
    state->main_thread = root.main_thread;
    state->subagents   = std::make_shared<SubagentSubsystem>();
    state->permissions = std::make_shared<PermissionStore>();
    state->permissions->set_skip_permissions(
        root.permissions->skip_permissions());
    if (const auto root_grants = root.permissions->snapshot();
        root_grants && !root_grants->empty()) {
        (void)state->permissions->install(*root_grants);
    }
    state->session         = std::make_shared<Session>();
    state->sessions        = root.sessions;
    state->input_history   = root.input_history;
    state->config          = root.config;
    state->credentials     = root.credentials;
    state->providers       = root.providers;
    state->mcp             = root.mcp;
    state->environment     = root.environment;
    state->skill_subsystem = root.skill_subsystem;
    state->prompts         = root.prompts;
    state->notifications   = root.notifications;
    state->bg_processes    = root.bg_processes;
    state->parent_state    = &root;
    state->post            = guarded_post(state.get(), std::move(post));
    wire_error_sink(*state);
    state->on_exit        = [] { };
    state->parent_routing = std::move(parent_routing);
    state->agent_label    = "ACP";
    state->runtime_flags  = root.runtime_flags;
    state->web_access     = root.web_access;
    state->max_subagents  = root.max_subagents;
    state->can_delegate   = false;
    std::vector<Tool> tools = default_tools(lua_host(state.get()),
        skill_deps(state.get()), *state->lua_state, mcp_docs(&root));
    wire(state, std::move(stream_fn), std::move(tools));
    return state;
}

std::shared_ptr<ApplicationState> make_sidechat_application_state(
    ApplicationState& parent)
{
    std::shared_ptr<ApplicationState> state(new ApplicationState());
    state->lua_state = make_lua_state();
    // Marks the flows that copy the parent transcript or open UI on the
    // parent; the teardown guard in register_stoppable keys on
    // parent_state instead, which initialize_child sets for every child.
    state->is_sidechat = true;
    // Built first: the roster captures the child that is moved below.
    std::vector<Tool> roster = sidechat_roster(parent, *state);
    state                    = initialize_child(
        std::move(state), parent, parent.post, { },
        [&parent](ModalPayload payload) -> std::future<ModalResult> {
            if (!parent.alive.load()) {
                std::promise<ModalResult> abandoned;
                abandoned.set_value(std::monostate { });
                return abandoned.get_future();
            }
            return request_modal(parent, std::move(payload));
        },
        "Sidechat", std::move(roster));
    return state;
}

} // namespace imza
