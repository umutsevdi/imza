#include "flow_internal.h"

#include "permissions/evaluator.h"
#include "permissions/permission_store.h"

#include <future>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace imza {
namespace {

    void prefix_label(ModalPayload& payload, const std::string& agent_label)
    {
        if (agent_label.empty()) {
            return;
        }
        if (auto* prompt = std::get_if<PermissionPrompt>(&payload)) {
            prompt->description = agent_label + " · "
                + (prompt->description.empty() ? prompt->name
                                               : prompt->description);
        } else if (auto* form = std::get_if<QuestionForm>(&payload)) {
            if (!form->empty()) {
                form->front().prompt
                    = agent_label + " · " + form->front().prompt;
            }
        }
    }

    void begin_connect(ApplicationState& state, const ConnectResult& result)
    {
        state.providers->connect(result, [&state](ConnectOutcome outcome) {
            state.post([&state, outcome] {
                if (outcome.status != Status::OK) {
                    state.session->set_connect_status(outcome.message.empty()
                            ? error_text(outcome.status)
                            : outcome.message);
                    return;
                }
                state.session->set_connect_status(
                    "✓ " + std::to_string(outcome.model_count) + " models");
                if (outcome.persisted
                    && std::holds_alternative<SettingsModal>(
                        state.session->modal())) {
                    if (outcome.first_connection) {
                        state.session->set_modal(ModelPickerModal { });
                    }
                    state.session->bump_modal_serial();
                }
            });
        });
    }

} // namespace

void close_modal(ApplicationState& state)
{
    if (std::holds_alternative<PermissionPrompt>(state.session->modal())) {
        interrupt(state);
    }
    resolve_modal(state, std::monostate { });
}

void enqueue_user_modal(ApplicationState& state, ModalPayload payload)
{
    state.session->queue.enqueue(std::move(payload), ModalOrigin::USER);
    if (state.session->modal().index() == 0
        && (state.session->phase() == Session::Phase::IDLE
            || state.session->phase() == Session::Phase::CONNECTING
            || state.session->phase() == Session::Phase::STREAMING)) {
        present_front(state);
    }
}

std::future<ModalResult> request_modal(
    ApplicationState& state, ModalPayload payload)
{
    prefix_label(payload, state.agent_label);
    if (state.parent_routing) {
        return state.parent_routing(std::move(payload));
    }
    auto promise = std::make_shared<std::promise<ModalResult>>();
    auto future  = promise->get_future();
    state.session->queue.enqueue(
        std::move(payload), ModalOrigin::AGENT, std::move(promise));
    state.post([&state] { present_front(state); });
    return future;
}

void present_front(ApplicationState& state)
{
    if (state.session->modal().index() != 0) {
        return;
    }
    auto pending = state.session->queue.peek_front();
    if (!pending) {
        return;
    }
    state.session->present_modal(std::move(pending->payload));
    if (pending->origin == ModalOrigin::AGENT) {
        detail::notify_user(state, detail::AgentNotification::INPUT_REQUIRED);
    }
}

void resolve_modal(ApplicationState& state, ModalResult result)
{
    bool manual_skill                = false;
    bool manual_accepted             = false;
    const ModalPayload current_modal = state.session->modal();
    if (const auto* prompt = std::get_if<PermissionPrompt>(&current_modal);
        prompt != nullptr && prompt->id == "undo") {
        detail::resolve_pending_undo(state, *prompt, result);
    }
    if (const auto* prompt = std::get_if<PermissionPrompt>(&current_modal);
        prompt != nullptr && prompt->id == "manual-skill") {
        manual_skill        = true;
        const auto* verdict = std::get_if<ToolVerdict>(&result);
        manual_accepted
            = verdict != nullptr && verdict->decision != ToolDecision::REJECT;
        const std::optional<PendingSkillTurn> pending
            = state.session->pending_skill_turn();
        std::optional<ToolCallRequest> manual_authorization;
        if (manual_accepted) {
            const ToolCallRequest request
                = detail::authorized_skill_request(*prompt);
            const PermissionEvaluation evaluation
                = evaluate_permission(state, request, state.session->mode());
            manual_accepted
                = evaluation.decision.kind != PermissionDecision::Kind::REJECT
                && evaluation.request.args == request.args;
            if (manual_accepted) {
                manual_authorization = evaluation.request;
            }
            if (manual_accepted
                && verdict->decision == ToolDecision::ACCEPT_FOR_SESSION) {
                manual_accepted = !evaluation.session_grants.empty()
                    && state.permissions->install(evaluation.session_grants);
            }
        }
        if (manual_accepted && manual_authorization && pending
            && pending->next < pending->awaiting.size()) {
            manual_accepted = detail::load_skill(
                state, pending->awaiting[pending->next], *manual_authorization);
        }
    }
    if (auto* path = std::get_if<std::filesystem::path>(&result)) {
        switch_session(state, *path);
    }
    if (auto* connect = std::get_if<ConnectResult>(&result)) {
        begin_connect(state, *connect);
        return;
    }
    if (auto* choice = std::get_if<ModelChoice>(&result)) {
        state.providers->select_model(*choice);
    }
    if (auto* commit = std::get_if<CommitResult>(&result)) {
        commit_and_notify(state, std::move(commit->message), commit->push);
    }
    {
        auto entry = state.session->queue.try_pop();
        if (entry && entry->promise) {
            entry->promise->set_value(std::move(result));
        }
    }
    state.session->clear_modal();
    if (state.session->phase() == Session::Phase::AWAITING) {
        state.session->set_phase(Session::Phase::CONNECTING);
    }
    present_front(state);
    if (!manual_skill) {
        return;
    }
    if (!manual_accepted) {
        state.session->take_pending_skill_turn();
        state.session->set_error("Skill activation cancelled.");
        return;
    }
    detail::advance_pending_skill(state);
}

} // namespace imza
