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


} // namespace imza
