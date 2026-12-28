#include "app/application_state.h"
#include "app/flows.h"
#include "app/slash_commands.h"
#include "common/util.h"
#include "platform/config.h"
#include "test_fs.h"
#include "test_helpers.h"
#include "test_state.h"
#include <cstdlib>
#include <filesystem>
#include <functional>

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>

namespace imza {

TEST_CASE("find_command matches case-insensitively")
{
    CHECK(find_command("/compact")->action == SlashCommand::Action::COMPACT);
    CHECK(find_command("/make-skill")->action
        == SlashCommand::Action::MAKE_SKILL);
    CHECK(find_command("/help") == nullptr);
    CHECK(find_command("/exit")->action == SlashCommand::Action::EXIT);
    CHECK(find_command("/EXIT")->action == SlashCommand::Action::EXIT);
    CHECK(find_command("/Connect")->action == SlashCommand::Action::CONNECT);
    CHECK(find_command("/new")->action == SlashCommand::Action::NEW);
    CHECK(find_command("/connect")->action == SlashCommand::Action::CONNECT);
    CHECK(find_command("/model")->action == SlashCommand::Action::MODEL);
    CHECK(
        find_command("/changelog")->action == SlashCommand::Action::CHANGELOG);
    CHECK(find_command("/split") == nullptr);
    CHECK(find_command("/refresh") == nullptr);
    CHECK(find_command("/handoff") == nullptr);
    CHECK(find_command("/foo") == nullptr);
}

TEST_CASE("harness aliases resolve to their canonical commands")
{
    struct Case {
        std::string_view alias;
        SlashCommand::Action action;
    };
    const Case cases[] = {
        { "/quit", SlashCommand::Action::EXIT },
        { "/reset", SlashCommand::Action::NEW },
        { "/reasoning-effort", SlashCommand::Action::VARIANT },
        { "/directory", SlashCommand::Action::CHDIR },
        { "/approvals", SlashCommand::Action::AUTO },
        { "/prefs", SlashCommand::Action::PREFERENCES },
        { "/settings", SlashCommand::Action::PREFERENCES },
        { "/preferences", SlashCommand::Action::PREFERENCES },
    };
    for (const Case& c : cases) {
        const SlashCommand* command = find_command(c.alias);
        REQUIRE_MESSAGE(command != nullptr, c.alias);
        CHECK_MESSAGE(command->action == c.action, c.alias);
    }
    CHECK(find_command("/QUIT")->action == SlashCommand::Action::EXIT);
    CHECK(find_command("/Agents")->action == SlashCommand::Action::SUBAGENTS);
    CHECK(find_command("/init") == nullptr);
}

TEST_CASE("alias table has no duplicates and never shadows a canonical name")
{
    std::vector<std::string> seen;
    for (const SlashCommand& command : slash_commands()) {
        seen.emplace_back(to_lower(command.name.substr(1)));
    }
    const std::size_t canonical = seen.size();
    for (const SlashCommand& command : slash_commands()) {
        for (const std::string_view alias : command.aliases) {
            CHECK_MESSAGE(std::ranges::find(seen, alias) == seen.end(), alias);
            seen.emplace_back(alias);
        }
    }
    CHECK(seen.size() > canonical);
}

TEST_CASE("match_commands ranks canonical prefixes above alias hits")
{
    const auto matches = match_commands("/ex");
    REQUIRE(!matches.empty());
    CHECK(matches.front().command->name == "/exit");
    CHECK(matches.front().alias.empty());

    const auto quit = match_commands("/qui");
    REQUIRE(!quit.empty());
    CHECK(quit.front().command->name == "/exit");
    CHECK(quit.front().alias == "quit");

    const auto model = match_commands("/model");
    REQUIRE(!model.empty());
    CHECK(model.front().command->name == "/model");
    CHECK(model.front().alias.empty());

    const auto sub = match_commands("/cmp");
    CHECK(std::ranges::any_of(sub,
        [](const CommandMatch& m) { return m.command->name == "/compact"; }));
    CHECK(match_commands("/zq").empty());
}

TEST_CASE("suggest_command offers a near miss and stays quiet on a far one")
{
    const auto typo = suggest_command("/quitt");
    REQUIRE(typo.has_value());
    CHECK(typo->command->name == "/exit");
    CHECK(typo->alias == "quit");

    const auto canonical = suggest_command("/exitt");
    REQUIRE(canonical.has_value());
    CHECK(canonical->command->name == "/exit");
    CHECK(canonical->alias.empty());

    CHECK_FALSE(suggest_command("/zzzzzz").has_value());
    CHECK_FALSE(suggest_command("/").has_value());
}

TEST_CASE("CLI continues interactively without arguments")
{
    char program[] = "imza";
    char* argv[]   = { program };

    const CliResult result = run_cli(1, argv);

    CHECK(result.continue_as_interactive);
    CHECK(result.exit_code == 0);
    CHECK_FALSE(result.working_directory.has_value());
}

TEST_CASE("CLI returns an interactive working directory")
{
    char program[]   = "imza";
    char directory[] = ".";
    char* argv[]     = { program, directory };

    const CliResult result = run_cli(2, argv);

    CHECK(result.continue_as_interactive);
    CHECK(result.exit_code == 0);
    REQUIRE(result.working_directory.has_value());
    CHECK(*result.working_directory == std::filesystem::path("."));
}

TEST_CASE("CLI returns runtime session overrides")
{
    char program[]        = "imza";
    char model_option[]   = "--model";
    char model[]          = "gpt-test";
    char variant_option[] = "--variant";
    char variant[]        = "high";
    char web_option[]     = "--web";
    char disabled[]       = "false";
    char shell_option[]   = "--shell";
    char enabled[]        = "true";
    char* argv[] = { program, model_option, model, variant_option, variant,
        web_option, disabled, shell_option, enabled };

    const CliResult result = run_cli(9, argv);

    CHECK(result.continue_as_interactive);
    CHECK(result.model == "gpt-test");
    CHECK(result.variant == "high");
    CHECK(result.web == WebAccessMode::OFF);
    CHECK(result.shell == true);
}

TEST_CASE("CLI accepts web protection modes and --allow-domain")
{
    char program[] = "imza";
    char web_opt[] = "--web";
    char strict[]  = "strict";
    char dom_opt[] = "--allow-domain";
    char dom1[]    = "*.Docs.RS";
    char dom2[]    = "localhost:3000";
    char* argv[]   = { program, web_opt, strict, dom_opt, dom1, dom2 };

    const CliResult result = run_cli(6, argv);
    CHECK(result.continue_as_interactive);
    CHECK(result.web == WebAccessMode::STRICT_MODE);
    CHECK(result.allowed_domains
        == std::vector<std::string> { "*.docs.rs", "localhost:3000" });
    CHECK((runtime_flags_for(result) & RuntimeFlag::WEB) != RuntimeFlag::NONE);
}

TEST_CASE("CLI accepts --start-in plan|build|review and rejects unknown values")
{
    for (const auto& [arg, expected] :
        std::array<std::pair<const char*, Preferences::StartMode>, 3> { {
            { "plan", Preferences::StartMode::PLAN },
            { "build", Preferences::StartMode::BUILD },
            { "review", Preferences::StartMode::REVIEW },
        } }) {
        std::string prog = "imza";
        std::string opt  = "--start-in";
        std::string val  = arg;
        char* argv[]     = { prog.data(), opt.data(), val.data() };
        const CliResult result = run_cli(3, argv);
        CHECK(result.continue_as_interactive);
        CHECK(result.start_in == expected);
    }

    char prog[] = "imza";
    char opt[]  = "--start-in";
    char bad[]  = "ship";
    char* argv[] = { prog, opt, bad };
    const CliResult rejected = run_cli(3, argv);
    CHECK_FALSE(rejected.continue_as_interactive);
    CHECK(rejected.exit_code != 0);
}

TEST_CASE("CLI exposes dangerous permission skipping in interactive mode")
{
    char program[]  = "imza";
    char skip[]     = "--skip-permissions";
    char shell[]    = "--shell";
    char disabled[] = "false";
    char* argv[]    = { program, skip, shell, disabled };

    const CliResult result  = run_cli(4, argv);
    const RuntimeFlag flags = runtime_flags_for(result);

    CHECK(result.continue_as_interactive);
    CHECK(result.skip_permissions);
    CHECK((flags & RuntimeFlag::SKIP_PERMISSIONS) != RuntimeFlag::NONE);
    CHECK((flags & RuntimeFlag::ATTENDED) != RuntimeFlag::NONE);
    CHECK((flags & RuntimeFlag::SHELL) == RuntimeFlag::NONE);
}

TEST_CASE("CLI accepts multiple allowed directories")
{
    const imza::test::TempDir root;
    const std::filesystem::path first  = root.file("first");
    const std::filesystem::path second = root.file("second");
    std::error_code error;
    std::filesystem::create_directories(first, error);
    REQUIRE_FALSE(error);
    std::filesystem::create_directories(second, error);
    REQUIRE_FALSE(error);

    std::string first_string  = first.string();
    std::string second_string = second.string();
    char program[]            = "imza";
    char option[]             = "--allow-dir";
    char* argv[]
        = { program, option, first_string.data(), second_string.data() };

    const CliResult result = run_cli(4, argv);

    REQUIRE(result.continue_as_interactive);
    REQUIRE(result.allowed_directories.size() == 2);
    CHECK(result.allowed_directories[0]
        == std::filesystem::weakly_canonical(first));
    CHECK(result.allowed_directories[1]
        == std::filesystem::weakly_canonical(second));
}

TEST_CASE("CLI config creates the file and opens an editor")
{
    const imza::test::IsolatedDataHome home;
    const imza::test::ScopedEnv visual("VISUAL", imza::test::editor_command());

    char program[]         = "imza";
    char option[]          = "--config";
    char* argv[]           = { program, option };
    const CliResult result = run_cli(2, argv);

    CHECK_FALSE(result.continue_as_interactive);
    CHECK(result.exit_code == 0);
    CHECK(std::filesystem::is_regular_file(home.imza_dir() / "config.json"));
}

TEST_CASE("CLI parses ask as an unattended Plan one-shot")
{
    char program[] = "imza";
    char ask[]     = "--ask";
    char query[]   = "summarize this project";
    char* argv[]   = { program, ask, query };

    const CliResult result  = run_cli(3, argv);
    const RuntimeFlag flags = runtime_flags_for(result);

    REQUIRE(result.one_shot.has_value());
    CHECK(result.one_shot->mode == OneShotRequest::Mode::ASK);
    CHECK(result.one_shot->query == query);
    CHECK((flags & RuntimeFlag::WEB) != RuntimeFlag::NONE);
    CHECK((flags & RuntimeFlag::SHELL) != RuntimeFlag::NONE);
    CHECK((flags & RuntimeFlag::ATTENDED) == RuntimeFlag::NONE);
}

TEST_CASE("CLI accepts command and command-subcommand startup grants")
{
    char program[]       = "imza";
    char option[]        = "--allow-cmd";
    char command[]       = "git status";
    char whole_command[] = "cmake";
    char* argv[]         = { program, option, command, whole_command };

    const CliResult result = run_cli(4, argv);

    REQUIRE(result.allowed_commands.size() == 2);
    CHECK(
        result.allowed_commands[0] == (ShellCommandGrant { "git", "status" }));
    CHECK(result.allowed_commands[1]
        == (ShellCommandGrant { "cmake", std::nullopt }));
}

TEST_CASE("CLI rejects compound command startup grants")
{
    char program[] = "imza";
    char option[]  = "--allow-cmd";
    char command[] = "git status && make";
    char* argv[]   = { program, option, command };

    const CliResult result = run_cli(3, argv);

    CHECK_FALSE(result.continue_as_interactive);
    CHECK(result.exit_code == 2);
}

TEST_CASE("CLI parses exec with explicit shell access")
{
    char program[] = "imza";
    char exec[]    = "--exec";
    char query[]   = "build this project";
    char shell[]   = "--shell";
    char enabled[] = "true";
    char* argv[]   = { program, exec, query, shell, enabled };

    const CliResult result  = run_cli(5, argv);
    const RuntimeFlag flags = runtime_flags_for(result);

    REQUIRE(result.one_shot.has_value());
    CHECK(result.one_shot->mode == OneShotRequest::Mode::EXEC);
    CHECK(result.one_shot->query == query);
    CHECK((flags & RuntimeFlag::SHELL) != RuntimeFlag::NONE);
    CHECK((flags & RuntimeFlag::ATTENDED) == RuntimeFlag::NONE);
}

TEST_CASE("run_slash /make-skill requires a description")
{
    auto state = imza::test::make_test_state();

    run_slash(*state, "/make-skill");
    CHECK(
        state->session->error() == "Usage: /make-skill <workflow description>");
    CHECK(state->session->phase() == imza::Session::Phase::IDLE);
    CHECK_FALSE(state->session->has_items());
}

TEST_CASE("run_slash /make-skill seeds a Build-mode turn")
{
    std::string transcript_user_turn;
    std::string last_model_message;
    bool build_mode = false;
    auto state      = imza::test::make_test_state(imza::test::run_immediately,
        imza::test::test_config(),
        [&](const imza::ChatRequest& request, const imza::StreamCallback& cb) {
            const auto& messages = request.messages;
            transcript_user_turn = messages[1].content;
            last_model_message = imza::test::last_turn_message(request).content;
            build_mode
                = messages.back().content.find("<runtime-mode name=\"build\"/>")
                != std::string::npos;
            cb(imza::make_delta_event("ok"));
            cb(imza::make_done_event());
            return imza::Status::OK;
        });
    REQUIRE(state->providers->active_selection().has_value());
    REQUIRE(
        imza::test::wait_until([&] { return state->environment->ready(); }));

    int mode_changes = 0;
    const auto subscription
        = state->session->subscribe_to_mode_change([&] { ++mode_changes; });

    run_slash(*state, "/make-skill deploy with docker compose");
    REQUIRE(imza::test::wait_until(
        [&] { return state->session->phase() == imza::Session::Phase::IDLE; }));

    CHECK(state->session->mode() == imza::Session::Mode::BUILD);
    CHECK(mode_changes > 0);
    CHECK(build_mode);
    // The seeded instructions ride the model history's final user message.
    CHECK(transcript_user_turn.find("deploy with docker compose")
        != std::string::npos);
    CHECK(transcript_user_turn.find(".agents/skills") == std::string::npos);
    CHECK(last_model_message.find("deploy with docker compose")
        != std::string::npos);
    CHECK(last_model_message.find(".agents/skills") != std::string::npos);
    REQUIRE(state->session->has_items());
    const SessionSnapshot snapshot = state->session->snapshot();
    const auto* user_turn = std::get_if<UserTurn>(&snapshot.items->front());
    REQUIRE(user_turn != nullptr);
    CHECK(user_turn->text == "/make-skill deploy with docker compose");
}

TEST_CASE("run_slash /compact guards an empty session")
{
    auto state = imza::test::make_test_state();

    run_slash(*state, "/compact");
    CHECK(state->session->error() == "Nothing to compact.");
    CHECK(std::ranges::none_of(
        *state->notifications->notifications(), [](const Notification& entry) {
            return entry.description.find("Compacting") == 0
                || entry.description == "Conversation compacted.";
        }));
}

TEST_CASE("run_slash /compact folds a forced summary into the session")
{
    std::string summarizer_input;
    auto state = imza::test::make_test_state(imza::test::run_immediately,
        imza::test::test_config(),
        [&](const imza::ChatRequest& request, const imza::StreamCallback& cb) {
            // The compaction request: system prompt is the compaction prompt,
            // the single user message is the transcript.
            if (request.messages.size() == 2
                && request.messages[0].content.find("Summarize")
                    != std::string::npos) {
                summarizer_input = request.messages[1].content;
                cb(imza::make_delta_event("condensed history"));
                cb(imza::make_done_event());
                return imza::Status::OK;
            }
            return imza::Status::OK;
        });
    REQUIRE(state->providers->active_selection().has_value());
    REQUIRE(
        imza::test::wait_until([&] { return state->environment->ready(); }));

    submit(*state, "first user message");
    REQUIRE(imza::test::wait_until(
        [&] { return state->session->phase() == imza::Session::Phase::IDLE; }));
    state->session->clear_error();

    run_slash(*state, "/compact");
    REQUIRE(imza::test::wait_until([&] {
        const auto items = state->session->items();
        for (const auto& item : *items) {
            if (const auto* event = std::get_if<imza::CompactionEvent>(&item)) {
                return event->status != imza::CompactionEvent::Status::RUNNING;
            }
        }
        return false;
    }));

    CHECK(summarizer_input.find("first user message") != std::string::npos);
    CHECK(state->session->error().empty());
    // build_history leads with the summary; the raw turn stays in the
    // timeline but is skipped as compacted.
    const std::string prompt
        = state->session->build_history("system", imza::ApiStandard::OPENAI)
              .empty()
        ? ""
        : [&] {
              std::string joined;
              for (const auto& m : state->session->build_history(
                       "system", imza::ApiStandard::OPENAI)) {
                  joined += m.content + "\n";
              }
              return joined;
          }();
    CHECK(prompt.find("condensed history") != std::string::npos);
    CHECK(prompt.find("first user message") == std::string::npos);
}

TEST_CASE("run_slash emits application effects")
{
    auto state     = imza::test::make_test_state();
    bool exited    = false;
    state->on_exit = [&] { exited = true; };

    run_slash(*state, "/exit");
    CHECK(exited);

    run_slash(*state, "/connect");
    const ModalPayload modal = state->session->modal();
    REQUIRE(std::holds_alternative<SettingsModal>(modal));
    CHECK(std::get<SettingsModal>(modal).tab == SettingsTabId::CONNECTIONS);

    run_slash(*state, "/missing");
    CHECK(state->session->error() == "Unknown command: /missing.");

    run_slash(*state, "/quitt");
    CHECK(state->session->error()
        == "Unknown command: /quitt. Did you mean /exit (quit)?");
}

TEST_CASE("CLI accepts MCP and skill startup allow lists")
{
    char program[]      = "imza";
    char mcp_option[]   = "--allow-mcp";
    char mcp_first[]    = "cloudflare";
    char mcp_second[]   = "github";
    char skill_option[] = "--allow-skill";
    char skill_first[]  = "review";
    char skill_second[] = "anatomy";
    char* argv[] = { program, mcp_option, mcp_first, mcp_second, skill_option,
        skill_first, skill_second };

    const CliResult result = run_cli(7, argv);

    REQUIRE(result.continue_as_interactive);
    REQUIRE(result.allowed_mcp.size() == 2);
    CHECK(result.allowed_mcp[0] == "cloudflare");
    CHECK(result.allowed_mcp[1] == "github");
    REQUIRE(result.allowed_skills.size() == 2);
    CHECK(result.allowed_skills[0] == "review");
    CHECK(result.allowed_skills[1] == "anatomy");
}

TEST_CASE("/cd changes the working directory and records a notice")
{
    const imza::test::CurrentDirectory original;
    const imza::test::TempDir target;
    auto state = imza::test::make_test_state();
    imza::test::wait_for_environment(*state);

    run_slash(*state, "/cd " + target.path.string());

    std::error_code error;
    CHECK(state->session->error().empty());
    CHECK(std::filesystem::current_path(error)
        == std::filesystem::weakly_canonical(target.path));

    const auto items = state->session->items();
    REQUIRE(items->size() == 1);
    const auto* notice = std::get_if<imza::Notice>(&items->front());
    REQUIRE(notice != nullptr);
    CHECK(notice->text.find("Working directory changed") != std::string::npos);

    const auto history
        = state->session->build_history("system", imza::ApiStandard::OPENAI);
    REQUIRE(history.size() == 2);
    CHECK(history[1].content.find("<notice>") != std::string::npos);
    CHECK(history[1].content.find(target.path.filename().string())
        != std::string::npos);
}

TEST_CASE("/cd clears grants and loaded skills")
{
    const imza::test::CurrentDirectory original;
    const imza::test::TempDir target;
    const imza::test::TempDir granted;
    auto state = imza::test::make_test_state();
    imza::test::wait_for_environment(*state);

    REQUIRE(
        state->permissions->install({ imza::ExternalGrant { granted.path } }));
    state->session->record_skill_load(granted.file("SKILL.md"), "body");
    REQUIRE(state->permissions->snapshot()->size() == 1);
    REQUIRE(state->session->loaded_skill_directories().size() == 1);

    run_slash(*state, "/cd " + target.path.string());

    CHECK(state->session->error().empty());
    CHECK(state->permissions->snapshot()->empty());
    CHECK(state->session->loaded_skill_directories().empty());
}

TEST_CASE("/cd rejects an empty argument and a missing directory")
{
    const imza::test::CurrentDirectory original;
    auto state = imza::test::make_test_state();
    imza::test::wait_for_environment(*state);

    run_slash(*state, "/cd");
    CHECK(state->session->error() == "Usage: /cd <directory>");

    run_slash(*state, "/cd /definitely/not/a/directory/here");
    CHECK(state->session->error().find("Not a directory") != std::string::npos);
    CHECK_FALSE(state->session->has_items());
    std::error_code error;
    CHECK(std::filesystem::current_path(error) == original.original);
}

TEST_CASE("/cd during a turn waits in the queue")
{
    const imza::test::CurrentDirectory original;
    const imza::test::TempDir target;
    auto state = imza::test::make_test_state();
    imza::test::wait_for_environment(*state);

    state->session->set_phase(imza::Session::Phase::STREAMING);
    run_slash(*state, "/cd " + target.path.string());

    CHECK(state->session->error().empty());
    REQUIRE(state->session->queued()->size() == 1);
    CHECK(state->session->queued()->front().text
        == "/cd " + target.path.string());
    std::error_code error;
    CHECK(std::filesystem::current_path(error) == original.original);

    state->session->set_phase(imza::Session::Phase::IDLE);
    imza::drain_queued(*state);
    CHECK(state->session->error().empty());
    CHECK(std::filesystem::current_path(error)
        == std::filesystem::weakly_canonical(target.path));
    CHECK(state->session->queued()->empty());
    const auto items = state->session->items();
    REQUIRE(items->size() == 1);
    CHECK(std::holds_alternative<imza::Notice>(items->front()));
}

TEST_CASE("/auto toggles the shared approval-skipping switch")
{
    auto state = imza::test::make_test_state();
    REQUIRE_FALSE(state->permissions->skip_permissions());

    run_slash(*state, "/auto on");
    CHECK(state->permissions->skip_permissions());
    CHECK(state->session->error().empty());

    run_slash(*state, "/auto off");
    CHECK_FALSE(state->permissions->skip_permissions());
    CHECK(state->session->error().empty());

    run_slash(*state, "/auto");
    CHECK(state->permissions->skip_permissions());
}

TEST_CASE("/auto rejects unknown arguments without flipping")
{
    auto state = imza::test::make_test_state();

    run_slash(*state, "/auto maybe");
    CHECK_FALSE(state->permissions->skip_permissions());
    CHECK(state->session->error().find("Usage") != std::string::npos);

    run_slash(*state, "/auto ON");
    CHECK(state->permissions->skip_permissions());
}

TEST_CASE("/variant sets the reasoning effort from its argument")
{
    auto state = imza::test::make_test_state();

    run_slash(*state, "/variant high");
    CHECK(state->providers->status().reasoning_effort == "high");
    CHECK(state->session->error().empty());
    CHECK(std::holds_alternative<std::monostate>(state->session->modal()));

    run_slash(*state, "/variant off");
    CHECK(state->providers->status().reasoning_effort == "off");
}

TEST_CASE("/variant is off until an effort is picked")
{
    auto state = imza::test::make_test_state();
    CHECK(state->providers->status().reasoning_effort == "off");
}

TEST_CASE("/variant rejects a missing or unknown effort")
{
    auto state               = imza::test::make_test_state();
    const std::string before = state->providers->status().reasoning_effort;

    run_slash(*state, "/variant");
    CHECK(state->providers->status().reasoning_effort == before);
    CHECK(state->session->error().find("Usage") != std::string::npos);

    run_slash(*state, "/variant bogus");
    CHECK(state->providers->status().reasoning_effort == before);
    CHECK(state->session->error().find("Usage") != std::string::npos);
    CHECK(std::holds_alternative<std::monostate>(state->session->modal()));
}

TEST_CASE("/permissions opens the grants modal, not the /auto toggle")
{
    const SlashCommand* command = find_command("/permissions");
    REQUIRE(command != nullptr);
    CHECK(command->action == SlashCommand::Action::PERMISSIONS);
    CHECK_FALSE(command->takes_argument);

    auto state = imza::test::make_test_state();
    run_slash(*state, "/permissions");
    REQUIRE(std::holds_alternative<SettingsModal>(state->session->modal()));
    CHECK(std::get<SettingsModal>(state->session->modal()).tab
        == SettingsTabId::PERMISSIONS);
    CHECK_FALSE(state->permissions->skip_permissions());
    CHECK(state->session->error().empty());
}

TEST_CASE("each settings command opens Settings on its own tab")
{
    struct Case {
        const char* command;
        SettingsTabId tab;
    };
    const Case cases[] = {
        { "/preferences", SettingsTabId::PREFERENCES },
        { "/prefs", SettingsTabId::PREFERENCES },
        { "/settings", SettingsTabId::PREFERENCES },
        { "/permissions", SettingsTabId::PERMISSIONS },
        { "/connect", SettingsTabId::CONNECTIONS },
        { "/mcp", SettingsTabId::MCP },
        { "/skills", SettingsTabId::SKILLS },
        { "/subagents", SettingsTabId::SUBAGENTS },
        { "/agents", SettingsTabId::SUBAGENTS },
    };
    auto state = imza::test::make_test_state();
    for (const Case& c : cases) {
        resolve_modal(*state, std::monostate { });
        run_slash(*state, c.command);
        REQUIRE_MESSAGE(
            std::holds_alternative<SettingsModal>(state->session->modal()),
            c.command);
        CHECK_MESSAGE(
            std::get<SettingsModal>(state->session->modal()).tab == c.tab,
            c.command);
    }
    CHECK(state->session->error().empty());
}

} // namespace imza
