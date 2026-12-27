#include "app/application_state.h"
#include "common/util.h"
#include "frontends/tui/ui.h"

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


} // namespace imza
