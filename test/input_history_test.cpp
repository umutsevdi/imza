#include <doctest/doctest.h>
#include <ftxui/component/event.hpp>

#include "app/application_state.h"
#include "conversation/input_history.h"
#include "test_fs.h"
#include "test_helpers.h"
#include "test_state.h"
#include "frontends/tui/ui.h"

#include <filesystem>
#include <string>

namespace {

struct HistoryFile {
    HistoryFile()
        : path(dir.file("history.json"))
    {
    }

    imza::test::TempDir dir;
    std::filesystem::path path;
};

ftxui::Component make_test_chat(
    const std::shared_ptr<imza::ApplicationState>& state)
{
    return imza::make_chat(state, [] {
        return imza::LayoutCtx { imza::LayoutCtx::Kind::WIDE, 100, 40 };
    });
}

ftxui::Event ctrl_up() { return ftxui::Event::ArrowUpCtrl; }

ftxui::Event ctrl_down() { return ftxui::Event::ArrowDownCtrl; }

} // namespace

TEST_CASE(
    "input history persists a bounded list without consecutive duplicates")
{
    HistoryFile file;
    imza::InputHistoryStore history(file.path, 3);
    REQUIRE(history.record("one") == imza::Status::OK);
    REQUIRE(history.record("one") == imza::Status::OK);
    REQUIRE(history.record("two") == imza::Status::OK);
    REQUIRE(history.record("three") == imza::Status::OK);
    REQUIRE(history.record("four") == imza::Status::OK);

    CHECK(history.entries()
        == std::vector<std::string> { "two", "three", "four" });
    const imza::InputHistoryStore reloaded(file.path, 3);
    CHECK(reloaded.entries()
        == std::vector<std::string> { "two", "three", "four" });

    imza::InputHistoryStore concurrent(file.path, 3);
    REQUIRE(concurrent.record("five") == imza::Status::OK);
    REQUIRE(history.record("six") == imza::Status::OK);
    const imza::InputHistoryStore merged(file.path, 3);
    CHECK(
        merged.entries() == std::vector<std::string> { "four", "five", "six" });

    imza::InputHistoryStore bounded(file.path);
    for (int index = 0; index <= 100; ++index) {
        REQUIRE(bounded.record("entry " + std::to_string(index))
            == imza::Status::OK);
    }
    const std::vector<std::string> entries = bounded.entries();
    REQUIRE(entries.size() == 100);
    CHECK(entries.front() == "entry 1");
    CHECK(entries.back() == "entry 100");
}

TEST_CASE("input history recovers from malformed storage")
{
    HistoryFile file;
    imza::test::write_file(file.path, "not json");

    imza::InputHistoryStore history(file.path);
    CHECK(history.entries().empty());
    REQUIRE(history.record("replacement") == imza::Status::OK);
    CHECK(history.entries() == std::vector<std::string> { "replacement" });
}

TEST_CASE("chat input history recalls entries and restores the draft")
{
    HistoryFile file;
    auto state           = imza::test::make_test_state();
    state->input_history = std::make_shared<imza::InputHistoryStore>(file.path);
    REQUIRE(state->input_history->record("first") == imza::Status::OK);
    REQUIRE(
        state->input_history->record("multiple\nlines") == imza::Status::OK);
    REQUIRE(state->input_history->record("second") == imza::Status::OK);
    auto chat = make_test_chat(state);

    imza::test::type(chat, "draft");
    REQUIRE(chat->OnEvent(ctrl_up()));
    chat->OnEvent(ftxui::Event::Return);
    CHECK(state->input_history->entries().back() == "second");

    imza::test::type(chat, "draft");
    REQUIRE(chat->OnEvent(ctrl_up()));
    REQUIRE(chat->OnEvent(ctrl_up()));
    REQUIRE(chat->OnEvent(ctrl_up()));
    REQUIRE(chat->OnEvent(ctrl_down()));
    REQUIRE(chat->OnEvent(ctrl_down()));
    REQUIRE(chat->OnEvent(ctrl_down()));
    chat->OnEvent(ftxui::Event::Return);
    CHECK(state->input_history->entries().back() == "draft");
}

TEST_CASE("plain arrows do not recall chat input history")
{
    HistoryFile file;
    auto state           = imza::test::make_test_state();
    state->input_history = std::make_shared<imza::InputHistoryStore>(file.path);
    REQUIRE(state->input_history->record("previous") == imza::Status::OK);
    auto chat = make_test_chat(state);

    imza::test::type(chat, "draft");
    REQUIRE(chat->OnEvent(ftxui::Event::ArrowUp));
    REQUIRE(chat->OnEvent(ftxui::Event::ArrowDown));
    REQUIRE(chat->OnEvent(ftxui::Event::Return));

    CHECK(state->input_history->entries().back() == "draft");
}

TEST_CASE("chat records slash commands and queued prompts")
{
    HistoryFile file;
    auto state           = imza::test::make_test_state();
    state->input_history = std::make_shared<imza::InputHistoryStore>(file.path);
    auto chat            = make_test_chat(state);

    imza::test::type(chat, "/new");
    REQUIRE(chat->OnEvent(ftxui::Event::Return));
    state->session->set_phase(imza::Session::Phase::STREAMING);
    imza::test::type(chat, "queued prompt");
    REQUIRE(chat->OnEvent(ftxui::Event::Return));

    CHECK(state->input_history->entries()
        == std::vector<std::string> { "/new", "queued prompt" });
    const auto queued = state->session->queued();
    REQUIRE(queued->size() == 1);
    CHECK(queued->front().text == "queued prompt");
}
TEST_CASE("shift enter inserts a newline in every terminal encoding")
{
    HistoryFile file;
    auto state           = imza::test::make_test_state();
    state->input_history = std::make_shared<imza::InputHistoryStore>(file.path);
    auto chat            = make_test_chat(state);

    imza::test::type(chat, "one");
    REQUIRE(chat->OnEvent(ftxui::Event::Special("\x1B[13;2u")));
    imza::test::type(chat, "two");
    REQUIRE(chat->OnEvent(ftxui::Event::Special("\x1B[27;2;13~")));
    REQUIRE(chat->OnEvent(ftxui::Event::Return));

    CHECK(state->input_history->entries()
        == std::vector<std::string> { "one\ntwo\n" });
}

TEST_CASE("alt enter is no longer a newline key")
{
    HistoryFile file;
    auto state           = imza::test::make_test_state();
    state->input_history = std::make_shared<imza::InputHistoryStore>(file.path);
    auto chat            = make_test_chat(state);

    imza::test::type(chat, "one");
    CHECK_FALSE(chat->OnEvent(ftxui::Event::Special("\x1B[13;3u")));
    imza::test::type(chat, "two");
    REQUIRE(chat->OnEvent(ftxui::Event::Return));

    CHECK(state->input_history->entries()
        == std::vector<std::string> { "onetwo" });
}

TEST_CASE("ctrl+backspace and shift+backspace delete the previous word")
{
    HistoryFile file;
    auto state           = imza::test::make_test_state();
    state->input_history = std::make_shared<imza::InputHistoryStore>(file.path);
    auto chat            = make_test_chat(state);

    imza::test::type(chat, "one two ");
    REQUIRE(chat->OnEvent(ftxui::Event::Special("\x1B[3;5~")));
    imza::test::type(chat, "three ");
    REQUIRE(chat->OnEvent(ftxui::Event::Special("\x1B[127;2u")));
    imza::test::type(chat, "four");
    REQUIRE(chat->OnEvent(ftxui::Event::Return));

    CHECK(state->input_history->entries()
        == std::vector<std::string> { "one four" });
}

TEST_CASE("word deletion keeps multi-byte glyphs and stops at line breaks")
{
    HistoryFile file;
    auto state           = imza::test::make_test_state();
    state->input_history = std::make_shared<imza::InputHistoryStore>(file.path);
    auto chat            = make_test_chat(state);

    // "é" is two bytes; deleting after "cafés" must remove the whole word.
    imza::test::type(chat, "cafés ");
    REQUIRE(chat->OnEvent(ftxui::Event::Special("\x1B[3;5~")));
    imza::test::type(chat, "x");
    // A newline inserted by the paste path bounds the deletion.
    REQUIRE(chat->OnEvent(ftxui::Event::Special("\x1B[200~")));
    imza::test::type(chat, "\n");
    REQUIRE(chat->OnEvent(ftxui::Event::Special("\x1B[201~")));
    REQUIRE(chat->OnEvent(ftxui::Event::Special("\x1B[3;5~")));
    imza::test::type(chat, "y");
    REQUIRE(chat->OnEvent(ftxui::Event::Return));

    CHECK(
        state->input_history->entries() == std::vector<std::string> { "x\ny" });
}

TEST_CASE("chat footer hints list the editing keys")
{
    auto state               = imza::test::make_test_state();
    auto chat                = make_test_chat(state);
    const std::string footer = imza::test::without_ansi(
        imza::test::to_text(chat->Render(), 100, 40));
    CHECK(footer.find("Shift+Enter line · Ctrl/Shift+Bksp word")
        != std::string::npos);
    CHECK(footer.find("@ attach") != std::string::npos);
}

TEST_CASE("shift+delete clears the draft")
{
    HistoryFile file;
    auto state           = imza::test::make_test_state();
    state->input_history = std::make_shared<imza::InputHistoryStore>(file.path);
    auto chat            = make_test_chat(state);

    imza::test::type(chat, "first");
    REQUIRE(chat->OnEvent(ftxui::Event::Special("\x1B[13;2u")));
    imza::test::type(chat, "second");
    REQUIRE(chat->OnEvent(ftxui::Event::Special("\x1B[3;2~")));
    imza::test::type(chat, "fresh");
    REQUIRE(chat->OnEvent(ftxui::Event::Return));

    CHECK(state->input_history->entries()
        == std::vector<std::string> { "fresh" });
}

TEST_CASE("bracketed multiline paste is submitted as one history entry")
{
    HistoryFile file;
    auto state           = imza::test::make_test_state();
    state->input_history = std::make_shared<imza::InputHistoryStore>(file.path);
    auto chat            = make_test_chat(state);

    REQUIRE(chat->OnEvent(ftxui::Event::Special("\x1B[200~")));
    imza::test::type(chat, "  line one");
    REQUIRE(chat->OnEvent(ftxui::Event::Return));
    imza::test::type(chat, "line two  ");
    REQUIRE(chat->OnEvent(ftxui::Event::Special("\x1B[201~")));
    REQUIRE(chat->OnEvent(ftxui::Event::Return));

    CHECK(state->input_history->entries()
        == std::vector<std::string> { "  line one\nline two  " });
}
