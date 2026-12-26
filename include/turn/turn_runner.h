#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "common/imza_signal.h"
#include "common/subsystem.h"
#include "common/types.h"
#include "conversation/session.h"
#include "network/network.h"
#include "runtime/callbacks.h"
#include "tools/tool.h"
#include "turn/stream_updates.h"

namespace imza {

class Environment;
class McpSubsystem;
class NotificationStore;
class PermissionStore;
class PromptStore;
class ProviderStore;
struct PermissionEvaluation;

struct TurnDeps {
    std::shared_ptr<Session> session;
    std::shared_ptr<ProviderStore> providers;
    std::shared_ptr<PromptStore> prompts;
    std::shared_ptr<Environment> environment;
    std::shared_ptr<PermissionStore> permissions;
    std::shared_ptr<NotificationStore> notifications;
    std::shared_ptr<McpSubsystem> mcp;
    RuntimeFlag runtime_flags = RuntimeFlag::NONE;
    bool is_sidechat          = false;
    int max_subagents         = 0;
};

struct TurnSettings {
    std::string model;
    std::string reasoning_effort;
    Session::Mode mode = Session::Mode::PLAN;
    std::string connection_id;
    Route route;
    std::optional<Capabilities> capabilities;
};

struct ProviderSelection;

TurnSettings make_turn_settings(
    const ProviderSelection& selection, Session::Mode mode);

class TurnRunner final : public Subsystem {
public:
    TurnRunner(TurnDeps deps, PostFn post, std::vector<Tool> tools,
        StreamFn stream_fn, ModalRequestFn modal_request,
        std::function<void(std::string)> on_finish);
    ~TurnRunner();

    TurnRunner(const TurnRunner&)            = delete;
    TurnRunner& operator=(const TurnRunner&) = delete;

    void spawn(std::vector<Message> history, TurnSettings settings);
    // Forced compaction of the active session, outside any agent turn:
    // the caller guarantees the IDLE phase and a non-empty session. No
    // user or assistant item is appended; only the CompactionEvent shows.
    // No-op when a compaction is already running.
    void spawn_compaction(TurnSettings settings);
    bool compaction_active() const { return _compaction_active.load(); }
    void clear();
    void stop() override;
    bool has_stream_override() const { return _has_stream(); }
    const StreamFn& stream_fn() const { return _stream_fn; }
    Status run_stream(const ChatRequest& req, const Route& route,
        const StreamCallback& cb) const;
    bool blocked_permission() const { return _blocked_permission.load(); }
    // The Status behind the last failed request this runner saw; OK when
    // the failure came from somewhere without a Status. ACP maps a
    // truncation to the max_tokens stop reason.
    Status last_fail() const { return static_cast<Status>(_last_fail.load()); }

private:
    // Null unless the caller supplied a stream override; the default
    // transport is reached through the explicit non-override paths.
    bool _has_stream() const { return _stream_fn != nullptr; }
    void _authenticate_route(TurnSettings& settings);
    void _drive(std::vector<Message> history, TurnSettings settings);
    std::optional<std::string> _summarize(const std::vector<Message>& history,
        std::size_t begin, std::size_t end, const TurnSettings& settings);
    // Shared body of the automatic trigger and manual /compact, run on
    // the compaction worker.
    enum class CompactionOutcome { COMPACTED, NOTHING, FAILED };
    CompactionOutcome _run_compaction(
        TurnSettings settings, bool report_nothing);
    void _begin_compaction_job(TurnSettings settings, bool report_nothing);
    void _drain_pending_asks(std::vector<Message>& history,
        const std::string& assistant_text,
        const AssistantTurn& reasoning_turn, ApiStandard dialect,
        Session::Mode mode, std::optional<Capabilities> capabilities);
    void _apply_tool_result(const PermissionEvaluation& evaluation,
        const ModalResult& res, Session::Mode mode,
        std::vector<Message>& tool_msgs);
    void _reject_tool(const ToolCallRequest& req, std::string reason,
        std::vector<Message>& tool_msgs);
    // Posts the tool result into the session and appends the history
    // message carrying `history_text`.
    void _finish_tool(const ToolCallRequest& req, ToolCall::Result result,
        std::string history_text, std::vector<Message>& tool_msgs);
    void _run_tool(const PermissionEvaluation& evaluation, Session::Mode mode,
        std::vector<Message>& tool_msgs);
    PermissionEvaluation _evaluate_permission(
        const ToolCallRequest& request, Session::Mode mode) const;
    // Ends the current run with no error text.
    void _finish_idle();
    void _post(std::function<void()> f);

    TurnDeps _deps;
    PostFn _post_fn;
    ModalRequestFn _modal_request;
    std::function<void(std::string)> _on_finish;
    StreamFn _stream_fn;
    std::vector<Tool> _tools;
    std::vector<ToolSpec> _specs_all;
    // Written and read on the turn worker; clear() is the one main-thread
    // access, so every touch guards on this mutex.
    std::vector<StreamEvent> _stream_events;
    std::mutex _stream_mutex;
    std::atomic<bool> _blocked_permission { false };
    std::atomic<int> _last_fail { static_cast<int>(Status::OK) };
    std::atomic<bool> _compaction_active { false };
    std::optional<std::jthread> _worker;
    std::optional<std::jthread> _compaction_worker;
    // Gates the retry backoff wait; mark_dead() plus a notify ends it.
    std::mutex _wait_mutex;
    std::condition_variable _wait_cv;
    Signal<>::Subscription _interrupt_subscription;
    int _retry_after_secs = 0;
};

void apply_reasoning(ChatRequest& req, ApiStandard dialect,
    std::string_view effort, const ProviderStore& providers,
    std::string_view connection_id);

} // namespace imza
