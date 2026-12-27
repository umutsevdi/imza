#include <chrono>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include <doctest/doctest.h>

#include "app/application_state.h"
#include "common/text_edit.h"
#include "conversation/format.h"
#include "test_helpers.h"
#include "test_state.h"
#include "frontends/tui/ui.h"

using imza::test::to_text;

TEST_CASE("the model tag shows the prompt cache hit share")
{
    const auto render = [](std::uint64_t cached_read) {
        auto state = imza::test::make_test_state();
        state->session->begin_send("hello");
        state->session->append_assistant("m", "high");
        imza::Usage usage;
        usage.prompt      = 20000;
        usage.cached_read = cached_read;
        usage.total       = 21000;
        state->session->apply(
            imza::make_usage_event(usage), imza::ModelPricing { });
        state->session->set_phase(imza::Session::Phase::IDLE);
        auto chat
            = imza::make_chat(state, [] { return imza::test::wide_layout(); });
        return to_text(chat->Render(), 140, 40);
    };

    CHECK(render(0).find("cached") == std::string::npos);
    CHECK(render(16000).find("80% cached") != std::string::npos);
}

TEST_CASE("reasoning text expands inline and toggles on the Thought row")
{
    auto state = imza::test::make_test_state();
    state->session->begin_send("hello");
    state->session->append_item(imza::AssistantTurn {
        .markdown         = "answer",
        .reasoning        = "deliberating carefully",
        .reasoning_ms     = std::chrono::milliseconds { 800 },
        .reasoning_effort = "high",
    });
    state->session->set_phase(imza::Session::Phase::IDLE);
    auto chat
        = imza::make_chat(state, [] { return imza::test::wide_layout(); });

    std::string rendered = to_text(chat->Render(), 100, 40);
    REQUIRE(rendered.find("Thought 0.8s") != std::string::npos);
    CHECK(rendered.find("deliberating carefully") == std::string::npos);

    REQUIRE(imza::test::click_label(chat, "Thought 0.8s"));
    rendered = to_text(chat->Render(), 100, 40);
    CHECK(rendered.find("deliberating carefully") != std::string::npos);
    CHECK(rendered.find("\xe2\x96\xbe Thought 0.8s") != std::string::npos);

    REQUIRE(imza::test::click_label(chat, "Thought 0.8s"));
    rendered = to_text(chat->Render(), 100, 40);
    CHECK(rendered.find("deliberating carefully") == std::string::npos);
}

TEST_CASE("expanded reasoning wraps at the full pane width")
{
    auto state = imza::test::make_test_state();
    state->session->begin_send("hello");
    state->session->append_item(imza::AssistantTurn {
        .reasoning        = std::string(80, 'x') + " " + std::string(80, 'y'),
        .reasoning_ms     = std::chrono::milliseconds { 800 },
        .reasoning_effort = "high",
    });
    state->session->set_phase(imza::Session::Phase::IDLE);
    auto chat
        = imza::make_chat(state, [] { return imza::test::wide_layout(); });
    REQUIRE(imza::test::click_label(chat, "Thought 0.8s"));

    const std::string rendered = to_text(chat->Render(), 100, 40);
    std::size_t longest        = 0;
    for (const auto& line : imza::split_lines(rendered)) {
        longest = std::max(longest, line.size());
    }
    CHECK(longest > 60);
}

TEST_CASE("streaming reasoning shows inline without a click")
{
    auto state = imza::test::make_test_state();
    state->session->begin_send("hello");
    state->session->append_item(imza::AssistantTurn {
        .reasoning        = "still deliberating",
        .reasoning_effort = "high",
    });
    state->session->set_phase(imza::Session::Phase::STREAMING);
    auto chat
        = imza::make_chat(state, [] { return imza::test::wide_layout(); });

    const std::string rendered = to_text(chat->Render(), 100, 40);
    CHECK(rendered.find("Thinking") != std::string::npos);
    CHECK(rendered.find("still deliberating") != std::string::npos);
}
TEST_CASE("finished turn without reasoning content hides the thought row")
{
    auto state = imza::test::make_test_state();
    state->session->begin_send("hello");
    state->session->append_item(imza::AssistantTurn {
        .reasoning        = "  \n\t",
        .reasoning_ms     = std::chrono::milliseconds { 800 },
        .reasoning_effort = "high",
    });
    auto chat
        = imza::make_chat(state, [] { return imza::test::wide_layout(); });

    std::string rendered = to_text(chat->Render(), 100, 40);
    CHECK(rendered.find("Thought") == std::string::npos);
    CHECK(rendered.find("Thinking") == std::string::npos);

    state->session->append_item(imza::AssistantTurn {
        .reasoning        = "deliberating",
        .reasoning_ms     = std::chrono::milliseconds { 800 },
        .reasoning_effort = "high",
    });
    rendered = to_text(chat->Render(), 100, 40);
    CHECK(rendered.find("Thought 0.8s") != std::string::npos);
}

TEST_CASE("chat shows planning between thought and lua execution")
{
    auto state = imza::test::make_test_state();
    state->session->begin_send("inspect the project");
    state->session->append_item(imza::AssistantTurn {
        .reasoning        = "I should inspect the files.",
        .reasoning_ms     = std::chrono::milliseconds { 1000 },
        .reasoning_effort = "high",
    });
    state->session->set_phase(imza::Session::Phase::STREAMING);

    const imza::ToolCallRequest request { "lua",
        R"json({"script":"return imza.fs.list('.')"})json", "", "call-1" };
    state->session->apply(imza::make_tool_call_start_event(request), { });
    auto chat
        = imza::make_chat(state, [] { return imza::test::wide_layout(); });

    std::string rendered          = to_text(chat->Render(), 100, 40);
    const std::size_t thought_at  = rendered.find("Thought 1.0s");
    const std::size_t planning_at = rendered.find("Planning…");
    REQUIRE(thought_at != std::string::npos);
    REQUIRE(planning_at != std::string::npos);
    CHECK(thought_at < planning_at);

    state->session->apply(imza::make_tool_call_event(request), { });
    rendered = to_text(chat->Render(), 100, 40);
    CHECK(rendered.find("Planning…") == std::string::npos);
    CHECK(rendered.find("Executing…") != std::string::npos);

    state->session->fill_tool_result(
        request, { imza::ToolCall::Result::Kind::OUTPUT, "done" });
    rendered = to_text(chat->Render(), 100, 40);
    CHECK(rendered.find("Executing…") == std::string::npos);
    CHECK(rendered.find("Executed") != std::string::npos);
}

TEST_CASE("finished lua card labels the run by workspace buckets")
{
    auto state = imza::test::make_test_state();
    state->session->begin_send("x");

    const imza::ToolCallRequest request { "lua",
        R"json({"script":"return 1"})json", "", "call-1" };
    state->session->apply(imza::make_tool_call_start_event(request), { });
    state->session->apply(imza::make_tool_call_event(request), { });
    imza::ToolCall::Result result { imza::ToolCall::Result::Kind::OUTPUT, "" };
    result.dispatch_log = { { "fs.read", "a.cpp", true },
        { "fs.grep", "src", true }, { "fs.edit", "a.cpp", true },
        { "shell", "ls", true }, { "sleep", "", true } };
    state->session->fill_tool_result(request, std::move(result));

    auto chat
        = imza::make_chat(state, [] { return imza::test::wide_layout(); });
    const std::string rendered
        = imza::test::without_ansi(to_text(chat->Render(), 100, 40));
    CHECK(rendered.find("Executed · 2 reads · 1 edit · 1 command")
        != std::string::npos);
}

TEST_CASE("deleted and moved files collapse to one line in the lua card")
{
    auto state = imza::test::make_test_state();
    state->session->begin_send("x");

    const imza::ToolCallRequest request { "lua",
        R"json({"script":"return 1"})json", "", "call-1" };
    state->session->apply(imza::make_tool_call_start_event(request), { });
    state->session->apply(imza::make_tool_call_event(request), { });
    imza::ToolCall::Result result { imza::ToolCall::Result::Kind::OUTPUT, "" };
    const std::string gone = "/work/gone.txt";
    const std::string from = "/work/old.txt";
    const std::string to   = "/work/new.txt";
    const std::string copy = "/work/copy.txt";
    const std::string edit = "/work/edit.txt";
    result.dispatch_log    = { { "fs.remove", gone, true },
        { "fs.move", to, true }, { "fs.move", from, true },
        { "fs.copy", copy, true }, { "fs.edit", edit, true } };
    result.diffs           = {
        imza::make_diff_view(gone, imza::split_lines("a\nb\n"), { }),
        imza::make_diff_view(to, { }, imza::split_lines("a\nb\n")),
        imza::make_diff_view(from, imza::split_lines("a\nb\n"), { }),
        imza::make_diff_view(copy, { }, imza::split_lines("c\nd\n")),
        imza::make_diff_view(
            edit, imza::split_lines("x\ny\n"), imza::split_lines("x\nz\n")),
    };
    state->session->fill_tool_result(request, std::move(result));

    auto chat
        = imza::make_chat(state, [] { return imza::test::wide_layout(); });
    const std::string rendered
        = imza::test::without_ansi(to_text(chat->Render(), 100, 40));

    CHECK(rendered.find("Deleted /work/gone.txt") != std::string::npos);
    CHECK(rendered.find("Moved /work/old.txt -> /work/new.txt")
        != std::string::npos);
    CHECK(rendered.find("+ a") == std::string::npos);
    CHECK(rendered.find("+ b") == std::string::npos);
    CHECK(rendered.find("/work/copy.txt") != std::string::npos);
    CHECK(rendered.find("+ c") != std::string::npos);
    CHECK(rendered.find("/work/edit.txt") != std::string::npos);
    CHECK(rendered.find("+ z") != std::string::npos);
}

TEST_CASE("virtual list windows the visible rows and keeps measured heights")
{
    imza::VirtualListState list(3);
    list.resize(100);
    CHECK(list.total_height() == 300);

    // Scrolled into the middle, the window is non-empty and bounded by the
    // row count.
    const imza::VirtualListWindow middle = list.window(150, 12, 0);
    CHECK(middle.begin > 0);
    CHECK(middle.end > middle.begin);
    CHECK(middle.end <= 100);
    CHECK(middle.before + middle.after > 0);

    // A measured height survives a grow and is dropped when the item goes.
    imza::VirtualListState measured(2);
    measured.resize(2);
    measured.set_height(0, 7);
    measured.resize(4);
    CHECK(measured.total_height() == 4 * 2 + 5);
    measured.resize(1);
    CHECK(measured.total_height() == 7);
}
TEST_CASE("busy chat footer shows the phase hint without a progress sweep")
{
    auto state = imza::test::make_test_state();
    state->session->begin_send("keep working");
    state->session->append_item(imza::AssistantTurn { });
    state->session->set_phase(imza::Session::Phase::STREAMING);

    auto chat
        = imza::make_chat(state, [] { return imza::test::wide_layout(); });
    const std::string rendered
        = imza::test::without_ansi(to_text(chat->Render(), 100, 40));

    bool seen_hint = false;
    for (const std::string& line : imza::split_lines(rendered)) {
        if (line.find("Ctrl+E Sidechat") == std::string::npos) {
            continue;
        }
        seen_hint = true;
    }
    CHECK(seen_hint);
}
TEST_CASE("the agent turn follows the terminal palette")
{
    const imza::test::ScopedColorSupport color;
    auto state = imza::test::make_test_state();
    state->session->begin_send("hi");
    state->session->append_item(imza::AssistantTurn {
        .markdown = "# Plan\n\nDone.\n",
    });
    const imza::ToolCallRequest request { "read", R"json({"path":"a.cpp"})json",
        "", "call-1" };
    state->session->apply(imza::make_tool_call_start_event(request), { });
    state->session->apply(imza::make_tool_call_event(request), { });
    imza::ToolCall::Result result { imza::ToolCall::Result::Kind::ERROR,
        "boom" };
    state->session->fill_tool_result(request, std::move(result));
    state->session->set_phase(imza::Session::Phase::IDLE);

    auto chat
        = imza::make_chat(state, [] { return imza::test::wide_layout(); });
    const std::vector<std::string> lines
        = imza::split_lines(to_text(chat->Render(), 100, 40));

    // The user bubble is a panel card; the turn below it is not.
    const std::string panel_bg = imza::PANEL_COLOR.Print(true);
    std::size_t bubble         = lines.size();
    std::size_t first          = lines.size();
    std::size_t last           = 0;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const std::string plain = imza::test::without_ansi(lines[i]);
        const bool has_fill     = lines[i].find(panel_bg) != std::string::npos;
        if (bubble == lines.size() && plain.find("hi") != std::string::npos
            && has_fill) {
            bubble = i;
        }
        if (first == lines.size() && plain.find("Plan") != std::string::npos) {
            first = i;
        }
        if (plain.find("Error: boom") != std::string::npos) {
            last = i;
        }
    }
    REQUIRE(bubble < first);
    REQUIRE(first < last);
    for (std::size_t i = first; i <= last; ++i) {
        CHECK(lines[i].find("38;2;") == std::string::npos);
        CHECK(lines[i].find("48;2;") == std::string::npos);
    }
}
