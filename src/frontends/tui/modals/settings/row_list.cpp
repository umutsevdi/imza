#include "frontends/tui/modals/settings/row_list.h"

#include <ftxui/component/component.hpp>

namespace imza {

using namespace ftxui;

void RowList::set_add_input(Component add_input)
{
    _add_input = std::move(add_input);
}

void RowList::_notify()
{
    if (_changed) {
        _changed();
    }
}

void RowList::arm(int index)
{
    _confirm.clear();
    _confirm.arm(index);
    _cursor.in_add   = false;
    _cursor.selected = index;
    _notify();
}

void RowList::confirm_remove(int index)
{
    _confirm.disarm(index);
    if (_on_remove) {
        _on_remove(index);
    }
    _notify();
}

bool RowList::handle_confirm_key(const Event& event)
{
    if (!_confirm.any()) {
        return false;
    }
    int target = _cursor.selected;
    if (!_confirm.armed_at(target)) {
        for (const auto& [index, armed] : _confirm.armed) {
            if (armed) {
                target = index;
                break;
            }
        }
    }
    if (event == Event::Character('y')) {
        confirm_remove(target);
        return true;
    }
    if (event == Event::Character('n')) {
        cancel_confirm(target);
        return true;
    }
    return false;
}

void RowList::cancel_confirm(int index)
{
    _confirm.disarm(index);
    _notify();
}

bool RowList::clear_confirms()
{
    if (!_confirm.any()) {
        return false;
    }
    _confirm.clear();
    return true;
}

Component RowList::rebuild(int count, LabelFn label, ControlsFn controls,
    RemoveFn on_remove, BelowFn below)
{
    _on_remove = std::move(on_remove);
    clamp_selection(count);
    _row_buttons.clear();
    Components rows;
    for (int i = 0; i < count; ++i) {
        Component right;
        if (_confirm.armed_at(i)) {
            right = Container::Horizontal(confirm_buttons(
                true, { }, [this, i] { confirm_remove(i); },
                [this, i] { cancel_confirm(i); }));
        } else {
            right = Container::Horizontal(controls(i));
        }
        _row_buttons.push_back(right);
        Component row = Container::Horizontal({ right });
        row->SetActiveChild(right);
        rows.push_back(Renderer(row, [this, row, i, label, below] {
            Element line
                = hbox({ label(i), filler(), row->Render() | xflex }) | xflex;
            if (_confirm.armed_at(i)
                || (i == _cursor.selected && !_cursor.in_add)) {
                line |= bgcolor(PANEL_COLOR_FOCUS);
            }
            if (below) {
                if (Element extra = below(i)) {
                    return vbox({ std::move(line), std::move(extra) });
                }
            }
            return line;
        }));
    }
    return Container::Vertical(std::move(rows));
}

void RowList::refocus()
{
    // With no rows the add form is the only focusable place, so the
    // cursor lands in it instead of nowhere.
    if (_cursor.in_add || _row_buttons.empty()) {
        if (_add_input) {
            _cursor.in_add = true;
            _add_input->TakeFocus();
        }
        return;
    }
    _row_buttons[static_cast<std::size_t>(std::clamp(_cursor.selected, 0,
                     static_cast<int>(_row_buttons.size()) - 1))]
        ->TakeFocus();
}

void RowList::sync_row_focus()
{
    for (std::size_t i = 0; i < _row_buttons.size(); ++i) {
        if (_row_buttons[i]->Focused()) {
            _cursor.in_add   = false;
            _cursor.selected = static_cast<int>(i);
            return;
        }
    }
}

bool RowList::handle_navigation(const Event& event)
{
    if (_confirm.any()) {
        return false;
    }
    const bool up   = event == Event::ArrowUp;
    const bool down = event == Event::ArrowDown;
    if (down || up) {
        const int count = static_cast<int>(_row_buttons.size());
        switch (_cursor.move(down ? 1 : -1, count, _add_input != nullptr)) {
        case RowCursor::Move::ENTER_ADD:
            if (_add_input) {
                _add_input->TakeFocus();
            }
            break;
        case RowCursor::Move::LEAVE_ADD:
        case RowCursor::Move::ROW: refocus(); break;
        case RowCursor::Move::NONE: break;
        }
        return true;
    }
    return false;
}

int RowList::selected() const { return _cursor.in_add ? -1 : _cursor.selected; }

void RowList::leave_add()
{
    _cursor.in_add   = false;
    _cursor.selected = static_cast<int>(_row_buttons.size()) - 1;
    refocus();
}

void RowList::clamp_selection(int count)
{
    _cursor.selected = std::clamp(_cursor.selected, 0, std::max(0, count - 1));
}

} // namespace imza
