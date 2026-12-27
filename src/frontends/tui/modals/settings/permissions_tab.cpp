#include "frontends/tui/modals/settings/row_list.h"
#include "frontends/tui/modals/settings/settings.h"

#include "app/flows.h"
#include "frontends/tui/ui.h"

#include <ftxui/component/component.hpp>
#include <ftxui/component/component_base.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>

#include <algorithm>
#include <array>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace imza {
namespace {

    using namespace ftxui;

    constexpr int FORM_LABEL = 9;
    constexpr int COL_GRANT  = 34;
    constexpr int COL_KIND   = 15;

    std::string command_label(const ShellCommandGrant& command)
    {
        return command.subcommand ? command.program + " " + *command.subcommand
                                  : command.program;
    }

    class PermissionsTab : public SettingsTabComponent {
    public:
        explicit PermissionsTab(std::shared_ptr<ApplicationState> state)
            : _state(std::move(state))
        {
            static constexpr std::array<const char*, 3> placeholders {
                "path, e.g. ~/shared-assets or docs",
                "command, e.g. git push",
                "domain or host:port, e.g. *.docs.rs or localhost:3000",
            };
            for (std::size_t s = 0; s < _sections.size(); ++s) {
                Section& sec = _sections[s];
                sec.input    = make_input(field_option(
                    &sec.buf, &sec.cursor, placeholders[s],
                    [this, s] { _sections[s].error.clear(); },
                    [this, s] { _add(s); }));
                sec.add_button = action_button("Add", [this, s] { _add(s); });
                sec.rows.set_add_input(sec.input);
                sec.rows.set_changed([this, s] {
                    _rebuild();
                    _sections[s].rows.refocus();
                });
            }
            Add(_content = Container::Vertical({ }));
            _refresh_entries();
            _rebuild();
            _sections[0].rows.refocus();
        }

        Element OnRender() override
        {
            _refresh_entries();
            static constexpr std::array<
                std::tuple<const char*, const char*, const char*>, 3>
                meta { {
                    { "Allow Directory",
                        "  granted at every start, saved to the config",
                        "Path" },
                    { "Allow Command",
                        "  program, or program plus one subcommand",
                        "Command" },
                    { "Allow Domain",
                        "  host, *.domain, or host:port for web access",
                        "Domain" },
                } };
            Elements rows;
            for (std::size_t s = 0; s < _sections.size(); ++s) {
                if (s > 0) {
                    rows.push_back(separator() | color(PANEL_BORDER));
                }
                const auto& [title, note, label] = meta[s];
                rows.push_back(_render_section(s, title, note, label));
            }
            return vbox(std::move(rows));
        }

        std::string hint() override
        {
            const bool confirming = std::ranges::any_of(
                _sections, [](const Section& s) { return s.rows.confirming(); });
            return confirming ? "y confirm · n cancel"
                              : "↑↓ rows/add form · DEL remove · Enter add";
        }

        EscapeResult on_escape() override
        {
            bool cleared = false;
            for (Section& s : _sections) {
                cleared |= s.rows.clear_confirms();
            }
            if (cleared) {
                _rebuild();
                return EscapeResult::HANDLED;
            }
            return EscapeResult::DECLINED;
        }

        bool OnEvent(Event event) override
        {
            for (Section& s : _sections) {
                if (s.rows.handle_confirm_key(event)) {
                    return true;
                }
            }
            const auto [sec_idx, in_form] = _focus();
            Section& sec                  = _sections[sec_idx];
            if (!in_form) {
                sec.rows.sync_row_focus();
                if (event == Event::ArrowUp && sec_idx > 0
                    && sec.rows.selected() == 0) {
                    _focus_form(sec_idx - 1);
                    return true;
                }
            } else {
                sec.rows.cursor().in_add = true;
                if (event == Event::ArrowUp && sec_idx > 0
                    && _count(sec_idx) == 0) {
                    _focus_form(sec_idx - 1);
                    return true;
                }
                if (event == Event::ArrowDown
                    && sec_idx + 1 < _sections.size()) {
                    _count(sec_idx + 1) == 0 ? _focus_form(sec_idx + 1)
                                             : _focus_row(sec_idx + 1, 0);
                    return true;
                }
            }
            if (sec.rows.handle_navigation(event)) {
                return true;
            }
            if (event == Event::Delete && !in_form
                && sec.rows.selected() >= 0) {
                sec.rows.arm(sec.rows.selected());
                return true;
            }
            return ComponentBase::OnEvent(event);
        }

    private:
        struct Section {
            RowList rows;
            Component container;
            Component input;
            Component add_button;
            std::string buf;
            std::string error;
            int cursor = 0;
        };

        std::size_t _count(std::size_t s) const
        {
            return s == 0 ? _dirs.size()
                : s == 1  ? _commands.size()
                          : _domains.size();
        }

        std::pair<std::size_t, bool> _focus() const
        {
            for (std::size_t s = 0; s < _sections.size(); ++s) {
                if (_sections[s].container && _sections[s].container->Focused()) {
                    return { s, false };
                }
                if (_sections[s].input->Focused()
                    || _sections[s].add_button->Focused()) {
                    return { s, true };
                }
            }
            return { 0, _sections[0].rows.in_add() };
        }

        void _focus_form(std::size_t s)
        {
            _sections[s].rows.cursor().in_add = true;
            _sections[s].rows.refocus();
        }

        void _focus_row(std::size_t s, int index)
        {
            _sections[s].rows.cursor().in_add   = false;
            _sections[s].rows.cursor().selected = index;
            _sections[s].rows.refocus();
        }

        void _refresh_entries()
        {
            const auto snap = _state->config->snapshot();
            if (snap->allow.directories == _dirs
                && snap->allow.commands == _commands
                && snap->allow.domains == _domains) {
                return;
            }
            _dirs     = snap->allow.directories;
            _commands = snap->allow.commands;
            _domains  = snap->allow.domains;
            for (std::size_t s = 0; s < _sections.size(); ++s) {
                _sections[s].rows.clamp_selection(static_cast<int>(_count(s)));
                _sections[s].rows.clear_confirms();
            }
            _rebuild();
        }

        void _rebuild()
        {
            _content->DetachAllChildren();
            for (std::size_t s = 0; s < _sections.size(); ++s) {
                Section& sec  = _sections[s];
                sec.container = sec.rows.rebuild(
                    static_cast<int>(_count(s)),
                    [this, s](int i) { return _row_label(s, i); },
                    [this, s](int i) {
                        return Components { action_button("Remove",
                            [this, s, i] { _sections[s].rows.arm(i); }) };
                    },
                    [this, s](int i) { _remove(s, i); });
                _content->Add(sec.container);
                _content->Add(sec.input);
                _content->Add(sec.add_button);
            }
        }

        Element _row_label(std::size_t s, int index)
        {
            const auto i = static_cast<std::size_t>(index);
            if (index < 0 || i >= _count(s)) {
                return text("");
            }
            if (s == 0) {
                return text(fit(_dirs[i].string(), COL_GRANT)) | bold;
            }
            if (s == 2) {
                return text(fit(_domains[i], COL_GRANT)) | bold;
            }
            const char* kind = _commands[i].subcommand.has_value()
                ? "one subcommand"
                : "whole program";
            return hbox({ text(fit(command_label(_commands[i]), COL_GRANT)) | bold,
                text("  "), text(fit(kind, COL_KIND)) | color(PANEL_FG_DIM) });
        }

        void _add(std::size_t s)
        {
            Section& sec = _sections[s];
            std::string error;
            const bool ok = s == 0 ? allow_add_directory(*_state, sec.buf, error)
                : s == 1           ? allow_add_command(*_state, sec.buf, error)
                                   : allow_add_domain(*_state, sec.buf, error);
            if (!ok) {
                sec.error = error;
                return;
            }
            sec.buf.clear();
            sec.cursor = 0;
            sec.error.clear();
            sec.rows.leave_add();
            _refresh_entries();
            sec.rows.cursor().selected = static_cast<int>(_count(s)) - 1;
            sec.rows.refocus();
        }

        void _remove(std::size_t s, int index)
        {
            const auto i = static_cast<std::size_t>(index);
            if (s == 0 && allow_remove_directory(*_state, i)) {
                _dirs.erase(_dirs.begin() + index);
            } else if (s == 1 && allow_remove_command(*_state, i)) {
                _commands.erase(_commands.begin() + index);
            } else if (s == 2 && allow_remove_domain(*_state, i)) {
                _domains.erase(_domains.begin() + index);
            }
            _sections[s].rows.reset_selection();
        }

        Element _render_section(std::size_t s, const char* title,
            const char* note, const char* label)
        {
            Section& sec = _sections[s];
            Elements rows;
            if (_count(s) == 0) {
                rows.push_back(text("  (none - add one below)") | dim);
            } else {
                rows.push_back(sec.container->Render() | yflex);
            }
            rows.push_back(hbox({ section_title(title), text(note) | dim }));
            rows.push_back(hbox({
                text("  " + std::string(fit(label, FORM_LABEL))) | bold,
                sec.input->Render() | xflex,
            }));
            rows.push_back(hbox({ text(std::string(FORM_LABEL + 2, ' ')),
                sec.add_button->Render(), text("  "), error_line(sec.error) }));
            return vbox(std::move(rows));
        }

        std::shared_ptr<ApplicationState> _state;
        Component _content;
        std::vector<std::filesystem::path> _dirs;
        std::vector<ShellCommandGrant> _commands;
        std::vector<std::string> _domains;
        std::array<Section, 3> _sections;
    };

} // namespace

SettingsTabPtr make_permissions_tab(std::shared_ptr<ApplicationState> state)
{
    return ftxui::Make<PermissionsTab>(std::move(state));
}

} // namespace imza
