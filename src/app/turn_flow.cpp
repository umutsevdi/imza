#include "flow_internal.h"

#include "common/util.h"
#include "permissions/evaluator.h"
#include "permissions/permission_store.h"
#include "platform/credential_subsystem.h"
#include "turn/delegation.h"
#include "turn/prompt_store.h"
#include "turn/turn_runner.h"
#include "workspace/skills.h"

#include <chrono>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace imza {
namespace {

    ToolCallRequest skill_request(const Skill& skill)
    {
        SkillToolArgs args;
        args.name = skill.name;
        args.scope
            = skill.scope == Skill::Scope::PROJECT ? "project" : "global";
        return { "load_skill", json_dump(args), "Load skill " + skill.name,
            "manual-skill" };
    }

    void submit_with_skills(ApplicationState& state, std::string text,
        std::vector<Attachment> attachments)
    {
        const std::vector<Skill> catalog = state.environment->skills();
        std::vector<Skill> awaiting;
        for (const Skill& skill : mentioned_skills(catalog, text)) {
            const PermissionEvaluation evaluation = evaluate_permission(
                state, skill_request(skill), state.session->mode());
            if (evaluation.decision.kind == PermissionDecision::Kind::ACCEPT
                || state.permissions->skip_permissions()) {
                if (!detail::load_skill(state, skill, evaluation.request)) {
                    return;
                }
                continue;
            }
            if ((state.runtime_flags & RuntimeFlag::ATTENDED)
                == RuntimeFlag::NONE) {
                state.session->set_error(
                    "Skill permission is unavailable in unattended mode.");
                return;
            }
            awaiting.push_back(skill);
        }
        if (awaiting.empty()) {
            detail::start_turn(state, std::move(text), std::move(attachments));
            return;
        }
        const Skill first = awaiting.front();
        state.session->set_pending_skill_turn(PendingSkillTurn {
            std::move(text), std::move(attachments), std::move(awaiting), 0 });
        const PermissionEvaluation evaluation = evaluate_permission(
            state, skill_request(first), state.session->mode());
        if (evaluation.prompt) {
            enqueue_user_modal(state, *evaluation.prompt);
            return;
        }
        detail::advance_pending_skill(state);
    }

} // namespace

namespace detail {

    void notify_user(ApplicationState& state, AgentNotification notification,
        std::optional<std::string> message)
    {
        if (!state.agent_label.empty()
            || (state.runtime_flags & RuntimeFlag::ATTENDED)
                == RuntimeFlag::NONE
            || !state.notifications) {
            return;
        }
        if (message.has_value()) {
            state.notifications->alert(std::move(*message));
            return;
        }
        state.notifications->alert(
            notification == AgentNotification::TURN_FINISHED
                ? "Imza finished"
                : "Imza needs your attention");
    }

    bool load_skill(ApplicationState& state, const Skill& skill,
        const ToolCallRequest& authorized)
    {
        if (!authorized_skill_path(skill, authorized)) {
            state.session->set_error(
                "Skill permission target changed before activation.");
            return false;
        }
        std::string error;
        if (!state.session->load_skill(skill, error)) {
            state.session->set_error(std::move(error));
            return false;
        }
        return true;
    }

    ToolCallRequest authorized_skill_request(const PermissionPrompt& prompt)
    {
        const auto& details = std::get<SkillRequest>(prompt.request);
        SkillToolArgs args;
        args.name  = details.name;
        args.scope = details.scope;
        args.path  = details.path;
        return { "load_skill", json_dump(args), prompt.description, prompt.id };
    }

    void begin_turn(ApplicationState& state, Session::Mode mode,
        std::string text, std::vector<Attachment> attachments,
        std::string title, std::optional<Message> extra)
    {
        const std::optional<ProviderSelection> selection
            = state.providers->active_selection();
        if (!selection.has_value()) {
            state.session->set_error(NO_MODEL_SELECTED);
            return;
        }
        if (mode != state.session->mode()) {
            state.session->set_mode(mode);
        }
        if (!state.environment->ready()) {
            state.session->enqueue_message(
                std::move(text), std::move(attachments));
            return;
        }
        if (!state.credentials->wait_ready(std::chrono::seconds { 10 })) {
            state.session->set_error(
                "Credentials are still loading; try again in a moment.");
            return;
        }
        const TurnSettings settings = make_turn_settings(*selection, mode);
        const bool generate_title   = state.session->claim_title_generation();
        state.session->clear_interrupt();
        state.session->begin_send(std::move(text), std::move(attachments));
        std::optional<std::string> submission
            = state.session->plan_submission_for_build();
        std::vector<Message> history = state.session->build_history(
            stable_system_prompt(*state.prompts, *state.environment,
                *state.providers, state.mcp.get(), *state.session),
            settings.route.dialect);
        if (submission) {
            history.push_back({ Message::Type::USER, std::move(*submission) });
        }
        if (extra) {
            history.push_back(std::move(*extra));
        }
        state.runner->spawn(std::move(history), std::move(settings));
        if (generate_title && state.subagents != nullptr
            && !state.runner->has_stream_override()) {
            const auto title_selection
                = state.providers->subagent_selection(SubagentRole::BASIC);
            const ProviderSelection& selected
                = title_selection ? *title_selection : *selection;
            state.delegation->spawn_title(std::move(title),
                make_turn_settings(selected, state.session->mode()));
        }
    }

    void start_turn(ApplicationState& state, std::string text,
        std::vector<Attachment> attachments)
    {
        begin_turn(state, state.session->mode(), text, std::move(attachments),
            text, std::nullopt);
    }

    void advance_pending_skill(ApplicationState& state)
    {
        const std::optional<PendingSkillTurn> pending
            = state.session->advance_pending_skill_turn();
        if (!pending) {
            return;
        }
        if (pending->next < pending->awaiting.size()) {
            const Skill& skill = pending->awaiting[pending->next];
            const PermissionEvaluation evaluation = evaluate_permission(
                state, skill_request(skill), state.session->mode());
            if (evaluation.prompt) {
                enqueue_user_modal(state, *evaluation.prompt);
                return;
            }
            advance_pending_skill(state);
            return;
        }
        std::optional<PendingSkillTurn> turn
            = state.session->take_pending_skill_turn();
        start_turn(state, std::move(turn->text), std::move(turn->attachments));
    }

} // namespace detail

void submit(ApplicationState& state, std::string text,
    std::vector<Attachment> attachments)
{
    std::string_view t = trim(text);
    if (t.empty()) {
        return;
    }
    if (t[0] == '/') {
        const std::size_t space = t.find(' ');
        const std::string name(t.substr(
            1, space == std::string_view::npos ? t.size() - 1 : space - 1));
        for (const Skill& skill : state.environment->skills()) {
            if (skill.name == name) {
                text = "$" + name
                    + std::string(space == std::string_view::npos
                            ? ""
                            : " " + std::string(t.substr(space + 1)));
                t = trim(text);
                break;
            }
        }
        if (t[0] == '/') {
            run_slash(state, t);
            return;
        }
    }
    if (state.is_sidechat && state.session->phase() == Session::Phase::IDLE) {
        ensure_sidechat_seeded(state);
    }
    if (state.session->phase() == Session::Phase::IDLE) {
        submit_with_skills(state, std::string(t), std::move(attachments));
    } else {
        state.session->enqueue_message(std::string(t), std::move(attachments));
    }
}

void drain_queued(ApplicationState& state)
{
    std::optional<QueuedMessage> next = state.session->pop_queued();
    if (!next.has_value()) {
        return;
    }
    submit(state, std::move(next->text), std::move(next->attachments));
}

void on_turn_finished(ApplicationState& state, std::string error)
{
    const bool failed = !error.empty();
    const bool ended  = state.session->finish_session(std::move(error));
    if (!ended) {
        return;
    }
    if (failed && state.notifications) {
        state.notifications->publish(true, state.session->error());
    }
    detail::notify_user(state, detail::AgentNotification::TURN_FINISHED);
    present_front(state);
    drain_queued(state);
}

void compact_session(ApplicationState& state, TurnSettings settings)
{
    if (state.runner->compaction_active()) {
        state.session->set_error("Compaction already in progress.");
        return;
    }
    state.session->clear_interrupt();
    state.runner->spawn_compaction(std::move(settings));
}

void interrupt(ApplicationState& state)
{
    if (state.session->phase() != Session::Phase::IDLE) {
        state.session->request_interrupt();
    }
}

PermissionContext permission_context_for(
    ApplicationState& state, Session::Mode mode)
{
    std::vector<std::string> denied_domains;
    if (state.config) {
        denied_domains = state.config->snapshot()->deny.domains;
    }
    return make_permission_context(*state.environment, *state.permissions, mode,
        state.session->loaded_skill_directories(), state.mcp.get(),
        state.max_subagents, state.web_access, std::move(denied_domains));
}

PermissionEvaluation evaluate_permission(
    ApplicationState& state, const ToolCallRequest& request, Session::Mode mode)
{
    return evaluate_tool_request(request, permission_context_for(state, mode),
        state.providers->config(), state.environment->skills(), *state.session);
}

} // namespace imza
