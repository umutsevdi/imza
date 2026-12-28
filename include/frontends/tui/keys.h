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
        int code       = 0;
        int modifiers  = 1;
        int event_type = 1;
    };

    inline int parse_uint(std::string_view digits)
    {
        if (digits.empty()) {
            return -1;
        }
        int value = 0;
        for (const char d : digits) {
            if (d < '0' || d > '9') {
                return -1;
            }
            value = value * 10 + (d - '0');
            if (value > 0x10FFFF) {
                return -1;
            }
        }
        return value;
    }

    inline constexpr int KITTY_SHIFT     = 1;
    inline constexpr int KITTY_ALT       = 2;
    inline constexpr int KITTY_CTRL      = 4;
    inline constexpr int KITTY_SUPER     = 8;
    inline constexpr int KITTY_HYPER     = 16;
    inline constexpr int KITTY_META      = 32;
    inline constexpr int KITTY_CAPS_LOCK = 64;
    inline constexpr int KITTY_NUM_LOCK  = 128;
    inline constexpr int KITTY_LOCK_MASK = KITTY_CAPS_LOCK | KITTY_NUM_LOCK;

    // Parse "ESC [ code[:shifted[:base]] [; mods[:event_type] [; text]] u".
    inline std::optional<KittyKey> parse_kitty_key(const std::string& raw)
    {
        constexpr std::string_view PREFIX = "\x1B[";
        if (raw.size() < 4
            || std::string_view(raw).substr(0, PREFIX.size()) != PREFIX
            || raw.back() != 'u') {
            return std::nullopt;
        }
        const std::string_view body = std::string_view(raw).substr(
            PREFIX.size(), raw.size() - PREFIX.size() - 1);
        const std::size_t semi1 = body.find(';');
        const std::string_view code_field
            = semi1 == std::string_view::npos ? body : body.substr(0, semi1);
        const std::size_t code_colon = code_field.find(':');
        KittyKey key;
        key.code = parse_uint(code_colon == std::string_view::npos
                ? code_field
                : code_field.substr(0, code_colon));
        if (semi1 != std::string_view::npos) {
            const std::string_view rest = body.substr(semi1 + 1);
            const std::size_t semi2     = rest.find(';');
            const std::string_view mod_field
                = semi2 == std::string_view::npos ? rest
                                                  : rest.substr(0, semi2);
            const std::size_t mod_colon = mod_field.find(':');
            const std::string_view mod_part
                = mod_colon == std::string_view::npos
                ? mod_field
                : mod_field.substr(0, mod_colon);
            if (!mod_part.empty()) {
                key.modifiers = parse_uint(mod_part);
            }
            if (mod_colon != std::string_view::npos) {
                const std::string_view type_part
                    = mod_field.substr(mod_colon + 1);
                if (!type_part.empty()) {
                    key.event_type = parse_uint(type_part);
                }
            }
        }
        if (key.code < 0 || key.modifiers < 1 || key.event_type < 1) {
            return std::nullopt;
        }
        return key;
    }

    // Strip Kitty caps_lock/num_lock bits from CSI ~ and CSI 1;mods [A-DFH]
    // sequences so functional keys keep matching with Lock keys active.
    inline std::optional<std::string> strip_csi_lock_modifiers(
        const std::string& raw)
    {
        constexpr std::string_view PREFIX = "\x1B[";
        if (raw.size() < 6
            || std::string_view(raw).substr(0, PREFIX.size()) != PREFIX) {
            return std::nullopt;
        }
        const char final_byte = raw.back();
        const bool is_tilde   = final_byte == '~';
        const bool is_cursor  = final_byte == 'A' || final_byte == 'B'
            || final_byte == 'C' || final_byte == 'D' || final_byte == 'F'
            || final_byte == 'H';
        if (!is_tilde && !is_cursor) {
            return std::nullopt;
        }
        const std::string_view body = std::string_view(raw).substr(
            PREFIX.size(), raw.size() - PREFIX.size() - 1);
        const std::size_t semi1 = body.find(';');
        if (semi1 == std::string_view::npos) {
            return std::nullopt;
        }
        const std::string_view p0 = body.substr(0, semi1);
        const std::string_view rest = body.substr(semi1 + 1);
        const std::size_t semi2   = rest.find(';');
        const std::string_view mod_field
            = semi2 == std::string_view::npos ? rest : rest.substr(0, semi2);
        const std::size_t mod_colon = mod_field.find(':');
        const int mods_raw          = parse_uint(
            mod_colon == std::string_view::npos
                ? mod_field
                : mod_field.substr(0, mod_colon));
        if (mods_raw < 1) {
            return std::nullopt;
        }
        if (mod_colon != std::string_view::npos) {
            const int ev_type = parse_uint(mod_field.substr(mod_colon + 1));
            if (ev_type < 1 || ev_type == 3) {
                return std::nullopt;
            }
        }
        const int clean_m = ((mods_raw - 1) & ~KITTY_LOCK_MASK) + 1;
        if (clean_m == mods_raw && mod_colon == std::string_view::npos) {
            return std::nullopt;
        }
        if (semi2 != std::string_view::npos) {
            if (!is_tilde || p0 != "27") {
                return std::nullopt;
            }
            const std::string_view p2 = rest.substr(semi2 + 1);
            if (parse_uint(p2) < 0) {
                return std::nullopt;
            }
            return std::string("\x1B[27;") + std::to_string(clean_m) + ";"
                + std::string(p2) + "~";
        }
        if (parse_uint(p0) < 0) {
            return std::nullopt;
        }
        if (clean_m == 1) {
            if (is_cursor && p0 == "1") {
                return std::string("\x1B[") + final_byte;
            }
            return std::string("\x1B[") + std::string(p0) + final_byte;
        }
        return std::string("\x1B[") + std::string(p0) + ";"
            + std::to_string(clean_m) + final_byte;
    }

    inline std::optional<ftxui::Event> normalize_keypad_key(int code, int mods)
    {
        if (mods == 0) {
            if (code >= 57399 && code <= 57408) {
                return ftxui::Event::Character(
                    static_cast<char>('0' + (code - 57399)));
            }
            switch (code) {
            case 57409: return ftxui::Event::Character('.');
            case 57410: return ftxui::Event::Character('/');
            case 57411: return ftxui::Event::Character('*');
            case 57412: return ftxui::Event::Character('-');
            case 57413: return ftxui::Event::Character('+');
            case 57414: return ftxui::Event::Return;
            case 57415: return ftxui::Event::Character('=');
            case 57417: return ftxui::Event::ArrowLeft;
            case 57418: return ftxui::Event::ArrowRight;
            case 57419: return ftxui::Event::ArrowUp;
            case 57420: return ftxui::Event::ArrowDown;
            case 57421: return ftxui::Event::PageUp;
            case 57422: return ftxui::Event::PageDown;
            case 57423: return ftxui::Event::Home;
            case 57424: return ftxui::Event::End;
            case 57425: return ftxui::Event::Insert;
            case 57426: return ftxui::Event::Delete;
            default: return std::nullopt;
            }
        }
        if (code == 57414 && mods == KITTY_SHIFT) {
            return ftxui::Event::Special("\x1B[13;2u");
        }
        if (mods == KITTY_CTRL) {
            switch (code) {
            case 57417: return ftxui::Event::ArrowLeftCtrl;
            case 57418: return ftxui::Event::ArrowRightCtrl;
            case 57419: return ftxui::Event::ArrowUpCtrl;
            case 57420: return ftxui::Event::ArrowDownCtrl;
            case 57426: return ftxui::Event::Special("\x1B[3;5~");
            default: return std::nullopt;
            }
        }
        if (code == 57426 && mods == KITTY_SHIFT) {
            return ftxui::Event::Special("\x1B[3;2~");
        }
        return std::nullopt;
    }

} // namespace kitty_detail

inline ftxui::Event normalize_kitty_event(const ftxui::Event& event)
{
    if (event.is_character() || event.is_mouse()) {
        return event;
    }
    const auto key = kitty_detail::parse_kitty_key(event.input());
    if (!key) {
        if (auto stripped
            = kitty_detail::strip_csi_lock_modifiers(event.input())) {
            return ftxui::Event::Special(std::move(*stripped));
        }
        return event;
    }
    if (key->event_type == 3) {
        return event;
    }
    const int code    = key->code;
    const int mods    = (key->modifiers - 1) & ~kitty_detail::KITTY_LOCK_MASK;
    const int clean_m = mods + 1;
    const bool alt    = (mods & kitty_detail::KITTY_ALT) != 0;
    const bool ctrl   = (mods & kitty_detail::KITTY_CTRL) != 0;
    const bool extra  = (mods
                           & (kitty_detail::KITTY_SUPER
                               | kitty_detail::KITTY_HYPER
                               | kitty_detail::KITTY_META))
        != 0;
    if (mods == 0) {
        switch (code) {
        case 9: return ftxui::Event::Tab;
        case 13: return ftxui::Event::Return;
        case 27: return ftxui::Event::Escape;
        case 127: return ftxui::Event::Backspace;
        default: break;
        }
    }
    if (code == 9 && mods == kitty_detail::KITTY_SHIFT) {
        return ftxui::Event::TabReverse;
    }
    if (auto kp = kitty_detail::normalize_keypad_key(code, mods)) {
        return *kp;
    }
    const int letter = code >= 'A' && code <= 'Z' ? code - 'A' + 'a' : code;
    if (!extra && letter >= 'a' && letter <= 'z') {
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
    }
    // Re-encode modified functional keys (e.g. Shift+Enter, Ctrl+Backspace)
    // without lock bits or subparameters so fixed binding checks still match.
    std::string canonical = "\x1B[" + std::to_string(code);
    if (clean_m != 1) {
        canonical += ";" + std::to_string(clean_m);
    }
    canonical += 'u';
    if (canonical != event.input()) {
        return ftxui::Event::Special(std::move(canonical));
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
