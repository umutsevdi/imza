#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <variant>
#include <vector>

#include <doctest/doctest.h>
#include <ftxui/component/event.hpp>
#include <ftxui/screen/screen.hpp>

#include "app/application_state.h"
#include "app/flows.h"
#include "common/util.h"
#include "conversation/persistence.h"
#include "conversation/session.h"
#include "conversation/session_store.h"
#include "test_fs.h"
#include "test_helpers.h"
#include "test_state.h"

#include <functional>

namespace {

using DataHome = imza::test::IsolatedDataHome;
using imza::test::CurrentDirectory;

} // namespace

TEST_CASE("settings Permissions tab adds a grant from the keyboard")
{
    imza::test::IsolatedDataHome home;
    imza::test::AgentEnv env;
    imza::enqueue_user_modal(
        *env.state, imza::SettingsModal::on(imza::SettingsTabId::PERMISSIONS));
    REQUIRE(env.pump.wait_for([&] {
        return std::holds_alternative<imza::SettingsModal>(
            env.session->modal());
    }));

    ftxui::Component modal = imza::make_modal(env.state);
    // With no rows, the add form owns the input, so the terminal cursor is
    // visible without an arrow press.
    modal->Render();
    ftxui::Screen screen = ftxui::Screen::Create(
        ftxui::Dimension::Fixed(80), ftxui::Dimension::Fixed(30));
    ftxui::Render(screen, modal->Render());
    CHECK(screen.cursor().shape != ftxui::Screen::Cursor::Shape::Hidden);

    // A missing directory is refused inline without writing the config.
    REQUIRE(modal->OnEvent(ftxui::Event::Character("d")));
    REQUIRE(modal->OnEvent(ftxui::Event::Return));
    modal->Render();
    const std::string refused = imza::test::without_ansi(
        imza::test::to_text(modal->Render(), 80, 30));
    CHECK(refused.find("Not a directory") != std::string::npos);
    CHECK(env.state->config->snapshot()->allow.directories.empty());

    // ArrowDown past the directory add form enters the command list,
    // which accepts a grantable command and installs it live.
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowDown));
    REQUIRE(modal->OnEvent(ftxui::Event::Character("r")));
    REQUIRE(modal->OnEvent(ftxui::Event::Character("g")));
    REQUIRE(modal->OnEvent(ftxui::Event::Return));
    REQUIRE(env.pump.wait_for([&] {
        return imza::grants_cover(env.state->permissions->snapshot(),
            imza::ShellCommandGrant { "rg" });
    }));
    imza::close_modal(*env.state);
}

TEST_CASE("submit rewrites /skill-name prompts to skill mentions")
{
    imza::test::TempDir bundled_root;
    imza::test::write_file(bundled_root.path / "demo-skill" / "SKILL.md",
        "---\ndescription: demo\n---\n\nBody.\n");
    const imza::test::ScopedEnv bundled(
        "IMZA_BUNDLED_SKILLS", bundled_root.path.string());

    DataHome home;
    auto state = imza::test::make_test_state(
        imza::test::run_immediately, imza::test::test_config());
    imza::test::wait_for_environment(*state);

    imza::submit(*state, "/demo-skill do things");
    // The rewrite loads the skill instead of failing slash dispatch; the
    // turn itself may fail later on the missing stream.
    CHECK(state->session->error().find("Unknown command") == std::string::npos);
    CHECK_FALSE(state->session->loaded_skill_directories().empty());

    imza::submit(*state, "/definitely-not-a-command");
    CHECK(state->session->error().find("Unknown command") != std::string::npos);
}

TEST_CASE("Settings Skills tab marks bundled skills and skips their policies")
{
    // The bundled root must exist before the environment scan runs.
    imza::test::TempDir bundled_root;
    imza::test::write_file(bundled_root.path / "imza-docs" / "SKILL.md",
        "---\ndescription: bundled manual\n---\n\nDocs body.\n");
    const imza::test::ScopedEnv bundled(
        "IMZA_BUNDLED_SKILLS", bundled_root.path.string());

    DataHome home;
    auto state = imza::test::make_test_state();
    imza::test::wait_for_environment(*state);

    const std::vector<imza::SkillsEntry> entries = imza::skills_entries(*state);
    bool saw_bundled                             = false;
    for (const auto& entry : entries) {
        if (entry.name == "imza-docs") {
            saw_bundled = true;
            REQUIRE(entry.bundled);
            CHECK(entry.policy == imza::SkillPolicy::ALLOW);
        } else {
            CHECK_FALSE(entry.bundled);
        }
    }
    REQUIRE(saw_bundled);

    // Simulating the tab's persist: bundled entries are excluded, and a
    // deny policy set for another skill never lands on the bundled one.
    imza::SkillPolicyChanges changes;
    for (const auto& entry : entries) {
        if (!entry.bundled) {
            changes.entries.push_back(
                { entry.name, entry.project_root, entry.policy });
        }
    }
    CHECK(state->config->update([&changes](imza::Config& config) {
        imza::apply_skill_policies(config, changes);
        return true;
    }) != imza::ConfigUpdateResult::FAILURE);
    const imza::Config config = state->providers->config();
    CHECK(config.global_skills.find("imza-docs") == config.global_skills.end());
}

TEST_CASE("CLI session list aligns columns without terminal tabs")
{
    const std::vector<imza::SavedSession> sessions {
        { "1789291986542-c06df75e.json", "Long title", "2026-09-13 12:33:06" },
        { "short.json", "Other title", "2026-09-13 12:25:53" },
    };

    const std::string listed = imza::format_session_list(sessions);
    CHECK(listed.find('\t') == std::string::npos);
    const std::vector<std::string> lines = imza::split_lines(listed);
    REQUIRE(lines.size() == 3);
    // Every row puts the title at the same column, past the id and date.
    const std::size_t title_at = lines.front().find("TITLE");
    REQUIRE(title_at != std::string::npos);
    CHECK(lines[1].find("Long title") == title_at);
    CHECK(lines[2].find("Other title") == title_at);
    // A short id still leaves the saved column aligned.
    CHECK(lines[1].find("2026-09-13 12:33:06")
        == lines[2].find("2026-09-13 12:25:53"));
}
TEST_CASE("CLI opens and removes saved sessions by ID")
{
    DataHome home;
    imza::Session source;
    source.begin_send("remember this");
    REQUIRE(imza::save_session(source) == imza::Status::OK);
    const auto saved = imza::saved_sessions();
    REQUIRE(saved.size() == 1);
    std::string id = saved.front().path.stem().string();

    char program[]    = "imza";
    char directory[]  = ".";
    char session[]    = "--session";
    char* open_argv[] = { program, directory, session, id.data() };
    const imza::CliResult open_result = imza::run_cli(4, open_argv);

    CHECK(open_result.continue_as_interactive);
    CHECK(open_result.exit_code == 0);
    REQUIRE(open_result.working_directory.has_value());
    CHECK(*open_result.working_directory == std::filesystem::path("."));
    REQUIRE(open_result.session_path.has_value());
    CHECK(*open_result.session_path == saved.front().path);

    char ask[]                 = "--ask";
    char query[]               = "continue";
    char* one_shot_argv[]      = { program, ask, query, session, id.data() };
    const auto one_shot_result = imza::run_cli(5, one_shot_argv);

    REQUIRE(one_shot_result.one_shot.has_value());
    CHECK(one_shot_result.one_shot->mode == imza::OneShotRequest::Mode::ASK);
    CHECK(one_shot_result.session_path == saved.front().path);

    char remove[]       = "rm";
    char* remove_argv[] = { program, session, remove, id.data() };
    const imza::CliResult remove_result = imza::run_cli(4, remove_argv);

    CHECK_FALSE(remove_result.continue_as_interactive);
    CHECK(remove_result.exit_code == 0);
    CHECK(imza::saved_sessions().empty());
}

TEST_CASE("switch_session locks the target and reports foreign locks")
{
    DataHome home;
    CurrentDirectory directory;
    auto state = imza::test::make_test_state();
    state->session->set_title("Current");
    state->session->begin_send("hello");
    state->session->append_assistant("model", "off");
    state->session->apply(imza::make_delta_event("world"), { });
    state->session->finish_session("");
    REQUIRE(imza::save_session(*state->session) == imza::Status::OK);
    const std::string current_stem = state->session->session_id();

    imza::Session target;
    target.set_title("Target");
    target.begin_send("hola");
    REQUIRE(imza::save_session(target) == imza::Status::OK);
    const auto sessions = imza::saved_sessions();
    REQUIRE(sessions.size() == 2);
    const auto target_path = std::find_if(
        sessions.begin(), sessions.end(), [&](const auto& entry) {
            return entry.title == "Target";
        })->path;

    imza::test::ForeignLock foreign(target_path);

    imza::switch_session(*state, target_path);
    CHECK(state->session->title() == "Current");
    CHECK(
        state->session->error() == "Session is open in another imza process.");
    CHECK(state->session->session_id() == current_stem);
    CHECK(imza::saved_sessions().size() == 2);

    foreign.release();
    imza::switch_session(*state, target_path);
    CHECK(state->session->title() == "Target");
    CHECK(state->session->error().empty());
    CHECK(state->session->session_id() == target_path.stem().string());

    state->session->begin_send("grew the target in place");
    REQUIRE(imza::save_session(*state->session) == imza::Status::OK);
    CHECK(imza::saved_sessions().size() == 2);
}
TEST_CASE("new session clears every conversation-scoped surface")
{
    imza::test::IsolatedDataHome home;
    auto state = imza::test::make_test_state();
    imza::test::wait_for_environment(*state);

    const imza::test::TempDir scratch;
    const std::filesystem::path skill_path = scratch.file("SKILL.md");
    imza::test::write_file(skill_path, "instructions");
    state->session->record_skill_load(skill_path, "body");
    state->session->set_pending_skill_turn(
        imza::PendingSkillTurn { "text", { }, { }, 0 });
    state->session->queue.enqueue(
        imza::ViewerModal { .title = "t", .content = "c" },
        imza::ModalOrigin::USER);
    REQUIRE(
        state->permissions->install({ imza::ExternalGrant { scratch.path } }));

    imza::run_slash(*state, "/new");

    CHECK(state->session->loaded_skill_directories().empty());
    CHECK_FALSE(state->session->pending_skill_turn().has_value());
    CHECK(state->session->queue.size() == 0);
    CHECK(state->permissions->snapshot()->empty());
    CHECK(state->session->has_items() == false);
}

namespace {

const char* review_diff()
{
    return "diff --git a/file.cpp b/file.cpp\n"
           "--- a/file.cpp\n+++ b/file.cpp\n@@ -1,1 +1,2 @@\n same\n+added\n";
}

std::string findings_reply()
{
    return "{\"findings\":[{\"file\":\"file.cpp\",\"side\":\"new\","
           "\"line\":2,\"severity\":\"P1\",\"body\":\"oops\"}]}";
}

std::string toast_text(const imza::ApplicationState& state)
{
    std::string text;
    for (const imza::Notification& entry :
        *state.notifications->notifications()) {
        if (!text.empty()) {
            text += "\n";
        }
        text += entry.description;
    }
    return text;
}

} // namespace

TEST_CASE("a finished review pass alerts and toasts the attended root")
{
    auto pump  = std::make_shared<imza::test::PostPump>();
    auto state = imza::test::make_test_state(
        [pump](std::function<void()> task) { pump->fn()(std::move(task)); },
        imza::test::review_pass_config(),
        [](const imza::ChatRequest&, const imza::StreamCallback& cb) {
            cb(imza::make_delta_event(findings_reply()));
            cb(imza::make_done_event());
            return imza::Status::OK;
        });
    imza::test::wait_for_environment(*state);
    state->review->set_result(imza::parse_git_diff(review_diff()));
    std::vector<std::string> alerts;
    auto alerts_subscription = state->notifications->subscribe_to_alert(
        [&alerts](const std::string& message) { alerts.push_back(message); });

    std::string error;
    (void)imza::run_review_pass(*state,
        imza::ReviewPassRequest { .pass = imza::ReviewPass::FINDINGS,
            .prompt                     = "review this",
            .label                      = "AI review",
            .complete =
                [state](std::string output) {
                    const imza::ReviewSubsystem::Snapshot current
                        = state->review->snapshot();
                    if (!current.review) {
                        return std::string { };
                    }
                    imza::AiReviewParseResult parsed
                        = imza::parse_ai_review_response(
                            output, *current.review);
                    if (auto* parse_error = std::get_if<std::string>(&parsed)) {
                        return std::move(*parse_error);
                    }
                    std::vector<imza::ReviewCommentDraft> drafts = std::move(
                        std::get<std::vector<imza::ReviewCommentDraft>>(
                            parsed));
                    const std::size_t count = drafts.size();
                    state->review->add_comments(std::move(drafts));
                    if (state->notifications) {
                        state->notifications->publish(false,
                            count == 1 ? "AI review found 1 finding."
                                       : "AI review found "
                                    + std::to_string(count) + " findings.");
                    }
                    return std::string { };
                } },
        error);
    CHECK(error.empty());
    REQUIRE(pump->wait_for([&] { return alerts.size() == 1; }));
    CHECK(alerts.front() == "AI review finished");
    CHECK(toast_text(*state) == "AI review found 1 finding.");
    CHECK(state->session->error().empty());

    imza::run_handoff(*state);
    REQUIRE(pump->wait_for([&] { return alerts.size() == 2; }));
    CHECK(alerts.back() == "Handoff report ready");
    REQUIRE(pump->wait_for(
        [&] { return !state->session->snapshot().documents->empty(); }));
    CHECK(
        toast_text(*state).find("Handoff report saved.") != std::string::npos);
}

TEST_CASE("a cancelled review pass stays silent")
{
    auto pump  = std::make_shared<imza::test::PostPump>();
    auto state = imza::test::make_test_state(
        [pump](std::function<void()> task) { pump->fn()(std::move(task)); },
        imza::test::review_pass_config(),
        [](const imza::ChatRequest&, const imza::StreamCallback& cb) {
            cb(imza::make_delta_event(findings_reply()));
            return imza::Status::CANCELLED;
        });
    imza::test::wait_for_environment(*state);
    state->review->set_result(imza::parse_git_diff(review_diff()));
    std::vector<std::string> alerts;
    auto alerts_subscription = state->notifications->subscribe_to_alert(
        [&alerts](const std::string& message) { alerts.push_back(message); });

    std::string error;
    (void)imza::run_review_pass(*state,
        imza::ReviewPassRequest { .pass = imza::ReviewPass::FINDINGS,
            .prompt                     = "review this",
            .label                      = "AI review",
            .complete
            = [](std::string) -> std::string { return std::string { }; },
            .retry = false },
        error);

    REQUIRE(pump->wait_for([&] {
        return !state->review->snapshot().findings.task_id.has_value();
    }));
    CHECK(alerts.empty());
    CHECK(state->session->error().empty());
    CHECK(toast_text(*state).empty());
}

TEST_CASE("workflow phase navigation")
{
    using imza::Session;
    using imza::WorkflowPhase;

    CHECK(imza::next_workflow_phase(WorkflowPhase::PLAN, true)
        == WorkflowPhase::BUILD);
    CHECK(imza::next_workflow_phase(WorkflowPhase::BUILD, true)
        == WorkflowPhase::REVIEW);
    CHECK(imza::next_workflow_phase(WorkflowPhase::REVIEW, true)
        == WorkflowPhase::PLAN);
    CHECK(imza::previous_workflow_phase(WorkflowPhase::PLAN, true)
        == WorkflowPhase::REVIEW);
    CHECK(imza::previous_workflow_phase(WorkflowPhase::REVIEW, true)
        == WorkflowPhase::BUILD);
    CHECK(imza::previous_workflow_phase(WorkflowPhase::BUILD, true)
        == WorkflowPhase::PLAN);

    CHECK(imza::next_workflow_phase(WorkflowPhase::PLAN, false)
        == WorkflowPhase::BUILD);
    CHECK(imza::next_workflow_phase(WorkflowPhase::BUILD, false)
        == WorkflowPhase::PLAN);
    CHECK(imza::previous_workflow_phase(WorkflowPhase::PLAN, false)
        == WorkflowPhase::BUILD);
    CHECK(imza::previous_workflow_phase(WorkflowPhase::BUILD, false)
        == WorkflowPhase::PLAN);

    CHECK(imza::workflow_mode(WorkflowPhase::PLAN) == Session::Mode::PLAN);
    CHECK(imza::workflow_mode(WorkflowPhase::BUILD) == Session::Mode::BUILD);
    CHECK_FALSE(imza::workflow_mode(WorkflowPhase::REVIEW).has_value());
}

TEST_CASE("settings Preferences tab saves from the keyboard")
{
    imza::test::IsolatedDataHome home;
    imza::test::AgentEnv env;
    imza::enqueue_user_modal(
        *env.state, imza::SettingsModal::on(imza::SettingsTabId::PREFERENCES));
    REQUIRE(env.pump.wait_for([&] {
        return std::holds_alternative<imza::SettingsModal>(
            env.session->modal());
    }));

    ftxui::Component modal = imza::make_modal(env.state);
    modal->Render();
    std::string shown = imza::test::without_ansi(
        imza::test::to_text(modal->Render(), 100, 40));
    CHECK(shown.find("Update checks") != std::string::npos);
    CHECK(shown.find("Keep sessions") != std::string::npos);
    CHECK(shown.find("Web access") != std::string::npos);
    CHECK(shown.find("Sidebar") != std::string::npos);
    CHECK(shown.find("Start in") != std::string::npos);
    CHECK(shown.find("Instruction files") != std::string::npos);

    // Retention -> "Forever"; activating it writes config.json.
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowDown));
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowRight));
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowRight));
    REQUIRE(modal->OnEvent(ftxui::Event::Return));
    CHECK(env.state->config->snapshot()->preferences.trim_frequency
        == imza::Preferences::TrimFrequency::NEVER);
    imza::Config persisted;
    REQUIRE(
        imza::load_config(imza::config_path(), persisted) == imza::Status::OK);
    CHECK(persisted.preferences.trim_frequency
        == imza::Preferences::TrimFrequency::NEVER);

    // Web access -> Off (No Protection | Relaxed | Strict | Off).
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowDown));
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowRight));
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowRight));
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowRight));
    REQUIRE(modal->OnEvent(ftxui::Event::Return));
    CHECK(env.state->config->snapshot()->capabilities.web
        == imza::WebAccessMode::OFF);

    // Sidebar -> Off; activating it writes config.json.
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowDown));
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowRight));
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowRight));
    REQUIRE(modal->OnEvent(ftxui::Event::Return));
    CHECK(env.state->config->snapshot()->preferences.sidebar
        == imza::Preferences::Sidebar::OFF);
    REQUIRE(
        imza::load_config(imza::config_path(), persisted) == imza::Status::OK);
    CHECK(persisted.preferences.sidebar == imza::Preferences::Sidebar::OFF);

    // Start in -> Build (Plan | Build | Review); activating it writes config.json.
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowDown));
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowRight));
    REQUIRE(modal->OnEvent(ftxui::Event::Return));
    CHECK(env.state->config->snapshot()->preferences.start_mode
        == imza::Preferences::StartMode::BUILD);
    REQUIRE(
        imza::load_config(imza::config_path(), persisted) == imza::Status::OK);
    CHECK(persisted.preferences.start_mode
        == imza::Preferences::StartMode::BUILD);

    // /new honors the saved start_mode preference.
    imza::close_modal(*env.state);
    imza::run_slash(*env.state, "/new");
    CHECK(env.state->session->mode() == imza::Session::Mode::BUILD);
    imza::enqueue_user_modal(
        *env.state, imza::SettingsModal::on(imza::SettingsTabId::PREFERENCES));
    REQUIRE(env.pump.wait_for([&] {
        return std::holds_alternative<imza::SettingsModal>(
            env.session->modal());
    }));
    modal->Render();

    // Tab moves to the Permissions tab without disturbing the saved value.
    REQUIRE(modal->OnEvent(ftxui::Event::Tab));
    modal->Render();
    CHECK(
        imza::test::without_ansi(imza::test::to_text(modal->Render(), 100, 40))
            .find("Allow Directory")
        != std::string::npos);
    CHECK(env.state->config->snapshot()->preferences.trim_frequency
        == imza::Preferences::TrimFrequency::NEVER);
    imza::close_modal(*env.state);
}

TEST_CASE("make_application_state honors preferences.start_mode")
{
    imza::test::IsolatedDataHome home;
    imza::Config build_cfg;
    build_cfg.preferences.start_mode = imza::Preferences::StartMode::BUILD;
    auto build_state = imza::make_application_state(
        imza::PostFn { }, std::move(build_cfg), imza::StreamFn { });
    CHECK(build_state->start_mode == imza::Preferences::StartMode::BUILD);
    CHECK(build_state->session->mode() == imza::Session::Mode::BUILD);

    imza::Config review_cfg;
    review_cfg.preferences.start_mode = imza::Preferences::StartMode::REVIEW;
    auto review_state = imza::make_application_state(
        imza::PostFn { }, std::move(review_cfg), imza::StreamFn { });
    CHECK(review_state->start_mode == imza::Preferences::StartMode::REVIEW);
    CHECK(review_state->session->mode() == imza::Session::Mode::PLAN);
}

TEST_CASE("settings modal cycles all six tabs and wraps")
{
    imza::test::IsolatedDataHome home;
    imza::test::AgentEnv env;
    imza::enqueue_user_modal(
        *env.state, imza::SettingsModal::on(imza::SettingsTabId::PREFERENCES));
    REQUIRE(env.pump.wait_for([&] {
        return std::holds_alternative<imza::SettingsModal>(
            env.session->modal());
    }));

    ftxui::Component modal = imza::make_modal(env.state);
    auto shown             = [&] {
        return imza::test::without_ansi(
            imza::test::to_text(modal->Render(), 100, 40));
    };
    auto tab = [&] {
        return std::get<imza::SettingsModal>(env.session->modal()).tab;
    };
    auto tab_is_bold = [&](const std::string& label) {
        ftxui::Screen screen = ftxui::Screen::Create(
            ftxui::Dimension::Fixed(100), ftxui::Dimension::Fixed(40));
        ftxui::Render(screen, modal->Render());
        for (int y = 0; y < 40; ++y) {
            std::string line;
            for (int x = 0; x < 100; ++x) {
                line += screen.PixelAt(x, y).character;
            }
            const std::size_t at = line.find(label);
            if (at != std::string::npos) {
                return screen.PixelAt(static_cast<int>(at), y).bold;
            }
        }
        return false;
    };

    modal->Render();
    CHECK(shown().find("Settings") != std::string::npos);
    CHECK(shown().find("Update checks") != std::string::npos);
    CHECK(tab() == imza::SettingsTabId::PREFERENCES);
    CHECK(tab_is_bold("Preferences"));

    struct TabCase {
        const char* marker;
        const char* label;
        imza::SettingsTabId id;
    };
    const std::vector<TabCase> order {
        { "Allow Directory", "Permissions", imza::SettingsTabId::PERMISSIONS },
        { "Add Provider", "Connections", imza::SettingsTabId::CONNECTIONS },
        { "Add Server", "MCP", imza::SettingsTabId::MCP },
        { "search skills.sh", "Skills", imza::SettingsTabId::SKILLS },
        { "Builder Subagent", "Subagents", imza::SettingsTabId::SUBAGENTS },
        { "Update checks", "Preferences", imza::SettingsTabId::PREFERENCES },
    };
    for (const auto& [marker, label, expected] : order) {
        REQUIRE(modal->OnEvent(ftxui::Event::Tab));
        CHECK_MESSAGE(shown().find(marker) != std::string::npos, marker);
        CHECK(tab() == expected);
        CHECK_MESSAGE(tab_is_bold(label), label);
    }

    // Shift+Tab wraps backwards from Preferences to Subagents.
    REQUIRE(modal->OnEvent(ftxui::Event::TabReverse));
    CHECK(shown().find("Builder Subagent") != std::string::npos);
    CHECK(tab() == imza::SettingsTabId::SUBAGENTS);
    CHECK(tab_is_bold("Subagents"));
    imza::close_modal(*env.state);
}

TEST_CASE("settings Subagents tab steps the limit and changes a variant")
{
    imza::test::IsolatedDataHome home;
    imza::test::AgentEnv env;
    imza::enqueue_user_modal(
        *env.state, imza::SettingsModal::on(imza::SettingsTabId::SUBAGENTS));
    REQUIRE(env.pump.wait_for([&] {
        return std::holds_alternative<imza::SettingsModal>(
            env.session->modal());
    }));

    ftxui::Component modal = imza::make_modal(env.state);
    modal->Render();
    const std::string shown = imza::test::without_ansi(
        imza::test::to_text(modal->Render(), 100, 40));
    CHECK(shown.find("Builder Subagent") != std::string::npos);
    CHECK(shown.find("Basic Subagent") != std::string::npos);

    // Focus starts on the limit's "-".
    const int start = env.state->config->snapshot()->capabilities.subagents;
    REQUIRE(modal->OnEvent(ftxui::Event::Return));
    CHECK(env.state->config->snapshot()->capabilities.subagents == start - 1);
    // Down to Builder; Left lowers its variant from medium to low.
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowDown));
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowLeft));
    const auto config = env.state->config->snapshot();
    CHECK(config->subagents.at(imza::SubagentRole::BUILDER).variant == "low");
    imza::close_modal(*env.state);
}

TEST_CASE("settings Preferences tab adds and removes an instruction file")
{
    imza::test::IsolatedDataHome home;
    imza::test::CurrentDirectory directory;
    const imza::test::TempDir root;
    REQUIRE(std::filesystem::create_directories(root.path / ".git"));
    imza::test::write_file(root.path / "style.md", "house rules");
    std::error_code ec;
    std::filesystem::current_path(root.path, ec);
    REQUIRE_FALSE(ec);

    imza::test::AgentEnv env;
    imza::enqueue_user_modal(
        *env.state, imza::SettingsModal::on(imza::SettingsTabId::PREFERENCES));
    REQUIRE(env.pump.wait_for([&] {
        return std::holds_alternative<imza::SettingsModal>(
            env.session->modal());
    }));

    ftxui::Component modal = imza::make_modal(env.state);
    auto shown             = [&] {
        modal->Render();
        return imza::test::without_ansi(
            imza::test::to_text(modal->Render(), 100, 40));
    };
    auto listed = [&] { return env.state->config->snapshot()->instructions; };

    // Down past the five preference rows lands in the add form.
    for (int i = 0; i < 5; ++i) {
        REQUIRE(modal->OnEvent(ftxui::Event::ArrowDown));
    }
    imza::test::type(modal, "style.md");
    REQUIRE(modal->OnEvent(ftxui::Event::Return));
    REQUIRE(listed() == std::vector<std::string> { "style.md" });
    CHECK(shown().find("✓ style.md") != std::string::npos);
    imza::Config persisted;
    REQUIRE(
        imza::load_config(imza::config_path(), persisted) == imza::Status::OK);
    CHECK(persisted.instructions == listed());

    // A duplicate is refused; a missing file is flagged but saved.
    imza::test::type(modal, "style.md");
    REQUIRE(modal->OnEvent(ftxui::Event::Return));
    CHECK(shown().find("Already listed.") != std::string::npos);
    for (int i = 0; i < 8; ++i) {
        REQUIRE(modal->OnEvent(ftxui::Event::Backspace));
    }
    imza::test::type(modal, "nope.md");
    REQUIRE(modal->OnEvent(ftxui::Event::Return));
    REQUIRE(listed().size() == 2);
    CHECK(shown().find("✗ nope.md") != std::string::npos);

    // Up into the list, then remove the flagged file.
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowUp));
    REQUIRE(modal->OnEvent(ftxui::Event::Delete));
    REQUIRE(modal->OnEvent(ftxui::Event::Character('y')));
    REQUIRE(listed() == std::vector<std::string> { "style.md" });
    imza::close_modal(*env.state);
}

TEST_CASE("settings skills tab keeps its search text across a tab switch")
{
    imza::test::IsolatedDataHome home;
    imza::test::AgentEnv env;
    imza::enqueue_user_modal(
        *env.state, imza::SettingsModal::on(imza::SettingsTabId::SKILLS));
    REQUIRE(env.pump.wait_for([&] {
        return std::holds_alternative<imza::SettingsModal>(
            env.session->modal());
    }));

    ftxui::Component modal = imza::make_modal(env.state);
    modal->Render();
    imza::test::type(modal, "zqx");
    CHECK(imza::test::to_text(modal->Render(), 100, 40).find("zqx")
        != std::string::npos);

    // Away to Subagents and back: the draft query is still in the box.
    REQUIRE(modal->OnEvent(ftxui::Event::Tab));
    modal->Render();
    CHECK(imza::test::to_text(modal->Render(), 100, 40).find("Builder Subagent")
        != std::string::npos);
    REQUIRE(modal->OnEvent(ftxui::Event::TabReverse));
    CHECK(imza::test::to_text(modal->Render(), 100, 40).find("zqx")
        != std::string::npos);
    imza::close_modal(*env.state);
}

TEST_CASE("settings escape backs out of a skills policy list before closing")
{
    imza::test::IsolatedDataHome home;
    imza::test::IsolatedConfigHome config_home;
    config_home.add_skill("demo", "Demo skill");
    imza::test::AgentEnv env;
    imza::enqueue_user_modal(
        *env.state, imza::SettingsModal::on(imza::SettingsTabId::SKILLS));
    REQUIRE(env.pump.wait_for([&] {
        return std::holds_alternative<imza::SettingsModal>(
            env.session->modal());
    }));

    ftxui::Component modal = imza::make_modal(env.state);
    modal->Render();
    // Enter opens the focused row's policy chip; the list is now open.
    REQUIRE(modal->OnEvent(ftxui::Event::Return));
    CHECK(imza::test::to_text(modal->Render(), 100, 40).find("Deny")
        != std::string::npos);

    // First Escape closes the list, the modal stays up.
    REQUIRE(modal->OnEvent(ftxui::Event::Escape));
    CHECK(std::holds_alternative<imza::SettingsModal>(env.session->modal()));
    CHECK(imza::test::to_text(modal->Render(), 100, 40).find("Deny")
        == std::string::npos);

    // Second Escape with nothing open closes the modal.
    REQUIRE(modal->OnEvent(ftxui::Event::Escape));
    CHECK_FALSE(
        std::holds_alternative<imza::SettingsModal>(env.session->modal()));
}

TEST_CASE("/model opens the standalone model picker")
{
    imza::test::IsolatedDataHome home;
    imza::test::AgentEnv env;
    imza::run_slash(*env.state, "/model");
    CHECK(std::holds_alternative<imza::ModelPickerModal>(env.session->modal()));
    imza::close_modal(*env.state);
}

TEST_CASE("permissions arrows cross between the two lists in both directions")
{
    imza::test::IsolatedDataHome home;
    imza::test::AgentEnv env;
    imza::test::TempDir shared;
    std::string ignored;
    REQUIRE(
        imza::allow_add_directory(*env.state, shared.path.string(), ignored));
    REQUIRE(imza::allow_add_command(*env.state, "rg", ignored));
    imza::enqueue_user_modal(
        *env.state, imza::SettingsModal::on(imza::SettingsTabId::PERMISSIONS));
    REQUIRE(env.pump.wait_for([&] {
        return std::holds_alternative<imza::SettingsModal>(
            env.session->modal());
    }));

    ftxui::Component modal = imza::make_modal(env.state);
    modal->Render();
    auto down   = [&] { REQUIRE(modal->OnEvent(ftxui::Event::ArrowDown)); };
    auto up     = [&] { REQUIRE(modal->OnEvent(ftxui::Event::ArrowUp)); };
    auto submit = [&](std::string key) {
        REQUIRE(modal->OnEvent(ftxui::Event::Character(key)));
        REQUIRE(modal->OnEvent(ftxui::Event::Return));
        modal->Render();
    };
    auto has_command = [&](const std::string& program) {
        const auto snapshot = env.state->config->snapshot();
        return std::any_of(snapshot->allow.commands.begin(),
            snapshot->allow.commands.end(),
            [&](const imza::ShellCommandGrant& grant) {
                return grant.program == program;
            });
    };

    // Directory row -> directory add form -> command row -> command form.
    down();
    down();
    down();
    submit("z");
    CHECK(has_command("z"));

    // The new command is selected; two ups cross the command rows and land
    // in the directory add form.
    up();
    up();
    const std::size_t directories
        = env.state->config->snapshot()->allow.directories.size();
    submit("y");
    const auto snapshot = env.state->config->snapshot();
    CHECK(snapshot->allow.directories.size() == directories);
    CHECK_FALSE(has_command("y"));
    imza::close_modal(*env.state);
}

TEST_CASE(
    "permissions ArrowUp from a clicked command input selects its last row")
{
    imza::test::IsolatedDataHome home;
    imza::test::AgentEnv env;
    std::string ignored;
    REQUIRE(imza::allow_add_command(*env.state, "rg", ignored));
    REQUIRE(imza::allow_add_command(*env.state, "ls", ignored));
    imza::enqueue_user_modal(
        *env.state, imza::SettingsModal::on(imza::SettingsTabId::PERMISSIONS));
    REQUIRE(env.pump.wait_for([&] {
        return std::holds_alternative<imza::SettingsModal>(
            env.session->modal());
    }));

    ftxui::Component modal = imza::make_modal(env.state);
    ftxui::Screen screen   = ftxui::Screen::Create(
        ftxui::Dimension::Fixed(100), ftxui::Dimension::Fixed(40));
    ftxui::Render(screen, modal->Render());
    bool clicked = false;
    for (int y = 0; y < 40 && !clicked; ++y) {
        std::string line;
        for (int x = 0; x < 100; ++x) {
            line += screen.PixelAt(x, y).character;
        }
        const std::size_t at = line.find("command, e.g.");
        if (at == std::string::npos) {
            continue;
        }
        ftxui::Mouse mouse;
        mouse.button = ftxui::Mouse::Left;
        mouse.motion = ftxui::Mouse::Pressed;
        mouse.x      = static_cast<int>(at) + 2;
        mouse.y      = y;
        REQUIRE(modal->OnEvent(ftxui::Event::Mouse("", mouse)));
        clicked = true;
    }
    REQUIRE(clicked);

    // Focus entered the input by mouse, bypassing RowList's enter-add move.
    // Up must still walk to the last command row, not jump to the directory
    // form.
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowUp));
    REQUIRE(modal->OnEvent(ftxui::Event::Delete));
    REQUIRE(modal->OnEvent(ftxui::Event::Character("y")));
    const auto snapshot = env.state->config->snapshot();
    CHECK(snapshot->allow.commands.size() == 1);
    CHECK(snapshot->allow.commands.front().program == "rg");
    imza::close_modal(*env.state);
}

TEST_CASE(
    "settings tabs target mouse-armed row confirms and keep form focus on refresh")
{
    imza::test::IsolatedDataHome home;
    imza::test::AgentEnv env;
    std::string error;
    REQUIRE(imza::allow_add_command(*env.state, "rg", error));
    REQUIRE(imza::allow_add_command(*env.state, "git status", error));

    imza::enqueue_user_modal(
        *env.state, imza::SettingsModal::on(imza::SettingsTabId::PERMISSIONS));
    REQUIRE(env.pump.wait_for([&] {
        return std::holds_alternative<imza::SettingsModal>(
            env.session->modal());
    }));

    ftxui::Component modal = imza::make_modal(env.state);
    ftxui::Screen screen   = ftxui::Screen::Create(
        ftxui::Dimension::Fixed(100), ftxui::Dimension::Fixed(40));
    ftxui::Render(screen, modal->Render());

    // Keyboard selection is still on row 0 ("rg"); click Remove on row 1
    // ("git status") and confirm with 'y'.
    bool clicked = false;
    const std::vector<std::string> lines = imza::split_lines(screen.ToString());
    for (std::size_t y = 0; y < lines.size() && !clicked; ++y) {
        const std::string line = imza::test::without_ansi(lines[y]);
        if (line.find("git status") == std::string::npos) {
            continue;
        }
        const std::size_t at = line.find("Remove");
        REQUIRE(at != std::string::npos);
        ftxui::Mouse mouse;
        mouse.button = ftxui::Mouse::Left;
        mouse.motion = ftxui::Mouse::Pressed;
        mouse.x      = static_cast<int>(at) + 1;
        mouse.y      = static_cast<int>(y);
        REQUIRE(modal->OnEvent(ftxui::Event::Mouse("", mouse)));
        clicked = true;
    }
    REQUIRE(clicked);
    REQUIRE(modal->OnEvent(ftxui::Event::Character('y')));
    const auto snapshot = env.state->config->snapshot();
    REQUIRE(snapshot->allow.commands.size() == 1);
    CHECK(snapshot->allow.commands.front().program == "rg");

    // Tab to Connections, move past the existing connection into Label, and
    // verify a background modal_serial bump does not steal focus back to the
    // provider picker.
    REQUIRE(modal->OnEvent(ftxui::Event::Tab));
    (void)modal->Render();
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowDown));
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowDown));
    imza::test::type(modal, "my-");
    (void)modal->Render();

    env.session->bump_modal_serial();
    (void)modal->Render();
    imza::test::type(modal, "prod");
    const std::string rendered = imza::test::without_ansi(
        imza::test::to_text(modal->Render(), 100, 40));
    CHECK(rendered.find("my-prod") != std::string::npos);
    imza::close_modal(*env.state);
}
