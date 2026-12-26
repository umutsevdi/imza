#include "turn/turn_runner.h"
#include "common/types.h"
#include "common/util.h"
#include "conversation/format.h"
#include "permissions/evaluator.h"
#include "permissions/filesystem.h"
#include "permissions/permission_store.h"
#include "permissions/verdict.h"
#include "providers/pricing.h"
#include "providers/provider_store.h"
#include "runtime/mcp_subsystem.h"
#include "runtime/notification_store.h"
#include "turn/prompt_store.h"
#include "workspace/attachments.h"
#include "workspace/environment.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace imza {

namespace {

    constexpr std::uint64_t COMPACTION_PERCENT = 80;

    constexpr std::size_t TURN_LINE_CAP    = 40;
    constexpr std::size_t TOOL_LINE_CAP    = 8;
    constexpr std::string_view TOOL_PREFIX = "TOOL: ";

    std::string capped(std::string_view text, std::size_t max_lines)
    {
        const std::string body = take_lines(text, max_lines);
        return count_lines(text) > max_lines ? body + "\n…" : body;
    }

    std::string item_transcript(const ConversationItem& item)
    {
        std::string out;
        if (const auto* user = std::get_if<UserTurn>(&item)) {
            out += "\nUSER:\n";
            out += capped(
                message_with_attachments(user->text, user->attachments),
                TURN_LINE_CAP);
        } else if (const auto* assistant = std::get_if<AssistantTurn>(&item)) {
            out += "\nASSISTANT:\n";
            out += capped(assistant->markdown, TURN_LINE_CAP);
        } else if (const auto* notice = std::get_if<Notice>(&item)) {
            out += "\nNOTICE:\n";
            out += capped(notice->text, TURN_LINE_CAP);
        } else if (const auto* call = std::get_if<ToolCall>(&item)) {
            out += "\n";
            out += TOOL_PREFIX;
            out += call->name;
            out += "\n";
            out += capped(call->args, TOOL_LINE_CAP);
            if (call->result) {
                out += "\nRESULT:\n";
                out += capped(tool_result_text(*call), TOOL_LINE_CAP);
            }
        }
        return out;
    }

    std::string transcript_range(
        const std::vector<Message>& history, std::size_t begin, std::size_t end)
    {
        std::string out;
        for (std::size_t index = begin; index < end; ++index) {
            const Message& message = history[index];
            out += message.type == Message::Type::USER     ? "\nUSER:\n"
                : message.type == Message::Type::ASSISTANT ? "\nASSISTANT:\n"
                                                           : "\nTOOL:\n";
            out += message.content;
            for (const auto& call : message.tool_calls) {
                out += "\nTOOL CALL " + call.name + ": " + call.args;
            }
        }
        return out;
    }

    // A model with no reported window (a local server, an injected
    // provider) would otherwise never compact. Assume a conservative window
    // so it still does: over-compacting wastes context, but overflowing the
    // real window fails the turn.
    constexpr std::uint64_t FALLBACK_CONTEXT_LIMIT = 16384;

    bool compaction_due(std::uint64_t context_limit,
        std::uint64_t prompt_tokens, std::size_t history_size)
    {
        const std::uint64_t window
            = context_limit > 0 ? context_limit : FALLBACK_CONTEXT_LIMIT;
        return prompt_tokens > 0
            && prompt_tokens * 100 >= window * COMPACTION_PERCENT
            && history_size >= 4;
    }

    // Unknown capabilities keep the media: a capable request renders it,
    // an incapable one fails loudly once.
    void gate_tool_media(Message& message, std::optional<Capabilities> caps)
    {
        if (!caps || message.media.empty()) {
            return;
        }
        std::vector<Attachment> kept;
        for (Attachment& media : message.media) {
            const Capabilities needed = media.type == Attachment::Type::IMAGE
                ? Capabilities::IMAGE
                : Capabilities::PDF;
            if (has_capability(*caps, needed)) {
                kept.push_back(std::move(media));
                continue;
            }
            message.content += "\n[media dropped: the current model cannot "
                               "view "
                + media.media_type + " " + media.path + "]";
        }
        message.media = std::move(kept);
    }

} // namespace

TurnSettings make_turn_settings(
    const ProviderSelection& selection, Session::Mode mode)
{
    TurnSettings settings;
    settings.model            = selection.model;
    settings.reasoning_effort = to_config_effort(selection.reasoning_effort);
    settings.connection_id    = selection.connection_id;
    settings.route            = selection.route;
    settings.mode             = mode;
    return settings;
}

std::string conversation_transcript(
    const std::string& compacted_summary, const SessionSnapshot& snapshot)
{
    std::size_t total
        = compacted_summary.empty() ? 0 : compacted_summary.size() + 32;
    for (const ConversationItem& item : *snapshot.items) {
        if (const auto* user = std::get_if<UserTurn>(&item)) {
            total += user->text.size();
        } else if (const auto* assistant = std::get_if<AssistantTurn>(&item)) {
            total += assistant->markdown.size();
        } else if (const auto* notice = std::get_if<Notice>(&item)) {
            total += notice->text.size();
        } else if (const auto* call = std::get_if<ToolCall>(&item)) {
            total += call->args.size();
            if (call->result) {
                total += call->result->text.size();
            }
        }
    }
    std::string out;
    out.reserve(total);
    if (!compacted_summary.empty()) {
        out += "\nUSER:\n<session-summary>\n";
        out += compacted_summary;
        out += "\n";
    }
    for (const ConversationItem& item : *snapshot.items) {
        out += item_transcript(item);
    }
    return out;
}

void apply_reasoning(ChatRequest& req, ApiStandard dialect,
    std::string_view effort, const ProviderStore& providers,
    std::string_view connection_id)
{
    req.reasoning_effort.reset();
    req.thinking_budget.reset();
    const std::string configured = to_config_effort(effort);
    if (configured == "off" || req.model.empty()
        || !providers.model_reasons(req.model, connection_id)) {
        return;
    }
    apply_reasoning_dialect(req, dialect, configured);
}

TurnRunner::TurnRunner(TurnDeps deps, PostFn post, std::vector<Tool> tools,
    StreamFn stream_fn, ModalRequestFn modal_request,
    std::function<void(std::string)> on_finish)
    : _deps(std::move(deps))
    , _post_fn(std::move(post))
    , _modal_request(std::move(modal_request))
    , _on_finish(std::move(on_finish))
    , _stream_fn(std::move(stream_fn))
    , _tools(std::move(tools))
{
    _specs_all              = tool_specs(_tools);
    _interrupt_subscription = _deps.session->subscribe_to_interrupt(
        [this] { _wait_cv.notify_all(); });
}

PermissionEvaluation TurnRunner::_evaluate_permission(
    const ToolCallRequest& request, Session::Mode mode) const
{
    const PermissionContext context = make_permission_context(
        *_deps.environment, *_deps.permissions, mode,
        _deps.session->loaded_skill_directories(), _deps.mcp.get(),
        _deps.max_subagents);
    return evaluate_tool_request(request, context, _deps.providers->config(),
        _deps.environment->skills(), *_deps.session);
}

TurnRunner::~TurnRunner()
{
    mark_dead();
    {
        std::lock_guard lock(_wait_mutex);
    }
    _wait_cv.notify_all();
    _compaction_worker.reset();
    _worker.reset();
}

void TurnRunner::spawn(std::vector<Message> history, TurnSettings settings)
{
    _blocked_permission.store(false);
    _last_fail.store(static_cast<int>(Status::OK));
    _deps.session->append_assistant(
        settings.model, settings.reasoning_effort);
    _worker.emplace([this, history = std::move(history),
                        settings = std::move(settings)]() mutable {
        _drive(std::move(history), std::move(settings));
    });
}

void TurnRunner::clear()
{
    _blocked_permission.store(false);
    std::lock_guard lock(_stream_mutex);
    _stream_events.clear();
}

void TurnRunner::stop()
{
    mark_dead();
    {
        std::lock_guard lock(_wait_mutex);
    }
    _wait_cv.notify_all();
    _worker.reset();
    _compaction_worker.reset();
}

void TurnRunner::_post(std::function<void()> f)
{
    if (alive()) {
        _post_fn(std::move(f));
    }
}

void TurnRunner::_finish_idle()
{
    _post([this] { _on_finish(""); });
}

void TurnRunner::_authenticate_route(TurnSettings& settings)
{
    if (_has_stream()) {
        return;
    }
    settings.route
        = _deps.providers->authenticated_route_for(settings.connection_id,
            settings.route.dialect, _deps.session->session_id());
}

Status TurnRunner::run_stream(
    const ChatRequest& req, const Route& route, const StreamCallback& cb) const
{
    return _has_stream() ? _stream_fn(req, cb)
                         : stream(route, req, cb, nullptr);
}

// Streams a summary of history[begin..end) through the compaction
// prompt. The caller owns the CompactionEvent lifecycle: it calls
// begin_compaction, then commits (finish_compaction for the in-turn
// path, complete_manual_compaction for the /compact path). Returns the
// raw summary on success.
std::optional<std::string> TurnRunner::_summarize(
    const std::vector<Message>& history, std::size_t begin, std::size_t end,
    const TurnSettings& settings)
{
    ChatRequest request;
    request.model       = settings.model;
    request.temperature = 0.2;
    request.interrupted = [session = _deps.session] {
        return session->interrupt_requested();
    };
    request.messages = {
        { Message::Type::SYSTEM, _deps.prompts->compaction() },
        { Message::Type::USER, transcript_range(history, begin, end) },
    };

    std::string summary;
    std::string error;
    const StreamCallback callback = [&](const StreamEvent& event) {
        if (event.kind == StreamEvent::Kind::CONTENT_DELTA) {
            summary += event.text;
        } else if (event.kind == StreamEvent::Kind::ERROR) {
            error = event.text;
        }
    };

    const Status status = run_stream(request, settings.route, callback);
    const bool success  = status == Status::OK && error.empty()
        && !summary.empty() && !_deps.session->interrupt_requested();
    return success ? std::optional(std::move(summary)) : std::nullopt;
}

// Summarize everything past the previous compaction boundary and fold the
// result into the session's compacted context. Runs on the compaction
// worker; the caller dispatched `_begin_compaction_job` first.
TurnRunner::CompactionOutcome TurnRunner::_run_compaction(
    TurnSettings settings, bool report_nothing)
{
    _authenticate_route(settings);
    const auto nothing_to_compact = [this, report_nothing] {
        if (!report_nothing) {
            return;
        }
        _post([this] {
            _deps.session->set_error("Nothing to compact.");
            _on_finish("");
        });
    };

    const SessionSnapshot snapshot = _deps.session->snapshot();
    const std::optional<std::size_t> last_user
        = last_user_turn_index(*snapshot.items);
    const std::size_t boundary = last_user.has_value() ? *last_user + 1 : 0;
    if (boundary <= snapshot.compacted_item_count) {
        nothing_to_compact();
        return CompactionOutcome::NOTHING;
    }

    // A sidechat's seeded context is a verbatim copy of the parent
    // transcript: re-summarizing it would pay a full round-trip over
    // material the parent already owns. Drop the stale seed instead;
    // the sidechat's own items stay in the timeline.
    if (_deps.is_sidechat && !snapshot.compacted_summary.empty()) {
        const auto event_id = _deps.session->begin_compaction().first;
        _deps.session->finish_compaction(event_id, "", 0, true);
        _finish_idle();
        return CompactionOutcome::NOTHING;
    }

    std::vector<Message> history = _deps.session->build_history(
        _deps.prompts->system(), settings.route.dialect);
    if (history.size() < 2) {
        nothing_to_compact();
        return CompactionOutcome::NOTHING;
    }

    // build_history leads with [system, <session-summary>] when a
    // summary exists; summarize only what that summary does not cover.
    const std::size_t begin = snapshot.compacted_summary.empty() ? 1 : 2;

    // Only the background job has no timeline event to show the pause.
    if (!report_nothing && !_deps.is_sidechat && _deps.notifications) {
        _deps.notifications->publish(
            false, "Compacting the conversation in the background…");
    }

    const auto [event_id, prefix_size] = _deps.session->begin_compaction();
    const std::optional<std::string> summary
        = _summarize(history, begin, history.size(), settings);
    if (!summary) {
        _deps.session->finish_compaction(event_id, "", prefix_size, false);
        _finish_idle();
        return CompactionOutcome::FAILED;
    }

    const auto absorbed = boundary - snapshot.compacted_item_count;
    if (report_nothing) {
        _post([this, event_id, text = *summary, absorbed] {
            _deps.session->complete_manual_compaction(
                event_id, std::move(text), absorbed);
            _on_finish("");
        });
        return CompactionOutcome::COMPACTED;
    }
    // The automatic path replaces the compacted context wholesale, so
    // the previous summary rides along under the earlier-compactions tag.
    _deps.session->finish_compaction(event_id,
        fold_compaction_summary(snapshot.compacted_summary, *summary),
        prefix_size, true);
    return CompactionOutcome::COMPACTED;
}

void TurnRunner::_begin_compaction_job(
    TurnSettings settings, bool report_nothing)
{
    if (_compaction_active.exchange(true)) {
        return;
    }
    _compaction_worker.emplace(
        [this, settings = std::move(settings), report_nothing]() mutable {
            const CompactionOutcome outcome
                = _run_compaction(std::move(settings), report_nothing);
            _compaction_active.store(false);
            // The manual path reports its own outcome and a sidechat
            // shares the root's overlay.
            if (report_nothing || _deps.is_sidechat) {
                return;
            }
            // NOTHING is routine: the trigger is a token estimate.
            _post([this, outcome] {
                if (outcome == CompactionOutcome::FAILED) {
                    _deps.session->set_error("Compaction failed.");
                } else if (outcome == CompactionOutcome::COMPACTED
                    && _deps.notifications) {
                    _deps.notifications->publish(
                        false, "Conversation compacted.");
                }
            });
        });
}

// The manual /compact path: forced compaction while the session is idle.
void TurnRunner::spawn_compaction(TurnSettings settings)
{
    _blocked_permission.store(false);
    _begin_compaction_job(std::move(settings), true);
}

void TurnRunner::_drive(std::vector<Message> history, TurnSettings settings)
{
    _authenticate_route(settings);
    settings.capabilities
        = _deps.providers
              ->model_metadata_for(settings.model, settings.connection_id)
              .capabilities;
    for (const ConnectionView& view : _deps.providers->connections()) {
        if (view.id == settings.connection_id) {
            _deps.session->set_entry_provider(view.provider);
            break;
        }
    }
    for (Message& message : history) {
        gate_tool_media(message, settings.capabilities);
    }
    int retries                 = 0;
    std::uint64_t prompt_tokens = 0;
    for (;;) {
        prompt_tokens = 0;
        ChatRequest req;
        req.model    = settings.model;
        req.messages = std::move(history);
        // After the history, so a change re-bills only this block.
        req.messages.push_back({ Message::Type::USER,
            volatile_context_prompt(
                settings.mode, _deps.environment->system()->today) });
        req.tools       = _specs_all;
        req.interrupted = [session = _deps.session] {
            return session->interrupt_requested();
        };
        _deps.session->reset_reasoning();
        {
            std::lock_guard lock(_stream_mutex);
            _stream_events.clear();
        }
        std::string text_buffer;
        AssistantTurn reasoning_turn;
        std::string error_msg;
        Status error_status                 = Status::OK;
        bool saw_stream                     = false;
        bool received_data                  = false;
        std::uint64_t request_prompt_tokens = 0;
        StreamUpdateBuffer stream_updates(
            [this](std::function<void()> f) { _post(std::move(f)); },
            _deps.session);

        StreamCallback cb =
            [this, model = req.model, connection_id = settings.connection_id,
                &text_buffer, &reasoning_turn, &error_msg, &error_status,
                &saw_stream, &received_data, &request_prompt_tokens,
                &stream_updates](const StreamEvent& ev) {
                if (ev.kind == StreamEvent::Kind::ERROR) {
                    error_status = ev.error;
                    error_msg    = ev.text;
                    return;
                }
                if (ev.kind == StreamEvent::Kind::TOOL_CALL) {
                    std::lock_guard lock(_stream_mutex);
                    _stream_events.push_back(ev);
                }
                if (ev.kind == StreamEvent::Kind::CONTENT_DELTA
                    || ev.kind == StreamEvent::Kind::CONNECTED) {
                    saw_stream = true;
                }
                if (ev.kind == StreamEvent::Kind::CONTENT_DELTA
                    || ev.kind == StreamEvent::Kind::REASONING
                    || ev.kind == StreamEvent::Kind::TOOL_CALL_START
                    || ev.kind == StreamEvent::Kind::TOOL_CALL
                    || ev.kind == StreamEvent::Kind::USAGE) {
                    received_data = true;
                }
                if (ev.kind == StreamEvent::Kind::CONTENT_DELTA) {
                    text_buffer += ev.text;
                }
                if (ev.kind == StreamEvent::Kind::REASONING) {
                    if (!ev.text.empty()) {
                        reasoning_turn.reasoning += ev.text;
                    }
                    if (!ev.thinking_signature.empty()) {
                        reasoning_turn.reasoning_signature
                            = ev.thinking_signature;
                    }
                }
                if (ev.kind == StreamEvent::Kind::USAGE) {
                    request_prompt_tokens = ev.usage.prompt;
                }
                const ModelPricing pricing = ev.kind == StreamEvent::Kind::USAGE
                    ? _deps.providers->pricing_for(model, connection_id)
                    : ModelPricing { };
                stream_updates.push(ev, pricing);
            };

        const StreamFn& fn = _stream_fn;
        _retry_after_secs  = 0;
        Status st;
        ApiStandard active_dialect = ApiStandard::OPENAI;
        std::string current_model;
        std::string current_effort;
        if (_has_stream()) {
            req.reasoning_effort = settings.reasoning_effort == "off"
                ? std::nullopt
                : std::optional<std::string>(
                      to_wire_effort(settings.reasoning_effort));
            current_model        = req.model;
            current_effort       = settings.reasoning_effort;
            _deps.session->set_last_assistant_metadata(
                current_model, current_effort);
            st = fn(req, cb);
        } else {
            Route route          = settings.route;
            current_model        = req.model;
            const auto try_route = [&](const Route& candidate) {
                _retry_after_secs = 0;
                error_status      = Status::OK;
                error_msg.clear();
                apply_reasoning(req, candidate.dialect,
                    settings.reasoning_effort, *_deps.providers,
                    settings.connection_id);
                active_dialect = candidate.dialect;
                current_effort = req.reasoning_effort.has_value()
                        || req.thinking_budget.has_value()
                    ? settings.reasoning_effort
                    : "off";
                _deps.session->set_last_assistant_metadata(
                    current_model, current_effort);
                return stream(candidate, req, cb, &_retry_after_secs);
            };

            std::vector<std::string> attempted_endpoints { route.endpoint };
            st = try_route(route);
            std::vector<ApiStandard> alternatives;
            if (route.dialect == ApiStandard::OPENAI_RESPONSES) {
                alternatives = { ApiStandard::OPENAI, ApiStandard::ANTHROPIC };
            } else if (route.dialect == ApiStandard::OPENAI) {
                alternatives = route.auth == AuthType::ANTHROPIC
                    ? std::vector { ApiStandard::ANTHROPIC,
                          ApiStandard::OPENAI_RESPONSES }
                    : std::vector { ApiStandard::OPENAI_RESPONSES,
                          ApiStandard::ANTHROPIC };
            }
            for (const ApiStandard dialect : alternatives) {
                const Status attempt
                    = error_status != Status::OK ? error_status : st;
                if (attempt != Status::API_ERROR || saw_stream) {
                    break;
                }
                Route alternative = _deps.providers->route_for(
                    settings.connection_id, dialect);
                if (alternative.endpoint.empty()
                    || std::find(attempted_endpoints.begin(),
                           attempted_endpoints.end(), alternative.endpoint)
                        != attempted_endpoints.end()) {
                    continue;
                }
                attempted_endpoints.push_back(alternative.endpoint);
                st    = try_route(alternative);
                route = std::move(alternative);
                const Status retried
                    = error_status != Status::OK ? error_status : st;
                if (retried == Status::OK) {
                    _deps.providers->remember_dialect(
                        settings.connection_id, req.model, dialect);
                    settings.route = route;
                    break;
                }
            }
        }
        stream_updates.finish();
        history = std::move(req.messages);
        // Per-request only: never saved with the history.
        history.pop_back();

        if (_deps.session->interrupt_requested()) {
            _finish_idle();
            return;
        }

        const Status fail = error_status != Status::OK ? error_status : st;
        // A stalled connection or a transient server failure before any
        // data can be retried safely; once content has arrived a retry
        // would duplicate visible output.
        const bool retryable_stall = !received_data
            && (fail == Status::TIMEOUT || fail == Status::NETWORK_ERROR);
        const bool retryable_server
            = !received_data && fail == Status::SERVER_ERROR;
        if ((fail == Status::RATE_LIMITED || retryable_stall
                || retryable_server)
            && retries < 2) {
            ++retries;
            int wait = _retry_after_secs;
            if (wait <= 0) {
                wait = retries == 1 ? 2 : 5;
            }
            wait = std::clamp(wait, 1, 30);
            _post([this, wait, stalled = retryable_stall] {
                _deps.session->mark_retry(wait, stalled);
            });
            using namespace std::chrono_literals;
            const auto deadline
                = std::chrono::steady_clock::now() + std::chrono::seconds(wait);
            {
                std::unique_lock lock(_wait_mutex);
                _wait_cv.wait_until(lock, deadline, [this] {
                    return !alive() || _deps.session->interrupt_requested();
                });
            }
            if (!alive() || _deps.session->interrupt_requested()) {
                _finish_idle();
                return;
            }
            continue;
        }
        if (fail != Status::OK) {
            _last_fail.store(static_cast<int>(fail));
            _post([this, fail, msg = error_msg] {
                _deps.session->clear_error();
                std::string error = error_text(fail);
                if (!msg.empty()) {
                    if (error.ends_with('.')) {
                        error.pop_back();
                    }
                    error += ": " + msg;
                    error = ensure_sentence_end(std::move(error));
                }
                _on_finish(std::move(error));
            });
            return;
        }
        retries       = 0;
        prompt_tokens = request_prompt_tokens;

        if (!alive()) {
            return;
        }

        const size_t history_before = history.size();
        _drain_pending_asks(history, text_buffer, reasoning_turn,
            active_dialect, settings.mode, settings.capabilities);
        if (!alive()) {
            return;
        }
        if (_deps.session->interrupt_requested()) {
            _finish_idle();
            return;
        }

        if (history.size() == history_before) {
            _finish_idle();
            // Compact in the background: the next submission never waits
            // on a summarize round-trip, and the 80% trigger leaves
            // headroom for this turn's uncompacted history.
            const std::uint64_t window = _deps.providers->context_limit_for(
                settings.model, settings.connection_id);
            if (compaction_due(window, prompt_tokens, history.size())) {
                _begin_compaction_job(settings, false);
            }
            return;
        }
        _post([this, settings] {
            _deps.session->append_assistant(
                settings.model, settings.reasoning_effort);
        });
    }
}

void TurnRunner::_drain_pending_asks(std::vector<Message>& history,
    const std::string& assistant_text, const AssistantTurn& reasoning_turn,
    ApiStandard dialect, Session::Mode mode,
    std::optional<Capabilities> capabilities)
{
    std::vector<Message> tool_msgs;
    bool had_tool_calls = false;
    std::vector<StreamEvent> events;
    {
        std::lock_guard lock(_stream_mutex);
        events = _stream_events;
    }

    for (const auto& ev : events) {
        if (!alive()) {
            return;
        }
        if (ev.kind != StreamEvent::Kind::TOOL_CALL) {
            continue;
        }

        had_tool_calls                  = true;
        const ToolCallRequest& original = ev.tool_call;
        if (find_tool(_tools, original.name) == nullptr) {
            const std::string error = UNKNOWN_TOOL_PREFIX + original.name;
            _finish_tool(original, { ToolCall::Result::Kind::ERROR, error },
                error, tool_msgs);
            continue;
        }

        const PermissionEvaluation evaluation
            = _evaluate_permission(original, mode);
        if (evaluation.decision.kind == PermissionDecision::Kind::REJECT) {
            _reject_tool(original, evaluation.decision.reason, tool_msgs);
            continue;
        }
        if (evaluation.decision.kind == PermissionDecision::Kind::ACCEPT
            || _deps.permissions->skip_permissions()) {
            _run_tool(evaluation, mode, tool_msgs);
            continue;
        }
        if ((_deps.runtime_flags & RuntimeFlag::ATTENDED)
            == RuntimeFlag::NONE) {
            _blocked_permission.store(true);
            _reject_tool(original,
                "permission is unavailable in unattended mode: "
                    + evaluation.decision.reason,
                tool_msgs);
            continue;
        }

        // The roster gate only asks for skills, which carry a prompt.
        // The future is settled by a modal queue this worker cannot reach
        // (the parent's when routed through parent_routing), so poll
        // instead of blocking: stop() marks this runner dead and the wait
        // must not outlive it, or teardown's join would hang.
        std::future<ModalResult> asked = _modal_request(*evaluation.prompt);
        ModalResult res;
        while (true) {
            if (asked.wait_for(std::chrono::milliseconds(50))
                == std::future_status::ready) {
                res = asked.get();
                break;
            }
            if (!alive()) {
                res = std::monostate { };
                break;
            }
        }
        _apply_tool_result(evaluation, res, mode, tool_msgs);
        if (_deps.session->interrupt_requested()) {
            return;
        }
    }

    if (!had_tool_calls) {
        return;
    }

    Message assistant
        = assistant_message(assistant_text, &reasoning_turn, dialect);
    for (const auto& ev : events) {
        if (ev.kind == StreamEvent::Kind::TOOL_CALL) {
            assistant.tool_calls.push_back(ToolCallEntry {
                ev.tool_call.id, ev.tool_call.name, ev.tool_call.args });
        }
    }
    if (!assistant.tool_calls.empty() || !assistant.content.empty()) {
        history.push_back(std::move(assistant));
    }
    for (auto& m : tool_msgs) {
        gate_tool_media(m, capabilities);
        history.push_back(std::move(m));
    }
}

void TurnRunner::_apply_tool_result(const PermissionEvaluation& evaluation,
    const ModalResult& res, Session::Mode mode, std::vector<Message>& tool_msgs)
{
    const ToolCallRequest& req = evaluation.request;
    const auto* verdict        = std::get_if<ToolVerdict>(&res);
    if (verdict == nullptr) {
        _finish_tool(req, { ToolCall::Result::Kind::CANCEL, "" },
            denial_text(""), tool_msgs);
        return;
    }
    if (verdict->decision == ToolDecision::REJECT) {
        std::string reason = verdict->reason;
        _finish_tool(req, { ToolCall::Result::Kind::REJECT, reason },
            denial_text(reason), tool_msgs);
        return;
    }
    const SessionGrantOutcome granted = resolve_session_grant(*verdict,
        evaluation.session_grants, [this](PermissionStore::Grants grants) {
            return _deps.permissions->install(std::move(grants));
        });
    if (!granted.ok) {
        _reject_tool(req, granted.reason, tool_msgs);
        return;
    }
    _run_tool(evaluation, mode, tool_msgs);
}

void TurnRunner::_reject_tool(const ToolCallRequest& req, std::string reason,
    std::vector<Message>& tool_msgs)
{
    _finish_tool(req, { ToolCall::Result::Kind::REJECT, reason },
        denial_text(reason), tool_msgs);
}

void TurnRunner::_finish_tool(const ToolCallRequest& req,
    ToolCall::Result result, std::string history_text,
    std::vector<Message>& tool_msgs)
{
    Message tool { Message::Type::TOOL, std::move(history_text), { }, req.id };
    // Copied, not moved: the session keeps the result for persistence.
    tool.media = result.media;
    _post([this, req, result = std::move(result)]() mutable {
        _deps.session->fill_tool_result(req, std::move(result));
    });
    tool_msgs.push_back(std::move(tool));
}

void TurnRunner::_run_tool(const PermissionEvaluation& evaluation,
    Session::Mode mode, std::vector<Message>& tool_msgs)
{
    const PermissionEvaluation current
        = _evaluate_permission(evaluation.request, mode);
    if (current.decision.kind == PermissionDecision::Kind::REJECT
        || current.request.args != evaluation.request.args) {
        const std::string reason
            = current.decision.kind == PermissionDecision::Kind::REJECT
            ? current.decision.reason
            : "permission target changed before execution";
        _reject_tool(evaluation.request, reason, tool_msgs);
        return;
    }

    const ToolCallRequest& req = current.request;
    ToolOutput out             = dispatch_tool(_tools, req);
    if (out.blocked_permission) {
        _blocked_permission.store(true);
    }
    const auto kind = out.kind == ToolOutput::Kind::OUTPUT
        ? ToolCall::Result::Kind::OUTPUT
        : ToolCall::Result::Kind::ERROR;
    ToolCall::Result result { kind, std::move(out.text) };
    result.return_value            = std::move(out.return_value);
    result.diffs                   = std::move(out.diffs);
    result.changes                 = std::move(out.changes);
    result.canvases                = std::move(out.canvases);
    result.media                   = std::move(out.media);
    result.dispatch_log            = std::move(out.dispatch_log);
    const std::string history_text = tool_result_text(result);
    _finish_tool(req, std::move(result), history_text, tool_msgs);
}

} // namespace imza
