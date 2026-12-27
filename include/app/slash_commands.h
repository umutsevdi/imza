#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/modal.h"
#include "common/types.h"

namespace imza {

struct SlashCommand {
    enum class Action {
        EXIT,
        NEW,
        CHANGELOG,
        CONNECT,
        PREFERENCES,
        MODEL,
        VARIANT,
        SUBAGENTS,
        SESSIONS,
        SKILLS,
        MCP,
        COMPACT,
        MAKE_SKILL,
        AUTO,
        PERMISSIONS,
        CHDIR,
        UNDO,
        USAGE,
        COMMIT
    };

    std::string_view name;
    std::string_view desc;
    Action action = Action::EXIT;
    // Argument-taking commands complete without submitting, so the user
    // can type the argument; the rest execute on the same Enter.
    bool takes_argument = false;
    // Other harnesses' names for this action, without the leading slash.
    // Aliases never shadow a canonical name; `find_command` resolves the
    // canonical name first.
    std::span<const std::string_view> aliases = { };
    // Closed argument vocabulary, offered by the autocomplete popup after
    // the command and a space; empty when the argument is free-form.
    std::span<const std::string_view> argument_choices { };
    // The Settings tab this command opens; nullopt for every other command.
    std::optional<SettingsTabId> settings_tab = std::nullopt;
};

// One autocomplete hit: the command to run and the alias that matched it,
// empty when the canonical name did.
struct CommandMatch {
    const SlashCommand* command = nullptr;
    std::string_view alias;
};

std::span<const SlashCommand> slash_commands();
const SlashCommand* find_command(std::string_view name);

// Ranked suggestions for a partially typed command (with or without the
// leading slash): canonical-name prefixes first, then alias prefixes, then
// subsequences of either. Order is stable within a tier.
std::vector<CommandMatch> match_commands(std::string_view query);

// Closest command name or alias to a mistyped one, when it is close enough
// to be worth suggesting.
std::optional<CommandMatch> suggest_command(std::string_view query);

// One Settings tab's command metadata: the tab bar label and the slash
// command that opens Settings on it.
struct SettingsTabSpec {
    std::string_view title;
    SlashCommand command;
};

// The tabs, in tab-bar order.
inline constexpr std::size_t SETTINGS_TAB_COUNT = 6;
std::span<const SettingsTabSpec> settings_tab_specs();

} // namespace imza
