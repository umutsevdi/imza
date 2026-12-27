#include "frontends/tui/modals/settings/settings.h"

#include "app/flows.h"
#include "common/modal.h"
#include "frontends/tui/ui.h"

#include <ftxui/component/component.hpp>
#include <ftxui/component/component_base.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>

#include <array>
#include <memory>
#include <string>
#include <vector>

namespace imza {

namespace {

    using namespace ftxui;

    class SettingsView : public ComponentBase {
    public:
        explicit SettingsView(std::shared_ptr<ApplicationState> state)
            : _state(std::move(state))
            , _session(_state->session)
        {
            const auto tabs = settings_tabs();
            _tab_names.reserve(tabs.size());
            for (const SettingsTab& tab : tabs) {
                _tab_names.emplace_back(tab.spec.title);
            }
            _bodies.resize(tabs.size());
            _tabs   = make_tab_bar(&_tab_names, &_tab,
                [this] { _switch_to(static_cast<std::size_t>(_tab)); });
            _active = _initial_tab();
            _tab    = static_cast<int>(_active);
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
            rows.push_back(hint_bar(_ensure_tab(_active)->hint()));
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
                if (_ensure_tab(_active)->on_escape()
                    == EscapeResult::HANDLED) {
                    return true;
                }
                imza::close_modal(*_state);
                return true;
            }
            // Tab bar takes first refusal on mouse clicks before body swallows them.
            if (event.is_mouse() && _tabs->OnEvent(event)) {
                return true;
            }
            return _body->OnEvent(event);
        }

    private:
        SettingsTabPtr& _ensure_tab(std::size_t index)
        {
            if (_bodies[index] == nullptr) {
                _bodies[index] = settings_tabs()[index].make(_state);
            }
            return _bodies[index];
        }

        std::size_t _initial_tab() const
        {
            if (const auto* modal
                = std::get_if<SettingsModal>(_session->modal_handle().get())) {
                return static_cast<std::size_t>(modal->tab);
            }
            return 0;
        }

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
            auto& tab = _ensure_tab(_active);
            _body->DetachAllChildren();
            _body->Add(tab);
            tab->TakeFocus();
        }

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
        std::vector<SettingsTabPtr> _bodies;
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
            = std::function<SettingsTabPtr(std::shared_ptr<ApplicationState>)>;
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
