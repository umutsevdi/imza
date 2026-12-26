#include "ui/modals/settings/row_list.h"
#include "ui/modals/settings/settings.h"

#include "app/flows.h"
#include "ui/ui.h"

#include <ftxui/component/component.hpp>
#include <ftxui/component/component_base.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>

#include <algorithm>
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

    std::string command_kind(const ShellCommandGrant& command)
    {
        return command.subcommand.has_value() ? "one subcommand"
                                              : "whole program";
    }

    class PermissionsTab : public ComponentBase {
    public:
        explicit PermissionsTab(std::shared_ptr<ApplicationState> state)
            : _state(std::move(state))
        {
            _dir_input = make_input(field_option(
                &_dir_buf, &_dir_cursor, "path, e.g. ~/shared-assets or docs",
                [this] { _dir_error.clear(); }, [this] { _add_directory(); }));
            _cmd_input = make_input(field_option(
                &_cmd_buf, &_cmd_cursor, "command, e.g. git push",
                [this] { _cmd_error.clear(); }, [this] { _add_command(); }));
            _add_dir_button
                = action_button("Add", [this] { _add_directory(); });
            _add_cmd_button = action_button("Add", [this] { _add_command(); });
            _dir_rows.set_add_input(_dir_input);
            _cmd_rows.set_add_input(_cmd_input);
            _dir_rows.set_changed([this] {
                _rebuild();
                _dir_rows.refocus();
            });
            _cmd_rows.set_changed([this] {
                _rebuild();
                _cmd_rows.refocus();
            });
            Add(_content = Container::Vertical({ }));
            _refresh_entries();
            _rebuild();
            _dir_rows.refocus();
        }

        Element OnRender() override
        {
            _refresh_entries();
            Elements rows;
            rows.push_back(_render_list(true, "Allow Directory",
                "  granted at every start, saved to the config", "Path",
                _dir_input, _add_dir_button, _dir_error));
            rows.push_back(separator() | color(PANEL_BORDER));
            rows.push_back(_render_list(false, "Allow Command",
                "  program, or program plus one subcommand", "Command",
                _cmd_input, _add_cmd_button, _cmd_error));
            return vbox(std::move(rows));
        }

        std::string hint() const
        {
            if (_dir_rows.confirming() || _cmd_rows.confirming()) {
                return "y confirm · n cancel";
            }
            return "↑↓ rows/add form · DEL remove · Enter add";
        }

        EscapeResult on_escape()
        {
            const bool dir_armed = _dir_rows.clear_confirms();
            const bool cmd_armed = _cmd_rows.clear_confirms();
            if (dir_armed || cmd_armed) {
                _rebuild();
                return EscapeResult::HANDLED;
            }
            return EscapeResult::DECLINED;
        }

        bool OnEvent(Event event) override
        {
            if (_dir_rows.handle_confirm_key(event)
                || _cmd_rows.handle_confirm_key(event)) {
                return true;
            }
            // Arrows follow the section that actually holds focus. Do not
            // infer it from RowList's cursor: a mouse click can focus an
            // input without going through the cursor's enter-add move.
            const FocusArea area = _focus_area();
            RowList* list        = nullptr;
            if (area == FocusArea::DirRows) {
                _dir_rows.sync_row_focus();
                list = &_dir_rows;
            } else if (area == FocusArea::DirForm) {
                _dir_rows.cursor().in_add = true;
                if (event == Event::ArrowDown) {
                    if (_commands.empty()) {
                        _focus_cmd_form();
                    } else {
                        _focus_cmd_row(0);
                    }
                    return true;
                }
                list = &_dir_rows;
            } else if (area == FocusArea::CmdRows) {
                _cmd_rows.sync_row_focus();
                if (event == Event::ArrowUp && _cmd_rows.selected() == 0) {
                    _focus_dir_form();
                    return true;
                }
                list = &_cmd_rows;
            } else {
                _cmd_rows.cursor().in_add = true;
                if (event == Event::ArrowUp && _commands.empty()) {
                    _focus_dir_form();
                    return true;
                }
                list = &_cmd_rows;
            }
            if (list->handle_navigation(event)) {
                return true;
            }
            if (event == Event::Delete
                && (area == FocusArea::DirRows || area == FocusArea::CmdRows)
                && _arm_focused(*list)) {
                return true;
            }
            return ComponentBase::OnEvent(event);
        }

    private:
        enum class FocusArea { DirRows, DirForm, CmdRows, CmdForm };

        FocusArea _focus_area() const
        {
            if (_dir_container && _dir_container->Focused()) {
                return FocusArea::DirRows;
            }
            if (_dir_input->Focused() || _add_dir_button->Focused()) {
                return FocusArea::DirForm;
            }
            if (_cmd_container && _cmd_container->Focused()) {
                return FocusArea::CmdRows;
            }
            if (_cmd_input->Focused() || _add_cmd_button->Focused()) {
                return FocusArea::CmdForm;
            }
            return _dir_rows.in_add() ? FocusArea::DirForm : FocusArea::DirRows;
        }

        void _focus_dir_form()
        {
            _dir_rows.cursor().in_add = true;
            _dir_rows.refocus();
        }

        void _focus_cmd_form()
        {
            _cmd_rows.cursor().in_add = true;
            _cmd_rows.refocus();
        }

        void _focus_cmd_row(int index)
        {
            _cmd_rows.cursor().in_add   = false;
            _cmd_rows.cursor().selected = index;
            _cmd_rows.refocus();
        }

        // Del arms the remove confirmation on the focused list's selected
        // row; false when there is no row to arm.
        bool _arm_focused(RowList& list)
        {
            const int index = list.selected();
            if (index < 0) {
                return false;
            }
            list.arm(index);
            return true;
        }

        // Picks up grants changed outside the modal (another Imza process
        // saving the config) without discarding in-progress input.
        void _refresh_entries()
        {
            const auto snapshot = _state->config->snapshot();
            if (snapshot->allow.directories == _dirs
                && snapshot->allow.commands == _commands) {
                return;
            }
            _dirs     = snapshot->allow.directories;
            _commands = snapshot->allow.commands;
            _dir_rows.clamp_selection(static_cast<int>(_dirs.size()));
            _cmd_rows.clamp_selection(static_cast<int>(_commands.size()));
            _dir_rows.clear_confirms();
            _cmd_rows.clear_confirms();
            _rebuild();
        }

        void _rebuild()
        {
            _dir_container = _dir_rows.rebuild(
                static_cast<int>(_dirs.size()),
                [this](int i) { return _row_label(true, i); },
                [this](int i) {
                    return Components { action_button(
                        "Remove", [this, i] { _dir_rows.arm(i); }) };
                },
                [this](int i) { _confirm_remove(true, i); });
            _cmd_container = _cmd_rows.rebuild(
                static_cast<int>(_commands.size()),
                [this](int i) { return _row_label(false, i); },
                [this](int i) {
                    return Components { action_button(
                        "Remove", [this, i] { _cmd_rows.arm(i); }) };
                },
                [this](int i) { _confirm_remove(false, i); });
            _content->DetachAllChildren();
            _content->Add(_dir_container);
            _content->Add(_dir_input);
            _content->Add(_add_dir_button);
            _content->Add(_cmd_container);
            _content->Add(_cmd_input);
            _content->Add(_add_cmd_button);
        }

        Element _row_label(bool is_dir, int index)
        {
            if (is_dir) {
                if (index < 0 || index >= static_cast<int>(_dirs.size())) {
                    return text("");
                }
                return text(fit(_dirs[static_cast<std::size_t>(index)].string(),
                           COL_GRANT))
                    | bold;
            }
            if (index < 0 || index >= static_cast<int>(_commands.size())) {
                return text("");
            }
            return hbox({
                text(fit(
                    command_label(_commands[static_cast<std::size_t>(index)]),
                    COL_GRANT))
                    | bold,
                text("  "),
                text(fit(
                    command_kind(_commands[static_cast<std::size_t>(index)]),
                    COL_KIND))
                    | color(PANEL_FG_DIM),
            });
        }

        void _confirm_remove(bool is_dir, int index)
        {
            RowList& list      = is_dir ? _dir_rows : _cmd_rows;
            const bool removed = is_dir ? allow_remove_directory(*_state,
                                              static_cast<std::size_t>(index))
                                        : allow_remove_command(*_state,
                                              static_cast<std::size_t>(index));
            if (removed) {
                if (is_dir) {
                    _dirs.erase(_dirs.begin() + index);
                } else {
                    _commands.erase(_commands.begin() + index);
                }
            }
            list.reset_selection();
        }

        Element _render_list(bool is_dir, const char* title, const char* note,
            const char* label, Component& input, Component& button,
            const std::string& error)
        {
            Component& container    = is_dir ? _dir_container : _cmd_container;
            const std::size_t count = is_dir ? _dirs.size() : _commands.size();
            Elements rows;
            if (count == 0) {
                rows.push_back(text("  (none - add one below)") | dim);
            } else {
                rows.push_back(container->Render() | yflex);
            }
            rows.push_back(hbox({ section_title(title), text(note) | dim }));
            rows.push_back(hbox({
                text("  " + std::string(fit(label, FORM_LABEL))) | bold,
                input->Render() | xflex,
            }));
            rows.push_back(hbox({
                text(std::string(FORM_LABEL + 2, ' ')),
                button->Render(),
                text("  "),
                _status(error),
            }));
            return vbox(std::move(rows));
        }

        Element _status(const std::string& text_value)
        {
            if (text_value.empty()) {
                return text("");
            }
            return status_text(text_value, false);
        }

        void _add_directory()
        {
            std::string error;
            if (allow_add_directory(*_state, _dir_buf, error)) {
                _dir_buf.clear();
                _dir_cursor = 0;
                _dir_error.clear();
                _dir_rows.leave_add();
                _dir_rows.cursor().selected
                    = static_cast<int>(
                          _state->config->snapshot()->allow.directories.size())
                    - 1;
                _refresh_entries();
                _dir_rows.refocus();
            } else {
                _dir_error = error;
            }
        }

        void _add_command()
        {
            std::string error;
            if (allow_add_command(*_state, _cmd_buf, error)) {
                _cmd_buf.clear();
                _cmd_cursor = 0;
                _cmd_error.clear();
                _cmd_rows.leave_add();
                _cmd_rows.cursor().selected
                    = static_cast<int>(
                          _state->config->snapshot()->allow.commands.size())
                    - 1;
                _refresh_entries();
                _cmd_rows.refocus();
            } else {
                _cmd_error = error;
            }
        }

        std::shared_ptr<ApplicationState> _state;

        Component _content;
        std::vector<std::filesystem::path> _dirs;
        std::vector<ShellCommandGrant> _commands;
        RowList _dir_rows;
        RowList _cmd_rows;
        Component _dir_container;
        Component _cmd_container;
        std::string _dir_error;
        std::string _cmd_error;
        Component _dir_input;
        std::string _dir_buf;
        int _dir_cursor = 0;
        Component _cmd_input;
        std::string _cmd_buf;
        int _cmd_cursor = 0;
        Component _add_dir_button;
        Component _add_cmd_button;
    };

} // namespace

SettingsTabBody make_permissions_tab(std::shared_ptr<ApplicationState> state)
{
    auto view           = ftxui::Make<PermissionsTab>(std::move(state));
    PermissionsTab* raw = view.get();
    return { view, [raw] { return raw->hint(); },
        [raw] { return raw->on_escape(); } };
}

} // namespace imza
