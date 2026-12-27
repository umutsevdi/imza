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
    static constexpr int WIDE_THRESHOLD                   = 100;
    static constexpr int COMPANION_HIDE_SIDEBAR_THRESHOLD = 130;
    static constexpr int LEFT_WIDTH                       = 34;
    static constexpr int RIGHT_WIDTH                      = 50;
    Kind kind                                             = Kind::NARROW;
    int width                                             = 0;
    int height                                            = 0;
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

inline constexpr int MODAL_MAX_WIDTH            = 100;
inline constexpr int NOTIFICATION_BOTTOM_MARGIN = 7;
inline constexpr int NOTIFICATION_WIDTH         = 36;
inline constexpr int EXIT_CONFIRM_WIDTH         = 52;
// Backlogs beyond this snap immediately instead of playout-animating.
inline constexpr std::size_t PLAYOUT_HARD_CAP = 4000;
// Matched to StreamUpdateBuffer's batch cadence; tests sleep across it.
inline constexpr auto TRAILING_MARKDOWN_INTERVAL
    = std::chrono::milliseconds(20);
inline constexpr int DIFF_VIEWER_MODAL_MAX_WIDTH = 160;
inline constexpr int SIDEBAR_MIN_ROWS            = 3;
inline constexpr int SPINNER_FRAME_MS            = 45;

// Wall-clock spinner accumulator resilient to FTXUI's 33ms animation
// hysteresis.
struct SpinnerClock {
    std::chrono::steady_clock::time_point last
        = std::chrono::steady_clock::now();
    std::chrono::milliseconds elapsed { 0 };

    void tick(bool active = true)
    {
        const auto now = std::chrono::steady_clock::now();
        if (active) {
            elapsed += std::chrono::duration_cast<std::chrono::milliseconds>(
                now - last);
        }
        last = now;
    }

    int frame() const
    {
        return static_cast<int>(elapsed.count()) / SPINNER_FRAME_MS;
    }
};

int modal_max_width(const ModalPayload& modal);

std::string fit(const std::string& text, int width);
std::vector<std::pair<std::size_t, std::size_t>> wrap_row_ranges(
    std::string_view line, int width);
void for_each_line(std::string_view body,
    const std::function<void(std::size_t, std::string_view)>& fn);
std::vector<std::string> wrap_text(std::string_view body, int width);
ftxui::Element wrapped_input_element(std::string_view content,
    std::size_t cursor, int width, std::string_view placeholder,
    bool focused = true);

ftxui::Element panel(ftxui::Element e);

// Marshals frame requests from arbitrary publisher threads onto main_thread.
std::function<void()> redraw_on_change(
    const std::shared_ptr<ApplicationState>& state);

LayoutCtx layout_context(int width, int height = 0);
bool sidebar_visible(Preferences::Sidebar mode, LayoutCtx ctx, bool has_content,
    bool companion_open, std::optional<bool> session_override = std::nullopt);

ftxui::Component space_activates(
    ftxui::Component child, std::function<void()> on_space);

ftxui::InputOption field_option(std::string* content, int* cursor,
    std::string placeholder, std::function<void()> on_change = { },
    std::function<void()> on_enter = { });
ftxui::InputOption password_option(std::string* content, int* cursor,
    std::string placeholder, std::function<void()> on_change = { });
ftxui::Component make_input(ftxui::InputOption option);
ftxui::InputOption multiline_field_option(std::string* content, int* cursor,
    std::string placeholder, std::function<void()> on_change = { });
ftxui::Component action_button(std::string label,
    std::function<void()> on_click, const ftxui::Color& color = PANEL_BORDER,
    const ftxui::Color& color_focussed = PANEL_COLOR_FOCUS);
ftxui::Component action_button(const std::string* label,
    std::function<void()> on_click, const ftxui::Color& color = PANEL_BORDER,
    const ftxui::Color& color_focussed = PANEL_COLOR_FOCUS);
ftxui::Component inline_link_button(std::function<ftxui::Element()> render,
    std::function<void()> on_click,
    const ftxui::Color& inactive_color = PANEL_FG_DIM);
// Mouse-only link that never takes focus so host inputs keep their cursor.
ftxui::Component hover_link(std::function<ftxui::Element()> render,
    std::function<void()> on_click,
    const ftxui::Color& inactive_color = PANEL_FG_DIM, bool fill = false);
ftxui::Component split_hover_link(std::string primary, std::string secondary,
    std::function<void()> on_click,
    const ftxui::Color& primary_color   = HL_GREEN,
    const ftxui::Color& secondary_color = PANEL_FG_DIM);
ftxui::Component make_tab_bar(std::vector<std::string>* entries, int* selected,
    std::function<void()> on_change = { });
// Emits OSC 8 escape and records hit-test cells for mouse-reporting terminals.
ftxui::Decorator clickable_link(std::string url);
void clear_link_targets();
std::optional<std::string> link_target_at(int x, int y);
bool set_link_hover(std::optional<std::string> url);
std::string elapsed_text(std::chrono::milliseconds elapsed);
std::string compact_number(std::uint64_t n);
std::string money_text(double cost);
ftxui::Element hint_bar(std::string hint);
ftxui::Element dim_spinner(int frame, const ftxui::Color& color = PANEL_FG_DIM);
ftxui::Element vertical_space(int height);
ftxui::Element status_text(const std::string& text, bool ok);
inline ftxui::Element error_line(const std::string& error)
{
    return error.empty() ? ftxui::text("") : status_text(error, false);
}
ftxui::Elements modal_header(std::string title, std::string subtitle = "");
std::string document_label(SessionDoc::Kind kind, std::size_t plan_index,
    std::size_t build_index, std::size_t handoff_index);
std::vector<std::string> document_labels(
    const std::vector<SessionDoc>& documents);

std::string choice_marker(bool multi, bool selected);
ftxui::Element choice_label(std::string label, bool selected, bool focused);
bool move_list_cursor(const ftxui::Event& event, int& cursor, int count);

// Captures unclipped child height (yframe reports the clipped viewport height).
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

ftxui::Element scroll_viewport(ftxui::Element content, ScrollView& view);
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
std::string capability_tags(const std::optional<Capabilities>& capabilities);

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

ftxui::Component make_model_pick_filter(ModelPickList& pick);
bool handle_model_pick_event(ModelPickList& pick, ftxui::Component container,
    ftxui::Event& event, std::function<void()> on_submit);
void append_model_pick_rows(const ModelPickList& pick, ftxui::Elements& rows);
void keep_selection_visible(ScrollView& view, int selected, int count);
inline constexpr int MODEL_PICK_MAX_ROWS = 14;

ftxui::Element render_model_pick(const std::string& title,
    ftxui::Component filter, ModelPickList& pick, ftxui::Element status_row,
    ftxui::Element empty_state, std::string hint);

std::vector<std::size_t> filter_visible(const std::string& filter,
    std::size_t row_count,
    const std::function<std::string(std::size_t)>& match);

struct PickerList {
    std::vector<std::string> ids;
    std::vector<std::string> labels;
    std::string buffer;
    int cursor   = 0;
    int selected = 0;
    bool open    = false;

    void refill(
        const std::vector<std::pair<std::string, std::string>>& entries);
    bool chosen(std::string& id) const;
    std::string selected_label() const;
    void close();
};

ftxui::Component make_picker_input(PickerList& picker, std::string placeholder,
    std::function<void()> on_change = { },
    std::function<void()> on_enter  = { });
ftxui::Element picker_area(
    const PickerList& picker, int label_width, std::string_view noun);
bool handle_picker_event(PickerList& picker, ftxui::Component container,
    const ftxui::Event& event, std::function<void()> on_commit);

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

std::optional<int> pane_navigation(
    const ftxui::Event& event, int selected, int count);
std::optional<int> pane_hit_test(ftxui::Event& event,
    const std::deque<ftxui::Box>& boxes, const std::vector<int>& rows);

ftxui::Components confirm_buttons(bool confirming,
    std::function<void()> on_remove, std::function<void()> on_yes,
    std::function<void()> on_no);

struct RowCursor {
    enum class Move { NONE, ROW, ENTER_ADD, LEAVE_ADD };

    int selected = 0;
    bool in_add  = false;

    Move move(int delta, int count, bool has_add_form = true);
};

ftxui::Element render_markdown_element(
    std::string_view md, int width, const Theme& theme = PANEL_THEME);

struct MarkdownBlock {
    ftxui::Element element;
    std::string source;
    int line = 0;
};

std::vector<MarkdownBlock> render_markdown_blocks(
    std::string_view md, int width, const Theme& theme = PANEL_THEME);

bool syntax_type_supported(std::string_view type);
std::string syntax_type_for_path(std::string_view path);
std::vector<std::vector<ftxui::Element>> highlight_code_wrapped(
    std::string_view code, std::string_view type, int width,
    const Theme& theme = PANEL_THEME);
ftxui::Elements highlighted_rows(std::string_view code, std::string_view syntax,
    int width, const Theme& theme = PANEL_THEME);

inline constexpr std::string_view MULTILINE_KEY = "Shift+Enter";

inline bool is_newline_key(const ftxui::Event& event)
{
    return event == ftxui::Event::Special("\x1B[13;2u")
        || event == ftxui::Event::Special("\x1B[27;2;13~");
}
// Alt+Backspace is left unbound: macOS without Option-as-Meta sends bare DEL.
inline bool is_delete_word(const ftxui::Event& event)
{
    return event == ftxui::Event::Special("\x1B[3;5~")
        || event == ftxui::Event::Special("\x1B[127;5u")
        || event == ftxui::Event::Special("\x1B[27;5;127~")
        || event == ftxui::Event::Special("\x1B[127;2u")
        || event == ftxui::Event::Special("\x1B[27;2;127~");
}
inline bool is_clear_input(const ftxui::Event& event)
{
    return event == ftxui::Event::Special("\x1B[3;2~")
        || event == ftxui::Event::Special("\x1B[3;2u");
}
// Flag 1 (disambiguate) only: Esc, Tab, and ctrl/alt arrive as CSI u.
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

    // Kitty modifiers are 1 + bitfield: shift=1, alt=2, ctrl=4.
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
std::string diff_marker(bool added);
ftxui::Color diff_background(bool added);
int diff_side_width(int width);
int diff_content_width(int width);
ftxui::Elements diff_line_rows(int number_width, bool dual_numbers,
    std::optional<std::size_t> old_no, std::optional<std::size_t> new_no,
    std::string_view marker, const ftxui::Elements& content_rows);
inline int review_side_content_width(int side_width)
{
    return std::max(1, side_width - 8);
}
int review_content_width(const LayoutCtx& ctx);
ftxui::Element diffstat_chip(std::size_t additions, std::size_t deletions,
    const Theme& theme = PANEL_THEME);
ftxui::Element canvas_chart(const CanvasView& view, int available_width,
    const Theme& theme = PANEL_THEME);
ftxui::Element render_notifications(const std::vector<Notification>& entries,
    const Session& session, std::map<std::size_t, ftxui::Box>& row_boxes);

ftxui::Element render_item(const ConversationItem& item, const LayoutCtx& ctx);
ftxui::Element render_todo(const TodoList& todo, const LayoutCtx& ctx);

struct ContextSkill {
    std::string name;
    bool loaded = false;
};

struct PermissionView {
    bool web_disabled        = false;
    WebAccessMode web_access = WebAccessMode::RELAXED;
    bool shell_disabled      = false;
    int subagent_limit       = MAX_SUBAGENT_TASKS;
    bool approvals_skipped   = false;
    std::vector<std::string> folders;
    std::vector<std::string> commands;
    std::vector<std::string> domains;
    std::vector<std::string> mcp_servers;
    std::vector<std::string> skills;
};

PermissionView make_permission_view(RuntimeFlag flags, bool approvals_skipped,
    const PermissionStore::Grants& grants,
    int max_subagents = MAX_SUBAGENT_TASKS,
    WebAccessMode web_access = WebAccessMode::RELAXED);
bool has_custom_permissions(const PermissionView& view);

struct RuntimeEntry {
    std::string label;
    std::string detail;
    bool operator==(const RuntimeEntry&) const = default;
};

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
std::string runtime_permissions_markdown(const RuntimeView& view);
using RuntimeRowLink = std::function<ftxui::Component(
    RuntimeRow row, std::string_view label, std::string_view value)>;
ftxui::Element render_runtime_box(const RuntimeView& view,
    const std::set<RuntimeRow>& expanded, const RuntimeRowLink& link);

struct ChatHints {
    std::function<int(const LayoutCtx&)> content_width;
    std::string scroll_line = "Ctrl+↑↓ input history · ↑↓ scroll";
    std::string phase_line
        = "Tab next phase · Shift+Tab previous phase · Ctrl+E Sidechat";
    std::function<std::string()> phase_line_fn;
    std::string placeholder = "Ask anything - type / for commands";
    std::string input_hint;
    bool empty_state_banner = true;
};

ftxui::Component make_chat(std::shared_ptr<ApplicationState> state,
    LayoutFn layout, struct ChatHints hints = { });
ftxui::Component make_plan_tab(std::shared_ptr<ApplicationState> state,
    LayoutFn layout, ftxui::Component chat);
ftxui::Component make_plan_doc(std::shared_ptr<ApplicationState> state,
    LayoutFn layout, const bool* focused);
ftxui::Component make_review(std::shared_ptr<ApplicationState> state,
    LayoutFn layout, WorkflowNavigateFn navigate);

struct SidePanelStatus {
    std::function<bool()> is_empty;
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
ftxui::Component make_settings(std::shared_ptr<ApplicationState> state);
ftxui::Component make_model_picker(std::shared_ptr<ApplicationState> state);
ftxui::Component make_migrate(
    std::shared_ptr<ApplicationState> state, const MigrateModal& modal);
ftxui::Component make_modal(std::shared_ptr<ApplicationState> state);

struct SidechatStatus {
    bool focused = false;
    ftxui::Component modal;
    std::function<bool()> has_modal;
};

ftxui::Component make_sidechat_component(
    std::shared_ptr<ApplicationState> state, std::function<void()> on_focus,
    SidechatStatus& status);
ftxui::Component make_repl_root(
    std::shared_ptr<ApplicationState> state, ftxui::ScreenInteractive* screen);

int run_repl(std::shared_ptr<ApplicationState> state);
std::string render_markdown_to_text(std::string_view md, int width);
void print_markdown_output(std::string_view md);
int run_update_display();

} // namespace imza
