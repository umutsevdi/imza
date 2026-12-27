#pragma once

#include "app/flows.h"
#include "workspace/environment.h"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace imza::detail {

enum class AgentNotification {
    TURN_FINISHED,
    INPUT_REQUIRED,
    REVIEW_PASS_FINISHED
};

void notify_user(ApplicationState& state, AgentNotification notification,
    std::optional<std::string> message = std::nullopt);

Environment::ChdirResult change_directory(
    ApplicationState& state, const std::filesystem::path& directory);

void begin_turn(ApplicationState& state, Session::Mode mode, std::string text,
    std::vector<Attachment> attachments, std::string title,
    std::optional<Message> extra);

void start_turn(ApplicationState& state, std::string text,
    std::vector<Attachment> attachments);

bool load_skill(ApplicationState& state, const Skill& skill,
    const ToolCallRequest& authorized);

ToolCallRequest authorized_skill_request(const PermissionPrompt& prompt);

void advance_pending_skill(ApplicationState& state);

void resolve_pending_undo(ApplicationState& state,
    const PermissionPrompt& prompt, const ModalResult& result);

void new_session(ApplicationState& state);

SettingsModal settings_modal_for(
    const ApplicationState& state, SettingsTabId tab);

} // namespace imza::detail
