#include "conversation/session.h"

#include "common/text_edit.h"
#include "common/types.h"
#include "common/util.h"
#include "conversation/format.h"
#include "providers/pricing.h"
#include "tools/skills.h"

#include <algorithm>
#include <cassert>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

namespace imza {

namespace {

    constexpr std::string_view PLAN_SKELETON[]
        = { "requirements", "approach", "changes", "verification" };

    bool plan_heading_matches(std::string_view line, std::string_view name)
    {
        std::size_t i = 0;
        while (i < line.size() && (line[i] == '#' || line[i] == ' ')) {
            ++i;
        }
        if (i >= line.size()) {
            return false;
        }
        const std::size_t begin = i;
        while (i < line.size() && line[i] != ':' && line[i] != '\n') {
            ++i;
        }
        std::size_t end = i;
        while (end > begin && line[end - 1] == ' ') {
            --end;
        }
        const std::string_view heading = line.substr(begin, end - begin);
        if (heading.size() != name.size()) {
            return false;
        }
        return iequal(heading, name);
    }

    std::string plan_validation_error(const std::string& content)
    {
        if (content.size() > MAX_PLAN_BYTES) {
            return "plan exceeds the " + std::to_string(MAX_PLAN_BYTES / 1024)
                + " KiB cap (" + std::to_string(content.size())
                + " bytes); split the work into a smaller plan";
        }
        const std::vector<std::string> lines = split_lines(content);
        std::string missing;
        for (const std::string_view name : PLAN_SKELETON) {
            bool found = false;
            for (const std::string& line : lines) {
                if (plan_heading_matches(line, name)) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                if (!missing.empty()) {
                    missing += ", ";
                }
                missing += name;
            }
        }
        if (!missing.empty()) {
            return "plan is missing required headings: " + missing;
        }
        return "";
    }

    // Reverse scan shared by the tool-call lookups; `skip` drops candidates
    // before `matches` is consulted.
    template <typename Skip, typename Match>
    ToolCall* find_call_locked(
        std::vector<ConversationItem>& items, Skip skip, Match matches)
    {
        for (auto it = items.rbegin(); it != items.rend(); ++it) {
            auto* call = std::get_if<ToolCall>(&*it);
            if (call == nullptr || skip(*call)) {
                continue;
            }
            if (matches(*call)) {
                return call;
            }
        }
        return nullptr;
    }

    bool call_matches_request(
        const ToolCall& call, const ToolCallRequest& req, bool match_args)
    {
        return !req.id.empty()
            ? call.call_id == req.id
            : call.name == req.name && (!match_args || call.args == req.args);
    }

} // namespace

std::optional<std::size_t> last_user_turn_index(
    const std::vector<ConversationItem>& items)
{
    for (std::size_t index = items.size(); index > 0; --index) {
        if (std::holds_alternative<UserTurn>(items[index - 1])) {
            return index - 1;
        }
    }
    return std::nullopt;
}

std::vector<SubmissionUsage> submission_usage(
    const std::vector<ConversationItem>& items)
{
    std::vector<SubmissionUsage> groups;
    for (const ConversationItem& item : items) {
        if (std::holds_alternative<UserTurn>(item)) {
            groups.emplace_back();
            continue;
        }
        const auto* turn = std::get_if<AssistantTurn>(&item);
        if (turn == nullptr || turn->usage.empty()) {
            continue;
        }
        if (groups.empty()) {
            groups.emplace_back();
        }
        SubmissionUsage& group = groups.back();
        for (const UsageEntry& entry : turn->usage) {
            group.tokens += entry.usage.total;
            group.cost += entry.cost;
        }
        // The final model and finish time label the group.
        group.model       = turn->model;
        group.finished_at = turn->finished_at;
    }
    std::erase_if(groups, [](const SubmissionUsage& group) {
        return group.tokens == 0 && group.cost == 0.0;
    });
    return groups;
}
void Session::_ensure_unique(
    std::shared_ptr<std::vector<ConversationItem>>& items)
{
    if (items.use_count() > 1) {
        items = std::make_shared<std::vector<ConversationItem>>(*items);
    }
}

void Session::_ensure_unique(std::shared_ptr<TodoList>& todo)
{
    if (todo.use_count() > 1) {
        todo = std::make_shared<TodoList>(*todo);
    }
}

void Session::_ensure_unique(
    std::shared_ptr<std::vector<QueuedMessage>>& queued)
{
    if (queued.use_count() > 1) {
        queued = std::make_shared<std::vector<QueuedMessage>>(*queued);
    }
}

void Session::_ensure_unique(
    std::shared_ptr<std::vector<SessionDoc>>& documents)
{
    if (documents.use_count() > 1) {
        documents = std::make_shared<std::vector<SessionDoc>>(*documents);
    }
}

std::shared_ptr<const std::vector<ConversationItem>> Session::items() const
{
    std::lock_guard lock(_mutex);
    return _items;
}

std::shared_ptr<const TodoList> Session::todo() const
{
    std::lock_guard lock(_mutex);
    return _todo;
}

std::shared_ptr<const std::vector<QueuedMessage>> Session::queued() const
{
    std::lock_guard lock(_mutex);
    return _queued;
}

std::shared_ptr<const std::vector<SessionDoc>> Session::documents() const
{
    std::lock_guard lock(_mutex);
    return _documents;
}

ModalPayload Session::modal() const
{
    std::lock_guard lock(_mutex);
    return _modal;
}

std::size_t Session::modal_kind() const
{
    std::lock_guard lock(_mutex);
    return _modal.index();
}

std::shared_ptr<const ModalPayload> Session::modal_handle() const
{
    std::lock_guard lock(_mutex);
    return _modal_handle;
}

std::uint64_t Session::modal_serial() const
{
    std::lock_guard lock(_mutex);
    return _modal_serial;
}

std::uint64_t Session::content_serial() const
{
    std::lock_guard lock(_mutex);
    return _content_serial;
}

std::string Session::session_id() const
{
    std::lock_guard lock(_mutex);
    return _session_id;
}

Session::Phase Session::phase() const
{
    std::lock_guard lock(_mutex);
    return _phase;
}

Session::Mode Session::mode() const
{
    std::lock_guard lock(_mutex);
    return _mode;
}

std::string Session::error() const
{
    std::lock_guard lock(_mutex);
    return _error;
}

std::string Session::connect_status() const
{
    std::lock_guard lock(_mutex);
    return _connect_status;
}

std::optional<Session::Countdown> Session::retry_countdown() const
{
    std::lock_guard lock(_mutex);
    return _retry_countdown;
}

Usage Session::last() const
{
    std::lock_guard lock(_mutex);
    return _last;
}

std::optional<std::chrono::milliseconds> Session::turn_elapsed() const
{
    std::lock_guard lock(_mutex);
    if (!_turn_started) {
        return std::nullopt;
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - *_turn_started);
}

Session::StatusView Session::status_view() const
{
    std::lock_guard lock(_mutex);
    return { _mode, _totals, _last, _total_cost };
}

bool Session::has_items() const
{
    std::lock_guard lock(_mutex);
    return !_items->empty();
}

bool Session::has_pending_work() const
{
    std::lock_guard lock(_mutex);
    if (_phase != Phase::IDLE || !_queued->empty()) {
        return true;
    }
    return std::any_of(
        _items->begin(), _items->end(), [](const ConversationItem& item) {
            const auto* tool = std::get_if<ToolCall>(&item);
            return tool != nullptr && !tool->result.has_value();
        });
}

Signal<>::Subscription Session::subscribe_to_documents_change(
    Signal<>::Callback callback)
{
    return _documents_changed.subscribe(std::move(callback));
}

Signal<>::Subscription Session::subscribe_to_compaction_change(
    Signal<>::Callback callback)
{
    return _compaction_changed.subscribe(std::move(callback));
}

std::string Session::plan_doc() const
{
    std::lock_guard lock(_mutex);
    for (auto it = _documents->rbegin(); it != _documents->rend(); ++it) {
        if (it->kind == SessionDoc::Kind::PLAN) {
            return it->content;
        }
    }
    return { };
}

bool Session::has_plan() const
{
    std::lock_guard lock(_mutex);
    return std::any_of(
        _documents->rbegin(), _documents->rend(), [](const SessionDoc& doc) {
            return doc.kind == SessionDoc::Kind::PLAN;
        });
}

SessionSnapshot Session::_build_snapshot() const
{
    return { _title, _items, _todo, _documents, _compacted_summary,
        _compacted_item_count, _mode == Mode::PLAN, _persistence, _totals,
        _last, _total_cost, _usage_log, _client };
}

SessionSnapshot Session::snapshot() const
{
    std::lock_guard lock(_mutex);
    return _build_snapshot();
}

std::optional<SessionSnapshot> Session::snapshot_for_save() const
{
    std::lock_guard lock(_mutex);
    if (_items->empty() || !_dirty) {
        return std::nullopt;
    }
    return _build_snapshot();
}

void Session::restore(SessionSnapshot snapshot)
{
    Mode previous_mode;
    {
        std::lock_guard lock(_mutex);
        previous_mode = _mode;
        _title        = std::move(snapshot.title);
        _items        = std::const_pointer_cast<std::vector<ConversationItem>>(
            std::move(snapshot.items));
        _todo = std::const_pointer_cast<TodoList>(std::move(snapshot.todo));
        _documents = std::const_pointer_cast<std::vector<SessionDoc>>(
            std::move(snapshot.documents));
        _plan_version           = _documents->size();
        _plan_seen_version      = _plan_version;
        _plan_submitted_version = 0;
        _compacted_summary      = std::move(snapshot.compacted_summary);
        _compacted_item_count   = snapshot.compacted_item_count;
        _persistence            = std::move(snapshot.persistence);
        _client                 = std::move(snapshot.client);
        // A loaded session continues its source file in place and adopts the
        // file stem as its id. Only fresh conversations (/new, brand-new
        // objects) rotate to a generated id so their first save gains a new
        // file instead of overwriting an archive.
        if (auto* persisted = std::get_if<PersistedSession>(&_persistence)) {
            _session_id = persisted->path.stem().string();
        } else {
            _session_id = unique_session_id();
        }
        _dirty        = false;
        _mode         = snapshot.plan_mode ? Mode::PLAN : Mode::BUILD;
        _modal        = std::monostate { };
        _modal_handle = std::make_shared<const ModalPayload>(_modal);
        _queued       = std::make_shared<std::vector<QueuedMessage>>();
        // A restored conversation carries no pending dialogs, loaded
        // skills, or skill-gated submissions; abandoning settles the
        // promises of any modal that never reached the screen.
        queue.abandon();
        _loaded_skills.clear();
        _skill_contents.clear();
        _pending_skill_turn.reset();
        _undo.clear();
        _undo_bytes = 0;
        _pending_undo.reset();
        _error.clear();
        _retry_countdown.reset();
        _reasoning_start.reset();
        _turn_started.reset();
        _phase      = Phase::IDLE;
        _totals     = snapshot.totals;
        _last       = snapshot.last;
        _total_cost = snapshot.total_cost;
        _usage_log  = std::move(snapshot.usage_log);
        _entry_provider.clear();
        _title_generation_claimed = !_title.empty();
        _interrupt_requested.store(false);
        _next_tool_id        = 1;
        _next_compaction_id  = 1;
        _running_compactions = 0;
        for (const auto& item : *_items) {
            if (const auto* tool = std::get_if<ToolCall>(&item)) {
                _next_tool_id = std::max(_next_tool_id, tool->id + 1);
            } else if (const auto* event
                = std::get_if<CompactionEvent>(&item)) {
                _next_compaction_id
                    = std::max(_next_compaction_id, event->id + 1);
            }
        }
        // Heal sessions saved mid-interrupt: dangling tool calls would
        // otherwise block compaction and switching forever.
        _cancel_dangling_tools_locked();
        ++_modal_serial;
        ++_content_serial;
    }
    _attachments_changed.publish();
    // The restore also replaces plan documents, todo, loaded skills,
    // compaction, and usage totals; their cached subscribers (plan editor,
    // side panel, ACP session updates) re-read the snapshot on publish,
    // mirroring the per-domain mutators.
    _documents_changed.publish();
    _todo_changed.publish();
    _skills_changed.publish();
    _compaction_changed.publish();
    _usage_changed.publish();
    // Published outside the lock, mirroring set_mode: the UI follows this
    // signal to land on the restored conversation's phase.
    if (_mode != previous_mode) {
        _mode_changed.publish();
    }
}

void Session::set_persistence(SessionPersistence persistence)
{
    std::lock_guard lock(_mutex);
    _persistence = std::move(persistence);
    // The file now mirrors the conversation until the next mutation.
    _dirty = false;
}

void Session::set_mode(Mode next_mode)
{
    bool changed = false;
    {
        std::lock_guard lock(_mutex);
        changed = _mode != next_mode;
        _mode   = next_mode;
    }
    // Published outside the lock; callbacks may re-enter accessors.
    if (changed) {
        _mode_changed.publish();
    }
}

void Session::set_error(std::string msg)
{
    ErrorSink sink;
    {
        std::lock_guard lock(_mutex);
        _error = msg;
        sink   = _error_sink;
    }
    // Published outside the lock; the sink may re-enter accessors.
    if (sink && !msg.empty()) {
        sink(msg);
    }
    if (!msg.empty()) {
        _error_published.publish(msg);
    }
}

void Session::clear_error()
{
    std::lock_guard lock(_mutex);
    _error.clear();
}

void Session::set_error_sink(ErrorSink sink)
{
    std::lock_guard lock(_mutex);
    _error_sink = std::move(sink);
}

void Session::set_connect_status(std::string status)
{
    std::lock_guard lock(_mutex);
    _connect_status = std::move(status);
}

std::string Session::title() const
{
    std::lock_guard lock(_mutex);
    return _title;
}

std::vector<std::string> Session::attachment_names() const
{
    std::lock_guard lock(_mutex);
    std::vector<std::string> names;
    std::set<std::string_view> seen;
    for (const ConversationItem& item : *_items) {
        const auto* user = std::get_if<UserTurn>(&item);
        if (user == nullptr) {
            continue;
        }
        for (const Attachment& attachment : user->attachments) {
            std::string name
                = utf8_from_path(path_from_utf8(attachment.path).filename());
            if (name.empty() || !seen.insert(name).second) {
                continue;
            }
            names.push_back(std::move(name));
        }
    }
    return names;
}

bool Session::claim_title_generation()
{
    std::lock_guard lock(_mutex);
    // A notice carries no user request: a /cd before the first turn must
    // not consume the one-shot claim.
    const bool has_conversation = std::any_of(
        _items->begin(), _items->end(), [](const ConversationItem& item) {
            return !std::holds_alternative<Notice>(item);
        });
    if (_title_generation_claimed || has_conversation) {
        return false;
    }
    _title_generation_claimed = true;
    return true;
}

void Session::set_title(std::string title)
{
    {
        std::lock_guard lock(_mutex);
        if (_title.empty()) {
            _title = std::move(title);
            _dirty = true;
        }
    }
    _notify_title_change();
}

void Session::cancel_queued(std::size_t id)
{
    std::lock_guard lock(_mutex);
    _ensure_unique(_queued);
    for (auto it = _queued->begin(); it != _queued->end(); ++it) {
        if (it->id == id) {
            _queued->erase(it);
            return;
        }
    }
}

void Session::enqueue_message(
    std::string text, std::vector<Attachment> attachments)
{
    std::lock_guard lock(_mutex);
    _ensure_unique(_queued);
    _queued->push_back(QueuedMessage {
        _next_queued_id++, std::move(text), std::move(attachments) });
}

std::optional<QueuedMessage> Session::pop_queued()
{
    std::lock_guard lock(_mutex);
    if (_queued->empty()) {
        return std::nullopt;
    }
    _ensure_unique(_queued);
    QueuedMessage next = std::move(_queued->front());
    _queued->erase(_queued->begin());
    return next;
}

bool Session::is_skill_loaded(const std::filesystem::path& path) const
{
    std::lock_guard lock(_mutex);
    return _loaded_skills.contains(path.string());
}

bool Session::load_skill(const Skill& skill, std::string& error)
{
    if (is_skill_loaded(skill.path)) {
        return true;
    }
    std::string reason;
    const std::optional<std::string> body = load_skill_checked(skill, reason);
    if (!body) {
        error = "Cannot load skill '" + skill.name + "': " + reason + ".";
        return false;
    }
    {
        std::lock_guard lock(_mutex);
        _loaded_skills.insert(skill.path.string());
        _skill_contents[skill.path.string()] = std::move(*body);
    }
    _skills_changed.publish();
    return true;
}

void Session::record_skill_load(
    const std::filesystem::path& path, std::string body)
{
    {
        std::lock_guard lock(_mutex);
        _loaded_skills.insert(path.string());
        _skill_contents[path.string()] = std::move(body);
    }
    _skills_changed.publish();
}

std::string Session::skill_prompt_suffix() const
{
    std::lock_guard lock(_mutex);
    std::string out;
    for (const auto& [path, content] : _skill_contents) {
        out += "\n\n" + content;
    }
    return out;
}

std::vector<std::filesystem::path> Session::loaded_skill_directories() const
{
    std::lock_guard lock(_mutex);
    std::vector<std::filesystem::path> out;
    out.reserve(_loaded_skills.size());
    for (const std::string& path : _loaded_skills) {
        out.push_back(std::filesystem::path(path).parent_path());
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

void Session::clear_loaded_skills()
{
    {
        std::lock_guard lock(_mutex);
        _loaded_skills.clear();
        _skill_contents.clear();
        _pending_skill_turn.reset();
    }
    _skills_changed.publish();
}

std::optional<PendingSkillTurn> Session::pending_skill_turn() const
{
    std::lock_guard lock(_mutex);
    return _pending_skill_turn;
}

void Session::set_pending_skill_turn(PendingSkillTurn turn)
{
    std::lock_guard lock(_mutex);
    _pending_skill_turn = std::move(turn);
}

std::optional<PendingSkillTurn> Session::advance_pending_skill_turn()
{
    std::lock_guard lock(_mutex);
    if (!_pending_skill_turn) {
        return std::nullopt;
    }
    ++_pending_skill_turn->next;
    return _pending_skill_turn;
}

std::optional<PendingSkillTurn> Session::take_pending_skill_turn()
{
    std::lock_guard lock(_mutex);
    std::optional<PendingSkillTurn> turn = std::move(_pending_skill_turn);
    _pending_skill_turn.reset();
    return turn;
}

Signal<>::Subscription Session::subscribe_to_skills_change(
    Signal<>::Callback callback)
{
    return _skills_changed.subscribe(std::move(callback));
}

void Session::begin_send(std::string text, std::vector<Attachment> attachments)
{
    const bool has_attachments = !attachments.empty();
    {
        std::lock_guard lock(_mutex);
        _persistence = UnsavedSession { };
        _dirty       = true;
        _ensure_unique(_items);
        _items->emplace_back(
            UserTurn { std::move(text), std::move(attachments) });
        _error.clear();
        _phase        = Phase::CONNECTING;
        _turn_started = std::chrono::steady_clock::now();
    }
    if (has_attachments) {
        _attachments_changed.publish();
    }
}

void Session::append_assistant(std::string model, std::string reasoning_effort)
{
    std::lock_guard lock(_mutex);
    _dirty = true;
    _ensure_unique(_items);
    _items->emplace_back(AssistantTurn { .model = std::move(model),
        .reasoning_effort = std::move(reasoning_effort) });
}

void Session::set_last_assistant_metadata(
    std::string model, std::string reasoning_effort)
{
    std::lock_guard lock(_mutex);
    _ensure_unique(_items);
    if (AssistantTurn* assistant = _last_assistant_locked()) {
        assistant->model            = std::move(model);
        assistant->reasoning_effort = std::move(reasoning_effort);
    }
}

void Session::append_item(ConversationItem item)
{
    std::lock_guard lock(_mutex);
    _dirty = true;
    _ensure_unique(_items);
    _items->push_back(std::move(item));
}

void Session::append_notice(std::string text)
{
    // Copy before the move below.
    const std::string published = text;
    {
        std::lock_guard lock(_mutex);
        _dirty = true;
        _ensure_unique(_items);
        _items->emplace_back(Notice { std::move(text) });
    }
    _notice_published.publish(published);
}

Signal<const std::string&>::Subscription Session::subscribe_to_notice(
    Signal<const std::string&>::Callback callback)
{
    return _notice_published.subscribe(std::move(callback));
}

Signal<const std::string&>::Subscription Session::subscribe_to_error(
    Signal<const std::string&>::Callback callback)
{
    return _error_published.subscribe(std::move(callback));
}

std::pair<std::size_t, std::size_t> Session::begin_compaction()
{
    std::pair<std::size_t, std::size_t> result;
    {
        std::lock_guard lock(_mutex);
        const std::size_t id     = _next_compaction_id++;
        const std::size_t prefix = last_user_turn_index(*_items).value_or(0);
        _ensure_unique(_items);
        _items->emplace_back(
            CompactionEvent { id, CompactionEvent::Status::RUNNING });
        ++_running_compactions;
        result = { id, prefix };
    }
    _compaction_changed.publish();
    return result;
}

CompactionEvent* Session::_find_compaction_locked(std::size_t id)
{
    for (auto& item : *_items) {
        auto* event = std::get_if<CompactionEvent>(&item);
        if (event != nullptr && event->id == id) {
            return event;
        }
    }
    return nullptr;
}

bool Session::_complete_compaction_locked(
    std::size_t id, CompactionEvent::Status status)
{
    CompactionEvent* event = _find_compaction_locked(id);
    if (event == nullptr) {
        return false;
    }
    event->status = status;
    _dirty        = true;
    --_running_compactions;
    return true;
}

void Session::finish_compaction(std::size_t id, std::string summary,
    std::size_t compacted_item_count, bool success)
{
    {
        std::lock_guard lock(_mutex);
        _ensure_unique(_items);
        if (!_complete_compaction_locked(id,
                success ? CompactionEvent::Status::COMPLETED
                        : CompactionEvent::Status::FAILED)) {
            return;
        }
        if (success) {
            _compacted_summary    = std::move(summary);
            _compacted_item_count = compacted_item_count;
        }
    }
    _compaction_changed.publish();
}

void Session::complete_manual_compaction(
    std::size_t id, std::string summary, std::size_t absorbed_items)
{
    {
        std::lock_guard lock(_mutex);
        _ensure_unique(_items);
        if (!_complete_compaction_locked(
                id, CompactionEvent::Status::COMPLETED)) {
            return;
        }
        _compacted_summary = fold_compaction_summary(
            std::move(_compacted_summary), std::move(summary));
        _compacted_item_count += absorbed_items;
    }
    _compaction_changed.publish();
}

ToolCall* Session::_find_tool_locked(
    const ToolCallRequest& req, const bool unfinished_only)
{
    return find_call_locked(
        *_items,
        [unfinished_only](const ToolCall& call) {
            return unfinished_only && call.result.has_value();
        },
        [&req](const ToolCall& call) {
            return call_matches_request(call, req, true);
        });
}

ToolCall* Session::_find_planning_tool_locked(const ToolCallRequest& req)
{
    return find_call_locked(
        *_items,
        [](const ToolCall& call) {
            return call.phase != ToolCall::Phase::PLANNING;
        },
        [&req](const ToolCall& call) {
            return call_matches_request(call, req, false);
        });
}

void Session::set_tool_subagent_chats(
    const ToolCallRequest& req, std::vector<SubagentChat> chats)
{
    std::lock_guard lock(_mutex);
    _ensure_unique(_items);
    if (auto* call = _find_tool_locked(req, false)) {
        call->subagent_chats = std::move(chats);
        ++_content_serial;
    }
}

void Session::set_tool_subagents(
    const ToolCallRequest& req, std::vector<std::size_t> ids)
{
    std::lock_guard lock(_mutex);
    _ensure_unique(_items);
    if (auto* call = _find_tool_locked(req, true)) {
        call->subagent_ids = std::move(ids);
        ++_content_serial;
    }
}

void Session::fill_tool_result(
    const ToolCallRequest& req, ToolCall::Result result)
{
    // Moved out first: the undo stack owns the contents, and the transcript
    // copy must not carry them.
    std::vector<FileChange> changes = std::move(result.changes);
    // The observer reads the filled call through the shared item buffer:
    // copy-on-write detaches before any mutation, so the reference stays
    // stable without an unbounded copy of the result text.
    std::shared_ptr<const std::vector<ConversationItem>> buffer;
    const ToolCall* finished = nullptr;
    ToolResultObserver observer;
    {
        std::lock_guard lock(_mutex);
        _ensure_unique(_items);
        if (auto* call = _find_tool_locked(req, true)) {
            call->result = std::move(result);
            finished     = call;
            _dirty       = true;
        }
        // Same lock as the result, so stack order matches transcript order.
        _push_undo_locked(std::move(changes));
        buffer   = _items;
        observer = _tool_result_observer;
    }
    // Outside the lock: external interfaces push the final update.
    if (observer && finished != nullptr && !finished->call_id.empty()) {
        observer(*finished);
    }
}

void Session::_push_undo_locked(std::vector<FileChange> changes)
{
    for (FileChange& change : changes) {
        _undo_bytes += change.before.size() + change.after.size();
        _undo.push_back(std::move(change));
    }
    // An entry over the byte cap is still kept when it is the only one:
    // dropping the newest change would make it un-undoable.
    while (_undo.size() > MAX_UNDO_STEPS
        || (_undo_bytes > MAX_UNDO_BYTES && _undo.size() > 1)) {
        _undo_bytes -= _undo.front().before.size() + _undo.front().after.size();
        _undo.erase(_undo.begin());
    }
}

void Session::push_undo(std::vector<FileChange> changes)
{
    std::lock_guard lock(_mutex);
    _push_undo_locked(std::move(changes));
}

std::optional<FileChange> Session::peek_undo() const
{
    std::lock_guard lock(_mutex);
    if (_undo.empty()) {
        return std::nullopt;
    }
    return _undo.back();
}

std::optional<FileChange> Session::pop_undo()
{
    std::lock_guard lock(_mutex);
    if (_undo.empty()) {
        return std::nullopt;
    }
    FileChange change = std::move(_undo.back());
    _undo.pop_back();
    _undo_bytes -= change.before.size() + change.after.size();
    return change;
}

std::vector<FileChange> Session::drain_undo()
{
    std::lock_guard lock(_mutex);
    std::vector<FileChange> drained = std::move(_undo);
    _undo.clear();
    _undo_bytes = 0;
    return drained;
}

std::size_t Session::undo_depth() const
{
    std::lock_guard lock(_mutex);
    return _undo.size();
}

std::optional<FileChange> Session::pending_undo() const
{
    std::lock_guard lock(_mutex);
    return _pending_undo;
}

void Session::set_pending_undo(std::optional<FileChange> change)
{
    std::lock_guard lock(_mutex);
    _pending_undo = std::move(change);
}

void Session::clear_undo()
{
    std::lock_guard lock(_mutex);
    _undo.clear();
    _undo_bytes = 0;
    _pending_undo.reset();
}

void Session::set_todo(TodoList todo)
{
    {
        std::lock_guard lock(_mutex);
        if (todo == *_todo) {
            return;
        }
        _dirty = true;
        _todo  = std::make_shared<TodoList>(std::move(todo));
    }
    _todo_changed.publish();
}

// The current plan is the last PLAN document in the sequence; build logs
// interleave with it but never become the plan. Both counters move
// together: the creating agent has seen exactly what it wrote.
std::string Session::create_plan(std::string content)
{
    // Publish outside the lock: callbacks read session state back.
    {
        std::lock_guard lock(_mutex);
        if (const std::string error = plan_validation_error(content);
            !error.empty()) {
            return error;
        }
        _ensure_unique(_documents);
        _documents->push_back(
            SessionDoc { SessionDoc::Kind::PLAN, std::move(content) });
        ++_plan_version;
        _plan_seen_version = _plan_version;
        _dirty             = true;
    }
    _documents_changed.publish();
    return "";
}

std::string Session::edit_plan(
    const std::string& old, const std::string& fresh, std::size_t count)
{
    {
        std::lock_guard lock(_mutex);
        SessionDoc* plan = nullptr;
        for (auto it = _documents->rbegin(); it != _documents->rend(); ++it) {
            if (it->kind == SessionDoc::Kind::PLAN) {
                plan = &*it;
                break;
            }
        }
        if (plan == nullptr) {
            return "no plan exists; create one with imza.plan.create";
        }
        if (_plan_seen_version != _plan_version) {
            return "plan has changed since it was last read; call "
                   "imza.plan.get() and retry";
        }
        std::string error;
        std::optional<std::string> patched
            = replace_text(plan->content, old, fresh, count, error);
        if (!patched) {
            return "imza.plan.edit: " + error;
        }
        _ensure_unique(_documents);
        // Re-resolve after the copy-on-write detach.
        for (auto it = _documents->rbegin(); it != _documents->rend(); ++it) {
            if (it->kind == SessionDoc::Kind::PLAN) {
                it->content = std::move(*patched);
                break;
            }
        }
        ++_plan_version;
        _plan_seen_version = _plan_version;
        _dirty             = true;
    }
    _documents_changed.publish();
    return "";
}

std::string Session::append_build_decision(std::string entry)
{
    {
        std::lock_guard lock(_mutex);
        _ensure_unique(_documents);
        if (_documents->empty()
            || _documents->back().kind != SessionDoc::Kind::BUILD) {
            _documents->push_back(SessionDoc { SessionDoc::Kind::BUILD, { } });
        }
        std::string& content = _documents->back().content;
        if (!content.empty()) {
            content += "\n\n";
        }
        content += entry;
        _dirty = true;
    }
    _documents_changed.publish();
    return "";
}

std::string Session::append_handoff_report(std::string content)
{
    {
        std::lock_guard lock(_mutex);
        _ensure_unique(_documents);
        _documents->push_back(
            SessionDoc { SessionDoc::Kind::HANDOFF, std::move(content) });
        _dirty = true;
    }
    _documents_changed.publish();
    return "";
}

void Session::mark_plan_seen()
{
    std::lock_guard lock(_mutex);
    _plan_seen_version = _plan_version;
}

std::optional<std::string> Session::plan_submission_for_build()
{
    std::lock_guard lock(_mutex);
    if (_mode != Mode::BUILD) {
        return std::nullopt;
    }
    // Inline the last-PLAN lookup: plan_doc() takes the same lock.
    const SessionDoc* plan = nullptr;
    for (auto it = _documents->rbegin(); it != _documents->rend(); ++it) {
        if (it->kind == SessionDoc::Kind::PLAN) {
            plan = &*it;
            break;
        }
    }
    if (plan == nullptr) {
        return std::nullopt;
    }
    if (_plan_submitted_version == _plan_version) {
        return std::nullopt;
    }
    std::string content = plan->content;
    if (content.size() > MAX_PLAN_BYTES) {
        content.resize(MAX_PLAN_BYTES);
    }
    std::string message     = _plan_submitted_version == 0
        ? "Plan approved for build: <plan>\n" + content + "\n</plan>"
        : "User has changed the plan: <plan>\n" + content + "\n</plan>";
    _plan_submitted_version = _plan_version;
    return message;
}

void Session::set_modal(ModalPayload payload)
{
    std::lock_guard lock(_mutex);
    _modal        = std::move(payload);
    _modal_handle = std::make_shared<const ModalPayload>(_modal);
}

void Session::clear_modal()
{
    std::lock_guard lock(_mutex);
    _modal        = std::monostate { };
    _modal_handle = std::make_shared<const ModalPayload>(_modal);
}

void Session::bump_modal_serial()
{
    std::lock_guard lock(_mutex);
    ++_modal_serial;
}

bool Session::exit_confirm() const
{
    std::lock_guard lock(_mutex);
    return _exit_confirm;
}

void Session::set_exit_confirm(bool open)
{
    std::lock_guard lock(_mutex);
    if (_exit_confirm == open) {
        return;
    }
    _exit_confirm = open;
    ++_modal_serial;
}

void Session::present_modal(ModalPayload payload)
{
    std::lock_guard lock(_mutex);
    _modal        = std::move(payload);
    _modal_handle = std::make_shared<const ModalPayload>(_modal);
    // AWAITING means a turn is blocked on an answer. A prompt raised
    // outside a turn must not move the phase: resolve_modal restores
    // CONNECTING, which only a turn advances.
    const bool during_turn = _phase != Phase::IDLE;
    if (during_turn
        && (std::holds_alternative<PermissionPrompt>(*(_modal_handle))
            || std::holds_alternative<QuestionForm>(*(_modal_handle)))) {
        _phase = Phase::AWAITING;
    }
    ++_modal_serial;
}

void Session::set_phase(Phase phase)
{
    std::lock_guard lock(_mutex);
    _phase = phase;
}

void Session::mark_retry(int wait_seconds, bool stalled)
{
    std::lock_guard lock(_mutex);
    _phase           = Phase::CONNECTING;
    _retry_countdown = Countdown { std::chrono::steady_clock::now()
            + std::chrono::seconds(wait_seconds),
        stalled, std::chrono::seconds(wait_seconds) };
}

void Session::reset_reasoning()
{
    std::lock_guard lock(_mutex);
    _reasoning_start = std::chrono::steady_clock::now();
}

void Session::request_interrupt()
{
    if (_interrupt_requested.exchange(true)) {
        return;
    }
    _interrupted.publish();
}

Signal<>::Subscription Session::subscribe_to_interrupt(
    Signal<>::Callback callback)
{
    return _interrupted.subscribe(std::move(callback));
}

void Session::clear_interrupt() { _interrupt_requested.store(false); }

bool Session::interrupt_requested() const
{
    return _interrupt_requested.load();
}

std::optional<AssistantTurn> Session::last_assistant() const
{
    std::lock_guard lock(_mutex);
    if (const auto* assistant = _last_assistant_locked()) {
        return *assistant;
    }
    return std::nullopt;
}

bool Session::finish_session(std::string error)
{
    std::lock_guard lock(_mutex);
    const bool finished = _phase != Phase::IDLE;
    _finish_session_locked(error);
    return finished;
}

std::vector<Message> Session::build_history(
    std::string_view system_prompt, ApiStandard dialect) const
{
    std::lock_guard lock(_mutex);
    std::vector<Message> history;
    history.push_back({ Message::Type::SYSTEM, std::string(system_prompt) });
    if (!_compacted_summary.empty()) {
        history.push_back({ Message::Type::USER,
            "<session-summary>\n" + _compacted_summary
                + "\n</session-summary>" });
    }
    const std::size_t begin = std::min(_compacted_item_count, _items->size());
    for (std::size_t index = begin; index < _items->size(); ++index) {
        const auto& item = (*_items)[index];
        if (const auto* u = std::get_if<UserTurn>(&item)) {
            Message user { Message::Type::USER,
                message_with_attachments(u->text, u->attachments) };
            for (const Attachment& attachment : u->attachments) {
                if (attachment.type != Attachment::Type::TEXT) {
                    user.media.push_back(attachment);
                }
            }
            history.push_back(std::move(user));
        } else if (const auto* a = std::get_if<AssistantTurn>(&item)) {
            history.push_back(assistant_message(a->markdown, a, dialect));
        } else if (const auto* notice = std::get_if<Notice>(&item)) {
            history.push_back({ Message::Type::USER,
                "<notice>\n" + notice->text + "\n</notice>" });
        } else if (const auto* tc = std::get_if<ToolCall>(&item)) {
            if (tc->phase == ToolCall::Phase::PLANNING) {
                continue;
            }
            if (history.empty()
                || history.back().type != Message::Type::ASSISTANT) {
                history.push_back({ Message::Type::ASSISTANT, "" });
            }
            history.back().tool_calls.push_back(
                ToolCallEntry { tc->call_id, tc->name, tc->args });
            Message tool { Message::Type::TOOL, tool_result_text(*tc), { },
                tc->call_id };
            if (tc->result) {
                tool.media = tc->result->media;
            }
            history.push_back(std::move(tool));
        }
    }

    return history;
}

void Session::apply(const StreamEvent& ev, const ModelPricing& pricing)
{
    bool usage_changed = false;
    StreamObserver observer;
    {
        std::lock_guard lock(_mutex);
        _apply_locked(ev, pricing);
        usage_changed = ev.kind == StreamEvent::Kind::USAGE;
        observer      = _stream_observer;
    }
    // Published outside the session lock: subscribers read status_view(),
    // which takes this mutex.
    if (usage_changed) {
        _usage_changed.publish();
    }
    if (observer) {
        observer(ev);
    }
}

void Session::set_stream_observer(StreamObserver observer)
{
    std::lock_guard lock(_mutex);
    _stream_observer = std::move(observer);
}

void Session::set_tool_result_observer(ToolResultObserver observer)
{
    std::lock_guard lock(_mutex);
    _tool_result_observer = std::move(observer);
}

void Session::_apply_locked(const StreamEvent& ev, const ModelPricing& pricing)
{
    _ensure_unique(_items);
    switch (ev.kind) {
    case StreamEvent::Kind::CONTENT_DELTA:
        assert(_phase != Phase::AWAITING);
        if (!_items->empty()) {
            if (auto* a = std::get_if<AssistantTurn>(&_items->back())) {
                if (!ev.text.empty()) {
                    _finalize_reasoning(*a);
                    _dirty = true;
                }
                a->markdown += ev.text;
            }
        }
        break;
    case StreamEvent::Kind::REASONING:
        if (!_items->empty()) {
            if (auto* a = std::get_if<AssistantTurn>(&_items->back())) {
                if (a->reasoning.empty() && !_reasoning_start.has_value()) {
                    _reasoning_start = std::chrono::steady_clock::now();
                }
                if (!ev.text.empty()) {
                    a->reasoning += ev.text;
                    _dirty = true;
                }
                if (!ev.thinking_signature.empty()) {
                    a->reasoning_signature = ev.thinking_signature;
                }
            }
        }
        break;
    case StreamEvent::Kind::TOOL_CALL_START:
        if (auto* a = _last_assistant_locked()) {
            _finalize_reasoning(*a);
        }
        // Transient: arguments are still streaming, so the item is not
        // marked dirty and is never persisted or sent back as history.
        _items->emplace_back(
            ToolCall { _next_tool_id++, ev.tool_call.id, ev.tool_call.name, "",
                { }, { }, std::nullopt, ToolCall::Phase::PLANNING });
        break;
    case StreamEvent::Kind::TOOL_CALL:
        if (auto* a = _last_assistant_locked()) {
            _finalize_reasoning(*a);
        }
        if (auto* planned = _find_planning_tool_locked(ev.tool_call)) {
            planned->name  = ev.tool_call.name;
            planned->args  = ev.tool_call.args;
            planned->phase = ToolCall::Phase::EXECUTING;
        } else {
            _items->emplace_back(ToolCall { _next_tool_id++, ev.tool_call.id,
                ev.tool_call.name, ev.tool_call.args, { }, { }, std::nullopt });
        }
        _dirty = true;
        break;
    case StreamEvent::Kind::DONE:
        if (auto* a = _last_assistant_locked()) {
            _finalize_reasoning(*a);
            if (a->finished_at == std::chrono::system_clock::time_point { }) {
                a->finished_at = std::chrono::system_clock::now();
            }
        }
        break;
    case StreamEvent::Kind::ERROR:
        _finish_session_locked(error_text(ev.error));
        break;
    case StreamEvent::Kind::CONNECTED:
        if (_phase == Phase::CONNECTING) {
            _error.clear();
            _retry_countdown.reset();
            _phase = Phase::STREAMING;
        }
        break;
    case StreamEvent::Kind::USAGE:
        _update_usage(ev, pricing);
        _dirty = true;
        break;
    }
}

AssistantTurn* Session::_last_assistant_locked()
{
    return const_cast<AssistantTurn*>(
        static_cast<const Session*>(this)->_last_assistant_locked());
}

const AssistantTurn* Session::_last_assistant_locked() const
{
    for (auto it = _items->rbegin(); it != _items->rend(); ++it) {
        if (const auto* a = std::get_if<AssistantTurn>(&*it)) {
            return a;
        }
    }
    return nullptr;
}

void Session::_finalize_reasoning(AssistantTurn& a)
{
    if (!_reasoning_start.has_value() || a.reasoning_ms.has_value()) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    a.reasoning_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        now - *_reasoning_start);
}

void Session::_finish_session_locked(const std::string& error)
{
    if (_phase == Phase::IDLE) {
        return;
    }
    _ensure_unique(_items);
    if (auto* a = _last_assistant_locked()) {
        _finalize_reasoning(*a);
    }
    _retry_countdown.reset();
    std::erase_if(*_items, [](const ConversationItem& item) {
        const auto* tool = std::get_if<ToolCall>(&item);
        return tool != nullptr && tool->phase == ToolCall::Phase::PLANNING;
    });
    _cancel_dangling_tools_locked();
    if (!error.empty() && _error.empty()) {
        _error = error;
    }
    _phase = Phase::IDLE;
}

void Session::_cancel_dangling_tools_locked()
{
    _ensure_unique(_items);
    for (auto& item : *_items) {
        auto* tool = std::get_if<ToolCall>(&item);
        if (tool != nullptr && !tool->result.has_value()) {
            tool->result = ToolCall::Result { ToolCall::Result::Kind::CANCEL,
                "interrupted" };
            _dirty       = true;
        }
    }
}

void Session::_update_usage(
    const StreamEvent& usage_event, const ModelPricing& pricing)
{
    _last = usage_event.usage;
    _totals.prompt += usage_event.usage.prompt;
    _totals.completion += usage_event.usage.completion;
    _totals.total += usage_event.usage.total;
    const double cost = compute_cost(usage_event.usage, pricing);
    _total_cost += cost;
    // The trailing assistant turn carries this turn's requests.
    if (AssistantTurn* turn = _last_assistant_locked()) {
        UsageEntry entry;
        entry.provider    = _entry_provider;
        entry.model       = turn->model;
        entry.usage       = usage_event.usage;
        entry.cost        = cost;
        entry.finished_at = std::chrono::system_clock::now();
        if (turn->finished_at == std::chrono::system_clock::time_point { }) {
            turn->finished_at = entry.finished_at;
        }
        turn->usage.push_back(entry);
        _usage_log.push_back(std::move(entry));
    }
}

std::vector<UsageEntry> Session::usage_log() const
{
    std::lock_guard lock(_mutex);
    return _usage_log;
}

std::vector<UsageEntry> Session::drain_usage()
{
    std::lock_guard lock(_mutex);
    // Zeroing the totals keeps a saved summary consistent with the now
    // empty log: the cost moved to the parent, it did not stay here too.
    _totals     = { };
    _last       = { };
    _total_cost = 0.0;
    return std::move(_usage_log);
}

void Session::set_entry_provider(std::string provider)
{
    std::lock_guard lock(_mutex);
    _entry_provider = std::move(provider);
}

void Session::add_usage(std::vector<UsageEntry> entries)
{
    if (entries.empty()) {
        return;
    }
    {
        std::lock_guard lock(_mutex);
        _ensure_unique(_items);
        AssistantTurn* turn = _last_assistant_locked();
        for (UsageEntry& entry : entries) {
            _totals.prompt += entry.usage.prompt;
            _totals.completion += entry.usage.completion;
            _totals.total += entry.usage.total;
            _total_cost += entry.cost;
            // The spawning turn carries the child's requests too, so turn
            // views include subagent spend.
            if (turn != nullptr) {
                entry.model = entry.model.empty() ? turn->model : entry.model;
                turn->usage.push_back(entry);
            }
        }
        _usage_log.insert(_usage_log.end(),
            std::make_move_iterator(entries.begin()),
            std::make_move_iterator(entries.end()));
    }
    // Outside the lock: subscribers re-enter status_view().
    _usage_changed.publish();
}

Signal<>::Subscription Session::subscribe_to_todo_change(
    Signal<>::Callback callback)
{
    return _todo_changed.subscribe(std::move(callback));
}

Signal<>::Subscription Session::subscribe_to_usage_change(
    Signal<>::Callback callback)
{
    return _usage_changed.subscribe(std::move(callback));
}

Signal<>::Subscription Session::subscribe_to_mode_change(
    Signal<>::Callback callback)
{
    return _mode_changed.subscribe(std::move(callback));
}

Signal<>::Subscription Session::subscribe_to_title_change(
    Signal<>::Callback callback)
{
    return _title_changed.subscribe(std::move(callback));
}

Signal<>::Subscription Session::subscribe_to_attachments_change(
    Signal<>::Callback callback)
{
    return _attachments_changed.subscribe(std::move(callback));
}

void Session::_notify_title_change() { _title_changed.publish(); }

WorkflowPhase next_workflow_phase(WorkflowPhase phase, bool review_available)
{
    switch (phase) {
    case WorkflowPhase::PLAN: return WorkflowPhase::BUILD;
    case WorkflowPhase::BUILD:
        return review_available ? WorkflowPhase::REVIEW : WorkflowPhase::PLAN;
    case WorkflowPhase::REVIEW: return WorkflowPhase::PLAN;
    }
    return WorkflowPhase::PLAN;
}

WorkflowPhase previous_workflow_phase(
    WorkflowPhase phase, bool review_available)
{
    switch (phase) {
    case WorkflowPhase::PLAN:
        return review_available ? WorkflowPhase::REVIEW : WorkflowPhase::BUILD;
    case WorkflowPhase::BUILD: return WorkflowPhase::PLAN;
    case WorkflowPhase::REVIEW: return WorkflowPhase::BUILD;
    }
    return WorkflowPhase::PLAN;
}

std::optional<Session::Mode> workflow_mode(WorkflowPhase phase)
{
    switch (phase) {
    case WorkflowPhase::PLAN: return Session::Mode::PLAN;
    case WorkflowPhase::BUILD: return Session::Mode::BUILD;
    case WorkflowPhase::REVIEW: return std::nullopt;
    }
    return std::nullopt;
}

} // namespace imza
