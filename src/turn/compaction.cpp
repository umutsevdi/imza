#include "turn/turn_runner.h"

#include "conversation/transcript.h"
#include "common/notification_store.h"
#include "turn/prompt_store.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace imza {

// Streams a summary of history[begin..end) through the compaction prompt.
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
    Message sys;
    sys.type    = Message::Type::SYSTEM;
    sys.content = _deps.prompts->compaction();
    Message usr;
    usr.type    = Message::Type::USER;
    usr.content = transcript_range(history, begin, end);
    request.messages = { std::move(sys), std::move(usr) };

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

    const std::size_t begin = snapshot.compacted_summary.empty() ? 1 : 2;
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
            if (report_nothing || _deps.is_sidechat) {
                return;
            }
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

void TurnRunner::spawn_compaction(TurnSettings settings)
{
    _blocked_permission.store(false);
    _begin_compaction_job(std::move(settings), true);
}

} // namespace imza
