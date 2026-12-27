#pragma once

#include <ftxui/screen/color.hpp>

#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>

namespace imza {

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
inline constexpr std::size_t PLAYOUT_HARD_CAP   = 4000;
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

} // namespace imza
