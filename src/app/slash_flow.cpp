#include "flow_internal.h"

#include "app/slash_commands.h"
#include "common/util.h"
#include "permissions/permission_store.h"
#include "platform/config.h"
#include "turn/prompt_store.h"
#include "turn/turn_runner.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <utility>

namespace imza {
namespace {

    void start_make_skill_turn(ApplicationState& state, std::string description)
    {
        detail::begin_turn(state, Session::Mode::BUILD,
            "/make-skill " + std::string(trim(description)), { },
            "/make-skill " + description,
            Message { Message::Type::USER,
                state.prompts->make_skill() + description });
    }

} // namespace

void run_slash(ApplicationState& state, std::string_view command)
{
    if (state.is_sidechat) {
        run_slash(*state.parent_state, command);
        return;
    }
    std::string_view args;
    std::string_view base = command;
    if (const std::size_t space = command.find(' ');
        space != std::string_view::npos) {
        base = command.substr(0, space);
        args = trim(command.substr(space + 1));
    }
    const SlashCommand* found = find_command(base);
    if (found == nullptr) {
        std::string message = "Unknown command: " + std::string(base) + ".";
        if (const auto suggestion = suggest_command(base)) {
            message
                += " Did you mean " + std::string(suggestion->command->name);
            if (!suggestion->alias.empty()) {
                message += " (" + std::string(suggestion->alias) + ")";
            }
            message += "?";
        }
        state.session->set_error(std::move(message));
        return;
    }
    if (found->settings_tab) {
        enqueue_user_modal(
            state, detail::settings_modal_for(state, *found->settings_tab));
        return;
    }
    switch (found->action) {
    case SlashCommand::Action::EXIT: state.on_exit(); break;
    case SlashCommand::Action::NEW: detail::new_session(state); break;
    case SlashCommand::Action::CONNECT:
    case SlashCommand::Action::PREFERENCES:
    case SlashCommand::Action::MCP:
    case SlashCommand::Action::PERMISSIONS:
    case SlashCommand::Action::SKILLS:
    case SlashCommand::Action::SUBAGENTS: break;
    case SlashCommand::Action::MODEL:
        if (state.providers->connections().empty()) {
            state.session->set_error("No connections - run /connect first.");
            break;
        }
        enqueue_user_modal(state, ModelPickerModal { });
        break;
    case SlashCommand::Action::VARIANT: {
        const std::string effort = to_lower(args);
        if (!std::ranges::contains(REASONING_EFFORT_CHOICES, effort)) {
            state.session->set_error(
                "Usage: /variant <effort> - off|low|default|high");
            break;
        }
        state.providers->set_reasoning_effort(std::move(effort));
        break;
    }
    case SlashCommand::Action::SESSIONS:
        enqueue_user_modal(state, SessionsModal { });
        break;
    case SlashCommand::Action::COMPACT:
        if (state.session->has_pending_work()) {
            state.session->set_error(
                "Finish or interrupt pending work before compacting.");
            break;
        }
        if (!state.session->has_items()) {
            state.session->set_error("Nothing to compact.");
            break;
        }
        if (const auto selection = state.providers->active_selection();
            !selection.has_value()) {
            state.session->set_error(NO_MODEL_SELECTED);
            break;
        }
        compact_session(state,
            make_turn_settings(
                *state.providers->active_selection(), state.session->mode()));
        break;
    case SlashCommand::Action::COMMIT: open_commit_modal(state); break;
    case SlashCommand::Action::MAKE_SKILL:
        if (args.empty()) {
            state.session->set_error(
                "Usage: /make-skill <workflow description>");
            break;
        }
        if (args.size() > 2000) {
            args = args.substr(0, 2000);
        }
        start_make_skill_turn(state, std::string(args));
        break;
    case SlashCommand::Action::AUTO: {
        const std::string arg = to_lower(args);
        if (!arg.empty() && arg != "on" && arg != "off") {
            state.session->set_error("Usage: /auto on|off");
            break;
        }
        const bool on = arg.empty() ? !state.permissions->skip_permissions()
                                    : arg == "on";
        state.permissions->set_skip_permissions(on);
        break;
    }
    case SlashCommand::Action::CHDIR: {
        if (args.empty()) {
            state.session->set_error("Usage: /cd <directory>");
            break;
        }
        if (state.session->phase() != Session::Phase::IDLE) {
            state.session->enqueue_message(std::string(command));
            break;
        }
        const std::filesystem::path target
            = path_from_utf8(expand_user_path(args));
        std::error_code error;
        if (!std::filesystem::is_directory(target, error) || error) {
            state.session->set_error("Not a directory: " + std::string(args));
            break;
        }
        switch (detail::change_directory(state, target)) {
        case Environment::ChdirResult::FAILED:
            state.session->set_error("Cannot change to: " + std::string(args));
            break;
        case Environment::ChdirResult::UNCHANGED: break;
        case Environment::ChdirResult::CHANGED: {
            const auto workspace = state.environment->workspace();
            state.session->append_notice("Working directory changed to "
                + (workspace ? workspace->working_directory.string()
                             : std::string(args)));
            break;
        }
        }
        break;
    }
    case SlashCommand::Action::UNDO: undo_last(state); break;
    case SlashCommand::Action::USAGE:
        enqueue_user_modal(state, UsageModal { });
        break;
    case SlashCommand::Action::CHANGELOG: {
        const std::optional<std::string> changelog = read_changelog();
        if (!changelog) {
            state.session->set_error("Changelog file not found.");
            break;
        }
        enqueue_user_modal(state,
            ViewerModal { .title = "Changelog",
                .content         = *changelog,
                .lang            = "md",
                .line_numbers    = false });
        break;
    }
    }
}

} // namespace imza
