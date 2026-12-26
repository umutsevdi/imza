#include "app/application_state.h"
#include "common/util.h"
#include "ui/ui.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <format>
#include <ftxui/component/animation.hpp>
#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/canvas.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>
#include <ftxui/screen/string.hpp>
#include <functional>
#include <iterator>
#include <memory>
#include <numbers>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace imza {

ModelRow make_model_row(const std::string& connection_id,
    const std::string& provider_name, const ModelInfo& info)
{
    ModelRow row;
    row.connection_id = connection_id;
    row.model_id      = info.id;
    const auto slash  = info.id.find('/');
    row.name = slash == std::string::npos ? info.id : info.id.substr(slash + 1);
    row.tag
        = slash == std::string::npos ? provider_name : info.id.substr(0, slash);
    row.provider     = provider_name;
    row.capabilities = info.capabilities;
    return row;
}

void delete_word_before(std::string& text, int& cursor)
{
    const std::size_t end = static_cast<std::size_t>(
        std::clamp(cursor, 0, static_cast<int>(text.size())));
    // Multi-byte glyphs end in continuation bytes; the lead byte carries
    // the character class.
    const auto lead_before = [&text](std::size_t at) {
        while (
            at > 0 && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80) {
            --at;
        }
        return at;
    };
    // Any non-ASCII glyph counts as a word character: the C locale's
    // isalnum rejects the lead byte of every accented letter.
    const auto word_at = [&text, &lead_before](std::size_t at) {
        const unsigned char lead
            = static_cast<unsigned char>(text[lead_before(at)]);
        return lead >= 0x80 || std::isalnum(lead) || lead == '_';
    };
    std::size_t start = end;
    while (start > 0 && !word_at(start - 1) && text[start - 1] != '\n') {
        start = lead_before(start - 1);
    }
    while (start > 0 && word_at(start - 1)) {
        start = lead_before(start - 1);
    }
    text.erase(start, end - start);
    cursor = static_cast<int>(start);
}

std::string capability_tags(const std::optional<Capabilities>& capabilities)
{
    if (!capabilities) {
        return "";
    }
    const bool image = has_capability(*capabilities, Capabilities::IMAGE);
    const bool pdf   = has_capability(*capabilities, Capabilities::PDF);
    if (image && pdf) {
        return "image · pdf";
    }
    return image ? "image" : pdf ? "pdf" : "";
}

ftxui::Element model_picker_row(const ModelRow& row, bool selected)
{
    std::vector<ftxui::Element> columns {
        ftxui::text(selected ? "› " : "  "),
        ftxui::text(row.name),
        ftxui::filler(),
    };
    const std::string tags = capability_tags(row.capabilities);
    if (!tags.empty()) {
        columns.push_back(ftxui::text(tags + " · ") | ftxui::dim);
    }
    columns.push_back(ftxui::text(row.tag) | ftxui::dim);
    ftxui::Element e = ftxui::hbox(std::move(columns));
    if (selected) {
        e = std::move(e) | ftxui::bold;
    }
    return e;
}

std::vector<std::size_t> filter_visible(const std::string& filter,
    std::size_t row_count, const std::function<std::string(std::size_t)>& match)
{
    const std::string needle = to_lower(trim(filter));
    std::vector<std::size_t> visible;
    for (std::size_t i = 0; i < row_count; ++i) {
        if (!needle.empty()
            && to_lower(match(i)).find(needle) == std::string::npos) {
            continue;
        }
        visible.push_back(i);
    }
    return visible;
}

void ModelPickList::refill_visible()
{
    visible = filter_visible(filter, rows.size(), [this](std::size_t i) {
        return rows[i].model_id + ' ' + rows[i].name + ' ' + rows[i].provider;
    });
}

void ModelPickList::move(int delta)
{
    if (visible.empty()) {
        return;
    }
    selected
        = std::clamp(selected + delta, 0, static_cast<int>(visible.size()) - 1);
    keep_selection_visible(view, selected, static_cast<int>(visible.size()));
}

void keep_selection_visible(ScrollView& view, int selected, int count)
{
    if (count <= 0) {
        return;
    }
    selected      = std::clamp(selected, 0, count - 1);
    const int end = view.scroll + std::max(1, view.viewport_lines());
    if (selected < view.scroll) {
        view.scroll = selected;
    } else if (selected >= end) {
        view.scroll = selected - std::max(1, view.viewport_lines()) + 1;
    }
    view.scroll = std::clamp(
        view.scroll, 0, std::max(0, count - view.viewport_lines()));
}

const ModelRow* ModelPickList::chosen() const
{
    if (visible.empty() || selected >= static_cast<int>(visible.size())) {
        return nullptr;
    }
    return &rows[visible[static_cast<std::size_t>(selected)]];
}

ftxui::Component make_model_pick_filter(ModelPickList& pick)
{
    return make_input(field_option(
        &pick.filter, &pick.filter_cursor, "filter models", [&pick] {
            pick.selected = 0;
            pick.refill_visible();
        }));
}

void append_model_pick_rows(const ModelPickList& pick, ftxui::Elements& rows)
{
    for (int i = 0; i < static_cast<int>(pick.visible.size()); ++i) {
        const ModelRow& row
            = pick.rows[pick.visible[static_cast<std::size_t>(i)]];
        rows.push_back(model_picker_row(row, i == pick.selected));
    }
}

bool handle_model_pick_event(ModelPickList& pick, ftxui::Component container,
    ftxui::Event& event, std::function<void()> on_submit)
{
    const int count = static_cast<int>(pick.visible.size());
    if (event == ftxui::Event::ArrowDown || event == ftxui::Event::ArrowUp) {
        pick.move(event == ftxui::Event::ArrowDown ? 1 : -1);
        return true;
    }
    if (event == ftxui::Event::Home) {
        pick.selected = 0;
        keep_selection_visible(pick.view, 0, count);
        return true;
    }
    if (event == ftxui::Event::End) {
        pick.selected = std::max(0, count - 1);
        keep_selection_visible(pick.view, pick.selected, count);
        return true;
    }
    if (event == ftxui::Event::PageUp || event == ftxui::Event::PageDown) {
        const int page = std::max(1, pick.view.viewport_lines() - 1);
        pick.move(event == ftxui::Event::PageDown ? page : -page);
        return true;
    }
    if (event.is_mouse()
        && (event.mouse().button == ftxui::Mouse::WheelUp
            || event.mouse().button == ftxui::Mouse::WheelDown)) {
        pick.move(event.mouse().button == ftxui::Mouse::WheelDown
                ? SCROLL_WHEEL_STEP
                : -SCROLL_WHEEL_STEP);
        return true;
    }
    if (event == ftxui::Event::Return) {
        on_submit();
        return true;
    }
    return container ? container->OnEvent(event) : false;
}

ftxui::Element render_model_pick(const std::string& title,
    ftxui::Component filter, ModelPickList& pick, ftxui::Element status_row,
    ftxui::Element empty_state, std::string hint)
{
    ftxui::Elements rows = modal_header(title);
    rows.push_back(filter->Render() | ftxui::xflex);
    if (status_row) {
        rows.push_back(std::move(status_row));
    }
    if (pick.visible.empty() && empty_state) {
        rows.push_back(std::move(empty_state));
    }
    ftxui::Elements list;
    append_model_pick_rows(pick, list);
    keep_selection_visible(
        pick.view, pick.selected, static_cast<int>(pick.visible.size()));
    rows.push_back(scroll_viewport(ftxui::vbox(std::move(list)), pick.view)
        | ftxui::xflex
        | ftxui::size(ftxui::HEIGHT, ftxui::LESS_THAN, MODEL_PICK_MAX_ROWS));
    rows.push_back(ftxui::separatorEmpty());
    rows.push_back(hint_bar(std::move(hint)));
    return ftxui::vbox(std::move(rows)) | ftxui::xflex;
}

void PickerList::refill(
    const std::vector<std::pair<std::string, std::string>>& entries)
{
    const std::string needle = to_lower(trim(buffer));
    ids.clear();
    labels.clear();
    selected = 0;
    for (const auto& [id, label] : entries) {
        if (!needle.empty() && to_lower(label).find(needle) == std::string::npos
            && to_lower(id).find(needle) == std::string::npos) {
            continue;
        }
        ids.push_back(id);
        labels.push_back(label);
    }
}

bool PickerList::chosen(std::string& id) const
{
    if (ids.empty() || selected >= static_cast<int>(ids.size())) {
        return false;
    }
    id = ids[static_cast<std::size_t>(selected)];
    return true;
}

std::string PickerList::selected_label() const
{
    if (ids.empty() || selected >= static_cast<int>(labels.size())) {
        return buffer;
    }
    return labels[static_cast<std::size_t>(selected)];
}

void PickerList::close()
{
    buffer = selected_label();
    cursor = static_cast<int>(buffer.size());
    open   = false;
}

ftxui::Component make_picker_input(PickerList& picker, std::string placeholder,
    std::function<void()> on_change, std::function<void()> on_enter)
{
    return make_input(field_option(
        &picker.buffer, &picker.cursor, std::move(placeholder),
        [&picker, on_change = std::move(on_change)] {
            picker.open = true;
            if (on_change) {
                on_change();
            }
        },
        [&picker, on_enter = std::move(on_enter)] {
            if (!picker.open) {
                return;
            }
            if (on_enter) {
                on_enter();
            } else {
                picker.close();
            }
        }));
}

ftxui::Element picker_area(
    const PickerList& picker, int label_width, std::string_view noun)
{
    const std::string pad(static_cast<std::size_t>(label_width) + 2, ' ');
    ftxui::Elements rows;
    if (!picker.open) {
        return ftxui::vbox(std::move(rows));
    }
    rows.push_back(
        ftxui::text(pad + std::to_string(picker.ids.size()) + " "
            + std::string(noun) + (picker.ids.size() == 1 ? "" : "s"))
        | ftxui::dim);
    if (picker.ids.empty()) {
        rows.push_back(
            ftxui::text(pad + "no matching " + std::string(noun) + "s")
            | ftxui::dim);
        return ftxui::vbox(std::move(rows));
    }
    for (int i = 0; i < static_cast<int>(picker.labels.size()); ++i) {
        const bool selected = i == picker.selected;
        ftxui::Element e    = ftxui::text(pad + (selected ? "› " : "  ")
            + picker.labels[static_cast<std::size_t>(i)]);
        if (selected) {
            e = std::move(e) | ftxui::bold | ftxui::color(PANEL_FG);
        } else {
            e = std::move(e) | ftxui::color(PANEL_FG_DIM);
        }
        rows.push_back(std::move(e));
    }
    return ftxui::vbox(std::move(rows));
}

bool handle_picker_event(PickerList& picker, ftxui::Component container,
    const ftxui::Event& event, std::function<void()> on_commit)
{
    if (event == ftxui::Event::ArrowDown || event == ftxui::Event::ArrowUp) {
        move_list_cursor(
            event, picker.selected, static_cast<int>(picker.ids.size()));
        return true;
    }
    if (event == ftxui::Event::Escape) {
        picker.close();
        return true;
    }
    if (event == ftxui::Event::Return) {
        if (on_commit) {
            on_commit();
        } else {
            picker.close();
        }
        return true;
    }
    return container && container->OnEvent(event);
}

std::optional<int> pane_navigation(
    const ftxui::Event& event, int selected, int count)
{
    if (count <= 0) {
        return std::nullopt;
    }
    const auto clamp
        = [count](int value) { return std::clamp(value, 0, count - 1); };
    if (event == ftxui::Event::ArrowUp) {
        return clamp(selected - 1);
    }
    if (event == ftxui::Event::ArrowDown) {
        return clamp(selected + 1);
    }
    if (event == ftxui::Event::PageUp) {
        return clamp(selected - 10);
    }
    if (event == ftxui::Event::PageDown) {
        return clamp(selected + 10);
    }
    if (event == ftxui::Event::Home) {
        return 0;
    }
    if (event == ftxui::Event::End) {
        return count - 1;
    }
    return std::nullopt;
}

std::optional<int> pane_hit_test(ftxui::Event& event,
    const std::deque<ftxui::Box>& boxes, const std::vector<int>& rows)
{
    if (!event.is_mouse()) {
        return std::nullopt;
    }
    const ftxui::Mouse& mouse = event.mouse();
    if (mouse.button != ftxui::Mouse::Left
        || mouse.motion != ftxui::Mouse::Pressed) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < boxes.size() && i < rows.size(); ++i) {
        if (boxes[i].Contain(mouse.x, mouse.y)) {
            return rows[i];
        }
    }
    return std::nullopt;
}

ftxui::Components confirm_buttons(bool confirming,
    std::function<void()> on_remove, std::function<void()> on_yes,
    std::function<void()> on_no)
{
    if (!confirming) {
        return { action_button("Remove", std::move(on_remove)) };
    }
    return { action_button("Yes", std::move(on_yes)),
        ftxui::Renderer([] { return ftxui::text(" "); }),
        action_button("No", std::move(on_no)) };
}

RowCursor::Move RowCursor::move(int delta, int count, bool has_add_form)
{
    if (count == 0) {
        if (has_add_form && !in_add) {
            in_add = true;
            return Move::ENTER_ADD;
        }
        return Move::NONE;
    }
    if (delta > 0 && has_add_form && (in_add || selected >= count - 1)) {
        in_add = true;
        return Move::ENTER_ADD;
    }
    if (delta < 0 && in_add) {
        in_add   = false;
        selected = count - 1;
        return Move::LEAVE_ADD;
    }
    selected = std::clamp(selected + delta, 0, count - 1);
    return Move::ROW;
}

std::string document_label(SessionDoc::Kind kind, std::size_t plan_index,
    std::size_t build_index, std::size_t handoff_index)
{
    if (kind == SessionDoc::Kind::BUILD) {
        return "Build Notes - " + std::to_string(build_index);
    }
    if (kind == SessionDoc::Kind::HANDOFF) {
        return "Handoff Report - " + std::to_string(handoff_index);
    }
    return plan_index == 0 ? std::string("Initial Plan")
                           : "Plan Revision - " + std::to_string(plan_index);
}

std::vector<std::string> document_labels(
    const std::vector<SessionDoc>& documents)
{
    std::vector<std::string> labels;
    labels.reserve(documents.size());
    std::size_t plans    = 0;
    std::size_t builds   = 0;
    std::size_t handoffs = 0;
    for (const SessionDoc& doc : documents) {
        if (doc.kind == SessionDoc::Kind::BUILD) {
            labels.push_back(document_label(doc.kind, 0, ++builds, 0));
        } else if (doc.kind == SessionDoc::Kind::HANDOFF) {
            labels.push_back(document_label(doc.kind, 0, 0, ++handoffs));
        } else {
            labels.push_back(document_label(doc.kind, plans++, 0, 0));
        }
    }
    return labels;
}

std::string compact_number(std::uint64_t n)
{
    const auto scaled
        = [n](double divisor) { return static_cast<double>(n) / divisor; };
    char buf[32];
    if (n >= 1'000'000) {
        const double m = scaled(1'000'000.0);
        std::snprintf(buf, sizeof(buf), m >= 10 ? "%.0fM" : "%.1fM", m);
        return buf;
    }
    if (n >= 1'000) {
        const double k = scaled(1'000.0);
        std::snprintf(buf, sizeof(buf), k >= 10 ? "%.0fK" : "%.1fK", k);
        return buf;
    }
    return std::to_string(n);
}

std::string money_text(double cost)
{
    std::ostringstream o;
    o << '$' << std::fixed << std::setprecision(cost >= 1.0 ? 2 : 3) << cost;
    return o.str();
}

std::string choice_marker(bool multi, bool selected)
{
    return multi ? (selected ? "▣ " : "☐ ") : (selected ? "◉ " : "○ ");
}

ftxui::Element hint_bar(std::string hint)
{
    return ftxui::hbox(
        { ftxui::filler(), ftxui::text(std::move(hint)) | ftxui::dim });
}

ftxui::Element dim_spinner(int frame, const ftxui::Color& color)
{
    return ftxui::spinner(15, static_cast<std::size_t>(frame))
        | ftxui::color(color);
}

ftxui::Element vertical_space(int height)
{
    return ftxui::text("")
        | ftxui::size(ftxui::HEIGHT, ftxui::EQUAL, std::max(0, height));
}

ftxui::Element status_text(const std::string& text, bool ok)
{
    return ftxui::text(text)
        | (ok ? ftxui::color(HL_GREEN) : ftxui::color(HL_RED));
}

ftxui::Element choice_label(std::string label, bool selected, bool focused)
{
    ftxui::Element e = ftxui::text(std::move(label));
    if (focused) {
        e = std::move(e) | ftxui::bold | ftxui::color(PANEL_FG)
            | ftxui::inverted;
    } else if (selected) {
        e = std::move(e) | ftxui::bold | ftxui::color(PANEL_FG);
    } else {
        e = std::move(e) | ftxui::color(PANEL_FG_DIM);
    }
    return e;
}

bool move_list_cursor(const ftxui::Event& event, int& cursor, int count)
{
    if (event == ftxui::Event::ArrowDown && cursor + 1 < count) {
        ++cursor;
        return true;
    }
    if (event == ftxui::Event::ArrowUp && cursor > 0) {
        --cursor;
        return true;
    }
    return false;
}

namespace {
    int glyph_width(std::string_view glyph)
    {
        const int width = ftxui::string_width(glyph);
        return width < 1 ? 1 : width;
    }
} // namespace

std::string fit(const std::string& value, int width)
{
    const std::size_t max = static_cast<std::size_t>(std::max(width, 0));
    std::string out;
    std::size_t seen = 0;
    std::size_t i    = 0;
    while (i < value.size() && seen < max) {
        const auto lead = static_cast<unsigned char>(value[i]);
        const std::size_t length
            = std::min(utf8_sequence_length(lead), value.size() - i);
        if (seen + 1 == max && i + length < value.size()) {
            return out + "…";
        }
        out.append(value, i, length);
        ++seen;
        i += length;
    }
    out.append(max - seen, ' ');
    return out;
}

std::vector<std::pair<std::size_t, std::size_t>> wrap_row_ranges(
    std::string_view line, int width)
{
    const std::size_t max = static_cast<std::size_t>(std::max(width, 1));
    std::vector<std::pair<std::size_t, std::size_t>> rows;
    std::size_t row_begin = 0;
    std::size_t row_width = 0;
    std::size_t break_at  = std::string_view::npos;
    std::size_t i         = 0;
    while (i < line.size()) {
        const std::size_t length
            = std::min(utf8_sequence_length(line[i]), line.size() - i);
        const std::size_t glyph
            = static_cast<std::size_t>(glyph_width(line.substr(i, length)));
        if (row_width + glyph > max && i > row_begin) {
            if (break_at != std::string_view::npos && break_at > row_begin) {
                rows.emplace_back(row_begin, break_at);
                i = break_at;
            } else {
                rows.emplace_back(row_begin, i);
            }
            row_begin = i;
            row_width = 0;
            break_at  = std::string_view::npos;
            continue;
        }
        row_width += glyph;
        if (line[i] == ' ') {
            break_at = i + 1;
        }
        i += length;
    }
    rows.emplace_back(row_begin, line.size());
    return rows;
}
void for_each_line(std::string_view body,
    const std::function<void(std::size_t, std::string_view)>& fn)
{
    std::size_t line_begin = 0;
    while (line_begin <= body.size()) {
        const std::size_t newline = body.find('\n', line_begin);
        const std::size_t line_end
            = newline == std::string_view::npos ? body.size() : newline;
        fn(line_begin, body.substr(line_begin, line_end - line_begin));
        if (newline == std::string_view::npos) {
            break;
        }
        line_begin = newline + 1;
    }
}

std::vector<std::string> wrap_text(std::string_view body, int width)
{
    std::vector<std::string> out;
    for_each_line(body, [&](std::size_t, std::string_view line) {
        for (const auto& [begin, end] : wrap_row_ranges(line, width)) {
            out.emplace_back(line.substr(begin, end - begin));
        }
    });
    return out;
}

ftxui::Element wrapped_input_element(std::string_view content,
    std::size_t cursor, int width, std::string_view placeholder, bool focused)
{
    using namespace ftxui;

    if (content.empty()) {
        return text(placeholder) | dim;
    }

    cursor = std::min(cursor, content.size());
    Elements rows;
    for_each_line(content, [&](std::size_t line_begin, std::string_view line) {
        for (const auto& [begin, end] : wrap_row_ranges(line, width)) {
            const std::size_t row_begin = line_begin + begin;
            const std::size_t row_end   = line_begin + end;
            const bool cursor_here      = cursor >= row_begin
                && (cursor < row_end
                    || (cursor == row_end && end == line.size()));
            if (!cursor_here) {
                rows.push_back(text(line.substr(begin, end - begin)));
                continue;
            }

            const std::size_t local_cursor = cursor - line_begin;
            const std::string_view before
                = line.substr(begin, local_cursor - begin);
            const std::size_t glyph_end = local_cursor < line.size()
                ? std::min(line.size(),
                      local_cursor
                          + utf8_sequence_length(
                              static_cast<unsigned char>(line[local_cursor])))
                : local_cursor;
            Element cursor_cell         = text(local_cursor < line.size()
                    ? line.substr(local_cursor, glyph_end - local_cursor)
                    : std::string_view(" "));
            if (focused) {
                cursor_cell = std::move(cursor_cell) | focusCursorBarBlinking;
            }
            rows.push_back(hbox({ text(before), std::move(cursor_cell),
                text(line.substr(glyph_end, end - glyph_end)) }));
        }
    });
    return vbox(std::move(rows));
}

LayoutCtx layout_context(int width, int height)
{
    return { width >= LayoutCtx::WIDE_THRESHOLD ? LayoutCtx::Kind::WIDE
                                                : LayoutCtx::Kind::NARROW,
        width, height };
}

bool sidebar_visible(Preferences::Sidebar mode, LayoutCtx ctx, bool has_content,
    bool companion_open, std::optional<bool> session_override)
{
    if (session_override.has_value()) {
        if (!*session_override) {
            return false;
        }
        return ctx.kind == LayoutCtx::Kind::WIDE || has_content;
    }
    switch (mode) {
    case Preferences::Sidebar::OFF: return false;
    case Preferences::Sidebar::ALWAYS_ON:
        return ctx.kind == LayoutCtx::Kind::WIDE || has_content;
    case Preferences::Sidebar::ADAPTIVE:
        if (!has_content) {
            return false;
        }
        if (ctx.kind == LayoutCtx::Kind::WIDE && companion_open
            && ctx.width < LayoutCtx::COMPANION_HIDE_SIDEBAR_THRESHOLD) {
            return false;
        }
        return true;
    }
    return false;
}

using namespace ftxui;

namespace {

    std::string error_sentence(std::string message)
    {
        std::string trimmed(trim(message));
        if (trimmed.empty()) {
            return trimmed;
        }
        trimmed.front() = static_cast<char>(
            std::toupper(static_cast<unsigned char>(trimmed.front())));
        return ensure_sentence_end(std::move(trimmed));
    }

} // namespace

namespace {

    Color notification_accent(bool error) { return error ? HL_RED : HL_GREEN; }

    float remaining_fraction(std::chrono::steady_clock::time_point deadline,
        std::chrono::milliseconds ttl)
    {
        if (ttl.count() <= 0) {
            return 0.0f;
        }
        const auto remaining
            = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now())
                  .count();
        return std::clamp(
            static_cast<float>(remaining) / static_cast<float>(ttl.count()),
            0.0f, 1.0f);
    }

    // A run of `count` copies of a multi-byte glyph. The box-drawing
    // character is three UTF-8 bytes, so it must be repeated as a string; a
    // char literal would truncate it to one byte and render nothing.
    std::string repeat_glyph(std::string_view glyph, int count)
    {
        std::string out;
        out.reserve(glyph.size() * static_cast<std::size_t>(count));
        for (int i = 0; i < count; ++i) {
            out += glyph;
        }
        return out;
    }

    // One notice at a fixed width: the message wrapped to the inner width,
    // and a rule beneath it whose accent part drains as the notice ages. The
    // whole card reflects into `row_box`, so a click anywhere dismisses it.
    Element notification_row(
        bool error, std::string message, float progress, Box& row_box)
    {
        // Not named WIDTH: that would shadow ftxui's direction enum.
        constexpr int card_width = NOTIFICATION_WIDTH;
        constexpr int inner      = card_width - 2;
        // One column of padding each side, shared by the text and the rule so
        // the bar lines up with the message.
        constexpr int content = inner - 2;
        const Color accent    = notification_accent(error);

        Elements body;
        for (const std::string& row : wrap_text(message, content)) {
            body.push_back(hbox(
                { text(" "), text(row) | color(PANEL_FG) | xflex, text(" ") }));
        }
        {
            constexpr std::string_view RULE = "─";
            const int left
                = std::clamp(static_cast<int>(progress * content), 0, content);
            body.push_back(hbox({
                text(" "),
                text(repeat_glyph(RULE, left)) | color(accent),
                text(repeat_glyph(RULE, content - left))
                    | color(PANEL_COLOR_FOCUS),
                text(" "),
            }));
        }
        return vbox(std::move(body)) | borderStyled(ROUNDED, accent)
            | size(ftxui::WIDTH, EQUAL, card_width) | reflect(row_box)
            | bgcolor(PANEL_COLOR);
    }

} // namespace

Element render_notifications(const std::vector<Notification>& entries,
    const Session& session, std::map<std::size_t, Box>& row_boxes)
{
    Elements rows;
    // The retry countdown has no store entry (it is live session state), so
    // it renders as a synthetic row above the published notices.
    if (const auto countdown = session.retry_countdown()) {
        auto remaining = std::chrono::duration_cast<std::chrono::seconds>(
            countdown->deadline - std::chrono::steady_clock::now())
                             .count();
        remaining                 = std::max<std::int64_t>(remaining, 0);
        const std::string message = countdown->stalled
            ? "Connection stalled - retrying in " + std::to_string(remaining)
                + "s…"
            : "Rate limited - retrying in " + std::to_string(remaining) + "s…";
        rows.push_back(notification_row(false, message,
            remaining_fraction(countdown->deadline, countdown->ttl),
            row_boxes[0]));
    }
    for (const Notification& entry : entries) {
        rows.push_back(
            notification_row(entry.error, error_sentence(entry.description),
                remaining_fraction(entry.expires_at, entry.ttl),
                row_boxes[entry.id]));
    }
    if (rows.empty()) {
        return text("");
    }
    return vbox(std::move(rows));
}

namespace {
    std::size_t digit_width(std::size_t n) { return std::to_string(n).size(); }

    Element code_block_frame(Elements body, const Color& bg, bool highlighted)
    {
        Element inner = vbox(std::move(body));
        Element block = hbox({ text(" "), std::move(inner) | xflex, text(" ") })
            | bgcolor(bg);
        return highlighted ? std::move(block) : std::move(block) | dim;
    }

} // namespace

Elements highlighted_rows(std::string_view code, std::string_view syntax,
    int width, const Theme& theme)
{
    Elements out;
    if (!syntax_type_supported(syntax)) {
        for (const std::string& segment : wrap_text(code, width)) {
            out.push_back(text(segment) | color(theme.text));
        }
        return out;
    }
    for (std::vector<Element>& rows :
        highlight_code_wrapped(code, syntax, width, theme)) {
        std::move(rows.begin(), rows.end(), std::back_inserter(out));
    }
    return out;
}

Element code_block(const std::string& code, const std::string& lang, int width,
    const Theme& theme)
{
    const Color bg = PANEL_COLOR;
    Elements body;
    if (!lang.empty()) {
        body.push_back(text(lang) | color(theme.dim));
    }
    const int content_width = std::max(1, width - 4);
    Elements rows = highlighted_rows(code, lang, content_width, theme);
    std::move(rows.begin(), rows.end(), std::back_inserter(body));
    return code_block_frame(std::move(body), bg, syntax_type_supported(lang));
}

Element code_block_with_lines(const std::string& code, const std::string& lang,
    std::size_t start_line, int width, const Theme& theme)
{
    const std::vector<std::string> lines = split_lines(code);

    std::size_t footer = lines.size();
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].rfind("[truncated", 0) == 0) {
            footer = i;
            break;
        }
    }
    const std::size_t content_end
        = footer > 0 && lines[footer - 1].empty() ? footer - 1 : footer;
    const std::size_t last_num = start_line + content_end;
    const std::size_t number_size
        = digit_width(last_num < start_line ? start_line : last_num);
    const int content_width
        = std::max(1, width - static_cast<int>(number_size) - 5);
    std::vector<std::vector<Element>> highlighted;
    if (syntax_type_supported(lang)) {
        highlighted = highlight_code_wrapped(code, lang, content_width, theme);
    }

    Elements body;
    if (!lang.empty()) {
        body.push_back(text(lang) | color(theme.dim));
    }
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i == footer) {
            body.push_back(text(lines[i]) | color(theme.dim));
            continue;
        }
        if (i == footer - 1 && lines[i].empty()) {
            continue;
        }
        const std::string num = std::to_string(start_line + i);
        std::string padded(number_size - num.size(), ' ');
        padded += num;
        const std::string blank_gutter(number_size, ' ');
        if (i < highlighted.size() && !highlighted[i].empty()) {
            const auto& line_rows = highlighted[i];
            for (std::size_t j = 0; j < line_rows.size(); ++j) {
                body.push_back(hbox({
                    j == 0 ? text(padded) | color(theme.dim)
                           : text(blank_gutter),
                    text(" "),
                    line_rows[j],
                }));
            }
        } else {
            const std::vector<std::string> segments
                = wrap_text(lines[i], content_width);
            for (std::size_t j = 0; j < segments.size(); ++j) {
                body.push_back(hbox({
                    j == 0 ? text(padded) | color(theme.dim)
                           : text(blank_gutter),
                    text(" "),
                    text(segments[j]) | color(theme.text),
                }));
            }
        }
    }
    const Color bg = PANEL_COLOR;
    return code_block_frame(std::move(body), bg, syntax_type_supported(lang));
}

Elements modal_header(std::string title, std::string subtitle)
{
    Elements rows;
    rows.push_back(text(std::move(title)) | bold);
    if (!subtitle.empty()) {
        rows.push_back(text(std::move(subtitle)) | dim);
    }
    rows.push_back(separatorEmpty());
    return rows;
}

std::function<void()> redraw_on_change(
    const std::shared_ptr<ApplicationState>& state)
{
    return [state = std::weak_ptr<ApplicationState>(state)] {
        if (const auto current = state.lock()) {
            current->post([] { animation::RequestAnimationFrame(); });
        }
    };
}

Element panel(Element e)
{
    return std::move(e) | bgcolor(PANEL_COLOR) | color(PANEL_FG);
}

Component space_activates(Component child, std::function<void()> on_space)
{
    return CatchEvent(std::move(child),
        [on_space = std::move(on_space)](const Event& e) -> bool {
            if (e == Event::Character(' ')) {
                on_space();
                return true;
            }
            return false;
        });
}

InputOption field_option(std::string* content, int* cursor,
    std::string placeholder, std::function<void()> on_change,
    std::function<void()> on_enter)
{
    InputOption io;
    io.content         = content;
    io.cursor_position = cursor;
    io.placeholder     = std::move(placeholder);
    io.multiline       = false;
    io.on_change       = std::move(on_change);
    io.on_enter        = std::move(on_enter);
    io.transform       = [](InputState state) {
        if (state.is_placeholder) {
            state.element |= dim;
        }
        state.element |= underlined;
        state.element
            |= bgcolor(state.focused ? PANEL_COLOR_FOCUS : PANEL_COLOR);
        return state.element;
    };
    return io;
}

Component make_input(InputOption option)
{
    StringRef content               = option.content;
    Ref<int> cursor                 = option.cursor_position;
    const bool multiline            = *option.multiline;
    std::function<void()> on_change = option.on_change;
    const auto edited               = [on_change] {
        ftxui::animation::RequestAnimationFrame();
        if (on_change) {
            on_change();
        }
    };
    return CatchEvent(Input(std::move(option)),
        [content, cursor, multiline, edited](
            const ftxui::Event& event) mutable {
            if (is_delete_word(event)) {
                delete_word_before(*content, *cursor);
                edited();
                return true;
            }
            if (is_clear_input(event)) {
                content->clear();
                *cursor = 0;
                edited();
                return true;
            }
            if (multiline && is_newline_key(event)) {
                insert_newline_at(*content, *cursor);
                edited();
                return true;
            }
            return false;
        });
}

InputOption password_option(std::string* content, int* cursor,
    std::string placeholder, std::function<void()> on_change)
{
    InputOption io = field_option(
        content, cursor, std::move(placeholder), std::move(on_change));
    io.password = true;
    return io;
}

InputOption multiline_field_option(std::string* content, int* cursor,
    std::string placeholder, std::function<void()> on_change)
{
    InputOption option = field_option(
        content, cursor, std::move(placeholder), std::move(on_change));
    option.multiline = true;
    option.transform = [](InputState state) {
        if (state.is_placeholder) {
            state.element |= dim | color(PANEL_FG_DIM);
        } else {
            state.element |= color(PANEL_FG);
        }
        state.element
            |= bgcolor(state.focused ? PANEL_COLOR_FOCUS : PANEL_COLOR);
        return state.element;
    };
    return option;
}

namespace {

    // Shared action-button styling; EntryState::label tracks both stored
    // and live (pointer) labels, so one transform serves both.
    ButtonOption action_button_option(
        const Color& color_bg, const Color& color_focussed)
    {
        ButtonOption option;
        option.transform = [color_bg, color_focussed](const EntryState& state) {
            Element e = text(" " + state.label + " ");
            if (state.focused) {
                return std::move(e) | bold | bgcolor(color_focussed)
                    | color(PANEL_FG);
            }
            return std::move(e) | bgcolor(color_bg) | color(PANEL_FG);
        };
        return option;
    }

} // namespace

Component action_button(std::string label, std::function<void()> on_click,
    const Color& color_bg, const Color& color_focussed)
{
    return space_activates(Button(std::move(label), on_click,
                               action_button_option(color_bg, color_focussed)),
        on_click);
}

Component action_button(const std::string* label,
    std::function<void()> on_click, const Color& color_bg,
    const Color& color_focussed)
{
    ButtonOption option = action_button_option(color_bg, color_focussed);
    option.label        = label;
    option.on_click     = on_click;
    return space_activates(Button(std::move(option)), on_click);
}

Component inline_link_button(std::function<Element()> render,
    std::function<void()> on_click, const Color& inactive_color)
{
    ButtonOption option;
    option.on_click  = on_click;
    option.transform = [render = std::move(render), inactive_color](
                           const EntryState& state) {
        Element element = render();
        if (state.focused) {
            return hbox(
                { std::move(element) | bold | underlined | color(PANEL_FG),
                    filler() });
        }
        return hbox({ std::move(element) | color(inactive_color), filler() });
    };
    return space_activates(Button(std::move(option)), std::move(on_click));
}

namespace {

    // ftxui's reflect() stores a reference to the caller's Box; the
    // element tree then dangles if the owning component dies before
    // Render() runs (a hover_link rendered outside a live container).
    // This variant owns the box through a shared_ptr, so the element
    // stays valid on its own.
    class SharedReflect : public ftxui::Node {
    public:
        SharedReflect(ftxui::Element child, std::shared_ptr<ftxui::Box> box)
            : ftxui::Node(ftxui::unpack(std::move(child)))
            , _box(std::move(box))
        {
        }

        void ComputeRequirement() override
        {
            ftxui::Node::ComputeRequirement();
            requirement_ = children_[0]->requirement();
        }

        void SetBox(ftxui::Box box) override
        {
            *_box = box;
            ftxui::Node::SetBox(box);
            children_[0]->SetBox(box);
        }

        void Render(ftxui::Screen& screen) override
        {
            *_box = ftxui::Box::Intersection(screen.stencil, *_box);
            ftxui::Node::Render(screen);
        }

    private:
        std::shared_ptr<ftxui::Box> _box;
    };

    ftxui::Decorator shared_reflect(std::shared_ptr<ftxui::Box> box)
    {
        return [box = std::move(box)](ftxui::Element child) {
            return std::make_shared<SharedReflect>(std::move(child), box);
        };
    }

    // Non-focusable, hover-driven link for panes that host a text input:
    // a click cannot move the parent container's selector, so the input
    // keeps the frame's cursor. Modal forms keep inline_link_button.
    class HoverLink : public ComponentBase {
    public:
        HoverLink(std::function<Element()> render,
            std::function<void()> on_click, Color inactive_color, bool fill)
            : _render(std::move(render))
            , _on_click(std::move(on_click))
            , _inactive_color(inactive_color)
            , _fill(fill)
        {
        }

        Element OnRender() override
        {
            Element element = _render();
            if (_hovered) {
                element = std::move(element) | bold | underlined;
                // Only a panel link brightens; PANEL_FG vanishes on a light
                // terminal.
                if (_inactive_color == PANEL_FG_DIM) {
                    element = std::move(element) | color(PANEL_FG);
                }
            } else {
                element = std::move(element) | color(_inactive_color);
            }
            if (_fill) {
                // A trailing filler would size the row to its natural width
                // and collapse any xflex inside it.
                return std::move(element) | xflex | shared_reflect(_box);
            }
            return hbox({ std::move(element), filler() })
                | shared_reflect(_box);
        }

        bool OnEvent(Event event) override
        {
            if (!event.is_mouse()) {
                return false;
            }
            const bool inside = _box->Contain(event.mouse().x, event.mouse().y);
            if (inside != _hovered) {
                _hovered = inside;
                animation::RequestAnimationFrame();
            }
            if (!inside || event.mouse().button != Mouse::Left
                || event.mouse().motion != Mouse::Pressed) {
                return false;
            }
            if (!CaptureMouse(event)) {
                return false;
            }
            _on_click();
            return true;
        }

    private:
        std::function<Element()> _render;
        std::function<void()> _on_click;
        Color _inactive_color;
        std::shared_ptr<Box> _box = std::make_shared<Box>();
        bool _hovered             = false;
        bool _fill                = false;
    };

    struct LinkTarget {
        Box box;
        std::string url;
    };

    struct LinkFrame {
        std::vector<LinkTarget> targets;
        std::optional<std::string> hovered;
    };

    // Rebuilt every frame by the root, so presses and hovers resolve against
    // exactly what is on screen.
    LinkFrame& link_frame()
    {
        static LinkFrame frame;
        return frame;
    }

    class LinkNode : public Node {
    public:
        LinkNode(Element child, std::string url)
            : Node(Elements { std::move(child) })
            , _url(std::move(url))
        {
        }

        void SetBox(Box box) override
        {
            Node::SetBox(box);
            children_[0]->SetBox(box);
        }

        void Render(Screen& screen) override
        {
            const Box visible  = Box::Intersection(screen.stencil, box_);
            const bool hovered = link_frame().hovered == _url;
            // Relative targets would swallow the click and open nothing.
            if (!visible.IsEmpty()
                && (_url.starts_with("http") || _url.starts_with("mailto:"))) {
                link_frame().targets.push_back({ visible, _url });
            }
            const uint8_t id = screen.RegisterHyperlink(_url);
            for (int y = visible.y_min; y <= visible.y_max; ++y) {
                for (int x = visible.x_min; x <= visible.x_max; ++x) {
                    Cell& cell     = screen.CellAt(x, y);
                    cell.hyperlink = id;
                    if (hovered) {
                        // Same rule as hover_link: only a panel link brightens.
                        if (cell.foreground_color == HL_CYAN) {
                            cell.foreground_color = PANEL_FG;
                        }
                        cell.bold = true;
                    }
                }
            }
            Node::Render(screen);
        }

    private:
        std::string _url;
    };

} // namespace

Decorator clickable_link(std::string url)
{
    return [url = std::move(url)](Element child) {
        return std::make_shared<LinkNode>(std::move(child), url);
    };
}

void clear_link_targets() { link_frame().targets.clear(); }

bool set_link_hover(std::optional<std::string> url)
{
    if (link_frame().hovered == url) {
        return false;
    }
    link_frame().hovered = std::move(url);
    return true;
}

std::optional<std::string> link_target_at(int x, int y)
{
    const auto& targets = link_frame().targets;
    for (auto it = targets.rbegin(); it != targets.rend(); ++it) {
        if (it->box.Contain(x, y)) {
            return it->url;
        }
    }
    return std::nullopt;
}

Component hover_link(std::function<Element()> render,
    std::function<void()> on_click, const Color& inactive_color, bool fill)
{
    return Make<HoverLink>(
        std::move(render), std::move(on_click), inactive_color, fill);
}

Component split_hover_link(std::string primary, std::string secondary,
    std::function<void()> on_click, const Color& primary_color,
    const Color& secondary_color)
{
    return hover_link(
        [primary = std::move(primary), secondary = std::move(secondary),
            primary_color, secondary_color] {
            Elements parts { text(primary) | bold | color(primary_color) };
            if (!secondary.empty()) {
                parts.push_back(text(" "));
                parts.push_back(text(secondary) | color(secondary_color));
            }
            return hbox(std::move(parts));
        },
        std::move(on_click), secondary_color);
}

namespace {

    // Mouse-driven tab strip shared by the workflow tabs and modals.
    // FTXUI's Menu calls TakeFocus on every mouse event over an entry
    // (including release), which would hand keyboard focus to the tab bar
    // and strand the chat input. The Menu stays detached from the component
    // tree, so its TakeFocus is a no-op; this wrapper is non-focusable and
    // only forwards mouse events and animations. Keyboard tab switching is
    // owned by each host (Tab/Shift+Tab) and reported through on_change.
    class TabBar : public ComponentBase {
    public:
        TabBar(std::vector<std::string>* entries, int* selected,
            std::function<void()> on_change)
            : _selected(selected)
            , _on_change(std::move(on_change))
        {
            MenuOption option               = MenuOption::HorizontalAnimated();
            option.entries_option.transform = [](const EntryState& state) {
                Element e = text(state.label);
                return state.active ? e | bold : e | dim;
            };
            _menu = Menu(entries, selected, std::move(option));
        }

        Element OnRender() override { return _menu->Render(); }

        bool OnEvent(Event event) override
        {
            if (!event.is_mouse()) {
                return false;
            }
            const int previous = *_selected;
            const bool handled = _menu->OnEvent(event);
            if (*_selected != previous && _on_change) {
                _on_change();
            }
            return handled;
        }

        void OnAnimation(animation::Params& params) override
        {
            _menu->OnAnimation(params);
        }

        bool Focusable() const override { return false; }

    private:
        int* _selected;
        std::function<void()> _on_change;
        Component _menu;
    };

} // namespace

Component make_tab_bar(std::vector<std::string>* entries, int* selected,
    std::function<void()> on_change)
{
    return Make<TabBar>(entries, selected, std::move(on_change));
}

std::string elapsed_text(std::chrono::milliseconds elapsed)
{
    const auto total = std::max<std::int64_t>(0, elapsed.count()) / 1000;
    return std::format("{}:{:02}", total / 60, total % 60);
}

Element card(Element body, std::optional<Color> bg, bool pad)
{
    Element inner = pad
        ? vbox({ separatorEmpty(), std::move(body), separatorEmpty() })
        : vbox({ std::move(body) });
    Element box   = vbox({ separatorEmpty(),
        hbox({ text("  "), std::move(inner) | xflex, text("  ") }),
        separatorEmpty() });
    if (bg) {
        box = std::move(box) | bgcolor(*bg) | color(PANEL_FG);
    }
    return std::move(box) | xflex;
}

Element section_title(std::string_view title, Color fg)
{
    return text(" " + std::string(title)) | bold | color(fg);
}

bool diff_row_left_changed(const DiffRow& row)
{
    return !row.left.empty() && (row.right.empty() || row.left != row.right);
}

bool diff_row_right_changed(const DiffRow& row)
{
    return !row.right.empty() && (row.left.empty() || row.left != row.right);
}

std::string diff_marker(bool added) { return added ? "+" : "−"; }

Color diff_background(bool added)
{
    return added ? DIFF_ADDITION_BG : DIFF_DELETION_BG;
}

int diff_side_width(int width) { return std::max(20, (width - 3) / 2); }

int diff_content_width(int width) { return std::max(1, width - 14); }

Elements diff_line_rows(int number_width, bool dual_numbers,
    std::optional<std::size_t> old_no, std::optional<std::size_t> new_no,
    std::string_view marker, const Elements& content_rows)
{
    const auto number = [&](const std::optional<std::size_t>& value) {
        return text(std::format("{:>{}}",
                   value ? std::to_string(*value) : std::string(),
                   number_width))
            | color(PANEL_FG_DIM);
    };
    const std::string blank_gutter = dual_numbers
        ? std::string(static_cast<std::size_t>(2 * number_width + 4), ' ')
        : std::string(static_cast<std::size_t>(number_width + 3), ' ');
    Elements rows;
    rows.reserve(content_rows.size());
    for (std::size_t i = 0; i < content_rows.size(); ++i) {
        Elements parts;
        if (i == 0) {
            if (dual_numbers) {
                parts.push_back(number(old_no));
                parts.push_back(text(" "));
                parts.push_back(number(new_no));
                parts.push_back(text(" "));
            } else {
                parts.push_back(number(new_no ? new_no : old_no));
                parts.push_back(text(" "));
            }
            parts.push_back(text(std::string(marker) + " "));
        } else {
            parts.push_back(text(blank_gutter));
        }
        parts.push_back(content_rows[i]);
        rows.push_back(hbox(std::move(parts)));
    }
    return rows;
}

int review_content_width(const LayoutCtx& ctx)
{
    return ctx.kind == LayoutCtx::Kind::WIDE
        ? ctx.width - LayoutCtx::RIGHT_WIDTH - 4
        : ctx.width;
}

Element diffstat_chip(
    std::size_t additions, std::size_t deletions, const Theme& theme)
{
    return hbox({
        text("+" + std::to_string(additions)) | color(theme.green),
        text(" "),
        text("−" + std::to_string(deletions)) | color(theme.red),
    });
}

namespace {

    // One terminal cell spans 2x4 canvas pixels.
    constexpr int CELL_X         = 2;
    constexpr int CELL_Y         = 4;
    constexpr int CHART_HEIGHT   = 64;
    constexpr int SURFACE_HEIGHT = 72;
    constexpr int AXIS_MARGIN    = 26;
    constexpr int PLOT_TOP       = 4;
    // Charts render at one fixed size; wide terminals must not stretch
    // them, so the width only shrinks below this when the chat column
    // is narrower.
    constexpr int FIXED_WIDTH_PX = 144;

    Color series_color(std::size_t index, const Theme& theme)
    {
        const Color colors[] = { theme.blue, theme.green, theme.yellow,
            theme.magenta, theme.cyan, theme.red };
        return colors[index % 6];
    }

    int canvas_width(int available_width)
    {
        return std::min(FIXED_WIDTH_PX,
            std::max(40, (std::max(available_width, 20) - 2) * CELL_X));
    }

    // Human-scale axis number, matching compact_number's K/M style;
    // scientific notation is unreadable at a glance.
    std::string axis_label(double value)
    {
        const double magnitude = std::abs(value);
        char buffer[32];
        if (magnitude >= 1'000'000'000.0) {
            std::snprintf(buffer, sizeof(buffer), "%.1fB", value / 1e9);
        } else if (magnitude >= 1'000'000.0) {
            std::snprintf(buffer, sizeof(buffer), "%.2fM", value / 1e6);
        } else if (magnitude >= 10'000.0) {
            std::snprintf(buffer, sizeof(buffer), "%.0fK", value / 1e3);
        } else if (magnitude >= 100.0) {
            std::snprintf(buffer, sizeof(buffer), "%.0f", value);
        } else if (magnitude >= 1.0) {
            std::snprintf(buffer, sizeof(buffer), "%.1f", value);
        } else if (magnitude == 0.0) {
            return "0";
        } else {
            std::snprintf(buffer, sizeof(buffer), "%.2f", value);
        }
        return buffer;
    }

    double category_value(const CanvasSeries& point)
    {
        return point.values.empty() ? 0.0 : point.values.front();
    }

    Element legend(const std::vector<std::pair<std::string, Color>>& items)
    {
        Elements rows;
        for (const auto& [label, tone] : items) {
            rows.push_back(
                hbox({ text("●") | color(tone), text(" " + label) }));
        }
        return vbox(std::move(rows));
    }

    void line_bounds(const CanvasView& view, double& vmin, double& vmax)
    {
        bool first = true;
        for (const CanvasSeries& series : view.series) {
            for (const double value : series.values) {
                if (first || value < vmin) {
                    vmin = value;
                }
                if (first || value > vmax) {
                    vmax = value;
                }
                first = false;
            }
        }
        // Counts never go below zero; anchoring the axis there keeps the
        // curve's slope honest instead of magnifying day-to-day noise.
        if (vmin > 0.0) {
            vmin = 0.0;
        }
        if (vmin == vmax) {
            vmin -= 1;
            vmax += 1;
        }
    }

    Element render_line(
        const CanvasView& view, int width_px, const Theme& theme)
    {
        double vmin = 0;
        double vmax = 0;
        line_bounds(view, vmin, vmax);
        Canvas c(width_px, CHART_HEIGHT);
        const int left   = AXIS_MARGIN;
        const int right  = width_px - 2;
        const int bottom = CHART_HEIGHT - 6;
        c.DrawPointLine(left, PLOT_TOP, left, bottom, theme.dim);
        c.DrawPointLine(left, bottom, right, bottom, theme.dim);
        c.DrawText(0, PLOT_TOP, axis_label(vmax), theme.dim);
        c.DrawText(0, bottom - CELL_Y, axis_label(vmin), theme.dim);
        for (std::size_t s = 0; s < view.series.size(); ++s) {
            const std::vector<double>& values = view.series[s].values;
            const Color tone                  = series_color(s, theme);
            const auto x                      = [&](std::size_t i) {
                const std::size_t n = values.size();
                return n == 1 ? (left + right) / 2
                              : left + int(i * (right - left) / (n - 1));
            };
            const auto y = [&](double value) {
                const double norm = (value - vmin) / (vmax - vmin);
                return bottom - int(norm * double(bottom - PLOT_TOP));
            };
            for (std::size_t i = 0; i + 1 < values.size(); ++i) {
                c.DrawPointLine(
                    x(i), y(values[i]), x(i + 1), y(values[i + 1]), tone);
            }
            if (values.size() == 1) {
                c.DrawPointCircle(x(0), y(values.front()), 2, tone);
            }
        }
        return canvas(std::move(c));
    }

    // Sum of every series' value at slot `i` (stacked mode) or the
    // single series value (classic mode).
    double slot_value(const CanvasView& view, int i)
    {
        if (!view.categories.empty()) {
            double sum = 0.0;
            for (const CanvasSeries& series : view.series) {
                if (i < int(series.values.size())) {
                    sum += series.values[std::size_t(i)];
                }
            }
            return sum;
        }
        return i < int(view.series.size())
            ? category_value(view.series[std::size_t(i)])
            : 0.0;
    }

    Element render_bar(const CanvasView& view, int width_px, const Theme& theme)
    {
        Canvas c(width_px, CHART_HEIGHT);
        double vmin     = 0;
        double vmax     = 0;
        const int slots = view.categories.empty() ? int(view.series.size())
                                                  : int(view.categories.size());
        for (int i = 0; i < slots; ++i) {
            vmax = std::max(vmax, slot_value(view, i));
            vmin = std::min(vmin, slot_value(view, i));
        }
        if (vmin == vmax) {
            vmax += 1;
        }
        const int left     = AXIS_MARGIN;
        const int right    = width_px - 2;
        const int top      = PLOT_TOP;
        const int bottom   = CHART_HEIGHT - 12;
        const auto block_y = [&](double value) {
            const double norm = (value - vmin) / (vmax - vmin);
            return (bottom - int(norm * double(bottom - top))) & ~1;
        };
        c.DrawBlockLine(left, top, left, bottom, theme.dim);
        c.DrawBlockLine(left, bottom, right, bottom, theme.dim);
        c.DrawText(0, top, axis_label(vmax), theme.dim);
        c.DrawText(0, bottom - CELL_Y, axis_label(vmin), theme.dim);

        const int span  = right - left;
        const int slot  = std::max(1, span / std::max(1, slots));
        const int gap   = std::min(4, slot / 4);
        const int x_end = left + slots * slot;
        for (int i = 0; i < slots; ++i) {
            const int x0 = left + i * slot + gap;
            const int x1 = std::min(x_end - gap, x0 + slot - 2 * gap);
            if (view.categories.empty()) {
                // One series per slot.
                const int y0
                    = block_y(category_value(view.series[std::size_t(i)]));
                const Color tone = series_color(std::size_t(i), theme);
                for (int x = x0; x <= x1; ++x) {
                    c.DrawBlockLine(x, y0, x, block_y(0), tone);
                }
                continue;
            }
            // Stacked: each series adds a segment from the running top.
            double running = 0.0;
            for (std::size_t s = 0; s < view.series.size(); ++s) {
                const CanvasSeries& series = view.series[s];
                if (i >= int(series.values.size())) {
                    continue;
                }
                const double value = series.values[std::size_t(i)];
                if (value <= 0.0) {
                    continue;
                }
                const int y0     = block_y(running + value);
                const int y1     = block_y(running);
                const Color tone = series_color(s, theme);
                for (int x = x0; x <= x1; ++x) {
                    c.DrawBlockLine(x, y0, x, y1, tone);
                }
                running += value;
            }
        }
        // Value atop each labeled slot, so numbers ride with the bars.
        const int fit         = std::max(1, span / (4 * CELL_X));
        const int step        = std::max(1, (slots + fit - 1) / fit);
        const int label_cells = std::max(2, slot * step / CELL_X - 1);
        for (int i = 0; i < slots; i += step) {
            const double value = slot_value(view, i);
            if (value > 0.0) {
                c.DrawText((left + i * slot) & ~1, top - CELL_Y + 2,
                    axis_label(value), theme.dim);
            }
        }
        for (int i = 0; i < slots; i += step) {
            const std::string& label = view.categories.empty()
                ? view.series[std::size_t(i)].label
                : view.categories[std::size_t(i)];
            c.DrawText((left + i * slot) & ~1, bottom + CELL_Y,
                label.substr(0, std::size_t(label_cells)), theme.dim);
        }
        return canvas(std::move(c));
    }

    Element render_pie(const CanvasView& view, int width_px, const Theme& theme)
    {
        double total = 0;
        for (const CanvasSeries& point : view.series) {
            total += category_value(point);
        }
        // Capped so the chart stays compact in the chat timeline.
        const int radius = std::max(8, std::min(width_px / 2, 56) - 4);
        Canvas c(width_px, radius * 2 + 8);
        const double cx = width_px / 2.0;
        const double cy = radius + 4.0;
        double angle    = -std::numbers::pi / 2;
        for (std::size_t i = 0; i < view.series.size(); ++i) {
            const double span = std::numbers::pi * 2.0
                * category_value(view.series[i]) / total;
            const Color tone = series_color(i, theme);
            const int steps = std::max(2, int(span * 360.0 / std::numbers::pi));
            for (int s = 0; s <= steps; ++s) {
                const double a = angle + span * double(s) / double(steps);
                c.DrawPointLine(int(cx), int(cy),
                    int(cx + radius * std::cos(a)),
                    int(cy + radius * std::sin(a)), tone);
            }
            angle += span;
        }
        return canvas(std::move(c));
    }

    Element render_surface(
        const CanvasView& view, int width_px, const Theme& theme)
    {
        const auto& grid = view.grid;
        if (grid.size() < 2 || grid[0].size() < 2) {
            return text("");
        }
        double zmin = grid[0][0];
        double zmax = grid[0][0];
        for (const std::vector<double>& row : grid) {
            for (const double value : row) {
                zmin = std::min(zmin, value);
                zmax = std::max(zmax, value);
            }
        }
        const double zspan = zmax == zmin ? 1.0 : zmax - zmin;
        // Isometric projection: row/col fold into a diamond, z lifts the
        // wireframe; then a uniform scale fits it into the plot area.
        const double rows    = double(grid.size());
        const double columns = double(grid[0].size());
        const double lift    = 0.35 * (rows + columns);
        const auto raw_x     = [&](std::size_t i, std::size_t j) {
            return double(j) - double(i);
        };
        const auto raw_y = [&](std::size_t i, std::size_t j) {
            const double zn = (grid[i][j] - zmin) / zspan;
            return (double(i) + double(j)) * 0.5 - zn * lift;
        };
        double x0 = raw_x(0, 0);
        double x1 = x0;
        double y0 = raw_y(0, 0);
        double y1 = y0;
        for (std::size_t i = 0; i < grid.size(); ++i) {
            for (std::size_t j = 0; j < grid[i].size(); ++j) {
                x0 = std::min(x0, raw_x(i, j));
                x1 = std::max(x1, raw_x(i, j));
                y0 = std::min(y0, raw_y(i, j));
                y1 = std::max(y1, raw_y(i, j));
            }
        }
        Canvas c(width_px, SURFACE_HEIGHT);
        const int left     = 2;
        const int right    = width_px - 2;
        const int top      = 2;
        const int bottom   = SURFACE_HEIGHT - 2;
        const double scale = std::min(
            double(right - left) / (x1 - x0), double(bottom - top) / (y1 - y0));
        const auto px = [&](double rx) {
            return int(double(left + right) / 2 + (rx - (x0 + x1) / 2) * scale);
        };
        const auto py = [&](double ry) {
            return int(double(top + bottom) / 2 + (ry - (y0 + y1) / 2) * scale);
        };
        const auto draw = [&](std::size_t i, std::size_t j) {
            if (j + 1 < grid[i].size()) {
                c.DrawPointLine(px(raw_x(i, j)), py(raw_y(i, j)),
                    px(raw_x(i, j + 1)), py(raw_y(i, j + 1)), theme.cyan);
            }
            if (i + 1 < grid.size()) {
                c.DrawPointLine(px(raw_x(i, j)), py(raw_y(i, j)),
                    px(raw_x(i + 1, j)), py(raw_y(i + 1, j)), theme.cyan);
            }
        };
        for (std::size_t i = 0; i < grid.size(); ++i) {
            for (std::size_t j = 0; j < grid[i].size(); ++j) {
                draw(i, j);
            }
        }
        return canvas(std::move(c));
    }

} // namespace

Element canvas_chart(
    const CanvasView& view, int available_width, const Theme& theme)
{
    const int width_px = canvas_width(available_width);
    Elements rows;
    if (!view.title.empty()) {
        rows.push_back(text(view.title) | bold | color(theme.text));
    }
    std::vector<std::pair<std::string, Color>> legend_items;
    switch (view.kind) {
    case CanvasView::Kind::LINE:
        rows.push_back(render_line(view, width_px, theme));
        for (std::size_t s = 0; s < view.series.size(); ++s) {
            if (!view.series[s].label.empty()) {
                legend_items.emplace_back(
                    view.series[s].label, series_color(s, theme));
            }
        }
        break;
    case CanvasView::Kind::BAR:
        rows.push_back(render_bar(view, width_px, theme));
        // Stacked bars label series (models), not slots (days).
        if (!view.categories.empty()) {
            for (std::size_t s = 0; s < view.series.size(); ++s) {
                if (!view.series[s].label.empty()) {
                    legend_items.emplace_back(
                        view.series[s].label, series_color(s, theme));
                }
            }
        }
        break;
    case CanvasView::Kind::PIE:
        rows.push_back(render_pie(view, width_px, theme));
        for (std::size_t s = 0; s < view.series.size(); ++s) {
            legend_items.emplace_back(
                view.series[s].label, series_color(s, theme));
        }
        break;
    case CanvasView::Kind::SURFACE:
        rows.push_back(render_surface(view, width_px, theme));
        break;
    }
    if (!legend_items.empty()) {
        rows.push_back(legend(legend_items));
    }
    return vbox(std::move(rows));
}

Element diff_split(const DiffView& diff, int available_width)
{
    const std::string syntax = syntax_type_for_path(diff.file);
    std::size_t max_line     = 1;
    for (const DiffRow& row : diff.rows) {
        if (row.left_no) {
            max_line = std::max(max_line, *row.left_no);
        }
        if (row.right_no) {
            max_line = std::max(max_line, *row.right_no);
        }
    }
    const std::size_t number_width = digit_width(max_line);
    const auto is_skip
        = [](const DiffRow& row) { return row.kind == DiffRow::Kind::SKIP; };

    Elements rows;
    if (available_width < 100) {
        const int content_width = std::max(
            1, available_width - static_cast<int>(2 * number_width + 6));
        for (const DiffRow& row : diff.rows) {
            if (is_skip(row)) {
                rows.push_back(hbox(
                    { text("  " + row.left) | color(PANEL_FG_DIM), filler() }));
                continue;
            }
            const auto append = [&](const std::optional<std::size_t>& old_no,
                                    const std::optional<std::size_t>& new_no,
                                    std::string marker,
                                    const std::string& content,
                                    std::optional<Color> background) {
                Elements line_rows = diff_line_rows(
                    static_cast<int>(number_width), true, old_no, new_no,
                    marker, highlighted_rows(content, syntax, content_width));
                for (Element& line : line_rows) {
                    rows.push_back(background
                            ? std::move(line) | bgcolor(*background)
                            : std::move(line));
                }
            };
            if (diff_row_left_changed(row)) {
                append(row.left_no, std::nullopt, diff_marker(false), row.left,
                    diff_background(false));
            }
            if (diff_row_right_changed(row)) {
                append(std::nullopt, row.right_no, diff_marker(true), row.right,
                    diff_background(true));
            }
            if (!diff_row_left_changed(row) && !diff_row_right_changed(row)) {
                append(row.left_no, row.right_no, " ", row.right, std::nullopt);
            }
        }
        return panel(vbox(std::move(rows))) | xflex;
    }

    const int side_width = diff_side_width(available_width);
    const int side_content_width
        = std::max(1, side_width - static_cast<int>(number_width) - 5);
    const auto side
        = [&](const std::optional<std::size_t>& number, std::string marker,
              const std::string& content, std::optional<Color> background) {
              Element line
                  = vbox(diff_line_rows(static_cast<int>(number_width), false,
                        number, std::nullopt, std::move(marker),
                        highlighted_rows(content, syntax, side_content_width)))
                  | size(WIDTH, EQUAL, side_width);
              if (background) {
                  line = std::move(line) | bgcolor(*background);
              }
              return line;
          };
    for (const DiffRow& row : diff.rows) {
        if (is_skip(row)) {
            rows.push_back(hbox(
                { text("  " + row.left) | color(PANEL_FG_DIM), filler() }));
            continue;
        }
        const bool removed = diff_row_left_changed(row);
        const bool added   = diff_row_right_changed(row);
        rows.push_back(hbox({
            side(row.left_no, removed ? diff_marker(false) : " ", row.left,
                removed ? std::optional<Color>(diff_background(false))
                        : std::nullopt),
            text(" │ ") | color(PANEL_BORDER),
            side(row.right_no, added ? diff_marker(true) : " ", row.right,
                added ? std::optional<Color>(diff_background(true))
                      : std::nullopt),
        }));
    }
    return panel(vbox(std::move(rows))) | xflex;
}
} // namespace imza
