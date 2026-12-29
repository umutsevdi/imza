#include "app/flows.h"
#include "common/modal.h"
#include "frontends/tui/ui.h"

#include <ftxui/component/animation.hpp>
#include <ftxui/component/component.hpp>
#include <ftxui/component/component_base.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>

#include <algorithm>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace imza {

using namespace ftxui;

namespace {

    constexpr int SESSIONS_MAX_ROWS = 14;

    class SessionsView : public ComponentBase {
    public:
        SessionsView(std::shared_ptr<ApplicationState> state)
            : _state(std::move(state))
            , _session(_state->session)
        {
            _store_subscription = _state->sessions->subscribe_to_change(
                [] { animation::RequestAnimationFrame(); });
            _filter_input = make_input(field_option(
                &_filter_text, &_filter_cursor, "filter sessions", [this] {
                    _cursor.selected = 0;
                    _refill();
                }));
            _refresh();
            _filter_input->TakeFocus();
        }

        Element OnRender() override
        {
            _refresh();
            Elements rows              = modal_header("Sessions");
            const bool loading_blocked = _session->has_pending_work();
            if (!_state->sessions->ready()) {
                rows.push_back(text("Loading sessions…") | dim);
            } else if (_sessions.empty()) {
                rows.push_back(text("No saved sessions") | dim);
            } else if (_confirm.any()) {
                rows.push_back(text("Delete “" + _row().title + "”?") | bold);
                rows.push_back(separatorEmpty());
                rows.push_back(hint_bar("Enter delete · Esc cancel"));
            } else {
                rows.push_back(_filter_input->Render() | xflex);
                if (_visible.empty()) {
                    rows.push_back(text("no matching sessions") | dim);
                }
                Elements list;
                for (int i = 0; i < static_cast<int>(_visible.size()); ++i) {
                    const SavedSession& entry = _sessions[_visible[i]];
                    const bool locked         = _locked.contains(entry.path);
                    Element row               = hbox({
                        text(i == _cursor.selected ? "› " : "  "),
                        text(entry.title),
                        filler(),
                        text(locked ? "locked" : entry.saved_at)
                            | color(PANEL_FG_DIM),
                    });
                    if (locked) {
                        row = std::move(row) | dim;
                    }
                    if (i == _cursor.selected) {
                        row = std::move(row) | bold;
                    }
                    list.push_back(std::move(row));
                }
                keep_selection_visible(
                    _view, _cursor.selected, static_cast<int>(_visible.size()));
                rows.push_back(scroll_viewport(vbox(std::move(list)), _view)
                    | xflex | size(HEIGHT, LESS_THAN, SESSIONS_MAX_ROWS));
                rows.push_back(separatorEmpty());
                if (loading_blocked) {
                    rows.push_back(
                        text("Finish or interrupt pending work before loading")
                        | color(PANEL_FG));
                }
                rows.push_back(hint_bar(loading_blocked
                        ? "type filter · ↑↓ rows · DEL delete · Esc close"
                        : "type filter · ↑↓ rows · Enter load · DEL delete · "
                          "Esc close"));
            }
            return vbox({ vbox(std::move(rows)), separatorEmpty() }) | xflex;
        }

        bool OnEvent(Event event) override
        {
            _refresh();
            if (_confirm.any()) {
                if (event == Event::Escape) {
                    _confirm.clear();
                    return true;
                }
                if (event == Event::Return) {
                    imza::delete_saved_session(*_state, _row().path);
                    _confirm.clear();
                    return true;
                }
                return true;
            }
            // Escape with nothing to back out of declines to the host,
            // which closes the modal.
            if (event == Event::Escape) {
                return false;
            }
            if (event == Event::ArrowDown || event == Event::ArrowUp) {
                move_list_cursor(
                    event, _cursor.selected, static_cast<int>(_visible.size()));
                return true;
            }
            if (const std::optional<int> step = pane_navigation(event,
                    _cursor.selected, static_cast<int>(_visible.size()))) {
                _cursor.selected = *step;
                return true;
            }
            if (event.is_mouse()
                && (event.mouse().button == Mouse::WheelUp
                    || event.mouse().button == Mouse::WheelDown)) {
                _cursor.selected = std::clamp(_cursor.selected
                        + (event.mouse().button == Mouse::WheelDown
                                ? SCROLL_WHEEL_STEP
                                : -SCROLL_WHEEL_STEP),
                    0, std::max(0, static_cast<int>(_visible.size()) - 1));
                return true;
            }
            if (event.is_mouse()) {
                return false;
            }
            if (event == Event::Delete && !_visible.empty()) {
                _confirm.arm(_cursor.selected);
                return true;
            }
            if (event == Event::Return && !_visible.empty()) {
                if (_session->has_pending_work() || _row_locked()) {
                    return true;
                }
                imza::resolve_modal(*_state, ModalResult { _row().path });
                return true;
            }
            return _filter_input->OnEvent(event);
        }

    private:
        const SavedSession& _row() const
        {
            return _sessions[_visible[static_cast<std::size_t>(
                _cursor.selected)]];
        }

        bool _row_locked() const { return _locked.contains(_row().path); }

        void _refill()
        {
            _visible = filter_visible(_filter_text, _sessions.size(),
                [this](std::size_t index) { return _sessions[index].title; });
        }

        void _refresh()
        {
            const auto all = _state->sessions->sessions();
            std::vector<SavedSession> sessions;
            for (const SavedSession& entry : all) {
                // The TUI lists only sessions the TUI created.
                if (entry.client.empty()) {
                    sessions.push_back(entry);
                }
            }
            if (sessions == _last_sessions) {
                return;
            }
            _last_sessions = sessions;
            _sessions      = std::move(sessions);
            _locked.clear();
            for (const SavedSession& entry : _sessions) {
                if (_state->sessions->is_locked(entry.path)) {
                    _locked.insert(entry.path);
                }
            }
            _cursor.selected = 0;
            _refill();
        }

        std::shared_ptr<ApplicationState> _state;
        std::shared_ptr<Session> _session;
        Signal<>::Subscription _store_subscription;
        std::vector<SavedSession> _sessions;
        std::vector<SavedSession> _last_sessions;
        std::vector<std::size_t> _visible;
        std::set<std::filesystem::path> _locked;
        std::string _filter_text;
        int _filter_cursor = 0;
        RowCursor _cursor;
        ConfirmState _confirm;
        Component _filter_input;
        ScrollView _view;
    };

} // namespace

ftxui::Component make_sessions(std::shared_ptr<ApplicationState> state)
{
    return ftxui::Make<SessionsView>(state);
}

} // namespace imza
