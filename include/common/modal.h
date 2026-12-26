#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "common/permission_request.h"
#include "common/tool_call.h"
#include "common/types.h"

namespace imza {

struct QuestionCard {
    std::string prompt;
    std::vector<std::string> options;
    bool multi     = false;
    bool free_text = false;
};

using QuestionForm = std::vector<QuestionCard>;

struct QuestionAnswer {
    std::vector<std::string> selected;
    std::string free_text;
    std::string prompt;
};

struct ModalAnswer {
    std::vector<QuestionAnswer> cards;
};

struct ConnectResult {
    std::string id;
    std::string endpoint;
    std::string api_key;
    std::string label;
    bool persist = true;
    std::string refresh_token;
    std::int64_t expires_at = 0;
    std::string account_id;
};

struct ModelChoice {
    std::string connection_id;
    std::string model_id;
};

struct SkillPolicyChange {
    std::string name;
    std::string project_root;
    SkillPolicy policy = SkillPolicy::ASK;
};

struct SkillPolicyChanges {
    std::vector<SkillPolicyChange> entries;
};

struct ViewerModal {
    std::string title;
    std::string content;
    std::string lang;
    std::size_t start_line = 1;
    bool line_numbers      = true;
    std::string metadata;
    // When set, renders the side-by-side diff view instead of the text.
    std::optional<DiffView> diff;
    // Slug for the exported filename; falls back to the title when empty.
    std::string save_name;
};

struct SessionsModal { };

// Commit dialog opened from the Changed files widget or /commit; the view
// owns the draft message and its own error line.
struct CommitModal { };

// The one settings surface: a tab per configuration area, opened on
// `tab`. `on(tab)` is the single way other code reaches a settings tab.
enum class SettingsTabId {
    PREFERENCES,
    PERMISSIONS,
    CONNECTIONS,
    MCP,
    SKILLS,
    SUBAGENTS
};

// What the Skills tab lists when it opens; the view refreshes it from
// the live catalogue afterwards.
struct SkillsEntry {
    std::string name;
    std::string description;
    std::string project_root;
    SkillPolicy policy = SkillPolicy::ASK;
    // Shipped with the application: no policy chip, not removable.
    bool bundled = false;

    bool operator==(const SkillsEntry&) const = default;
};

struct SettingsModal {
    SettingsTabId tab = SettingsTabId::PREFERENCES;
    std::vector<SkillsEntry> skills;

    static SettingsModal on(SettingsTabId id)
    {
        return SettingsModal { id, { } };
    }
};

// The quick model chooser behind /model.
struct ModelPickerModal { };

// First-launch import from another tool. The sources are what detection
// found; the view re-parses the chosen one at commit time, so the payload
// carries no file state.
struct MigrateModal {
    struct Source {
        std::string id;
        std::string label;
    };
    std::vector<Source> sources;
};

struct UsageModal { };

using ModalPayload = std::variant<std::monostate, ViewerModal, PermissionPrompt,
    QuestionForm, SessionsModal, UsageModal, CommitModal, MigrateModal,
    SettingsModal, ModelPickerModal>;

struct CommitResult {
    std::string message;
    // False: commit only. True: push after the commit succeeds.
    bool push = false;
};

using ModalResult = std::variant<std::monostate, ToolVerdict, ModalAnswer,
    ConnectResult, ModelChoice, std::filesystem::path, CommitResult>;

} // namespace imza
