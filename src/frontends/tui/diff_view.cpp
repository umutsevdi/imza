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

using namespace ftxui;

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
    const std::size_t number_width = std::to_string(max_line).size();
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
