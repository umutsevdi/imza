#include "app/flows.h"
#include "conversation/persistence.h"
#include "imza_version.h"
#include "platform/clipboard.h"
#include "platform/command_runner.h"
#include "providers/migration.h"
#include "common/main_thread_queue.h"
#include "frontends/tui/frame_pulse.h"
#include "frontends/tui/ui.h"
#include "workspace/skills.h"

#include <ftxui/component/animation.hpp>
#include <ftxui/component/component.hpp>
#include <ftxui/component/component_base.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/terminal.hpp>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <print>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace imza {

namespace {

    using namespace ftxui;

    std::string terminal_notification_sequence(
        bool osc9_supported, std::string_view message)
    {
        if (!osc9_supported) {
            return "\a";
        }
        return "\x1B]9;" + std::string(message) + "\a";
    }

    void print_session_saved_box(const SessionStore& store)
    {
        const int term_w = Terminal::Size().dimx;
        const int width  = std::max(40, std::min(term_w, 80));

        std::vector<SavedSession> sessions = store.sessions();
        std::erase_if(sessions,
            [](const SavedSession& entry) { return !entry.client.empty(); });
        if (static_cast<int>(sessions.size()) > 5) {
            sessions.resize(5);
        }

        const int inner  = width - 2;
        const int body_w = std::max(inner, 48);

        Elements rows;
        if (sessions.empty()) {
            rows.push_back(text("No other saved sessions.") | dim);
        } else {
            rows.push_back(text("Previous Sessions") | bold);
            const int stamp_col = 16;
            const int title_col = std::max(body_w - 2 - stamp_col, 1);
            for (const auto& session : sessions) {
                const std::string title
                    = session.title.empty() ? UNTITLED_TITLE : session.title;
                rows.push_back(hbox(
                    { text(fit(title, title_col)) | color(PANEL_FG) | xflex,
                        text(session.saved_at) | color(PANEL_FG_DIM) }));
            }
        }

        const int height = static_cast<int>(rows.size() + 6);
        Element frame    = vbox({
            text("Session has been saved."),
            text("Continue with /session next time you launch.") | dim | italic,
            separatorEmpty(),
            vbox(std::move(rows)) | borderStyled(ROUNDED, PANEL_BORDER)
                | bgcolor(PANEL_COLOR) | color(PANEL_FG),
        });

        auto screen = Screen::Create(
            Dimension::Fixed(body_w), Dimension::Fixed(height));
        Render(screen, frame);
        std::cout << screen.ToString() << std::endl;
    }

    bool is_interactive_terminal()
    {
#ifdef _WIN32
        return _isatty(_fileno(stdin)) && _isatty(_fileno(stdout));
#else
        return isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
#endif
    }

    bool terminal_supports_osc9()
    {
        const char* term_program = std::getenv("TERM_PROGRAM");
        if (term_program != nullptr) {
            const std::string_view program(term_program);
            if (program == "iTerm.app" || program == "WezTerm"
                || program == "ghostty") {
                return true;
            }
        }
        const char* windows_terminal = std::getenv("WT_SESSION");
        return windows_terminal != nullptr && *windows_terminal != '\0';
    }

    bool is_reverse_tab(const Event& event)
    {
        return event == Event::TabReverse
            || event == Event::Special("\x1B[9;2u")
            || event == Event::Special("\x1B[27;2;9~");
    }

    void set_bracketed_paste(bool enabled)
    {
        std::cout << (enabled ? "\x1B[?2004h" : "\x1B[?2004l") << std::flush;
    }

    class KittyKeyboardMode {
    public:
        explicit KittyKeyboardMode(ScreenInteractive& screen)
        {
            screen.Post([] { std::cout << KITTY_KEYBOARD_PUSH << std::flush; });
        }

        ~KittyKeyboardMode() { disable(); }

        // Written synchronously: once the loop has exited, posted tasks
        // may never run, and a missed pop leaves the shell in CSI u mode.
        void disable()
        {
            if (!_enabled) {
                return;
            }
            _enabled = false;
            std::cout << KITTY_KEYBOARD_POP << std::flush;
        }

    private:
        bool _enabled = true;
    };

    // CatchEvent cannot rewrite in place: a replaced key is dispatched
    // to the child from here and the raw one swallowed.
    Component normalize_keys(Component child)
    {
        return CatchEvent(child, [child](Event event) {
            const Event normalized = normalize_kitty_event(event);
            if (normalized == event) {
                return false;
            }
            return child->OnEvent(normalized);
        });
    }

    class BracketedPasteMode {
    public:
        explicit BracketedPasteMode(ScreenInteractive& screen)
        {
            screen.Post([] { set_bracketed_paste(true); });
        }

        ~BracketedPasteMode() { disable(); }

        void disable()
        {
            if (!_enabled) {
                return;
            }
            _enabled = false;
            set_bracketed_paste(false);
        }

    private:
        bool _enabled = true;
    };

    // Copies a finished mouse selection to the clipboard. A release at the
    // last motion position writes the same selection coordinates, so FTXUI
    // fires no change callback; the copy then runs on the release itself,
    // while a moving release is handled on the follow-up Custom event.
    class SelectionCopier {
    public:
        explicit SelectionCopier(ftxui::ScreenInteractive* screen)
            : _screen(screen)
        {
        }

        bool handle(Event& event, const ApplicationState& state)
        {
            if (event.is_mouse()) {
                const Mouse& m = event.mouse();
                if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
                    _active = true;
                    _moved  = false;
                    _x      = m.x;
                    _y      = m.y;
                } else if (_active && m.motion == Mouse::Moved) {
                    _moved = _moved || m.x != _x || m.y != _y;
                    _x     = m.x;
                    _y     = m.y;
                } else if (_active && m.button == Mouse::Left
                    && m.motion == Mouse::Released) {
                    _active = false;
                    if (!_moved) {
                        return false;
                    }
                    if (m.x == _x && m.y == _y) {
                        return _copy(state);
                    }
                    _release = true;
                } else if (m.button != Mouse::Left) {
                    _active = false;
                }
                return false;
            }
            if (event == Event::Custom && _release) {
                _release = false;
                _copy(state);
                return true;
            }
            return false;
        }

    private:
        bool _copy(const ApplicationState& state)
        {
            const std::string selected = _screen->GetSelection();
            if (selected.empty()) {
                return false;
            }
            const std::string& tool
                = state.environment->system()->clipboard_tool;
            const bool copied = copy_to_clipboard(tool, selected);
            if (state.notifications) {
                if (copied) {
                    state.notifications->publish(
                        false, "Copied the selection to the clipboard.");
                } else {
                    state.notifications->publish(false,
                        tool.empty()
                            ? "No clipboard tool found - install win32yank or "
                              "xclip to copy selections."
                            : "Could not copy the selection to the clipboard.");
                }
            }
            return true;
        }

        ftxui::ScreenInteractive* _screen;
        bool _active  = false;
        bool _moved   = false;
        int _x        = 0;
        int _y        = 0;
        bool _release = false;
    };

    Element empty_sidebar_panel()
    {
        return panel(vbox({
                   hbox({
                       text(" Sidebar ") | bold | color(PANEL_FG_DIM),
                       separatorLight() | color(PANEL_BORDER) | xflex,
                       text(" "),
                   }),
                   hbox({
                       text(" "),
                       paragraph("No active tasks, documents, or file changes "
                                 "yet.")
                           | color(PANEL_FG_DIM) | xflex,
                       text(" "),
                   }),
                   filler(),
               }))
            | size(WIDTH, EQUAL, LayoutCtx::LEFT_WIDTH);
    }

    class Repl : public ComponentBase {
    public:
        Repl(std::shared_ptr<ApplicationState> state,
            ftxui::ScreenInteractive* screen)
            : _state(std::move(state))
            , _selection(screen)
        {
            const LayoutFn layout     = [this] { return _layout; };
            const WorkflowFn workflow = [this] { return _phase; };
            // Before make_side_panel: the panel copies the callback at
            // construction.
            _side_panel_status.restore_focus = [this] { _focus_main(); };
            _side                            = make_side_panel(
                _state, layout, workflow,
                [this](WorkflowPhase phase) { _set_phase(phase); },
                &_side_panel_status);
            _status_line = make_status_line(_state, layout, workflow);
            _chat_hints.phase_line_fn = [this] {
                if (_phase != WorkflowPhase::PLAN) {
                    return std::string(
                        "Tab/Shift+Tab switch mode · Ctrl+E Sidechat · Ctrl+B "
                        "sidebar");
                }
                return _state->session->has_plan()
                    ? std::string("Tab/Shift+Tab switch mode · Ctrl+E "
                                  "plan/chat focus · Ctrl+B sidebar")
                    : std::string("Tab/Shift+Tab switch mode · Ctrl+B sidebar");
            };
            // The plan tab splits 50/50 once a document exists in wide/medium
            // layout; narrow mode and plan-less chats use the full width.
            _chat_hints.content_width = [this](const LayoutCtx& ctx) {
                return _phase == WorkflowPhase::PLAN
                        && ctx.kind != LayoutCtx::Kind::NARROW
                        && _state->session->has_plan() && ctx.width > 0
                    ? ctx.width / 2
                    : review_content_width(ctx);
            };
            _chat     = make_chat(_state, layout, _chat_hints);
            _plan_tab = make_plan_tab(_state, layout, _chat);
            // The Build tab hosts only the shared chat, which _attach_chat
            // moves into whichever tab is active.
            _build_tab = ftxui::Container::Vertical({ });
            _review    = make_review(_state, layout,
                [this](WorkflowPhase phase) { _set_phase(phase); });
            _modal     = make_modal(_state);
            _sidechat  = make_sidechat_component(
                _state, [this] { _focus_main(); }, _sidechat_status);

            _workspace_subscription
                = _state->environment->subscribe_to_workspace_change(
                    [] { animation::RequestAnimationFrame(); });
            _system_subscription
                = _state->environment->subscribe_to_system_change(
                    [] { animation::RequestAnimationFrame(); });
            _title_subscription = _state->session->subscribe_to_title_change(
                [] { animation::RequestAnimationFrame(); });
            _last_sidebar_pref
                = _state->config->snapshot()->preferences.sidebar;
            _config_subscription
                = _state->config->subscribe_to_change(redraw_on_change(_state));
            // Notifications publish from arbitrary workers, so marshal
            // the redraw request onto the main thread.
            _notification_subscription
                = _state->notifications->subscribe_to_change([this] {
                      _state->post([] { animation::RequestAnimationFrame(); });
                  });
            // Flows can flip the session mode directly (/make-skill seeds
            // a Build turn); follow so the tabs and status line agree.
            _mode_subscription = _state->session->subscribe_to_mode_change(
                [this, alive = _alive] {
                    _state->post([this, alive] {
                        if (!alive->load()) {
                            return;
                        }
                        const Session::Mode mode  = _state->session->mode();
                        const WorkflowPhase phase = mode == Session::Mode::PLAN
                            ? WorkflowPhase::PLAN
                            : WorkflowPhase::BUILD;
                        if (_phase != phase
                            && _phase != WorkflowPhase::REVIEW) {
                            _set_phase(phase);
                        }
                    });
                });
            _review_available_cached = _review_available();
            if (_state->start_mode == Preferences::StartMode::REVIEW) {
                if (_review_available_cached) {
                    _phase = WorkflowPhase::REVIEW;
                    _state->review->set_active(true);
                } else {
                    _phase = WorkflowPhase::PLAN;
                    _pending_start_review = !_state->environment->ready();
                }
            } else {
                _phase = _state->session->mode() == Session::Mode::PLAN
                    ? WorkflowPhase::PLAN
                    : WorkflowPhase::BUILD;
            }
            _selected = static_cast<int>(_phase);
            _attach_chat();
            _rebuild_tab_names();
            _tabs         = make_tab_bar(&_tab_names, &_selected,
                [this] { _set_phase(static_cast<WorkflowPhase>(_selected)); });
            _tabs_content = Container::Tab(
                { _plan_tab, _build_tab, _review }, &_selected);
            Add(Container::Stacked({
                Container::Vertical({ _tabs, _tabs_content }),
                _side,
                _status_line,
                _modal,
            }));
            _focus_main();
        }

        ~Repl() override { _alive->store(false); }

        Element OnRender() override
        {
            clear_link_targets();
            _sync_review_availability();
            _restore_focus_after_modal();
            const auto terminal_size = ftxui::Terminal::Size();
            _layout = layout_context(terminal_size.dimx, terminal_size.dimy);
            const int w       = _layout.width;
            Element side      = _side->Render();
            Element tab       = _tabs->Render();
            Element right_col = _tabs_content->Render();
            Element status    = _status_line->Render();

            const std::string title = _state->session->title();
            Element title_p = paragraphAlignRight(title.empty() ? "" : title)
                | bold | color(PANEL_FG);
            const bool narrow       = _layout.kind == LayoutCtx::Kind::NARROW;
            const bool side_by_side = _state->sidechat_open && !narrow
                && _phase != WorkflowPhase::PLAN;

            const bool side_empty
                = _side_panel_status.is_empty && _side_panel_status.is_empty();
            const Preferences::Sidebar sidebar_pref
                = _state->config->snapshot()->preferences.sidebar;
            if (sidebar_pref != _last_sidebar_pref) {
                _last_sidebar_pref = sidebar_pref;
                _sidebar_override.reset();
            }
            const bool companion_open = _phase == WorkflowPhase::PLAN
                ? _state->session->has_plan()
                : _state->sidechat_open;
            const bool show_sidebar   = sidebar_visible(sidebar_pref, _layout,
                !side_empty, companion_open, _sidebar_override);
            _sidebar_shown            = show_sidebar;
            _sidebar_interactive      = show_sidebar && !side_empty;

            Element root;
            if (narrow && _sidechat_status.focused
                && _phase != WorkflowPhase::PLAN) {
                root = vbox({ _sidechat->Render() | flex, separatorEmpty(),
                           status })
                    | flex;
            } else if (_layout.kind == LayoutCtx::Kind::WIDE) {
                Element content = std::move(right_col) | xflex | yflex
                    | reflect(_main_pane_box);
                if (side_by_side) {
                    content = hbox({ std::move(content), separatorEmpty(),
                                  _sidechat->Render() })
                        | yflex;
                }
                Element main_panel
                    = vbox({ hbox({ text(" "), tab, title_p | xflex }),
                          std::move(content) })
                    | xflex | yflex;
                Element body = !show_sidebar
                    ? std::move(main_panel)
                    : hbox({ (side_empty ? empty_sidebar_panel()
                                         : std::move(side))
                              | yflex,
                          text(" "), std::move(main_panel) | xflex | yflex });
                root
                    = vbox({ std::move(body) | flex, separatorEmpty(), status })
                    | flex;
            } else {
                Element content = std::move(right_col) | xflex | yflex;
                Elements rows { hbox({ tab, title_p | xflex }) };
                if (show_sidebar) {
                    rows.push_back(std::move(side));
                }
                rows.push_back(separatorEmpty());
                rows.push_back(std::move(content));
                rows.push_back(separatorEmpty());
                rows.push_back(std::move(status));
                root = vbox(std::move(rows)) | flex;
            }

            Component popup_source = nullptr;
            std::shared_ptr<Session> modal_session;
            if (_state->session->exit_confirm()) {
                popup_source  = _modal;
                modal_session = _state->session;
            } else if (_state->session->modal_kind() != 0) {
                popup_source  = _modal;
                modal_session = _state->session;
            } else if (_sidechat_status.has_modal
                && _sidechat_status.has_modal()) {
                popup_source  = _sidechat_status.modal;
                modal_session = _state->sidechat ? _state->sidechat->session
                                                 : _state->session;
            }
            if (popup_source) {
                const int h   = terminal_size.dimy;
                const int mw  = _state->session->exit_confirm()
                    ? std::min(w - 4, EXIT_CONFIRM_WIDTH)
                    : std::min(w - 4,
                          modal_max_width(*modal_session->modal_handle()));
                const int mh  = std::max(10, h - 4);
                Element popup = popup_source->Render()
                    | borderStyled(ROUNDED, PANEL_BORDER) | bgcolor(PANEL_COLOR)
                    | color(PANEL_FG) | clear_under | size(WIDTH, EQUAL, mw)
                    | size(HEIGHT, LESS_THAN, mh) | reflect(_modal_box);
                root = dbox({ dim(std::move(root)), center(std::move(popup)) });
            }

            _notification_boxes.clear();
            const auto notifications = _state->notifications->notifications();
            if (!notifications->empty() || _state->session->retry_countdown()) {
                Element overlay = render_notifications(
                    *notifications, *_state->session, _notification_boxes);
                // Bottom-right stack, lifted clear of the status line and
                // input hints; presentation only, so it never takes focus.
                root = dbox({ std::move(root),
                    vbox({ filler(), hbox({ filler(), std::move(overlay) }),
                        vertical_space(NOTIFICATION_BOTTOM_MARGIN) }) });
            }
            return root;
        }

        bool OnEvent(Event event) override
        {
            // A click anywhere on a notice, or Esc, dismisses it; neither
            // steals focus.
            if (event.is_mouse() && event.mouse().motion == Mouse::Pressed) {
                const Mouse& m = event.mouse();
                for (const auto& [id, box] : _notification_boxes) {
                    // id 0 is the synthetic countdown row: no store entry to
                    // dismiss, so the click falls through.
                    if (id != 0 && box.Contain(m.x, m.y)) {
                        _state->notifications->dismiss(id);
                        return true;
                    }
                }
            }
            // Esc dismisses the newest notice only while the session is
            // idle: during a turn Esc still interrupts.
            if (event == Event::Escape && !_notification_boxes.empty()
                && _state->session->modal_kind() == 0
                && _state->session->phase() == Session::Phase::IDLE) {
                const auto notifications
                    = _state->notifications->notifications();
                if (!notifications->empty()) {
                    _state->notifications->dismiss(notifications->back().id);
                    return true;
                }
            }
            if (event == Event::CtrlC || event == Event::CtrlD) {
                // A stray Ctrl+C must not throw the user out of a live
                // conversation: confirm first. Empty sessions have nothing
                // to lose and exit directly.
                if (_state->session->has_items()) {
                    _state->session->set_exit_confirm(true);
                } else {
                    _state->on_exit();
                }
                return true;
            }
            if (_selection.handle(event, *_state)) {
                return true;
            }
            if (_handle_link_mouse(event)) {
                return true;
            }
            if (_state->session->exit_confirm()
                || _state->session->modal_kind() != 0) {
                return _modal->OnEvent(event);
            }
            if (_sidechat_status.has_modal && _sidechat_status.has_modal()) {
                return _sidechat->OnEvent(event);
            }
            if (event == Event::CtrlB) {
                _sidebar_override = !_sidebar_shown;
                return true;
            }
            // The sidechat receives all events while visible; hidden, only
            // the toggle shortcut (stale clicks on its last-rendered box
            // must not reach it).
            const bool sidechat_visible = _state->sidechat_open
                && _phase != WorkflowPhase::PLAN
                && (_layout.kind != LayoutCtx::Kind::NARROW
                    || _sidechat_status.focused);
            if (sidechat_visible && _sidechat->OnEvent(event)) {
                return true;
            }
            if (is_sidechat_toggle(event) && _phase != WorkflowPhase::PLAN
                && _sidechat->OnEvent(event)) {
                return true;
            }
            // PLAN: the tab swaps doc/chat on Ctrl+E (no sidechat there).
            if (is_sidechat_toggle(event) && _phase == WorkflowPhase::PLAN
                && _tabs_content->OnEvent(event)) {
                return true;
            }
            if (event == Event::Tab) {
                _set_phase(
                    next_workflow_phase(_phase, _review_available_cached));
                return true;
            }
            if (is_reverse_tab(event)) {
                _set_phase(
                    previous_workflow_phase(_phase, _review_available_cached));
                return true;
            }
            if (event.is_mouse()) {
                const Mouse& m = event.mouse();
                if (m.button == Mouse::Left && m.motion == Mouse::Pressed
                    && _state->sidechat_open && _sidechat_status.focused
                    && _main_pane_box.Contain(m.x, m.y)) {
                    _focus_main();
                }
                if (_tabs->OnEvent(event)) {
                    return true;
                }
                if (_sidebar_interactive && _side->OnEvent(event)) {
                    return true;
                }
            }
            return _tabs_content->OnEvent(event);
        }

        void OnAnimation(animation::Params& params) override
        {
            ComponentBase::OnAnimation(params);
            _sidechat->OnAnimation(params);
            // Expiry is driven by the frame loop, not a timer thread. The
            // frame pulse keeps frames coming while a notice is pending, so
            // the loop does not stall with one still undismissed.
            _state->notifications->dismiss_expired();
        }

        Component ActiveChild() override
        {
            if (_state->sidechat_open && _sidechat_status.focused
                && _phase != WorkflowPhase::PLAN) {
                return _sidechat;
            }
            return ComponentBase::ActiveChild();
        }

        bool _review_available() const
        {
            const auto& environment = _state->environment;
            return environment->ready() && environment->system()->has_git
                && environment->workspace()->project_root.has_value();
        }

        void _sync_review_availability()
        {
            const bool available = _review_available();
            if (available != _review_available_cached) {
                _review_available_cached = available;
                _rebuild_tab_names();
            }
            if (_pending_start_review && _state->environment->ready()) {
                _pending_start_review = false;
                if (available) {
                    _set_phase(WorkflowPhase::REVIEW);
                    return;
                }
            }
            if (!available && _phase == WorkflowPhase::REVIEW) {
                _set_phase(WorkflowPhase::PLAN);
            }
        }

        void _rebuild_tab_names()
        {
            _tab_names = { "Plan", "Build" };
            if (_review_available_cached) {
                _tab_names.emplace_back("Review");
            }
        }

        void _set_phase(WorkflowPhase phase)
        {
            _pending_start_review = false;
            _phase    = phase;
            _selected = static_cast<int>(phase);
            if (const auto mode = workflow_mode(phase)) {
                _state->session->set_mode(*mode);
            }
            _state->review->set_active(phase == WorkflowPhase::REVIEW);
            if (phase != WorkflowPhase::REVIEW) {
                _attach_chat();
            }
            // The sidechat hides in PLAN; keeping focus on a hidden pane
            // would swallow all input.
            if (phase == WorkflowPhase::PLAN || !_sidechat_status.focused) {
                _focus_main();
            }
        }

        // Rendered links resolve against the frame's table: a hover brightens
        // what a press would open. Returns whether the press was consumed.
        bool _handle_link_mouse(Event& event)
        {
            if (!event.is_mouse()) {
                return false;
            }
            const Mouse& m = event.mouse();
            // A modal dims the panes behind it; their links stay inert.
            const bool dimmed = (_state->session->exit_confirm()
                                    || _state->session->modal_kind() != 0
                                    || (_sidechat_status.has_modal
                                        && _sidechat_status.has_modal()))
                && !_modal_box.Contain(m.x, m.y);
            const std::optional<std::string> url
                = dimmed ? std::nullopt : link_target_at(m.x, m.y);
            if (m.motion == Mouse::Moved) {
                if (set_link_hover(url)) {
                    animation::RequestAnimationFrame();
                }
                return false;
            }
            if (!url || m.button != Mouse::Left || m.motion != Mouse::Pressed) {
                return false;
            }
            if (!open_browser(*url) && _state->notifications) {
                _state->notifications->publish(
                    true, "Could not open " + *url + " in a browser.");
            }
            return true;
        }

        void _focus_main()
        {
            if (_selected == static_cast<int>(WorkflowPhase::REVIEW)) {
                _review->TakeFocus();
            } else {
                _chat->TakeFocus();
            }
        }

        // Buttons that open modals (sidebar links, review actions) call
        // TakeFocus, rotating the shared Stacked's active child away from
        // the main column. After the modal closes the rotation persists:
        // the main tree reports unfocused and keystrokes die.
        void _restore_focus_after_modal()
        {
            const bool open = _state->session->exit_confirm()
                || _state->session->modal_kind() != 0;
            if (_modal_was_open && !open) {
                // Tear down the closed modal view immediately so its
                // subscriptions and background workers do not linger until
                // another modal opens.
                (void)_modal->Render();
                if (_phase == WorkflowPhase::PLAN) {
                    _plan_tab->TakeFocus();
                } else {
                    _focus_main();
                }
            }
            _modal_was_open = open;
        }

        // Add detaches from the previous tab: one parent at all times.
        void _attach_chat()
        {
            if (_phase == WorkflowPhase::BUILD) {
                _build_tab->Add(_chat);
            } else {
                _plan_tab->Add(_chat);
            }
        }

        std::shared_ptr<ApplicationState> _state;
        std::shared_ptr<std::atomic<bool>> _alive
            = std::make_shared<std::atomic<bool>>(true);
        SelectionCopier _selection;
        ftxui::Component _sidechat;
        SidechatStatus _sidechat_status;
        SidePanelStatus _side_panel_status;
        Component _side;
        Component _modal;
        Component _status_line;
        Component _chat;
        Component _plan_tab;
        Component _build_tab;
        Component _review;
        ChatHints _chat_hints;
        Component _tabs_content;
        Component _tabs;
        std::map<std::size_t, ftxui::Box> _notification_boxes;
        LayoutCtx _layout = layout_context(0);
        WorkflowPhase _phase { WorkflowPhase::PLAN };
        std::vector<std::string> _tab_names;
        bool _review_available_cached { false };
        bool _pending_start_review { false };
        int _selected { 0 };
        ftxui::Box _main_pane_box { };
        ftxui::Box _modal_box { };
        bool _modal_was_open = false;
        Preferences::Sidebar _last_sidebar_pref
            = Preferences::Sidebar::ADAPTIVE;
        std::optional<bool> _sidebar_override;
        bool _sidebar_shown       = false;
        bool _sidebar_interactive = false;
        // Declared last so subscriptions disconnect before any state they
        // touch is destroyed.
        Signal<>::Subscription _workspace_subscription;
        Signal<>::Subscription _system_subscription;
        Signal<>::Subscription _title_subscription;
        Signal<>::Subscription _config_subscription;
        Signal<>::Subscription _mode_subscription;
        Signal<>::Subscription _notification_subscription;
    };

    // The import wizard belongs to a fresh install: no config document yet,
    // or one without any provider. A source is still required; with none
    // found the connect prompt opens directly.
    bool migration_wizard_due(const ApplicationState& state,
        const std::vector<MigrationSource>& sources)
    {
        std::error_code ec;
        const bool first_run
            = !std::filesystem::exists(config_path(), ec) || ec;
        if (!first_run && !state.providers->config().providers.empty()) {
            return false;
        }
        return !sources.empty();
    }

} // namespace

ftxui::Component make_repl_root(
    std::shared_ptr<ApplicationState> state, ftxui::ScreenInteractive* screen)
{
    return ftxui::Make<Repl>(std::move(state), screen);
}

int run_repl(std::shared_ptr<ApplicationState> state)
{
    if (!is_interactive_terminal()) {
        std::println("imza requires an interactive terminal");
        return 1;
    }
    MainThreadQueue& main_thread = *state->main_thread;

    ScreenInteractive screen = ScreenInteractive::FullscreenAlternateScreen();
    screen.ForceHandleCtrlC(false);
    // The store carries no terminal knowledge; the terminal layer encodes
    // its alerts here. Only the interactive root installs this, so headless
    // and child states stay silent.
    const bool osc9         = terminal_supports_osc9();
    auto alert_subscription = state->notifications->subscribe_to_alert(
        [osc9](const std::string& message) {
            std::cout << terminal_notification_sequence(osc9, message)
                      << std::flush;
        });
    auto task_subscription
        = main_thread.subscribe_to_change([&screen, &main_thread] {
              screen.Post([&main_thread] { main_thread.drain(); });
              screen.PostEvent(Event::Custom);
          });
    BracketedPasteMode bracketed_paste(screen);
    KittyKeyboardMode kitty_keyboard(screen);
    state->on_exit = [&screen, &bracketed_paste, &kitty_keyboard] {
        bracketed_paste.disable();
        kitty_keyboard.disable();
        screen.Exit();
    };
    state->providers->ensure_catalog_fresh();
    state->environment->check_for_updates(
        IMZA_VERSION, state->config->snapshot()->preferences.update_checks);
    const std::vector<MigrationSource> sources = migration_sources();
    if (migration_wizard_due(*state, sources)) {
        MigrateModal wizard;
        for (const MigrationSource& source : sources) {
            wizard.sources.push_back({ source.id, source.label });
        }
        imza::enqueue_user_modal(*state, std::move(wizard));
    } else if (state->providers->config().providers.empty()) {
        imza::enqueue_user_modal(
            *state, SettingsModal::on(SettingsTabId::CONNECTIONS));
    }
    auto app = normalize_keys(make_repl_root(state, &screen));
    // The pulse keeps frames arriving at spinner-step rate while anything
    // animates: components no longer sustain the request loop themselves.
    // Declared after the screen so its wake callback dies first.
    imza::FramePulse frame_pulse(
        std::chrono::milliseconds(SPINNER_FRAME_MS),
        [state] {
            const bool sidechat_busy = state->sidechat_open
                && state->sidechat != nullptr
                && (state->sidechat->session->phase() != Session::Phase::IDLE
                    || state->sidechat->session->compaction_running());
            return state->session->phase() != Session::Phase::IDLE
                || state->session->compaction_running() || sidechat_busy
                || !state->credentials->ready() || !state->environment->ready()
                || state->subagents->running_count(false) > 0
                || !state->notifications->notifications()->empty();
        },
        [] { animation::RequestAnimationFrame(); });
    // Empty callback: FTXUI only posts Event::Custom after selection changes
    // when one is registered; SelectionCopier consumes it.
    screen.SelectionChange([] { });
    screen.Loop(app);
    kitty_keyboard.disable();
    bracketed_paste.disable();
    if (!state->session->has_items()) {
        return 0;
    }
    const bool saved = state->sessions->save(*state->session) == Status::OK;
    if (saved) {
        print_session_saved_box(*state->sessions);
    }
    return saved ? 0 : 1;
}

} // namespace imza
