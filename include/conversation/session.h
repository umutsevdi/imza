#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "common/imza_signal.h"
#include "common/json.h"
#include "common/modal.h"
#include "common/subsystem.h"
#include "common/tool_call.h"
#include "common/types.h"
#include "common/util.h"
#include "network/chat.h"
#include "network/network.h"
#include "providers/pricing.h"
#include "runtime/modal_queue.h"
#include "workspace/attachments.h"
#include "workspace/skills.h"

namespace imza {

inline std::string fold_compaction_summary(
    std::string previous, std::string summary)
{
    if (previous.empty()) {
        return summary;
    }
    summary.insert(0, previous + "\n\n<earlier-compactions>\n");
    summary += "\n</earlier-compactions>";
    return summary;
}

struct UserTurn {
    std::string text;
    std::vector<Attachment> attachments;
};

struct AssistantTurn {
    std::string markdown;
    std::string reasoning;
    std::string reasoning_signature;
    std::optional<std::chrono::milliseconds> reasoning_ms;
    std::string model;
    std::string reasoning_effort;
    std::chrono::system_clock::time_point finished_at { };
    std::vector<UsageEntry> usage;
};

struct SubagentChat {
    std::string title;
    std::string transcript;
};

struct ToolCall {
    enum class Phase { PLANNING, EXECUTING };
    struct Result {
        enum class Kind { OUTPUT, ERROR, REJECT, CANCEL };
        Kind kind;
        std::string text;
        std::optional<JsonValue> return_value;
        std::vector<DiffView> diffs;
        std::vector<FileChange> changes;
        std::vector<CanvasView> canvases;
        std::vector<Attachment> media;
        std::optional<ShellStatus> shell_status;
        std::vector<LuaBindingCall> dispatch_log;
    };
    std::size_t id = 0;
    std::string call_id;
    std::string name;
    std::string args;
    std::vector<std::size_t> subagent_ids;
    std::vector<SubagentChat> subagent_chats;
    std::optional<Result> result;
    Phase phase = Phase::EXECUTING;
};

struct CompactionEvent {
    enum class Status { RUNNING, COMPLETED, FAILED };
    std::size_t id = 0;
    Status status  = Status::RUNNING;
};

struct Notice {
    std::string text;
};

using ConversationItem = std::variant<UserTurn, AssistantTurn, ToolCall,
    TodoList, CompactionEvent, Notice>;

std::optional<std::size_t> last_user_turn_index(
    const std::vector<ConversationItem>& items);

struct SubmissionUsage {
    std::string model;
    std::chrono::system_clock::time_point finished_at { };
    std::uint64_t tokens = 0;
    double cost          = 0.0;
};

std::vector<SubmissionUsage> submission_usage(
    const std::vector<ConversationItem>& items);

struct UnsavedSession { };

struct PersistedSession {
    std::filesystem::path path;
};

using SessionPersistence = std::variant<UnsavedSession, PersistedSession>;

struct SessionDoc {
    enum class Kind { PLAN, BUILD, HANDOFF };
    Kind kind = Kind::PLAN;
    std::string content;
};

struct PlanNote {
    std::size_t line = 0;
    std::string body;
};

inline constexpr std::size_t MAX_PLAN_BYTES = 16 * 1024;
inline constexpr std::size_t MAX_UNDO_STEPS = 200;
inline constexpr std::size_t MAX_UNDO_BYTES = 16 * 1024 * 1024;

struct SessionSnapshot {
    std::string title;
    std::shared_ptr<const std::vector<ConversationItem>> items
        = std::make_shared<std::vector<ConversationItem>>();
    std::shared_ptr<const TodoList> todo = std::make_shared<TodoList>();
    std::shared_ptr<const std::vector<SessionDoc>> documents
        = std::make_shared<std::vector<SessionDoc>>();
    std::string compacted_summary;
    std::size_t compacted_item_count = 0;
    bool plan_mode                   = true;
    SessionPersistence persistence   = UnsavedSession { };
    Usage totals;
    Usage last;
    double total_cost = 0.0;
    std::vector<UsageEntry> usage_log;
    std::string client;
};

struct LoadedSession {
    SessionSnapshot snapshot;
    std::filesystem::path workspace;
};

struct QueuedMessage {
    std::size_t id;
    std::string text;
    std::vector<Attachment> attachments;
};

struct PendingSkillTurn {
    std::string text;
    std::vector<Attachment> attachments;
    std::vector<Skill> awaiting;
    std::size_t next = 0;
};

class Session final : public Subsystem {
public:
    enum class Phase { IDLE, CONNECTING, STREAMING, AWAITING };
    using Mode = SessionMode;
    struct Countdown {
        std::chrono::steady_clock::time_point deadline;
        bool stalled = false;
        std::chrono::milliseconds ttl { 0 };
    };
    struct StatusView {
        Mode mode;
        Usage totals;
        Usage last;
        double total_cost;
    };

    Session() = default;
    ~Session() { queue.abandon(); }

    std::shared_ptr<const std::vector<ConversationItem>> items() const;
    std::shared_ptr<const TodoList> todo() const;
    std::shared_ptr<const std::vector<QueuedMessage>> queued() const;
    std::shared_ptr<const std::vector<SessionDoc>> documents() const;
    ModalPayload modal() const;
    // Per-frame render probes that avoid modal()'s deep copy.
    std::size_t modal_kind() const;
    std::shared_ptr<const ModalPayload> modal_handle() const;
    std::uint64_t modal_serial() const;
    std::uint64_t content_serial() const;
    std::string session_id() const;
    Phase phase() const;
    Mode mode() const;
    std::string error() const;
    std::string connect_status() const;
    std::string title() const;
    std::vector<std::string> attachment_names() const;
    std::string plan_doc() const;
    bool has_plan() const;
    std::optional<Countdown> retry_countdown() const;
    Usage last() const;
    std::optional<std::chrono::milliseconds> turn_elapsed() const;
    StatusView status_view() const;
    bool has_items() const;
    bool has_pending_work() const;
    bool compaction_running() const
    {
        std::lock_guard lock(_mutex);
        return _running_compactions > 0;
    }
    std::string compacted_summary() const
    {
        std::lock_guard lock(_mutex);
        return _compacted_summary;
    }
    SessionSnapshot snapshot() const;
    std::optional<SessionSnapshot> snapshot_for_save() const;
    void restore(SessionSnapshot snapshot);
    void set_persistence(SessionPersistence persistence);

    std::vector<UsageEntry> usage_log() const;
    void add_usage(std::vector<UsageEntry> entries);
    std::vector<UsageEntry> drain_usage();
    void set_entry_provider(std::string provider);

    void set_mode(Mode next_mode);
    void set_error(std::string msg);
    void clear_error();
    void set_connect_status(std::string status);
    bool claim_title_generation();
    void set_title(std::string title);
    void cancel_queued(std::size_t id);
    void enqueue_message(
        std::string text, std::vector<Attachment> attachments = { });
    std::optional<QueuedMessage> pop_queued();

    void begin_send(
        std::string text, std::vector<Attachment> attachments = { });
    void append_assistant(
        std::string model = "", std::string reasoning_effort = "");
    void set_last_assistant_metadata(
        std::string model, std::string reasoning_effort);
    void append_item(ConversationItem item);
    void append_notice(std::string text);
    std::pair<std::size_t, std::size_t> begin_compaction();
    void finish_compaction(std::size_t id, std::string summary,
        std::size_t compacted_item_count, bool success);
    void complete_manual_compaction(
        std::size_t id, std::string summary, std::size_t absorbed_items);
    void fill_tool_result(const ToolCallRequest& req, ToolCall::Result result);

    void push_undo(std::vector<FileChange> changes);
    std::optional<FileChange> peek_undo() const;
    std::optional<FileChange> pop_undo();
    std::vector<FileChange> drain_undo();
    std::size_t undo_depth() const;
    std::optional<FileChange> pending_undo() const;
    void set_pending_undo(std::optional<FileChange> change);
    void clear_undo();
    void set_tool_subagents(
        const ToolCallRequest& req, std::vector<std::size_t> ids);
    void set_tool_subagent_chats(
        const ToolCallRequest& req, std::vector<SubagentChat> chats);
    void set_todo(TodoList todo);
    std::string create_plan(std::string content);
    std::string edit_plan(
        const std::string& old, const std::string& fresh, std::size_t count);
    std::string append_build_decision(std::string entry);
    std::string append_handoff_report(std::string content);
    void mark_plan_seen();
    std::optional<std::string> plan_submission_for_build();
    void set_modal(ModalPayload payload);
    void clear_modal();
    void bump_modal_serial();
    void present_modal(ModalPayload payload);

    ModalQueue queue;

    bool is_skill_loaded(const std::filesystem::path& path) const;
    bool load_skill(const Skill& skill, std::string& error);
    void record_skill_load(const std::filesystem::path& path, std::string body);
    std::string skill_prompt_suffix() const;
    std::vector<std::filesystem::path> loaded_skill_directories() const;
    void clear_loaded_skills();
    std::optional<PendingSkillTurn> pending_skill_turn() const;
    void set_pending_skill_turn(PendingSkillTurn turn);
    std::optional<PendingSkillTurn> advance_pending_skill_turn();
    std::optional<PendingSkillTurn> take_pending_skill_turn();
    [[nodiscard]] Signal<>::Subscription subscribe_to_skills_change(
        Signal<>::Callback callback);
    bool exit_confirm() const;
    void set_exit_confirm(bool open);
    void set_phase(Phase phase);
    void mark_retry(int wait_seconds, bool stalled = false);

    void apply(const StreamEvent& ev, const ModelPricing& pricing);
    bool finish_session(std::string error);
    std::vector<Message> build_history(std::string_view system_prompt,
        ApiStandard dialect = ApiStandard::OPENAI) const;

    std::optional<AssistantTurn> last_assistant() const;
    void reset_reasoning();

    void request_interrupt();
    void clear_interrupt();
    bool interrupt_requested() const;

    // Invoked outside _mutex; observers must not re-enter mutating session APIs.
    using StreamObserver = std::function<void(const StreamEvent&)>;
    void set_stream_observer(StreamObserver observer);
    using ToolResultObserver = std::function<void(const ToolCall&)>;
    void set_tool_result_observer(ToolResultObserver observer);

    [[nodiscard]] Signal<>::Subscription subscribe_to_mode_change(
        Signal<>::Callback callback);
    [[nodiscard]] Signal<>::Subscription subscribe_to_title_change(
        Signal<>::Callback callback);
    [[nodiscard]] Signal<>::Subscription subscribe_to_attachments_change(
        Signal<>::Callback callback);
    [[nodiscard]] Signal<>::Subscription subscribe_to_documents_change(
        Signal<>::Callback callback);
    [[nodiscard]] Signal<>::Subscription subscribe_to_compaction_change(
        Signal<>::Callback callback);
    [[nodiscard]] Signal<>::Subscription subscribe_to_todo_change(
        Signal<>::Callback callback);
    [[nodiscard]] Signal<>::Subscription subscribe_to_usage_change(
        Signal<>::Callback callback);
    [[nodiscard]] Signal<const std::string&>::Subscription subscribe_to_notice(
        Signal<const std::string&>::Callback callback);
    [[nodiscard]] Signal<const std::string&>::Subscription subscribe_to_error(
        Signal<const std::string&>::Callback callback);
    [[nodiscard]] Signal<>::Subscription subscribe_to_interrupt(
        Signal<>::Callback callback);

private:
    AssistantTurn* _last_assistant_locked();
    const AssistantTurn* _last_assistant_locked() const;
    SessionSnapshot _build_snapshot() const;
    CompactionEvent* _find_compaction_locked(std::size_t id);
    bool _complete_compaction_locked(
        std::size_t id, CompactionEvent::Status status);
    ToolCall* _find_tool_locked(
        const ToolCallRequest& req, bool unfinished_only);
    void _push_undo_locked(std::vector<FileChange> changes);
    ToolCall* _find_planning_tool_locked(const ToolCallRequest& req);
    void _finalize_reasoning(AssistantTurn& a);
    void _finish_session_locked(const std::string& error);
    void _cancel_dangling_tools_locked();
    void _update_usage(
        const StreamEvent& usage_event, const ModelPricing& pricing);
    void _apply_locked(const StreamEvent& ev, const ModelPricing& pricing);
    void _notify_title_change();
    static void _ensure_unique(
        std::shared_ptr<std::vector<ConversationItem>>& items);
    static void _ensure_unique(std::shared_ptr<TodoList>& todo);
    static void _ensure_unique(
        std::shared_ptr<std::vector<QueuedMessage>>& queued);
    static void _ensure_unique(
        std::shared_ptr<std::vector<SessionDoc>>& documents);

    mutable std::mutex _mutex;

    std::shared_ptr<std::vector<ConversationItem>> _items
        = std::make_shared<std::vector<ConversationItem>>();
    ModalPayload _modal = std::monostate { };
    std::shared_ptr<const ModalPayload> _modal_handle
        = std::make_shared<const ModalPayload>();
    bool _exit_confirm            = false;
    std::uint64_t _modal_serial   = 0;
    std::uint64_t _content_serial = 0;
    Phase _phase                  = Phase::IDLE;
    Mode _mode                    = Mode::PLAN;
    std::string _client;
    std::string _error;
    std::string _connect_status;
    std::string _title;
    bool _title_generation_claimed = false;

    std::shared_ptr<TodoList> _todo = std::make_shared<TodoList>();
    std::shared_ptr<std::vector<SessionDoc>> _documents
        = std::make_shared<std::vector<SessionDoc>>();
    // Guard against editing a plan revision the model has not read yet.
    std::size_t _plan_version           = 0;
    std::size_t _plan_seen_version      = 0;
    std::size_t _plan_submitted_version = 0;
    std::shared_ptr<std::vector<QueuedMessage>> _queued
        = std::make_shared<std::vector<QueuedMessage>>();
    std::set<std::string> _loaded_skills;
    std::map<std::string, std::string> _skill_contents;
    std::optional<PendingSkillTurn> _pending_skill_turn;
    Signal<> _skills_changed;

    std::optional<Countdown> _retry_countdown;

    Usage _totals;
    Usage _last;
    double _total_cost = 0.0;
    std::vector<UsageEntry> _usage_log;
    std::string _entry_provider;
    StreamObserver _stream_observer;
    ToolResultObserver _tool_result_observer;

    std::size_t _next_tool_id        = 1;
    std::size_t _next_compaction_id  = 1;
    std::size_t _running_compactions = 0;
    std::size_t _next_queued_id      = 0;
    std::optional<std::chrono::steady_clock::time_point> _reasoning_start;
    std::optional<std::chrono::steady_clock::time_point> _turn_started;
    std::atomic<bool> _interrupt_requested { false };

    std::vector<FileChange> _undo;
    std::size_t _undo_bytes = 0;
    std::optional<FileChange> _pending_undo;

    std::string _compacted_summary;
    std::size_t _compacted_item_count = 0;
    SessionPersistence _persistence   = UnsavedSession { };
    bool _dirty                       = false;
    std::string _session_id           = unique_session_id();

    Signal<> _mode_changed;
    Signal<> _title_changed;
    Signal<> _attachments_changed;
    Signal<> _documents_changed;
    Signal<> _compaction_changed;
    Signal<> _todo_changed;
    Signal<> _usage_changed;
    Signal<const std::string&> _notice_published;
    Signal<const std::string&> _error_published;
    Signal<> _interrupted;
};

enum class WorkflowPhase { PLAN, BUILD, REVIEW };

WorkflowPhase next_workflow_phase(WorkflowPhase phase, bool review_available);
WorkflowPhase previous_workflow_phase(
    WorkflowPhase phase, bool review_available);
std::optional<Session::Mode> workflow_mode(WorkflowPhase phase);

using WorkflowFn         = std::function<WorkflowPhase()>;
using WorkflowNavigateFn = std::function<void(WorkflowPhase)>;

} // namespace imza
