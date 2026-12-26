#pragma once

#include <span>

#include "app/slash_commands.h"

namespace imza {

// One Settings tab's command metadata: the tab bar label and the slash
// command that opens Settings on it. Kept in the execution layer so the
// command table and the UI tab bar read the same list without the command
// table depending on the UI.
struct SettingsTabSpec {
    std::string_view title;
    SlashCommand command;
};

// The tabs, in tab-bar order.
inline constexpr std::size_t SETTINGS_TAB_COUNT = 6;
std::span<const SettingsTabSpec> settings_tab_specs();

} // namespace imza
