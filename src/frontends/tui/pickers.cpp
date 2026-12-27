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


} // namespace imza
