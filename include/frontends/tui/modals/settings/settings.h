#pragma once

#include <ftxui/component/component_base.hpp>

#include <functional>
#include <initializer_list>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "app/application_state.h"
#include "app/slash_commands.h"
#include "frontends/tui/modals/settings/row_list.h"

namespace imza {

enum class EscapeResult { HANDLED, DECLINED };

struct RowTabChrome {
    RowList* rows      = nullptr;
    PickerList* picker = nullptr;
    std::string_view default_hint;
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

// Returns the member slot whose Component currently holds focus, so a form
// rebuild can re-focus the replacement written into that same slot.
inline ftxui::Component* focused_slot(
    std::initializer_list<ftxui::Component*> slots)
{
    for (ftxui::Component* slot : slots) {
        if (slot != nullptr && *slot != nullptr && (*slot)->Focused()) {
            return slot;
        }
    }
    return nullptr;
}

class SettingsTabComponent : public ftxui::ComponentBase {
public:
    virtual std::string hint()          = 0;
    virtual EscapeResult on_escape()    = 0;
};

using SettingsTabPtr = std::shared_ptr<SettingsTabComponent>;

struct SettingsTab {
    SettingsTabSpec spec;
    std::function<SettingsTabPtr(std::shared_ptr<ApplicationState>)> make;
};

std::span<const SettingsTab> settings_tabs();

ftxui::Component make_settings(std::shared_ptr<ApplicationState> state);

SettingsTabPtr make_preferences_tab(std::shared_ptr<ApplicationState> state);
SettingsTabPtr make_permissions_tab(std::shared_ptr<ApplicationState> state);
SettingsTabPtr make_connections_tab(std::shared_ptr<ApplicationState> state);
SettingsTabPtr make_mcp_tab(std::shared_ptr<ApplicationState> state);
SettingsTabPtr make_skills_tab(std::shared_ptr<ApplicationState> state);
SettingsTabPtr make_subagents_tab(std::shared_ptr<ApplicationState> state);

} // namespace imza
