#pragma once

#include <ftxui/component/event.hpp>
#include <ftxui/component/mouse.hpp>

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>

namespace imza {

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

} // namespace imza
