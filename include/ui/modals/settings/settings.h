#pragma once

#include <ftxui/component/component_base.hpp>

#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "app/application_state.h"
#include "app/slash_commands.h"
#include "app/slash_commands.h"
#include "ui/modals/settings/row_list.h"

namespace imza {

enum class EscapeResult { HANDLED, DECLINED };

// The hint line and Escape handling shared by the tabs that own a row
// list and an optional picker overlay. Escape backs out one layer at a
// time: the picker, then a pending confirm, then (DECLINED) the host
// closes the modal.
struct RowTabChrome {
    RowList* rows      = nullptr;
    PickerList* picker = nullptr;
    std::string_view default_hint;
    // Called after a pending confirm is cancelled, so the host redraws.
    std::function<void()> refresh;

    std::string hint() const
    {
        if (rows != nullptr && rows->confirming()) {
            return "y confirm · n cancel";
        }
        if (picker != nullptr && picker->open) {
            return "↑↓ pick · Enter select · Esc close";
        }
        return std::string(default_hint);
    }

    EscapeResult on_escape()
    {
        if (picker != nullptr && picker->open) {
            picker->close();
            return EscapeResult::HANDLED;
        }
        if (rows != nullptr && rows->clear_confirms()) {
            if (refresh) {
                refresh();
            }
            return EscapeResult::HANDLED;
        }
        return EscapeResult::DECLINED;
    }
};

// A tab body plus the host's two questions to it: the hint line and
// whether Escape was consumed.
struct SettingsTabBody {
    ftxui::Component component;
    std::function<std::string()> hint;
    std::function<EscapeResult()> on_escape;
};

// One tab of the Settings modal: the metadata shared with the command
// table, and the factory that builds the body.
struct SettingsTab {
    SettingsTabSpec spec;
    std::function<SettingsTabBody(std::shared_ptr<ApplicationState>)> make;
};

// The tabs, in tab-bar order.
std::span<const SettingsTab> settings_tabs();

ftxui::Component make_settings(std::shared_ptr<ApplicationState> state);

// Tab bodies: a component rendered inside the modal frame; none renders
// a header, a hint bar or handles Tab.
SettingsTabBody make_preferences_tab(std::shared_ptr<ApplicationState> state);
SettingsTabBody make_permissions_tab(std::shared_ptr<ApplicationState> state);
SettingsTabBody make_connections_tab(std::shared_ptr<ApplicationState> state);
SettingsTabBody make_mcp_tab(std::shared_ptr<ApplicationState> state);
SettingsTabBody make_skills_tab(std::shared_ptr<ApplicationState> state);
SettingsTabBody make_subagents_tab(std::shared_ptr<ApplicationState> state);

} // namespace imza
