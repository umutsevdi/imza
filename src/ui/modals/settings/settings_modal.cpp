#include "ui/modals/settings/settings.h"

#include "app/flows.h"
#include "common/modal.h"
#include "ui/ui.h"

#include <ftxui/component/component.hpp>
#include <ftxui/component/component_base.hpp>
#include <ftxui/component/component_options.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>

#include <array>
#include <memory>
#include <string>
#include <vector>

namespace imza {

namespace {

    using namespace ftxui;

    // The Settings modal: one tab per configuration area. The tab bodies
    // are built once and kept for the modal's lifetime, so a half-typed
    // search or an open confirm survives a tab switch.
    class SettingsView : public ComponentBase {
    public:
        explicit SettingsView(std::shared_ptr<ApplicationState> state)
            : _state(std::move(state))
            , _session(_state->session)
        {
            for (const SettingsTab& tab : settings_tabs()) {
                _tab_names.emplace_back(tab.spec.title);
                _bodies.push_back(tab.make(_state));
            }
            // The tab bar is rendered directly, so it has no parent to
            // decide focus and would otherwise always report focused.
            // Style it without the inverted focus state; the animated
            // underline is unaffected.
            MenuOption tab_option = MenuOption::HorizontalAnimated();
            tab_option.entries_option.transform = [](const EntryState& s) {
                Element e = text(s.label);
                return s.active ? e | bold : e | dim;
            };
            tab_option.on_change = [this] { _switch_to(_tab); };
            _tabs   = Menu(&_tab_names, &_tab, std::move(tab_option));
            _active = _initial_tab();
            _tab    = static_cast<int>(_active);
            // Both are children so the tab menu only reports focused when
            // it is the active child; a detached menu would always be
            // focused and steal the terminal cursor from the tab body.
            Add(_body = Container::Vertical({ }));
            Add(_tabs);
            _attach();
        }

        Element OnRender() override
        {
            _sync_from_payload();
            Elements rows = modal_header("Settings");
            rows.push_back(_tabs->Render());
            rows.push_back(separatorEmpty());
            rows.push_back(_body->Render() | yflex);
            rows.push_back(separatorEmpty());
            rows.push_back(hint_bar(_bodies[_active].hint()));
            return vbox(std::move(rows)) | xflex;
        }

        bool OnEvent(Event event) override
        {
            if (event == Event::Tab || event == Event::TabReverse) {
                const std::size_t count = settings_tabs().size();
                const std::size_t step  = event == Event::Tab ? 1 : count - 1;
                _switch_to((_active + step) % count);
                return true;
            }
            if (event == Event::Escape) {
                if (_bodies[_active].on_escape() == EscapeResult::HANDLED) {
                    return true;
                }
                imza::close_modal(*_state);
                return true;
            }
            // The tab bar gets first refusal on mouse events, so a click on
            // a tab label reaches it before the body swallows the press.
            if (event.is_mouse() && _tabs->OnEvent(event)) {
                return true;
            }
            return _body->OnEvent(event);
        }

    private:
        std::size_t _initial_tab() const
        {
            if (const auto* modal
                = std::get_if<SettingsModal>(_session->modal_handle().get())) {
                return static_cast<std::size_t>(modal->tab);
            }
            return 0;
        }

        // Another section may re-open Settings on a different tab while it
        // is up (set_modal with a new SettingsModal); follow it.
        void _sync_from_payload()
        {
            const auto* modal
                = std::get_if<SettingsModal>(_session->modal_handle().get());
            if (modal && static_cast<std::size_t>(modal->tab) != _active) {
                _activate(static_cast<std::size_t>(modal->tab));
            }
        }

        void _switch_to(std::size_t index)
        {
            if (index == _active) {
                return;
            }
            _activate(index);
            _write_back();
        }

        void _activate(std::size_t index)
        {
            _active = index;
            _tab    = static_cast<int>(index);
            _attach();
        }

        void _attach()
        {
            _body->DetachAllChildren();
            _body->Add(_bodies[_active].component);
            _bodies[_active].component->TakeFocus();
        }

        // The payload stays the source of truth for which tab is showing.
        void _write_back()
        {
            SettingsModal modal
                = std::get<SettingsModal>(*_session->modal_handle());
            modal.tab = static_cast<SettingsTabId>(_active);
            _session->set_modal(std::move(modal));
        }

        std::shared_ptr<ApplicationState> _state;
        std::shared_ptr<Session> _session;

        std::vector<std::string> _tab_names;
        Component _tabs;
        int _tab            = 0;
        std::size_t _active = 0;
        std::vector<SettingsTabBody> _bodies;
        Component _body;
    };

} // namespace

ftxui::Component make_settings(std::shared_ptr<ApplicationState> state)
{
    return ftxui::Make<SettingsView>(std::move(state));
}

std::span<const SettingsTab> settings_tabs()
{
    static const std::array<SettingsTab, SETTINGS_TAB_COUNT> tabs = [] {
        using Factory
            = std::function<SettingsTabBody(std::shared_ptr<ApplicationState>)>;
        const auto factory_for = [](SettingsTabId id) -> Factory {
            switch (id) {
            case SettingsTabId::PREFERENCES: return make_preferences_tab;
            case SettingsTabId::PERMISSIONS: return make_permissions_tab;
            case SettingsTabId::CONNECTIONS: return make_connections_tab;
            case SettingsTabId::MCP: return make_mcp_tab;
            case SettingsTabId::SKILLS: return make_skills_tab;
            case SettingsTabId::SUBAGENTS: return make_subagents_tab;
            }
            return { };
        };
        const std::span<const SettingsTabSpec> specs = settings_tab_specs();
        std::array<SettingsTab, SETTINGS_TAB_COUNT> out { };
        for (std::size_t i = 0; i < specs.size(); ++i) {
            out[i] = { specs[i], factory_for(*specs[i].command.settings_tab) };
        }
        return out;
    }();
    return tabs;
}

} // namespace imza
