#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <ftxui/component/component.hpp>

#include "test_fs.h"
#include "test_helpers.h"
#include "test_state.h"
#include "frontends/tui/autocomplete.h"
#include "frontends/tui/ui.h"
#include "workspace/git.h"

using imza::test::to_text;
using imza::test::without_ansi;

TEST_CASE("fit truncates with an ellipsis and pads to width")
{
    CHECK(imza::fit("abcdefgh", 4) == "abc…");
    CHECK(imza::fit("●alpha", 2) == "●…");
    CHECK(imza::fit("abc", 5) == "abc  ");
}

TEST_CASE("wrap_row_ranges wraps to display width")
{
    using R         = std::pair<std::size_t, std::size_t>;
    const auto wide = std::string_view("漢漢漢");
    CHECK(imza::wrap_row_ranges("aaaa bbbb cccc", 9)
        == std::vector<R> { { 0, 5 }, { 5, 14 } });
    CHECK(imza::wrap_row_ranges("abcdefgh", 4)
        == std::vector<R> { { 0, 4 }, { 4, 8 } });
    CHECK(imza::wrap_row_ranges("exact", 5) == std::vector<R> { { 0, 5 } });
    CHECK(imza::wrap_row_ranges("", 4) == std::vector<R> { { 0, 0 } });
    CHECK(imza::wrap_row_ranges(wide, 4)
        == std::vector<R> { { 0, 6 }, { 6, 9 } });
}

TEST_CASE("wrap_text wraps every logical line")
{
    CHECK(imza::wrap_text("one two three four\n\nlast", 8)
        == std::vector<std::string> {
            "one two ", "three ", "four", "", "last" });
    CHECK(imza::wrap_text("last\n", 8)
        == std::vector<std::string> { "last", "" });
    CHECK(imza::wrap_text("", 8) == std::vector<std::string> { "" });
}

TEST_CASE("wrapped input keeps long draft text visible")
{
    const std::string draft = "one two three four";
    const std::string out
        = without_ansi(to_text(imza::wrapped_input_element(draft, draft.size(),
                                   8, "Leave a comment", false),
            8, 4));

    CHECK(out.find("one two") != std::string::npos);
    CHECK(out.find("three") != std::string::npos);
    CHECK(out.find("four") != std::string::npos);
}

TEST_CASE("wrapped input preserves UTF-8 text around the cursor")
{
    const std::string draft = "prefix 漢漢 suffix";
    const std::string out   = without_ansi(to_text(
        imza::wrapped_input_element(draft, draft.find(" suffix"), 9, "", false),
        9, 3));

    CHECK(out.find("prefix") != std::string::npos);
    CHECK(out.find("漢漢") != std::string::npos);
    CHECK(out.find("suffix") != std::string::npos);
}

TEST_CASE("render_markdown_element renders code blocks")
{
    const std::string out
        = to_text(imza::render_markdown_element("```\nint x = 42;\n```", 60));
    CHECK(out.find("int x = 42;") != std::string::npos);
}

TEST_CASE("markdown code blocks wrap long lines")
{
    const std::string md = "```\n" + std::string(80, 'x') + " tail\n```";
    const std::string out
        = to_text(imza::render_markdown_element(md, 60), 60, 8);
    CHECK(out.find("tail") != std::string::npos);
}

TEST_CASE("review highlighting wraps long hunk lines")
{
    imza::ReviewLine line;
    line.kind     = imza::ReviewLine::Kind::ADDITION;
    line.content  = "auto message = \"" + std::string(60, 'a') + "\";";
    line.new_line = 3;
    imza::ReviewHunk hunk;
    hunk.lines.push_back(line);
    imza::ReviewHighlights cache;
    imza::append_review_hunk_highlights(cache, hunk, "file.cpp", 60, false);
    REQUIRE(cache.size() == 1);
    const std::vector<ftxui::Element>& rows = cache.begin()->second.new_side;
    CHECK(rows.size() > 1);
}

TEST_CASE("syntax registry recognizes canonical languages and special files")
{
    CHECK(imza::syntax_type_supported("cpp"));
    CHECK(imza::syntax_type_supported("hpp"));
    CHECK(imza::syntax_type_for_path("src/example.cpp") == "cpp");
    CHECK(imza::syntax_type_for_path("include/example.h") == "cpp");
    CHECK_FALSE(imza::syntax_type_supported("c++"));
    CHECK_FALSE(imza::syntax_type_supported("txt"));
    CHECK(imza::syntax_type_for_path("notes.txt").empty());
    CHECK(imza::syntax_type_supported("javascript"));
    CHECK(imza::syntax_type_supported("js"));
    CHECK(imza::syntax_type_for_path("Dockerfile") == "dockerfile");
    CHECK(imza::syntax_type_for_path("CMakeLists.txt") == "cmake");
    CHECK(imza::syntax_type_for_path("Makefile") == "make");
    CHECK(imza::syntax_type_for_path(".bashrc") == "bash");
    CHECK_FALSE(imza::syntax_type_supported("golang"));
    CHECK_FALSE(imza::syntax_type_supported("makefile"));
    CHECK_FALSE(imza::syntax_type_supported("sql"));
}

TEST_CASE("render_markdown_element spaces inline code from neighbors")
{
    const std::string out
        = to_text(imza::render_markdown_element("see `code` now", 60));
    CHECK(out.find("see ") != std::string::npos);
    CHECK(out.find(" now") != std::string::npos);
    CHECK(out.find("seecode") == std::string::npos);
    CHECK(out.find("codenow") == std::string::npos);
}

TEST_CASE("render_markdown_element renders tables")
{
    const std::string out = to_text(imza::render_markdown_element("| a | b |\n"
                                                                  "| - | - |\n"
                                                                  "| 1 | 2 |\n",
        60));
    CHECK(out.find("a") != std::string::npos);
    CHECK(out.find("1") != std::string::npos);
}

TEST_CASE("render_markdown_element renders lists and headings")
{
    const std::string out = to_text(imza::render_markdown_element(
        "# Title\n\n- one\n- two\n\n1. first\n", 60));
    CHECK(out.find("Title") != std::string::npos);
    CHECK(out.find("- one") != std::string::npos);
    CHECK(out.find("1. first") != std::string::npos);
}

TEST_CASE("markdown links register clickable targets")
{
    imza::clear_link_targets();
    auto screen = ftxui::Screen::Create(
        ftxui::Dimension::Fixed(60), ftxui::Dimension::Fixed(6));
    ftxui::Render(screen,
        imza::render_markdown_element(
            "see [docs](https://example.com/x) now", 60));
    // "see " is four columns, so the label occupies 4..7 of the first row.
    CHECK(imza::link_target_at(4, 0)
        == std::optional<std::string>("https://example.com/x"));
    CHECK_FALSE(imza::link_target_at(0, 0).has_value());

    imza::clear_link_targets();
    CHECK_FALSE(imza::link_target_at(4, 0).has_value());
}

TEST_CASE("render_markdown_element drops html")
{
    const std::string out = to_text(
        imza::render_markdown_element("text <script>bad</script>", 60));
    CHECK(out.find("<script>") == std::string::npos);
    CHECK(out.find("text") != std::string::npos);
}

TEST_CASE("diff_split renders review-style side-by-side changes")
{
    imza::DiffView diff { "file.cpp",
        {
            { imza::DiffRow::Kind::REMOVE, 9, std::nullopt, "old", "" },
            { imza::DiffRow::Kind::ADD, 10, 10, "before", "after" },
        } };
    const std::string out = without_ansi(to_text(imza::diff_split(diff)));
    CHECK(out.find(" 9 − old") != std::string::npos);
    CHECK(out.find("10 − before") != std::string::npos);
    CHECK(out.find("10 + after") != std::string::npos);
}

TEST_CASE("diff_split renders unified changes on narrow screens")
{
    imza::DiffView diff { "file.cpp",
        {
            { imza::DiffRow::Kind::ADD, 10, 10, "before", "after" },
        } };
    const std::string out = without_ansi(to_text(imza::diff_split(diff, 80)));
    CHECK(out.find("− before") != std::string::npos);
    CHECK(out.find("+ after") != std::string::npos);
}

TEST_CASE("diff_split wraps long lines instead of clipping them")
{
    const std::string long_line
        = "right side of the diff has quite a long unwrapped line here";
    imza::DiffView unified { "file.cpp",
        {
            { imza::DiffRow::Kind::ADD, 10, 10, "", long_line },
        } };
    const std::string narrow
        = without_ansi(to_text(imza::diff_split(unified, 40), 40, 6));
    CHECK(narrow.find("right side") != std::string::npos);
    CHECK(narrow.find("here") != std::string::npos);

    imza::DiffView side_by_side { "file.cpp",
        {
            { imza::DiffRow::Kind::ADD, 10, 10, "", long_line },
        } };
    const std::string wide
        = without_ansi(to_text(imza::diff_split(side_by_side), 120, 6));
    CHECK(wide.find("right side") != std::string::npos);
    CHECK(wide.find("here") != std::string::npos);
}
TEST_CASE("diff_split renders skip rows as elision markers")
{
    imza::DiffView diff { "file.cpp",
        {
            { imza::DiffRow::Kind::SAME, 1, 1, "keep", "keep" },
            { imza::DiffRow::Kind::SKIP, 5, 5, "… 8 unchanged line(s) …",
                "… 8 unchanged line(s) …" },
            { imza::DiffRow::Kind::ADD, { }, 14, "", "new" },
        } };
    const std::string out = without_ansi(to_text(imza::diff_split(diff)));
    CHECK(out.find("8 unchanged line(s)") != std::string::npos);
    CHECK(out.find("14 + new") != std::string::npos);
}
TEST_CASE("markdown alert quote drops the [!ERROR] marker and keeps content")
{
    const std::string out = to_text(
        imza::render_markdown_element("> [!ERROR]\n> disk full\n", 60), 60, 8);
    CHECK(out.find("[!ERROR]") == std::string::npos);
    CHECK(out.find("disk full") != std::string::npos);

    const std::string plain
        = to_text(imza::render_markdown_element("> note\n", 60), 60, 8);
    CHECK(plain.find("note") != std::string::npos);
}

TEST_CASE("markdown follows the theme of its surface")
{
    const imza::test::ScopedColorSupport color;
    SUBCASE("the terminal theme paints no fixed colour")
    {
        const std::string md  = "# Title\n\nA [link](https://example.com) "
                                "and `code`.\n\n```cpp\nint x = 1;\n```\n\n> "
                                "quoted\n";
        const std::string out = to_text(
            imza::render_markdown_element(md, 60, imza::TERMINAL_THEME), 60,
            16);
        CHECK(out.find("38;2;") == std::string::npos);
        CHECK(out.find("48;2;") == std::string::npos);
        CHECK(without_ansi(out).find("int x = 1;") != std::string::npos);
        CHECK(without_ansi(out).find("│ quoted") != std::string::npos);
    }
    SUBCASE("the default theme is the panel palette")
    {
        const std::string out
            = to_text(imza::render_markdown_element("> note\n", 60), 60, 4);
        CHECK(
            out.find(imza::PANEL_COLOR_FOCUS.Print(true)) != std::string::npos);
    }
}

TEST_CASE("capability tags join advertised modalities with separators")
{
    using imza::Capabilities;
    const std::string both
        = imza::capability_tags(Capabilities::IMAGE | Capabilities::PDF);
    CHECK(both.find("image") != std::string::npos);
    CHECK(both.find("pdf") != std::string::npos);
    CHECK(imza::capability_tags(Capabilities::IMAGE).find("pdf")
        == std::string::npos);
    CHECK(imza::capability_tags(Capabilities::NONE).empty());
    CHECK(imza::capability_tags(std::nullopt).empty());
}

TEST_CASE("model picker rows display advertised capability tags")
{
    imza::ModelInfo info;
    info.id           = "openai/gpt-5.5";
    info.capabilities = imza::Capabilities::IMAGE | imza::Capabilities::PDF;
    const std::string tagged = without_ansi(to_text(imza::model_picker_row(
        imza::make_model_row("c", "OpenAI", info), false)));
    CHECK(tagged.find("gpt-5.5") != std::string::npos);
    CHECK(tagged.find("image") != std::string::npos);
    CHECK(tagged.find("pdf") != std::string::npos);

    imza::ModelInfo image_only;
    image_only.id           = "m1";
    image_only.capabilities = imza::Capabilities::IMAGE;
    const std::string image_only_text
        = without_ansi(to_text(imza::model_picker_row(
            imza::make_model_row("c", "OpenAI", image_only), false)));
    CHECK(image_only_text.find("image") != std::string::npos);
    CHECK(image_only_text.find("pdf") == std::string::npos);

    imza::ModelInfo unknown;
    unknown.id                 = "m2";
    const std::string untagged = without_ansi(to_text(imza::model_picker_row(
        imza::make_model_row("c", "OpenAI", unknown), false)));
    CHECK(untagged.find("image") == std::string::npos);
    CHECK(untagged.find("pdf") == std::string::npos);
}

TEST_CASE("model picker filter matches the provider name")
{
    imza::ModelPickList pick;
    imza::ModelInfo openai;
    openai.id = "openai/gpt-5.5";
    imza::ModelInfo local;
    local.id    = "llama3";
    pick.rows   = { imza::make_model_row("a", "OpenAI", openai),
        imza::make_model_row("b", "Ollama", local) };
    pick.filter = "ollama";
    pick.refill_visible();
    REQUIRE(pick.visible.size() == 1);
    CHECK(pick.rows[pick.visible[0]].model_id == "llama3");

    pick.filter = "openai";
    pick.refill_visible();
    CHECK(pick.visible.size() == 1);
}

TEST_CASE("model picker keeps the selected row visible when the list overflows")
{
    imza::ModelPickList pick;
    for (int i = 0; i < 40; ++i) {
        imza::ModelInfo info;
        info.id = "model-" + std::to_string(i);
        pick.rows.push_back(imza::make_model_row("c", "P", info));
    }
    pick.refill_visible();
    auto filter            = imza::make_model_pick_filter(pick);
    const auto screen_text = [&] {
        return without_ansi(to_text(imza::render_model_pick("Models", filter,
                                        pick, nullptr, nullptr, "hint"),
            60, 24));
    };
    screen_text();
    for (int i = 0; i < 30; ++i) {
        ftxui::Event down = ftxui::Event::ArrowDown;
        REQUIRE(imza::handle_model_pick_event(pick, nullptr, down, [] { }));
        screen_text();
    }
    CHECK(pick.selected == 30);
    const std::string shown = screen_text();
    CHECK(shown.find("model-30") != std::string::npos);
    CHECK(shown.find("model-0\n") == std::string::npos);

    ftxui::Event home = ftxui::Event::Home;
    REQUIRE(imza::handle_model_pick_event(pick, nullptr, home, [] { }));
    CHECK(pick.selected == 0);
    CHECK(pick.view.scroll == 0);
}

TEST_CASE("keep_selection_visible clamps the scroll offset to the row count")
{
    imza::ScrollView view;
    view.content_height = 100;
    view.box = ftxui::Box { .x_min = 0, .x_max = 10, .y_min = 0, .y_max = 9 };
    imza::keep_selection_visible(view, 0, 100);
    CHECK(view.scroll == 0);
    imza::keep_selection_visible(view, 15, 100);
    CHECK(view.scroll == 6);
    imza::keep_selection_visible(view, 99, 100);
    CHECK(view.scroll == 90);
    imza::keep_selection_visible(view, 5, 100);
    CHECK(view.scroll == 5);
    imza::keep_selection_visible(view, 3, 0);
    CHECK(view.scroll == 5);
}

TEST_CASE("kitty protocol events normalize onto the legacy keys")
{
    using imza::is_clear_input;
    using imza::is_delete_word;
    using imza::is_newline_key;
    using imza::normalize_kitty_event;
    using E = ftxui::Event;
    CHECK(normalize_kitty_event(E::Special("\x1B[27u")) == E::Escape);
    CHECK(normalize_kitty_event(E::Special("\x1B[27;1u")) == E::Escape);
    CHECK(normalize_kitty_event(E::Special("\x1B[9;2u")) == E::TabReverse);
    CHECK(normalize_kitty_event(E::Special("\x1B[99;5u")) == E::CtrlC);
    CHECK(normalize_kitty_event(E::Special("\x1B[69;6u"))
        == E::CtrlE); // Ctrl+Shift+E
    CHECK(normalize_kitty_event(E::Special("\x1B[101;7u")) == E::CtrlAltE);
    CHECK(normalize_kitty_event(E::Special("\x1B[101;3u")) == E::AltE);
    // The Shift bindings must reach the input unmapped.
    CHECK(normalize_kitty_event(E::Special("\x1B[13;2u"))
        == E::Special("\x1B[13;2u"));
    CHECK(normalize_kitty_event(E::Character("a")) == E::Character("a"));

    // Lock bits (CapsLock=64, NumLock=128) emitted by Windows Terminal and
    // Kitty on functional keys must not break Esc or modified editing keys.
    CHECK(normalize_kitty_event(E::Special("\x1B[27;65u")) == E::Escape);
    CHECK(normalize_kitty_event(E::Special("\x1B[27;129u")) == E::Escape);
    CHECK(normalize_kitty_event(E::Special("\x1B[27;193u")) == E::Escape);
    CHECK(normalize_kitty_event(E::Special("\x1B[27;129:1u")) == E::Escape);
    CHECK(normalize_kitty_event(E::Special("\x1B[27;129:3u"))
        == E::Special("\x1B[27;129:3u")); // key release ignored
    CHECK(normalize_kitty_event(E::Special("\x1B[27;9u"))
        == E::Special("\x1B[27;9u")); // Super+Esc stays distinct
    CHECK(normalize_kitty_event(E::Special("\x1B[9;129u")) == E::Tab);
    CHECK(normalize_kitty_event(E::Special("\x1B[9;130u")) == E::TabReverse);
    CHECK(normalize_kitty_event(E::Special("\x1B[13;129u")) == E::Return);
    CHECK(normalize_kitty_event(E::Special("\x1B[127;129u")) == E::Backspace);

    // Shift+Enter, Shift+Backspace, Ctrl+Backspace, Shift+Delete with NumLock
    // and/or CapsLock active.
    CHECK(is_newline_key(normalize_kitty_event(E::Special("\x1B[13;130u"))));
    CHECK(is_newline_key(normalize_kitty_event(E::Special("\x1B[13;66u"))));
    CHECK(is_newline_key(normalize_kitty_event(E::Special("\x1B[13;194u"))));
    CHECK(is_delete_word(normalize_kitty_event(E::Special("\x1B[127;130u"))));
    CHECK(is_delete_word(normalize_kitty_event(E::Special("\x1B[127;133u"))));
    CHECK(is_delete_word(normalize_kitty_event(E::Special("\x1B[127;69u"))));
    CHECK(is_clear_input(normalize_kitty_event(E::Special("\x1B[3;130u"))));

    // CSI ~ and cursor keys with lock bits stripped; bracketed paste untouched.
    CHECK(is_clear_input(normalize_kitty_event(E::Special("\x1B[3;130~"))));
    CHECK(is_delete_word(normalize_kitty_event(E::Special("\x1B[3;133~"))));
    CHECK(normalize_kitty_event(E::Special("\x1B[3;129~")) == E::Delete);
    CHECK(normalize_kitty_event(E::Special("\x1B[1;129A")) == E::ArrowUp);
    CHECK(
        normalize_kitty_event(E::Special("\x1B[1;133D")) == E::ArrowLeftCtrl);
    CHECK(is_newline_key(
        normalize_kitty_event(E::Special("\x1B[27;130;13~"))));
    CHECK(normalize_kitty_event(E::Special("\x1B[200~"))
        == E::Special("\x1B[200~"));

    // Keypad keys encoded under Kitty disambiguate mode (including Windows
    // Terminal's base-layout subparameter on numpad digits).
    CHECK(normalize_kitty_event(E::Special("\x1B[57414;129u")) == E::Return);
    CHECK(is_newline_key(
        normalize_kitty_event(E::Special("\x1B[57414;130u"))));
    CHECK(normalize_kitty_event(E::Special("\x1B[57400::57424;129u"))
        == E::Character("1"));
    CHECK(normalize_kitty_event(E::Special("\x1B[57409::57426;129u"))
        == E::Character("."));
    CHECK(normalize_kitty_event(E::Special("\x1B[57417u")) == E::ArrowLeft);
    CHECK(normalize_kitty_event(E::Special("\x1B[57426u")) == E::Delete);
    CHECK(is_clear_input(normalize_kitty_event(E::Special("\x1B[57426;2u"))));
    CHECK(is_delete_word(normalize_kitty_event(E::Special("\x1B[57426;5u"))));
}

TEST_CASE("make_input gives every field the shared editing keys")
{
    std::string text;
    int cursor  = 0;
    int changes = 0;
    auto input  = imza::make_input(
        imza::field_option(&text, &cursor, "", [&] { ++changes; }));

    imza::test::require_type(input, "one two ");
    REQUIRE(input->OnEvent(ftxui::Event::Special("\x1B[127;2u")));
    CHECK(text == "one ");
    imza::test::require_type(input, "three");
    const int before_clear = changes;
    REQUIRE(input->OnEvent(ftxui::Event::Special("\x1B[3;2~")));
    CHECK(text.empty());
    CHECK(cursor == 0);
    CHECK(changes > before_clear);
    // A single-line field leaves the newline key to its host.
    CHECK_FALSE(input->OnEvent(ftxui::Event::Special("\x1B[13;2u")));
}

TEST_CASE("make_input adds a line on the newline key only when multiline")
{
    std::string text;
    int cursor = 0;
    auto multi
        = imza::make_input(imza::multiline_field_option(&text, &cursor, ""));
    imza::test::require_type(multi, "a");
    REQUIRE(multi->OnEvent(ftxui::Event::Special("\x1B[13;2u")));
    imza::test::require_type(multi, "b");
    CHECK(text == "a\nb");
    CHECK(cursor == 3);
}

namespace {

// Braille patterns U+2800..U+28FF are UTF-8 E2 A0..A3 80..BF.
bool has_braille(const std::string& text)
{
    for (std::size_t i = 0; i + 2 < text.size(); ++i) {
        if (static_cast<unsigned char>(text[i]) == 0xE2
            && static_cast<unsigned char>(text[i + 1]) >= 0xA0
            && static_cast<unsigned char>(text[i + 1]) <= 0xA3) {
            return true;
        }
    }
    return false;
}

// Block elements U+2580..U+259F are UTF-8 E2 96 80..9F.
bool has_block(const std::string& text)
{
    for (std::size_t i = 0; i + 2 < text.size(); ++i) {
        if (static_cast<unsigned char>(text[i]) == 0xE2
            && static_cast<unsigned char>(text[i + 1]) == 0x96
            && static_cast<unsigned char>(text[i + 2]) >= 0x80
            && static_cast<unsigned char>(text[i + 2]) <= 0x9F) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE("canvas charts render their title and series labels")
{
    imza::CanvasView line;
    line.kind   = imza::CanvasView::Kind::LINE;
    line.title  = "Traffic";
    line.series = { { "in", { 1.0, 5.0, 3.0 } }, { "out", { 2.0, 1.0, 4.0 } } };
    const std::string drawn
        = without_ansi(to_text(imza::canvas_chart(line, 60), 60, 30));
    CHECK(drawn.find("Traffic") != std::string::npos);
    CHECK(drawn.find("in") != std::string::npos);
    CHECK(drawn.find("out") != std::string::npos);
    CHECK(has_braille(drawn));

    imza::CanvasView bar;
    bar.kind   = imza::CanvasView::Kind::BAR;
    bar.title  = "Sales";
    bar.series = { { "mon", { 3.0 } }, { "tue", { 5.0 } }, { "wed", { 4.0 } } };
    const std::string bars
        = without_ansi(to_text(imza::canvas_chart(bar, 60), 60, 30));
    CHECK(bars.find("Sales") != std::string::npos);
    CHECK(bars.find("mon") != std::string::npos);
    CHECK(has_block(bars));

    imza::CanvasView pie;
    pie.kind   = imza::CanvasView::Kind::PIE;
    pie.series = { { "red", { 3.0 } }, { "green", { 1.0 } } };
    const std::string slices
        = without_ansi(to_text(imza::canvas_chart(pie, 40), 60, 40));
    CHECK(slices.find("red") != std::string::npos);
    CHECK(slices.find("green") != std::string::npos);

    imza::CanvasView surface;
    surface.kind  = imza::CanvasView::Kind::SURFACE;
    surface.title = "Wave";
    surface.grid  = { { 0, 1, 0 }, { 1, 5, 1 }, { 0, 1, 0 } };
    const std::string wire
        = without_ansi(to_text(imza::canvas_chart(surface, 60), 60, 40));
    CHECK(wire.find("Wave") != std::string::npos);
    CHECK(has_braille(wire));
}
TEST_CASE("status line renders with the credential stage settled")
{
    auto state = imza::test::make_test_state();
    imza::test::wait_for_environment(*state);
    REQUIRE(state->credentials->ready());

    auto line = imza::make_status_line(
        state,
        [] { return imza::LayoutCtx { imza::LayoutCtx::Kind::WIDE, 120 }; },
        [] { return imza::WorkflowPhase::PLAN; });
    const std::string drawn
        = imza::test::without_ansi(imza::test::to_text(line->Render(), 120, 3));
    CHECK(drawn.find("PLAN") != std::string::npos);
    // A settled stage contributes no background-task label.
    CHECK(drawn.find("Authenticating") == std::string::npos);
}

TEST_CASE("autocomplete completes a command on Enter without submitting")
{
    auto state = imza::test::make_test_state();
    imza::Autocomplete autocomplete;

    autocomplete.refresh(*state, "/mak", 4);
    REQUIRE(autocomplete.active());

    std::string text = "/mak";
    int cursor       = 4;
    std::vector<imza::Attachment> attachments;
    const bool submit = autocomplete.accept(*state, text, cursor, attachments);

    // /make-skill takes an argument: Enter completes, keeps editing.
    CHECK_FALSE(submit);
    CHECK(text == "/make-skill");
    CHECK(cursor == static_cast<int>(text.size()));
    CHECK_FALSE(autocomplete.active());
    autocomplete.clear();
}

TEST_CASE("autocomplete resolves harness aliases to canonical commands")
{
    auto state = imza::test::make_test_state();
    imza::Autocomplete autocomplete;

    // `/quit` lists /exit, annotated with the alias that matched.
    autocomplete.refresh(*state, "/quit", 5);
    REQUIRE(autocomplete.active());
    const std::string menu
        = to_text(autocomplete.render({ imza::LayoutCtx::Kind::WIDE, 80 }));
    CHECK(menu.find("/exit") != std::string::npos);
    CHECK(menu.find("(quit)") != std::string::npos);

    std::string text = "/quit";
    int cursor       = 5;
    std::vector<imza::Attachment> attachments;
    const bool submit = autocomplete.accept(*state, text, cursor, attachments);
    // Inserting the canonical name submits, like typing /exit would.
    CHECK(submit);
    CHECK(text == "/exit");
    // `/reasoning` completes to /variant, which waits for its argument.
    autocomplete.refresh(*state, "/reasoning", 10);
    REQUIRE(autocomplete.active());
    text   = "/reasoning";
    cursor = 10;
    CHECK_FALSE(autocomplete.accept(*state, text, cursor, attachments));
    CHECK(text == "/variant");
    // The trailing space opens the effort choices; the active one is
    // marked and accepting one fills the argument.
    autocomplete.refresh(*state, "/variant ", 9);
    REQUIRE(autocomplete.active());
    std::string choices
        = to_text(autocomplete.render({ imza::LayoutCtx::Kind::WIDE, 80 }));
    CHECK(choices.find("off") != std::string::npos);
    CHECK(choices.find("high") != std::string::npos);
    CHECK(choices.find("current") != std::string::npos);
    // A fully typed choice closes the popup so Enter submits instead of
    // being eaten by another accept pass.
    autocomplete.refresh(*state, "/variant default", 16);
    CHECK_FALSE(autocomplete.active());
}

TEST_CASE("autocomplete completes /cd paths and keeps descending")
{
    const imza::test::CurrentDirectory original;
    const imza::test::TempDir root;
    std::error_code error;
    std::filesystem::create_directories(root.file("alpha") / "nested", error);
    REQUIRE_FALSE(error);
    std::filesystem::create_directories(root.file("beta"), error);
    REQUIRE_FALSE(error);
    std::filesystem::current_path(root.path, error);
    REQUIRE_FALSE(error);

    auto state = imza::test::make_test_state();
    imza::Autocomplete autocomplete;

    std::string text = "/cd ";
    autocomplete.refresh(*state, text, static_cast<int>(text.size()));
    REQUIRE(autocomplete.active());
    const std::string menu
        = to_text(autocomplete.render({ imza::LayoutCtx::Kind::WIDE, 80 }));
    CHECK(menu.find("alpha/") != std::string::npos);
    CHECK(menu.find("beta/") != std::string::npos);

    // Accepting descends and keeps the menu open instead of submitting.
    int cursor = static_cast<int>(text.size());
    std::vector<imza::Attachment> attachments;
    CHECK_FALSE(autocomplete.accept(*state, text, cursor, attachments));
    CHECK(text == "/cd alpha/");
    CHECK(cursor == static_cast<int>(text.size()));
    CHECK(autocomplete.active());
}

TEST_CASE("autocomplete submits argument-less commands on Enter")
{
    auto state = imza::test::make_test_state();
    imza::Autocomplete autocomplete;

    // A fully typed command clears the popup; Enter then submits
    // directly through the normal path (accept() is not involved).
    autocomplete.refresh(*state, "/exit", 5);
    CHECK_FALSE(autocomplete.active());
    autocomplete.clear();

    // A one-match prefix of an argument-less command completes AND
    // submits on the same Enter.
    autocomplete.refresh(*state, "/ex", 3);
    REQUIRE(autocomplete.active());
    std::string text = "/ex";
    int cursor       = 3;
    std::vector<imza::Attachment> attachments;
    const bool submit = autocomplete.accept(*state, text, cursor, attachments);
    CHECK(submit);
    CHECK(text == "/exit");
}
