#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <cctype>

#include <doctest/doctest.h>

#include "common/util.h"
#include "conversation/session.h"
#include "network/network.h"
#include "providers/pricing.h"
#include "tools/lua.h"
#include "tools/tool.h"
#include "frontends/tui/ui.h"

#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/mouse.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>
#include <ftxui/screen/terminal.hpp>

namespace imza::test {

// The minimal plan document the plan-validation contract accepts.
inline const std::string PLAN_SKELETON
    = "# Requirements\nx\n# Approach\nx\n# Changes\nx\n# Verification\nx";

// The wide pane geometry most tab and pane tests render against.
inline imza::LayoutCtx wide_layout()
{
    return imza::LayoutCtx { imza::LayoutCtx::Kind::WIDE, 100, 40 };
}

// Records a tool call through the production path (Session::apply).
inline void append_tool(
    imza::Session& session, const imza::ToolCallRequest& req)
{
    session.apply(imza::make_tool_call_event(req), imza::ModelPricing { });
}

// Runs a script through a fresh lua tool with the given host. `timeout`
// caps the run's compute budget; a test that deliberately burns the
// deadline passes a short one instead of waiting the 10 s default.
inline imza::ToolOutput run_lua(const std::string& script,
    imza::LuaHost host = { }, std::optional<long> timeout = std::nullopt)
{
    auto state            = imza::make_lua_state();
    const imza::Tool tool = imza::make_lua_tool(*state, std::move(host));
    imza::ToolCallRequest req;
    req.name             = "lua";
    imza::JsonValue args = imza::JsonValue::object_t { };
    auto& object         = args.get<imza::JsonValue::object_t>();
    object["script"]     = imza::JsonValue(script);
    if (timeout) {
        object["timeout"] = imza::JsonValue(static_cast<double>(*timeout));
    }
    req.args = imza::json_dump(args);
    return imza::dispatch_tool({ &tool, 1 }, req);
}

// Whitespace runs collapsed to single spaces, for comparing rendered text
// without depending on wrapping.
inline std::string collapse_whitespace(std::string_view input)
{
    std::string out;
    bool space = false;
    for (const char c : input) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            space = true;
            continue;
        }
        if (space && !out.empty()) {
            out += ' ';
        }
        space = false;
        out += c;
    }
    return out;
}

// Pins colour support for a scope: FTXUI drops every colour to the
// terminal default under NO_COLOR, which would make colour assertions vacuous.
class ScopedColorSupport {
public:
    explicit ScopedColorSupport(
        ftxui::Terminal::Color level = ftxui::Terminal::Color::TrueColor)
        : _previous(ftxui::Terminal::ColorSupport())
    {
        ftxui::Terminal::SetColorSupport(level);
    }

    ~ScopedColorSupport() { ftxui::Terminal::SetColorSupport(_previous); }

    ScopedColorSupport(const ScopedColorSupport&)            = delete;
    ScopedColorSupport& operator=(const ScopedColorSupport&) = delete;

private:
    ftxui::Terminal::Color _previous;
};

inline ftxui::Screen to_screen(
    ftxui::Element element, int width = 60, int height = 30)
{
    auto screen = ftxui::Screen::Create(
        ftxui::Dimension::Fixed(width), ftxui::Dimension::Fixed(height));
    ftxui::Render(screen, element);
    return screen;
}

inline std::string to_text(
    ftxui::Element element, int width = 60, int height = 30)
{
    return to_screen(std::move(element), width, height).ToString();
}

// Visible text of a rendered screen: ANSI-styled cells decode to their
// characters, so byte offsets in the result are click columns.
inline std::string without_ansi(std::string_view input)
{
    std::string out;
    for (std::size_t i = 0; i < input.size();) {
        if (input[i] != '\x1b' || i + 1 >= input.size()
            || input[i + 1] != '[') {
            out += input[i++];
            continue;
        }
        i += 2;
        while (i < input.size() && (input[i] < '@' || input[i] > '~')) {
            ++i;
        }
        if (i < input.size()) {
            ++i;
        }
    }
    return out;
}

// Render the component and press the left mouse button on the first row
// whose visible text contains `label`; the label's byte offset becomes the
// click column. Returns whether the component accepted the event.
inline bool click_label(ftxui::Component& component, std::string_view label,
    int width = 100, int height = 40)
{
    auto screen = ftxui::Screen::Create(
        ftxui::Dimension::Fixed(width), ftxui::Dimension::Fixed(height));
    ftxui::Render(screen, component->Render());
    const std::vector<std::string> lines = imza::split_lines(screen.ToString());
    for (std::size_t y = 0; y < lines.size(); ++y) {
        const std::size_t x = without_ansi(lines[y]).find(label);
        if (x == std::string::npos) {
            continue;
        }
        ftxui::Mouse mouse;
        mouse.button = ftxui::Mouse::Left;
        mouse.motion = ftxui::Mouse::Pressed;
        mouse.x      = static_cast<int>(x);
        mouse.y      = static_cast<int>(y);
        if (component->OnEvent(ftxui::Event::Mouse("", mouse))) {
            return true;
        }
    }
    return false;
}

// Type text into a component as one character event per key.
inline void type(ftxui::Component& component, std::string_view text)
{
    for (const char character : text) {
        component->OnEvent(ftxui::Event::Character(character));
    }
}

// type() that requires every keystroke to be accepted, so a swallowed key
// fails at the keystroke that dropped it rather than at a later assertion.
inline void require_type(ftxui::Component& component, std::string_view text)
{
    for (const char character : text) {
        REQUIRE(component->OnEvent(ftxui::Event::Character(character)));
    }
}

} // namespace imza::test
