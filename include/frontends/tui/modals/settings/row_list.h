#pragma once

#include <functional>
#include <vector>

#include "frontends/tui/ui.h"

namespace imza {

// The row-list machinery every settings tab shares: a cursor over the
// rows, inline remove confirmations, the per-row button components and
// the keyboard rules that move between them. The host supplies how a row
// looks and, optionally, the add form the cursor steps into past the
// last row.
class RowList {
public:
    // The row's left side, drawn each frame.
    using LabelFn = std::function<ftxui::Element(int index)>;
    // The row's right-side controls while the row is not confirming.
    using ControlsFn = std::function<ftxui::Components(int index)>;
    using RemoveFn   = std::function<void(int index)>;
    // Optional element drawn under the row's line; null for none.
    using BelowFn = std::function<ftxui::Element(int index)>;
    // Called after arm/disarm/confirm so the host rebuilds its rows.
    using ChangedFn = std::function<void()>;

    RowList() = default;
    // The component that takes focus when the cursor enters the add form
    // past the last row; unset for lists without one.
    void set_add_input(ftxui::Component add_input);
    void set_changed(ChangedFn changed) { _changed = std::move(changed); }

    // Rebuilds every row and returns the vertical container of rows,
    // which the host attaches and renders in place. An armed row shows
    // Yes/No in place of its controls.
    ftxui::Component rebuild(int count, LabelFn label, ControlsFn controls,
        RemoveFn on_remove, BelowFn below = { });
    void refocus();
    // Aligns the cursor with whichever row control currently holds focus.
    // Mouse focus can land on a row without going through handle_navigation.
    void sync_row_focus();
    // Arrow keys. Returns false when the event is none of them, or while
    // a confirmation is pending.
    bool handle_navigation(const ftxui::Event& event);
    // The y/n keys of a pending confirmation. Returns false when none is
    // pending or the event is neither key.
    bool handle_confirm_key(const ftxui::Event& event);
    // The selected row's index, or -1 when the cursor is in the add form.
    int selected() const;
    bool in_add() const { return _cursor.in_add; }
    void leave_add();
    bool confirming() const { return _confirm.any(); }
    void arm(int index);
    void confirm_remove(int index);
    void cancel_confirm(int index);
    // Cancels every pending confirmation; true when one was armed. Does
    // not notify: the caller rebuilds once.
    bool clear_confirms();
    void reset_selection() { _cursor.selected = 0; }
    void clamp_selection(int count);

    RowCursor& cursor() { return _cursor; }

private:
    void _notify();

    RowCursor _cursor;
    ConfirmState _confirm;
    std::vector<ftxui::Component> _row_buttons;
    ftxui::Component _add_input;
    ChangedFn _changed;
    RemoveFn _on_remove;
};

} // namespace imza
