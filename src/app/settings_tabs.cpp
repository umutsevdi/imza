#include "app/settings_tabs.h"

#include <array>

namespace imza {

namespace {

    constexpr std::array<std::string_view, 2> PREFERENCES_ALIASES { "prefs",
        "settings" };
    constexpr std::array<std::string_view, 3> CONNECT_ALIASES { "login", "auth",
        "connections" };
    constexpr std::array<std::string_view, 1> SUBAGENTS_ALIASES { "agents" };

} // namespace

std::span<const SettingsTabSpec> settings_tab_specs()
{
    static const std::array<SettingsTabSpec, SETTINGS_TAB_COUNT> specs { {
        { "Preferences",
            { "/preferences",
                "update checks, session retention, web access and instruction "
                "files",
                SlashCommand::Action::PREFERENCES, false, PREFERENCES_ALIASES,
                { }, SettingsTabId::PREFERENCES } },
        { "Permissions",
            { "/permissions", "manage persistent permission grants",
                SlashCommand::Action::PERMISSIONS, false, { }, { },
                SettingsTabId::PERMISSIONS } },
        { "Connections",
            { "/connect", "manage provider connections",
                SlashCommand::Action::CONNECT, false, CONNECT_ALIASES, { },
                SettingsTabId::CONNECTIONS } },
        { "MCP",
            { "/mcp", "manage MCP servers", SlashCommand::Action::MCP, false,
                { }, { }, SettingsTabId::MCP } },
        { "Skills",
            { "/skills", "manage or browse skills",
                SlashCommand::Action::SKILLS, false, { }, { },
                SettingsTabId::SKILLS } },
        { "Subagents",
            { "/subagents", "configure subagent models",
                SlashCommand::Action::SUBAGENTS, false, SUBAGENTS_ALIASES, { },
                SettingsTabId::SUBAGENTS } },
    } };
    return specs;
}

} // namespace imza
