#pragma once

#include <ftxui/component/component_base.hpp>
#include <ftxui/component/component_options.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/box.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/modal.h"
#include "common/notification_store.h"
#include "common/tool_call.h"
#include "conversation/session.h"
#include "network/network.h"
#include "platform/config.h"
#include "frontends/tui/theme.h"

namespace imza {

struct ApplicationState;
struct ReviewHunk;
struct ReviewLine;

int modal_max_width(const ModalPayload& modal);

// Text wrapping, layout, & formatting
std::string fit(const std::string& text, int width);
std::vector<std::pair<std::size_t, std::size_t>> wrap_row_ranges(
    std::string_view line, int width);
void for_each_line(std::string_view body,
    const std::function<void(std::size_t, std::string_view)>& fn);
std::vector<std::string> wrap_text(std::string_view body, int width);
ftxui::Element wrapped_input_element(std::string_view content,
    std::size_t cursor, int width, std::string_view placeholder,
    bool focused = true);
LayoutCtx layout_context(int width, int height = 0);
bool sidebar_visible(Preferences::Sidebar mode, LayoutCtx ctx, bool has_content,
    bool companion_open, std::optional<bool> session_override = std::nullopt);
std::string elapsed_text(std::chrono::milliseconds elapsed);
std::string compact_number(std::uint64_t n);
std::string money_text(double cost);
std::string document_label(SessionDoc::Kind kind, std::size_t plan_index,
    std::size_t build_index, std::size_t handoff_index);
std::vector<std::string> document_labels(
    const std::vector<SessionDoc>& documents);

// Widgets, buttons, inputs, & links
ftxui::Element panel(ftxui::Element e);
std::function<void()> redraw_on_change(
    const std::shared_ptr<ApplicationState>& state);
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
ftxui::Component hover_link(std::function<ftxui::Element()> render,
    std::function<void()> on_click,
    const ftxui::Color& inactive_color = PANEL_FG_DIM, bool fill = false);
ftxui::Component split_hover_link(std::string primary, std::string secondary,
    std::function<void()> on_click,
    const ftxui::Color& primary_color   = HL_GREEN,
    const ftxui::Color& secondary_color = PANEL_FG_DIM);
ftxui::Component make_tab_bar(std::vector<std::string>* entries, int* selected,
    std::function<void()> on_change = { });
ftxui::Decorator clickable_link(std::string url);
void clear_link_targets();
std::optional<std::string> link_target_at(int x, int y);
bool set_link_hover(std::optional<std::string> url);
ftxui::Element hint_bar(std::string hint);
ftxui::Element dim_spinner(int frame, const ftxui::Color& color = PANEL_FG_DIM);
ftxui::Element vertical_space(int height);
ftxui::Element status_text(const std::string& text, bool ok);
inline ftxui::Element error_line(const std::string& error)
{
    return error.empty() ? ftxui::text("") : status_text(error, false);
}
ftxui::Elements modal_header(std::string title, std::string subtitle = "");
ftxui::Element card(ftxui::Element body,
    std::optional<ftxui::Color> bg = std::nullopt, bool pad = true);
ftxui::Element section_title(
    std::string_view title, ftxui::Color color = PANEL_FG_DIM);
std::string choice_marker(bool multi, bool selected);
ftxui::Element choice_label(std::string label, bool selected, bool focused);
bool move_list_cursor(const ftxui::Event& event, int& cursor, int count);

// Scrolling & virtual lists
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

// Pickers & row-list helpers
struct ModelRow {
    std::string connection_id = { };
    std::string model_id = { };
    std::string name = { };
    std::string tag = { };
    std::string provider = { };
    std::optional<Capabilities> capabilities = std::nullopt;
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

// Markdown, syntax highlighting, diffs, canvas, & notifications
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
ftxui::Element code_block(const std::string& code, const std::string& lang,
    int width, const Theme& theme = PANEL_THEME);
ftxui::Element code_block_with_lines(const std::string& code,
    const std::string& lang, std::size_t start_line, int width,
    const Theme& theme = PANEL_THEME);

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

} // namespace imza
