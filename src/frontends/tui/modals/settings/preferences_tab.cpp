#include "frontends/tui/modals/settings/settings.h"

#include "app/flows.h"
#include "common/util.h"
#include "imza_version.h"
#include "frontends/tui/modals/settings/row_list.h"
#include "frontends/tui/ui.h"

#include <ftxui/component/component.hpp>
#include <ftxui/component/component_base.hpp>
#include <ftxui/component/component_options.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>

#include <algorithm>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace imza {

namespace {

    using namespace ftxui;

    // The preference rows, then the extra instruction files from
    // `config.instructions`. Saved to config.json, applied at next start.
    class PreferencesTab : public SettingsTabComponent {
    public:
        explicit PreferencesTab(std::shared_ptr<ApplicationState> state)
            : _state(std::move(state))
        {
            _rows         = _make_rows();
            _instructions = _state->config->snapshot()->instructions;
            _instr_input  = make_input(field_option(
                &_instr_buf, &_instr_cursor, "path, e.g. docs/style.md",
                [this] { _instr_error.clear(); },
                [this] { _add_instruction(); }));
            _add_button = action_button("Add", [this] { _add_instruction(); });
            _instr_rows.set_add_input(_instr_input);
            _instr_rows.set_changed([this] {
                _rebuild();
                _instr_rows.refocus();
            });
            Add(_content = Container::Vertical({ }));
            _rebuild();
            _rows->TakeFocus();
        }

        Element OnRender() override
        {
            _refresh_entries();
            Elements rows;
            rows.push_back(_rows->Render());
            rows.push_back(separator() | color(PANEL_BORDER));
            rows.push_back(hbox({ section_title("Instruction files"),
                text("  loaded after the agent file; applies at next start")
                    | dim }));
            if (_instructions.empty()) {
                rows.push_back(text("  (none - add one below)") | dim);
            } else {
                rows.push_back(_instr_container->Render());
            }
            rows.push_back(
                hbox({ text("  Path "), _instr_input->Render() | xflex }));
            rows.push_back(hbox({ text("        "), _add_button->Render(),
                text("  "), error_line(_instr_error) }));
            rows.push_back(hbox({ text("  "), error_line(_pref_error) }));
            return vbox(std::move(rows));
        }

        std::string hint() override
        {
            return _instr_rows.confirming() ? "y confirm · n cancel"
                                            : "arrows move · Enter select · "
                                              "DEL remove file";
        }

        EscapeResult on_escape() override
        {
            if (!_instr_rows.clear_confirms()) {
                return EscapeResult::DECLINED;
            }
            _rebuild();
            _instr_rows.refocus();
            return EscapeResult::HANDLED;
        }

        bool OnEvent(Event event) override
        {
            if (_instr_rows.handle_confirm_key(event)) {
                return true;
            }
            if (_instr_container && _instr_container->Focused()) {
                _instr_rows.sync_row_focus();
                if (_instr_rows.handle_navigation(event)) {
                    return true;
                }
                if (event == Event::Delete && _instr_rows.selected() >= 0) {
                    _instr_rows.arm(_instr_rows.selected());
                    return true;
                }
            } else if (_instr_input->Focused() || _add_button->Focused()) {
                _instr_rows.cursor().in_add = true;
                if (event == Event::ArrowUp) {
                    _instructions.empty() ? _rows->TakeFocus()
                                          : _instr_rows.leave_add();
                    return true;
                }
                if (event == Event::ArrowDown) {
                    return true;
                }
            } else if (_rows->Focused() && event == Event::ArrowDown) {
                if (_rows->OnEvent(event)) {
                    return true;
                }
                _instr_rows.cursor().in_add = _instructions.empty();
                _instr_rows.refocus();
                return true;
            }
            return ComponentBase::OnEvent(event);
        }

    private:
        // `is_selected` reads live config state, so a value changed
        // elsewhere (another imza process, or this row's own write) shows
        // on the next frame.
        Component _choice(std::string label, std::function<bool()> is_selected,
            std::function<void()> on_click)
        {
            ButtonOption option;
            option.on_click  = std::move(on_click);
            option.transform = [label          = std::move(label),
                                   is_selected = std::move(is_selected)](
                                   const EntryState& s) {
                Element e = text(label);
                if (s.focused) {
                    e = std::move(e) | bold | inverted;
                } else if (is_selected()) {
                    e = std::move(e) | bold | color(PANEL_FG);
                } else {
                    e = std::move(e) | color(PANEL_FG_DIM);
                }
                return hbox({ text(" "), std::move(e), text(" ") });
            };
            const std::function<void()> on_space = option.on_click;
            return space_activates(
                Button(std::move(option)), std::move(on_space));
        }

        Component _make_rows()
        {
            // A failed write is reported under the rows; the previous
            // value stays, since the rows only ever render the snapshot.
            auto save = [this](std::function<bool(Config&)> write) {
                return [this, write = std::move(write)] {
                    _pref_error = save_preferences(*_state, write)
                        ? ""
                        : "Could not save the configuration.";
                };
            };
            auto row = [](std::string label, Components choices,
                           const char* note = nullptr) {
                Component group = Container::Horizontal(std::move(choices));
                return Renderer(group, [group, label = std::move(label), note] {
                    Element line = hbox({ text("  " + label) | bold, filler(),
                        group->Render() });
                    if (note == nullptr) {
                        return line;
                    }
                    return vbox({ std::move(line),
                        hbox({ text("  "), text(note) | dim }) });
                });
            };
            auto choice = [this](std::string label, std::function<bool()> on,
                              std::function<void()> click) {
                return _choice(
                    std::move(label), std::move(on), std::move(click));
            };

            const auto config = _state->config;
            const auto checks = [config] {
                return config->snapshot()->preferences.update_checks;
            };
            const auto trim = [config] {
                return config->snapshot()->preferences.trim_frequency;
            };
            const auto web
                = [config] { return config->snapshot()->capabilities.web; };
            const auto sidebar
                = [config] { return config->snapshot()->preferences.sidebar; };
            const auto start_mode = [config] {
                return config->snapshot()->preferences.start_mode;
            };
            using Checks    = Preferences::UpdateChecks;
            using Trim      = Preferences::TrimFrequency;
            using Sidebar   = Preferences::Sidebar;
            using StartMode = Preferences::StartMode;
            auto set = [](auto Config::* section, auto member, auto value) {
                return [section, member, value](Config& c) {
                    (c.*section).*member = value;
                    return true;
                };
            };

            Components rows;
            // No-op after the startup call, except that it moves the
            // notices-off flag: Off hides a known update now.
            auto set_checks = [this, &save](Checks mode) {
                const auto write = save([mode](Config& c) {
                    c.preferences.update_checks = mode;
                    return true;
                });
                return [this, mode, write = std::move(write)] {
                    write();
                    _state->environment->check_for_updates(
                        std::string(IMZA_VERSION), mode);
                };
            };
            rows.push_back(row("Update checks",
                {
                    choice(
                        "Daily", [checks] { return checks() == Checks::DAILY; },
                        set_checks(Checks::DAILY)),
                    choice(
                        "Weekly",
                        [checks] { return checks() == Checks::WEEKLY; },
                        set_checks(Checks::WEEKLY)),
                    choice(
                        "Off", [checks] { return checks() == Checks::OFF; },
                        set_checks(Checks::OFF)),
                },
                "how often a new release is looked for"));
            rows.push_back(row("Keep sessions",
                {
                    choice(
                        "7 days", [trim] { return trim() == Trim::WEEKLY; },
                        save(set(&Config::preferences,
                            &Preferences::trim_frequency, Trim::WEEKLY))),
                    choice(
                        "30 days", [trim] { return trim() == Trim::MONTHLY; },
                        save(set(&Config::preferences,
                            &Preferences::trim_frequency, Trim::MONTHLY))),
                    choice(
                        "Forever", [trim] { return trim() == Trim::NEVER; },
                        save(set(&Config::preferences,
                            &Preferences::trim_frequency, Trim::NEVER))),
                },
                "older ones are deleted at startup; the newest 30 stay"));
            rows.push_back(row("Web access",
                {
                    choice(
                        "No Protection",
                        [web] { return web() == WebAccessMode::NO_PROTECTION; },
                        save(set(&Config::capabilities,
                            &CapabilitiesConfig::web,
                            WebAccessMode::NO_PROTECTION))),
                    choice(
                        "Relaxed",
                        [web] { return web() == WebAccessMode::RELAXED; },
                        save(set(&Config::capabilities,
                            &CapabilitiesConfig::web, WebAccessMode::RELAXED))),
                    choice(
                        "Strict",
                        [web] { return web() == WebAccessMode::STRICT_MODE; },
                        save(set(&Config::capabilities,
                            &CapabilitiesConfig::web,
                            WebAccessMode::STRICT_MODE))),
                    choice(
                        "Off", [web] { return web() == WebAccessMode::OFF; },
                        save(set(&Config::capabilities,
                            &CapabilitiesConfig::web, WebAccessMode::OFF))),
                },
                "agent web tools; applies at next start"));
            rows.push_back(row("Sidebar",
                {
                    choice(
                        "Always on",
                        [sidebar] { return sidebar() == Sidebar::ALWAYS_ON; },
                        save(set(&Config::preferences, &Preferences::sidebar,
                            Sidebar::ALWAYS_ON))),
                    choice(
                        "Adaptive",
                        [sidebar] { return sidebar() == Sidebar::ADAPTIVE; },
                        save(set(&Config::preferences, &Preferences::sidebar,
                            Sidebar::ADAPTIVE))),
                    choice(
                        "Off", [sidebar] { return sidebar() == Sidebar::OFF; },
                        save(set(&Config::preferences, &Preferences::sidebar,
                            Sidebar::OFF))),
                },
                "left panel visibility; Ctrl+B toggles mid-session"));
            rows.push_back(row("Start in",
                {
                    choice(
                        "Plan",
                        [start_mode] {
                            return start_mode() == StartMode::PLAN;
                        },
                        save(set(&Config::preferences, &Preferences::start_mode,
                            StartMode::PLAN))),
                    choice(
                        "Build",
                        [start_mode] {
                            return start_mode() == StartMode::BUILD;
                        },
                        save(set(&Config::preferences, &Preferences::start_mode,
                            StartMode::BUILD))),
                    choice(
                        "Review",
                        [start_mode] {
                            return start_mode() == StartMode::REVIEW;
                        },
                        save(set(&Config::preferences, &Preferences::start_mode,
                            StartMode::REVIEW))),
                },
                "initial mode at startup; Review requires a Git repo"));
            return Container::Vertical(std::move(rows));
        }

        void _refresh_entries()
        {
            const auto snapshot = _state->config->snapshot();
            if (snapshot->instructions != _instructions) {
                _instructions = snapshot->instructions;
                _instr_rows.clamp_selection(
                    static_cast<int>(_instructions.size()));
                _instr_rows.clear_confirms();
                _rebuild();
            }
        }

        void _rebuild()
        {
            _instr_container = _instr_rows.rebuild(
                static_cast<int>(_instructions.size()),
                [this](int i) { return _instr_label(i); },
                [this](int i) {
                    return Components { action_button(
                        "Remove", [this, i] { _instr_rows.arm(i); }) };
                },
                [this](int i) { _remove(i); });
            _content->DetachAllChildren();
            _content->Add(_rows);
            _content->Add(_instr_container);
            _content->Add(_instr_input);
            _content->Add(_add_button);
        }

        // The list rebuilds through the row list's change callback.
        void _write(std::vector<std::string> next)
        {
            if (!save_preferences(*_state, [&next](Config& c) {
                    c.instructions = next;
                    return true;
                })) {
                _instr_error = "Could not save the configuration.";
                return;
            }
            _instructions = std::move(next);
            _instr_buf.clear();
            _instr_cursor = 0;
            _instr_error.clear();
        }

        void _add_instruction()
        {
            const std::string entry(trim(_instr_buf));
            if (entry.empty() || std::ranges::contains(_instructions, entry)) {
                _instr_error
                    = entry.empty() ? "Enter a path." : "Already listed.";
                return;
            }
            std::vector<std::string> next = _instructions;
            next.push_back(entry);
            _instr_rows.cursor().in_add = true;
            _write(std::move(next));
            _rebuild();
            _instr_rows.refocus();
        }

        void _remove(int index)
        {
            std::vector<std::string> next = _instructions;
            next.erase(next.begin() + index);
            _write(std::move(next));
            _instr_rows.reset_selection();
        }

        // Relative paths resolve against the project root, as at load time.
        Element _instr_label(int index) const
        {
            const std::string& entry
                = _instructions[static_cast<std::size_t>(index)];
            const std::filesystem::path path(entry);
            const auto ws = _state->environment->workspace();
            std::error_code ec;
            const bool missing = !ws
                || !std::filesystem::is_regular_file(path.is_absolute()
                        ? path
                        : ws->project_root.value_or(ws->working_directory)
                            / path,
                    ec);
            return hbox({ text(missing ? "✗" : "✓")
                    | color(missing ? HL_RED : HL_GREEN),
                text(" "), text(entry) | bold });
        }

        std::shared_ptr<ApplicationState> _state;
        Component _content;
        Component _rows;
        std::string _pref_error;
        std::vector<std::string> _instructions;
        RowList _instr_rows;
        Component _instr_container;
        Component _instr_input;
        std::string _instr_buf;
        int _instr_cursor = 0;
        Component _add_button;
        std::string _instr_error;
    };

} // namespace

SettingsTabPtr make_preferences_tab(std::shared_ptr<ApplicationState> state)
{
    return ftxui::Make<PreferencesTab>(std::move(state));
}

} // namespace imza
