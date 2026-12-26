#pragma once

#include <ftxui/component/component_base.hpp>
#include <ftxui/component/component_options.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/mouse.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/box.hpp>
#include <ftxui/screen/color.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/modal.h"
#include "common/tool_call.h"
#include "conversation/session.h"
#include "network/network.h"
#include "permissions/permission_store.h"
#include "platform/config.h"
#include "runtime/notification_store.h"
#include "workspace/skills.h"

namespace imza {

class Session;
class MainThreadQueue;
struct ApplicationState;
struct ReviewHunk;
struct ReviewLine;
struct RepositoryState;

struct LayoutCtx {
    enum class Kind { WIDE, NARROW };
    static constexpr int WIDE_THRESHOLD = 100;
    static constexpr int LEFT_WIDTH     = 40;
    static constexpr int RIGHT_WIDTH    = 50;
    Kind kind                           = Kind::NARROW;
    int width                           = 0;
    int height                          = 0;
};

using LayoutFn = std::function<LayoutCtx()>;

inline const ftxui::Color PANEL_COLOR       = ftxui::Color::RGB(33, 36, 40);
inline const ftxui::Color PANEL_FG          = ftxui::Color::RGB(228, 231, 235);
inline const ftxui::Color PANEL_FG_DIM      = ftxui::Color::RGB(146, 152, 160);
inline const ftxui::Color PANEL_BORDER      = ftxui::Color::RGB(72, 79, 88);
inline const ftxui::Color PANEL_COLOR_FOCUS = ftxui::Color::RGB(45, 50, 56);
inline const ftxui::Color DIFF_ADDITION_BG  = ftxui::Color::RGB(25, 57, 45);
inline const ftxui::Color DIFF_DELETION_BG  = ftxui::Color::RGB(63, 37, 42);
inline const ftxui::Color HL_RED            = ftxui::Color::RGB(247, 114, 114);
inline const ftxui::Color HL_GREEN          = ftxui::Color::RGB(126, 231, 135);
inline const ftxui::Color HL_YELLOW         = ftxui::Color::RGB(242, 204, 96);
inline const ftxui::Color HL_BLUE           = ftxui::Color::RGB(121, 192, 255);
inline const ftxui::Color HL_MAGENTA        = ftxui::Color::RGB(210, 168, 255);
inline const ftxui::Color HL_CYAN           = ftxui::Color::RGB(104, 216, 232);

// Colours of one drawing surface: PANEL_THEME for Imza's own panels,
// TERMINAL_THEME for text laid directly on the terminal background. An
// empty background leaves the surface showing through.
struct Theme {
    ftxui::Color text;
    ftxui::Color dim;
    ftxui::Color red;
    ftxui::Color green;
    ftxui::Color yellow;
    ftxui::Color blue;
    ftxui::Color magenta;
    ftxui::Color cyan;
    std::optional<ftxui::Color> code_background;
    std::optional<ftxui::Color> quote_background;
};

inline const Theme TERMINAL_THEME = {
    .text             = ftxui::Color::Default,
    .dim              = ftxui::Color::GrayDark,
    .red              = ftxui::Color::Red,
    .green            = ftxui::Color::Green,
    .yellow           = ftxui::Color::Yellow,
    .blue             = ftxui::Color::Blue,
    .magenta          = ftxui::Color::Magenta,
    .cyan             = ftxui::Color::Cyan,
    .code_background  = std::nullopt,
    .quote_background = std::nullopt,
};

inline const Theme PANEL_THEME = {
    .text             = PANEL_FG,
    .dim              = PANEL_FG_DIM,
    .red              = HL_RED,
    .green            = HL_GREEN,
    .yellow           = HL_YELLOW,
    .blue             = HL_BLUE,
    .magenta          = HL_MAGENTA,
    .cyan             = HL_CYAN,
    .code_background  = PANEL_COLOR,
    .quote_background = PANEL_COLOR_FOCUS,
};

inline constexpr int MODAL_MAX_WIDTH = 100;
// The notification overlay sits at the bottom right, lifted this many rows
// clear of the status line and input hints.
inline constexpr int NOTIFICATION_BOTTOM_MARGIN = 7;
// Every notice is this wide, so the stack stays aligned and the progress
// rule has a constant denominator; longer messages wrap.
inline constexpr int NOTIFICATION_WIDTH = 36;
// The exit confirmation is a compact dialog, not a content modal.
inline constexpr int EXIT_CONFIRM_WIDTH = 52;
// Streaming tail playout: the view releases queued characters at a paced
// rate instead of materializing each arrival burst at once. The release
// budget rises with the backlog but never past the display ceiling, so the
// queue (not the network) decides the cadence, and a burst drains smoothly
// after the turn ends. The markdown re-parse stays gated by
// TRAILING_MARKDOWN_INTERVAL regardless.
// Pacing is time-proportional so it holds whatever cadence renders fire at:
// a release is at most 8 chars per 15ms of elapsed time (~530 chars/s
// steady), at least 1 char per 15ms, and otherwise drains 1/15 of the
// remaining backlog per 15ms.
// Backlogs beyond PLAYOUT_HARD_CAP snap to full text instead of animating
// (tool-call result insertions, compaction, restored turns).
inline constexpr std::size_t PLAYOUT_HARD_CAP = 4000;

// The streaming chat tail's markdown re-parse cadence. Matched to the
// stream-update batch period (src/turn/stream_updates.cpp) so the tail
// advances every batch, i.e. visibly per arrived chunk of characters.
// Tests sleep across it to assert the deferral.
inline constexpr auto TRAILING_MARKDOWN_INTERVAL
    = std::chrono::milliseconds(20);
// Wider frame for the side-by-side diff viewer, which needs two panes of
// readable code; every other modal keeps MODAL_MAX_WIDTH.
inline constexpr int DIFF_VIEWER_MODAL_MAX_WIDTH = 160;
// Keeps the narrow sidebar scroll viewport visible while it overflows.
inline constexpr int SIDEBAR_MIN_ROWS = 3;

// Spinner pacing is wall-clock based so animation speed does not follow the
// render loop's frame rate: one spinner step per SPINNER_FRAME_MS of
// accumulated wall time.
inline constexpr int SPINNER_FRAME_MS = 45;

int modal_max_width(const ModalPayload& modal);

std::string fit(const std::string& text, int width);
// Byte ranges [begin, end) of the visual rows of one logical line wrapped to
// `width` display columns. Breaks after spaces when one fits, else hard-wraps.
std::vector<std::pair<std::size_t, std::size_t>> wrap_row_ranges(
    std::string_view line, int width);
// Invokes `fn(begin, line)` for every logical line of `body`: the text
// between newlines, with `begin` its byte offset. A trailing newline yields a
// final empty line, matching the wrapping callers.
void for_each_line(std::string_view body,
    const std::function<void(std::size_t, std::string_view)>& fn);
// Wraps every logical line of `body`; always returns at least one row.
std::vector<std::string> wrap_text(std::string_view body, int width);
ftxui::Element wrapped_input_element(std::string_view content,
    std::size_t cursor, int width, std::string_view placeholder,
    bool focused = true);

ftxui::Element panel(ftxui::Element e);

// Redraw-on-change callback for a UI component's signal subscriptions.
// Publishers run on arbitrary threads, so the frame request is marshalled
// through the state's main-thread queue; the weak reference keeps a
// subscription from outliving the state it redraws.
std::function<void()> redraw_on_change(
    const std::shared_ptr<ApplicationState>& state);

LayoutCtx layout_context(int width, int height = 0);

ftxui::Component space_activates(
    ftxui::Component child, std::function<void()> on_space);

ftxui::InputOption field_option(std::string* content, int* cursor,
    std::string placeholder, std::function<void()> on_change = { },
    std::function<void()> on_enter = { });
ftxui::InputOption password_option(std::string* content, int* cursor,
    std::string placeholder, std::function<void()> on_change = { });
ftxui::Component make_input(ftxui::InputOption option);
// Multi-line variant for longer prose; Enter submits, MULTILINE_KEY adds
// a line.
ftxui::InputOption multiline_field_option(std::string* content, int* cursor,
    std::string placeholder, std::function<void()> on_change = { });
ftxui::Component action_button(std::string label,
    std::function<void()> on_click, const ftxui::Color& color = PANEL_BORDER,
    const ftxui::Color& color_focussed = PANEL_COLOR_FOCUS);
// Live-label variant: every frame renders the current value of *label.
ftxui::Component action_button(const std::string* label,
    std::function<void()> on_click, const ftxui::Color& color = PANEL_BORDER,
    const ftxui::Color& color_focussed = PANEL_COLOR_FOCUS);
ftxui::Component inline_link_button(std::function<ftxui::Element()> render,
    std::function<void()> on_click,
    const ftxui::Color& inactive_color = PANEL_FG_DIM);
// Mouse-only link that never takes focus. Emphasis follows hover, so a pane
// hosting it cannot lose its input cursor to it (see chat.cpp). `fill` lays the
// element out across the whole row instead of sizing it to its content.
ftxui::Component hover_link(std::function<ftxui::Element()> render,
    std::function<void()> on_click,
    const ftxui::Color& inactive_color = PANEL_FG_DIM, bool fill = false);
ftxui::Component split_hover_link(std::string primary, std::string secondary,
    std::function<void()> on_click,
    const ftxui::Color& primary_color   = HL_GREEN,
    const ftxui::Color& secondary_color = PANEL_FG_DIM);
// Mouse-driven horizontal tab strip. A click updates `selected` without
// taking keyboard focus, so a pane hosting it keeps its input cursor; the
// host owns keyboard navigation (Tab/Shift+Tab) and reacts via `on_change`.
ftxui::Component make_tab_bar(std::vector<std::string>* entries, int* selected,
    std::function<void()> on_change = { });
// Link text for markdown: paints the OSC 8 escape and records its cells, so
// a left press opens the URL even where the terminal reports clicks to imza.
ftxui::Decorator clickable_link(std::string url);
// The frame's link table, rebuilt by the root every render.
void clear_link_targets();
std::optional<std::string> link_target_at(int x, int y);
// Sets the link under the pointer; returns whether it changed.
bool set_link_hover(std::optional<std::string> url);
std::string elapsed_text(std::chrono::milliseconds elapsed);
std::string compact_number(std::uint64_t n);
std::string money_text(double cost);
ftxui::Element hint_bar(std::string hint);
// The shared busy spinner in `color`.
ftxui::Element dim_spinner(int frame, const ftxui::Color& color = PANEL_FG_DIM);
ftxui::Element vertical_space(int height);
ftxui::Element status_text(const std::string& text, bool ok);
ftxui::Elements modal_header(std::string title, std::string subtitle = "");
// Label for one document of the session sequence: plan revision #0 is
// the "Initial Plan", later ones "Plan Revision - N"; build logs are
// "Build Notes - N"; handoff reports are "Handoff Report - N". Each kind
// numbers independently from 1.
std::string document_label(SessionDoc::Kind kind, std::size_t plan_index,
    std::size_t build_index, std::size_t handoff_index);
// Per-entry labels for the whole sequence, counting each kind
// independently (they interleave).
std::vector<std::string> document_labels(
    const std::vector<SessionDoc>& documents);

// ◉/○ for single choice, ▣/☐ for multi choice.
std::string choice_marker(bool multi, bool selected);
ftxui::Element choice_label(std::string label, bool selected, bool focused);
bool move_list_cursor(const ftxui::Event& event, int& cursor, int count);

// Captures the unclipped content height of a child element (yframe renders
// report the clipped viewport instead).
ftxui::Decorator capture_content_height(int* out);
ftxui::Decorator capture_content_height(std::function<void(int)> out);

struct ScrollView {
    int scroll         = 0;
    int content_height = 0;
    ftxui::Box box { };

    int viewport_lines() const;
    int max_scroll() const;
    void scroll_lines(int delta);
};

// Renders a viewport over `content` driven by `view`'s scroll offset.
ftxui::Element scroll_viewport(ftxui::Element content, ScrollView& view);
// Shared arrow/page/home/end/wheel handling for a scroll_viewport.
bool scroll_viewport_event(ScrollView& view, ftxui::Event& event);

struct VirtualListWindow {
    std::size_t begin = 0;
    std::size_t end   = 0;
    int before        = 0;
    int after         = 0;
};

class VirtualListState {
public:
    explicit VirtualListState(int estimated_height = 3);

    void reset(std::size_t count);
    void resize(std::size_t count);
    int set_height(std::size_t index, int height);
    int total_height() const;
    VirtualListWindow window(int scroll, int viewport, int overscan) const;

private:
    void _rebuild_offsets() const;

    int _estimated_height = 3;
    std::vector<int> _heights;
    mutable std::vector<std::int64_t> _offsets;
    mutable bool _offsets_dirty = true;
};

struct ModelRow {
    std::string connection_id;
    std::string model_id;
    std::string name;
    std::string tag;
    std::string provider;
    std::optional<Capabilities> capabilities;
};

ModelRow make_model_row(const std::string& connection_id,
    const std::string& provider_name, const ModelInfo& info);
ftxui::Element model_picker_row(const ModelRow& row, bool selected);

// "image · pdf" labels for advertised input modalities; empty when the
// capabilities are unknown or advertise neither.
std::string capability_tags(const std::optional<Capabilities>& capabilities);

// Filterable model list shared by the model pickers.
struct ModelPickList {
    std::vector<ModelRow> rows;
    std::vector<std::size_t> visible;
    int selected = 0;
    std::string filter;
    int filter_cursor = 0;
    ScrollView view;

    void refill_visible();
    void move(int delta);
    const ModelRow* chosen() const;
};

// The picker's filter input, wired to refill the visible rows; `pick` must
// outlive the returned component.
ftxui::Component make_model_pick_filter(ModelPickList& pick);
// Shared picker event flow: arrows move the selection, Return calls
// `on_submit`, other events reach `container`. Modal-specific keys
// (refresh, cancel) are handled by the caller before this.
bool handle_model_pick_event(ModelPickList& pick, ftxui::Component container,
    ftxui::Event& event, std::function<void()> on_submit);
// Appends one row element per visible model entry.
void append_model_pick_rows(const ModelPickList& pick, ftxui::Elements& rows);
// Clamps `view.scroll` so `selected` is on screen; one row is one line.
void keep_selection_visible(ScrollView& view, int selected, int count);
// Row cap for the model picker's list viewport; longer lists scroll.
inline constexpr int MODEL_PICK_MAX_ROWS = 14;

// Picker modal body: header, filter row, `status_row` (fetch progress,
// when given), `empty_state` when no row is visible, the visible rows in
// a viewport that follows the selection, and the hint bar.
ftxui::Element render_model_pick(const std::string& title,
    ftxui::Component filter, ModelPickList& pick, ftxui::Element status_row,
    ftxui::Element empty_state, std::string hint);

// Indices of `rows` whose `match` text contains the lowercased, trimmed
// `filter`. Empty filter selects every row.
std::vector<std::size_t> filter_visible(const std::string& filter,
    std::size_t row_count,
    const std::function<std::string(std::size_t)>& match);

// Filterable id/label picker shared by the Connections and MCP tabs: type
// to narrow, arrows to choose, Enter to commit. The host owns what a
// committed id means; the kit owns the buffer, the visible rows, and the
// open/closed state.
struct PickerList {
    std::vector<std::string> ids;
    std::vector<std::string> labels;
    std::string buffer;
    int cursor   = 0;
    int selected = 0;
    bool open    = false;

    // Rebuilds the visible rows from `entries`, keeping those whose id or
    // label contains the lowercased, trimmed buffer.
    void refill(
        const std::vector<std::pair<std::string, std::string>>& entries);
    // The selected id; false when nothing is visible.
    bool chosen(std::string& id) const;
    // The selected row's label, or empty.
    std::string selected_label() const;
    // Collapses the list, restoring the buffer to the selected label.
    void close();
};

// The picker's filter input: typing opens the list and calls `on_change`;
// Enter calls `on_enter` (the host commits and moves focus). `picker` must
// outlive the returned component.
ftxui::Component make_picker_input(PickerList& picker, std::string placeholder,
    std::function<void()> on_change = { },
    std::function<void()> on_enter  = { });
// The picker's rows under the input, indented past `label_width`; `noun` is
// the pluralized row noun ("provider"/"server").
ftxui::Element picker_area(
    const PickerList& picker, int label_width, std::string_view noun);
// Key handling for an open picker overlay: arrows move, Escape closes
// it, Return calls `on_commit`, everything else reaches `container`.
// Returns false when the event is none of those and `container` is null.
bool handle_picker_event(PickerList& picker, ftxui::Component container,
    const ftxui::Event& event, std::function<void()> on_commit);

// Armed inline-removal state for a row list: which rows are asking "remove
// this?", plus the two derived queries every host needs.
struct ConfirmState {
    std::map<int, bool> armed;

    bool any() const
    {
        return std::ranges::any_of(
            armed, [](const auto& entry) { return entry.second; });
    }
    bool armed_at(int index) const
    {
        return armed.count(index) != 0 && armed.at(index);
    }
    bool empty() const { return armed.empty(); }
    void arm(int index) { armed[index] = true; }
    void disarm(int index) { armed.erase(index); }
    void clear() { armed.clear(); }
};

// One cursor step for the annotatable panes (Plan, Review): arrows move by
// one, PageUp/PageDown by ten, Home/End jump to the ends. Returns the new
// selection, or nullopt when the event is not a navigation key.
std::optional<int> pane_navigation(
    const ftxui::Event& event, int selected, int count);

// The row under a left press, or nullopt when the event is not a press or no
// box contains it. `rows` maps each box to the row index it selects.
std::optional<int> pane_hit_test(ftxui::Event& event,
    const std::deque<ftxui::Box>& boxes, const std::vector<int>& rows);

// The inline remove confirmation every row-list modal shares: a "Remove"
// button, or the Yes/No pair once the row is arming. The host owns what
// removal means and where the row's focus goes.
ftxui::Components confirm_buttons(bool confirming,
    std::function<void()> on_remove, std::function<void()> on_yes,
    std::function<void()> on_no);

// Row-list cursor shared by the picker modals: arrows walk the rows, moving
// past the last one enters the add form, and moving up from the form returns
// to the last row.
struct RowCursor {
    enum class Move { NONE, ROW, ENTER_ADD, LEAVE_ADD };

    int selected = 0;
    bool in_add  = false;

    // `count` rows, `has_add_form` false for a list with no add form (the
    // cursor then clamps).
    Move move(int delta, int count, bool has_add_form = true);
};

ftxui::Element render_markdown_element(
    std::string_view md, int width, const Theme& theme = PANEL_THEME);

// One rendered block of a markdown document: the pretty element, the
// block's first source line (the edit anchor), and its 1-based start line.
struct MarkdownBlock {
    ftxui::Element element;
    std::string source;
    int line = 0;
};

// Renders `md` as one element per top-level block (paragraph, list item,
// table, code block, quote); heading blocks delimit sections. Boundaries
// come from cmark positions, so hash characters inside fenced code never
// split a block.
std::vector<MarkdownBlock> render_markdown_blocks(
    std::string_view md, int width, const Theme& theme = PANEL_THEME);

bool syntax_type_supported(std::string_view type);
std::string syntax_type_for_path(std::string_view path);
// One vector of visual-row elements per logical line of `code`.
std::vector<std::vector<ftxui::Element>> highlight_code_wrapped(
    std::string_view code, std::string_view type, int width,
    const Theme& theme = PANEL_THEME);
// Flattened visual rows of `code`: highlighted when the language is
// supported, else wrapped text in the theme's text colour.
ftxui::Elements highlighted_rows(std::string_view code, std::string_view syntax,
    int width, const Theme& theme = PANEL_THEME);

inline constexpr std::string_view MULTILINE_KEY = "Shift+Enter";

// Only the kitty keyboard protocol and xterm modifyOtherKeys distinguish
// these from the unmodified key; Terminal.app sends neither.
inline bool is_newline_key(const ftxui::Event& event)
{
    return event == ftxui::Event::Special("\x1B[13;2u")     // kitty CSI u
        || event == ftxui::Event::Special("\x1B[27;2;13~"); // modifyOtherKeys
}
// Alt+Backspace is deliberately unbound: macOS terminals without
// Option-as-Meta send a bare DEL, indistinguishable from Backspace.
inline bool is_delete_word(const ftxui::Event& event)
{
    return event == ftxui::Event::Special("\x1B[3;5~")       // Ctrl, xterm
        || event == ftxui::Event::Special("\x1B[127;5u")     // Ctrl, kitty
        || event == ftxui::Event::Special("\x1B[27;5;127~")  // Ctrl, mOK
        || event == ftxui::Event::Special("\x1B[127;2u")     // Shift, kitty
        || event == ftxui::Event::Special("\x1B[27;2;127~"); // Shift, mOK
}
inline bool is_clear_input(const ftxui::Event& event)
{
    return event == ftxui::Event::Special("\x1B[3;2~")  // modifyOtherKeys
        || event == ftxui::Event::Special("\x1B[3;2u"); // kitty CSI u
}
// Flag 1 (disambiguate) only: Esc, Tab and every ctrl/alt combination
// then arrive as "CSI code[;mods]u", which FTXUI parses as opaque Specials.
inline constexpr std::string_view KITTY_KEYBOARD_PUSH = "\x1B[>1u";
inline constexpr std::string_view KITTY_KEYBOARD_POP  = "\x1B[<u";

namespace kitty_detail {

    struct KittyKey {
        int code      = 0;
        int modifiers = 1;
    };

    inline std::optional<KittyKey> parse_kitty_key(const std::string& raw)
    {
        constexpr std::string_view PREFIX = "\x1B[";
        if (raw.size() < 4
            || std::string_view(raw).substr(0, PREFIX.size()) != PREFIX
            || raw.back() != 'u') {
            return std::nullopt;
        }
        const auto to_int = [](std::string_view digits) {
            int value = 0;
            for (const char d : digits) {
                if (d < '0' || d > '9') {
                    return -1;
                }
                value = value * 10 + (d - '0');
            }
            return digits.empty() ? -1 : value;
        };
        const std::string_view body = std::string_view(raw).substr(
            PREFIX.size(), raw.size() - PREFIX.size() - 1);
        const std::size_t semi = body.find(';');
        KittyKey key;
        key.code = to_int(
            semi == std::string_view::npos ? body : body.substr(0, semi));
        if (semi != std::string_view::npos) {
            key.modifiers = to_int(body.substr(semi + 1));
        }
        if (key.code < 0 || key.modifiers < 1) {
            return std::nullopt;
        }
        return key;
    }

    // Modifiers are 1 + bitfield: shift=1, alt=2, ctrl=4.
    inline constexpr int KITTY_SHIFT = 1;
    inline constexpr int KITTY_ALT   = 2;
    inline constexpr int KITTY_CTRL  = 4;

    inline bool kitty_has(int modifiers, int bit)
    {
        return ((modifiers - 1) & bit) != 0;
    }

} // namespace kitty_detail

inline ftxui::Event normalize_kitty_event(const ftxui::Event& event)
{
    if (event.is_character() || event.is_mouse()) {
        return event;
    }
    const auto key = kitty_detail::parse_kitty_key(event.input());
    if (!key) {
        return event;
    }
    using kitty_detail::kitty_has;
    const int m      = key->modifiers;
    const int code   = key->code;
    const bool shift = kitty_has(m, kitty_detail::KITTY_SHIFT);
    const bool alt   = kitty_has(m, kitty_detail::KITTY_ALT);
    const bool ctrl  = kitty_has(m, kitty_detail::KITTY_CTRL);
    // Enter and Backspace stay legacy under flag 1; Esc and Tab do not.
    if (m == 1) {
        switch (code) {
        case 9: return ftxui::Event::Tab;
        case 27: return ftxui::Event::Escape;
        default: return event;
        }
    }
    if (code == 9 && shift && !alt && !ctrl) {
        return ftxui::Event::TabReverse;
    }
    // The key code is unshifted, so Shift drops out; non-letters keep
    // their raw sequence for the Shift+Enter / Shift+Backspace bindings.
    const int letter = code >= 'A' && code <= 'Z' ? code - 'A' + 'a' : code;
    if (letter < 'a' || letter > 'z') {
        return event;
    }
    const char c0 = static_cast<char>(letter - 'a' + 1);
    if (ctrl && alt) {
        return ftxui::Event::Special(std::string("\x1B") + c0);
    }
    if (ctrl) {
        return ftxui::Event::Special(std::string(1, c0));
    }
    if (alt) {
        return ftxui::Event::Special(
            std::string("\x1B") + static_cast<char>(letter));
    }
    return event;
}

inline bool is_bracketed_paste_begin(const ftxui::Event& event)
{
    return event == ftxui::Event::Special("\x1B[200~");
}
inline bool is_bracketed_paste_end(const ftxui::Event& event)
{
    return event == ftxui::Event::Special("\x1B[201~");
}
inline bool is_sidechat_toggle(const ftxui::Event& event)
{
    return event == ftxui::Event::CtrlE;
}
inline void insert_newline_at(std::string& text, int& cursor)
{
    text.insert(static_cast<std::size_t>(cursor), "\n");
    ++cursor;
}
void delete_word_before(std::string& text, int& cursor);

// Wheel and page scroll steps shared by the scrollers; arrows stay
// component-specific.
inline constexpr int SCROLL_WHEEL_STEP = 5;
inline std::optional<int> scroll_step(ftxui::Event& event, int viewport_lines)
{
    if (event.is_mouse()) {
        if (event.mouse().button == ftxui::Mouse::WheelUp) {
            return -SCROLL_WHEEL_STEP;
        }
        if (event.mouse().button == ftxui::Mouse::WheelDown) {
            return SCROLL_WHEEL_STEP;
        }
        return std::nullopt;
    }
    if (event == ftxui::Event::PageUp) {
        return -std::max(1, viewport_lines - 1);
    }
    if (event == ftxui::Event::PageDown) {
        return std::max(1, viewport_lines - 1);
    }
    return std::nullopt;
}

struct ReviewLineHighlights {
    std::vector<ftxui::Element> old_side;
    std::vector<ftxui::Element> new_side;
};

using ReviewHighlights
    = std::unordered_map<const ReviewLine*, ReviewLineHighlights>;
void append_review_hunk_highlights(ReviewHighlights& cache,
    const ReviewHunk& hunk, std::string_view path, int review_width,
    bool side_by_side);
ftxui::Element review_line_background(ftxui::Element row,
    std::optional<ftxui::Color> change_background, bool selected);

ftxui::Element card(ftxui::Element body,
    std::optional<ftxui::Color> bg = std::nullopt, bool pad = true);
ftxui::Element section_title(
    std::string_view title, ftxui::Color color = PANEL_FG_DIM);
ftxui::Element code_block(const std::string& code, const std::string& lang,
    int width, const Theme& theme = PANEL_THEME);
ftxui::Element code_block_with_lines(const std::string& code,
    const std::string& lang, std::size_t start_line, int width,
    const Theme& theme = PANEL_THEME);
ftxui::Element diff_split(const DiffView& diff, int available_width = 120);
bool diff_row_left_changed(const DiffRow& row);
bool diff_row_right_changed(const DiffRow& row);
// One source for diff glyphs, change backgrounds, and width math.
std::string diff_marker(bool added);
ftxui::Color diff_background(bool added);
int diff_side_width(int width);
int diff_content_width(int width);
// Rows of one rendered diff line: line-number gutter (blank on wrapped
// continuation rows), marker, then the given content rows. `dual_numbers`
// selects the unified old+new gutter; the single-number gutter shows
// `new_no` when set, else `old_no`.
ftxui::Elements diff_line_rows(int number_width, bool dual_numbers,
    std::optional<std::size_t> old_no, std::optional<std::size_t> new_no,
    std::string_view marker, const ftxui::Elements& content_rows);
// Text width of one diff side after the gutter; the highlight cache and
// the row renderer must agree on it.
inline int review_side_content_width(int side_width)
{
    return std::max(1, side_width - 8);
}
int review_content_width(const LayoutCtx& ctx);
ftxui::Element diffstat_chip(std::size_t additions, std::size_t deletions,
    const Theme& theme = PANEL_THEME);
// Draws a canvas module chart as an inline chat element at a fixed
// size that shrinks only when the content is narrower.
ftxui::Element canvas_chart(const CanvasView& view, int available_width,
    const Theme& theme = PANEL_THEME);
// App-wide notification overlay: one bordered card per live notice, the
// most recent last, plus a synthetic row for the session's retry countdown.
// A notice with a deadline carries a remaining-time bar. `row_boxes` receives
// each card's full box, keyed by notification id (0 for the countdown row),
// so the host can hit-test clicks anywhere on the card.
ftxui::Element render_notifications(const std::vector<Notification>& entries,
    const Session& session, std::map<std::size_t, ftxui::Box>& row_boxes);

ftxui::Element render_item(const ConversationItem& item, const LayoutCtx& ctx);
ftxui::Element render_todo(const TodoList& todo, const LayoutCtx& ctx);
// One sidebar context entry: a skill name and whether it is loaded.
struct ContextSkill {
    std::string name;
    bool loaded = false;
};

struct PermissionView {
    bool web_disabled   = false;
    bool shell_disabled = false;
    // Model-facing subagent tool cap; MAX_SUBAGENT_TASKS means unlimited.
    int subagent_limit     = MAX_SUBAGENT_TASKS;
    bool approvals_skipped = false;
    std::vector<std::string> folders;
    std::vector<std::string> commands;
    std::vector<std::string> mcp_servers;
    std::vector<std::string> skills;
};

// `approvals_skipped` comes from PermissionStore::skip_permissions():
// the live value, not the startup flags. `flags` still carries the
// static web/shell capability switches.
PermissionView make_permission_view(RuntimeFlag flags, bool approvals_skipped,
    const PermissionStore::Grants& grants,
    int max_subagents = MAX_SUBAGENT_TASKS);
bool has_custom_permissions(const PermissionView& view);

struct RuntimeEntry {
    std::string label;
    std::string detail;
    bool operator==(const RuntimeEntry&) const = default;
};

// One summary row of the Runtime widget; the first three expand in place,
// PERMISSIONS opens the read-only viewer.
enum class RuntimeRow { FILES, SKILLS, MCP, PERMISSIONS };

struct RuntimeView {
    std::optional<std::string> rules;
    std::vector<std::string> attachments;
    std::vector<ContextSkill> skills;
    std::vector<RuntimeEntry> mcp_connected;
    std::size_t mcp_total = 0;
    PermissionView permissions;
};

bool has_runtime_content(const RuntimeView& view);
// Read-only markdown behind the Permissions row.
std::string runtime_permissions_markdown(const RuntimeView& view);
// One clickable summary row; the caller owns the click behaviour.
using RuntimeRowLink = std::function<ftxui::Component(
    RuntimeRow row, std::string_view label, std::string_view value)>;
// `expanded` names the rows whose entries are listed under them.
ftxui::Element render_runtime_box(const RuntimeView& view,
    const std::set<RuntimeRow>& expanded, const RuntimeRowLink& link);

// Per-chat footer text; the sidechat clears hints and sets its own input
// hint.
struct ChatHints {
    // Content width budget override; the default derives it from the
    // layout (full terminal). Hosts that place the chat in a narrower
    // column (the plan tab's 50/50 split) supply the real column width so
    // items wrap for the slot they render in.
    std::function<int(const LayoutCtx&)> content_width;
    std::string scroll_line = "Ctrl+↑↓ input history · ↑↓ scroll";
    std::string phase_line
        = "Tab next phase · Shift+Tab previous phase · Ctrl+E Sidechat";
    // When set, replaces phase_line each render (the shared chat needs
    // phase-accurate hints without being re-created).
    std::function<std::string()> phase_line_fn;
    std::string placeholder = "Ask anything - type / for commands";
    // Empty selects the default built from MULTILINE_KEY in make_chat;
    // hosts that own the footer (the sidechat) set their own text.
    std::string input_hint;
    // Rendered while the session has no items; off for the sidechat.
    bool empty_state_banner = true;
};

ftxui::Component make_chat(std::shared_ptr<ApplicationState> state,
    LayoutFn layout, struct ChatHints hints = { });

ftxui::Component make_plan_tab(std::shared_ptr<ApplicationState> state,
    LayoutFn layout, ftxui::Component chat);
// Plan annotator pane: renders the document as block rows; focused, it
// accepts annotation keys (c/e/d, s revise, [/] sections) and unfocused
// it renders dim and only scrolls. `focused` is owned by the host tab.
ftxui::Component make_plan_doc(std::shared_ptr<ApplicationState> state,
    LayoutFn layout, const bool* focused);
ftxui::Component make_review(std::shared_ptr<ApplicationState> state,
    LayoutFn layout, WorkflowNavigateFn navigate);
struct SidePanelStatus {
    // Whether the panel's last frame drew no widget.
    std::function<bool()> is_empty;
    // The panel's controls (checkboxes, the commit button) are focusable
    // like any ftxui component; after one handles a click the panel hands
    // focus back so the chat input keeps the cursor.
    std::function<void()> restore_focus;
};

ftxui::Component make_side_panel(std::shared_ptr<ApplicationState> state,
    LayoutFn layout, WorkflowFn workflow, WorkflowNavigateFn navigate,
    SidePanelStatus* status = nullptr);

ftxui::Component make_status_line(std::shared_ptr<ApplicationState> state,
    LayoutFn layout, WorkflowFn workflow);
struct SubscriptionSigninView {
    enum class Phase { IDLE, STARTING, WAITING, FAILED };
    Phase phase = Phase::IDLE;
    std::string code;
    std::string url;
    std::string error;
};
ftxui::Element subscription_signin_element(const SubscriptionSigninView& view);
ftxui::Component make_subscription_signin(
    std::shared_ptr<ApplicationState> state, std::string connection_id,
    std::function<std::string()> label = { });
ftxui::Component make_sessions(std::shared_ptr<ApplicationState> state);
ftxui::Component make_usage(std::shared_ptr<ApplicationState> state);
ftxui::Component make_commit(std::shared_ptr<ApplicationState> state);
// The Settings modal (one tab per configuration area) and the standalone
// model picker behind /model.
ftxui::Component make_settings(std::shared_ptr<ApplicationState> state);
ftxui::Component make_model_picker(std::shared_ptr<ApplicationState> state);
// First-launch import wizard: pick a detected source, then show what landed.
ftxui::Component make_migrate(
    std::shared_ptr<ApplicationState> state, const MigrateModal& modal);
ftxui::Component make_modal(std::shared_ptr<ApplicationState> state);
// Sidechat column: owns its chat pane, modal host, focus state, and mouse
// box. `on_focus` fires when the pane gains or loses attention; `status`
// mirrors pane-private UI state for the app screen (UI thread only).
struct SidechatStatus {
    bool focused = false;
    ftxui::Component modal;
    // Live query: pane is open and a modal payload is pending on its session.
    std::function<bool()> has_modal;
};

ftxui::Component make_sidechat_component(
    std::shared_ptr<ApplicationState> state, std::function<void()> on_focus,
    SidechatStatus& status);

// The interactive composition root: sidebar, tab bar, tab content, status
// line and modal host stacked in the order the screen loop expects. Exposed
// so tests exercise the real root instead of rebuilding it.
ftxui::Component make_repl_root(
    std::shared_ptr<ApplicationState> state, ftxui::ScreenInteractive* screen);

int run_repl(std::shared_ptr<ApplicationState> state);

// Rendered markdown as terminal text (ANSI styled, wrapped at `width`).
std::string render_markdown_to_text(std::string_view md, int width);
// Final one-shot answer: rendered markdown when stdout is a terminal, raw
// text otherwise, so redirected output stays clean markdown.
void print_markdown_output(std::string_view md);
// --update presentation: spinner + stage line on a terminal, plain lines
// otherwise; the install runs after the screen closes. Returns the
// installer exit code.
int run_update_display();

} // namespace imza
