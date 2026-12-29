#include <doctest/doctest.h>
#include <ftxui/component/event.hpp>
#include <ftxui/component/mouse.hpp>
#include <ftxui/screen/screen.hpp>

#include "app/flows.h"
#include "common/modal.h"
#include "common/util.h"
#include "conversation/format.h"
#include "mcp/mcp_subsystem.h"
#include "platform/command_runner.h"
#include "test_fs.h"
#include "test_helpers.h"
#include "test_platform.h"
#include "test_state.h"
#include "tools/tool.h"
#include "turn/delegation.h"
#include "frontends/tui/ui.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

namespace {

using AgentEnv = imza::test::AgentEnv;

bool showing_tool_ask(const imza::Session& st)
{
    return std::holds_alternative<imza::PermissionPrompt>(st.modal())
        && st.phase() == imza::Session::Phase::AWAITING;
}

} // namespace

TEST_CASE("plan requests omit edit and write tools")
{
    AgentEnv env;
    env.stream
        = [&env](const imza::ChatRequest& req, const imza::StreamCallback& cb) {
              env.requests.push_back(req);
              cb(imza::make_done_event());
              return imza::Status::OK;
          };

    imza::submit(*env.state, "inspect");
    REQUIRE(env.pump.wait_for([&] { return imza::test::idle(*env.session); }));
    REQUIRE_FALSE(env.requests.empty());
    const auto& tools = env.requests.front().tools;
    CHECK(std::none_of(tools.begin(), tools.end(),
        [](const imza::ToolSpec& tool) { return tool.name == "edit"; }));
    CHECK(std::none_of(tools.begin(), tools.end(),
        [](const imza::ToolSpec& tool) { return tool.name == "write"; }));
    CHECK(std::any_of(tools.begin(), tools.end(),
        [](const imza::ToolSpec& tool) { return tool.name == "lua"; }));
}
TEST_CASE("agent shell approval alerts when input is required")
{
    AgentEnv env;
    std::vector<std::string> alerts;
    auto subscription = env.state->notifications->subscribe_to_alert(
        [&alerts](const std::string& message) { alerts.push_back(message); });
    env.stream = [](const imza::ChatRequest& request,
                     const imza::StreamCallback& callback) {
        if (imza::test::last_turn_message(request).type
            == imza::Message::Type::USER) {
            callback(imza::make_tool_call_event({ "lua",
                R"json({"script":"pcall(imza.shell, 'custom notify') print('ran')"})json",
                "", "call" }));
        }
        callback(imza::make_done_event());
        return imza::Status::OK;
    };

    imza::submit(*env.state, "run it");
    REQUIRE(env.pump.wait_for([&] { return showing_tool_ask(*env.session); }));
    REQUIRE(alerts.size() == 1);
    CHECK(alerts.front() == "Imza needs your attention");

    imza::resolve_modal(
        *env.state, imza::ToolVerdict { imza::ToolDecision::REJECT, "" });
    REQUIRE(env.pump.wait_for([&] { return imza::test::idle(*env.session); }));
    REQUIRE(alerts.size() == 2);
    CHECK(alerts.back() == "Imza finished");
}
TEST_CASE("plan mode rejects mutating file operations at the gate")
{
    AgentEnv env;
    const imza::test::TempDir directory;
    const std::filesystem::path out_path = directory.file("out.txt");
    auto round                           = std::make_shared<int>(0);
    env.stream = [out_path, round](
                     const imza::ChatRequest&, const imza::StreamCallback& cb) {
        if ((*round)++ == 0) {
            imza::JsonValue arguments = imza::JsonValue::object_t { };
            arguments["script"]
                = "imza.fs.write([[" + out_path.string() + "]], 'no')";
            cb(imza::make_tool_call_event(
                { "lua", imza::json_dump(arguments), "", "lua-call" }));
        }
        cb(imza::make_done_event());
        return imza::Status::OK;
    };

    imza::submit(*env.state, "write");
    REQUIRE(env.pump.wait_for([&] { return imza::test::idle(*env.session); }));
    const imza::ToolCall* call = env.pending_tool();
    REQUIRE(call != nullptr);
    REQUIRE(call->result.has_value());
    // The roster-level gate accepts a lua call, so the Plan-mode refusal
    // surfaces as a raised binding error that aborts the script.
    CHECK(call->result->kind == imza::ToolCall::Result::Kind::ERROR);
    CHECK(call->result->text.find("fs.write: denied") != std::string::npos);
    CHECK_FALSE(std::filesystem::is_regular_file(out_path));
}
TEST_CASE("subagent tool captures two concurrent agents separately")
{
    AgentEnv env;
    env.stream = [](const imza::ChatRequest& req,
                     const imza::StreamCallback& cb) {
        const std::string last = req.messages.empty()
            ? std::string { }
            : imza::test::last_turn_message(req).content;
        if (last.starts_with("delegate two")) {
            imza::JsonValue args = imza::JsonValue::object_t { };
            args.get<imza::JsonValue::object_t>()["script"] = imza::JsonValue(
                "local hs = imza.subagent.create({ { mode = 'research', "
                "prompt = 'alpha' }, { mode = 'research', prompt = "
                "'beta' } })\n"
                "imza.subagent.read(hs, -1)\n");
            cb(imza::make_tool_call_event({ "lua", imza::json_dump(args),
                "delegate two checks", "delegate-2" }));
        } else if (last.starts_with("alpha")) {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            cb(imza::make_delta_event("alpha report"));
        } else if (last.starts_with("beta")) {
            cb(imza::make_delta_event("beta report"));
        } else {
            cb(imza::make_delta_event("main joined reports"));
        }
        cb(imza::make_done_event());
        return imza::Status::OK;
    };

    imza::submit(*env.state, "delegate two");
    REQUIRE(env.pump.wait_for([&] {
        return imza::test::idle(*env.session) && env.pending_tool() != nullptr;
    }));
    const imza::ToolCall& call = *env.pending_tool();
    REQUIRE(call.result.has_value());
    REQUIRE(call.subagent_chats.size() == 2);
    CHECK(call.subagent_chats[0].transcript.find("alpha report")
        != std::string::npos);
    CHECK(call.subagent_chats[0].transcript.find("beta report")
        == std::string::npos);
    CHECK(call.subagent_chats[1].transcript.find("beta report")
        != std::string::npos);
    CHECK(call.subagent_chats[1].transcript.find("alpha report")
        == std::string::npos);
    CHECK(call.subagent_ids.size() == 2);
}

TEST_CASE("delegated-agent approvals surface through the main modal queue")
{
    AgentEnv env;
    env.stream = [](const imza::ChatRequest& req,
                     const imza::StreamCallback& cb) {
        const bool child = std::any_of(req.messages.begin(), req.messages.end(),
            [](const imza::Message& message) {
                return message.type == imza::Message::Type::USER
                    && message.content.starts_with("inspect");
            });
        const bool has_tool_result = std::any_of(req.messages.begin(),
            req.messages.end(), [](const imza::Message& message) {
                return message.type == imza::Message::Type::TOOL;
            });
        if (!child && !has_tool_result) {
            imza::JsonValue args = imza::JsonValue::object_t { };
            args.get<imza::JsonValue::object_t>()["script"] = imza::JsonValue(
                "local h = imza.subagent.create({ { mode = 'research', "
                "prompt = 'inspect' } })\n"
                "imza.subagent.read(h, -1)\n");
            cb(imza::make_tool_call_event({ "lua", imza::json_dump(args),
                "delegate inspection", "delegate-1" }));
        } else if (child && !has_tool_result) {
            cb(imza::make_tool_call_event({ "lua",
                R"json({"script":"print(pcall(imza.shell, 'probe child') == false)"})json",
                "probe child", "child-lua" }));
        } else {
            cb(imza::make_delta_event(
                child ? "child approved" : "main complete"));
        }
        cb(imza::make_done_event());
        return imza::Status::OK;
    };

    imza::submit(*env.state, "delegate");
    REQUIRE(env.pump.wait_for([&] { return showing_tool_ask(*env.session); }));
    const auto request = std::get<imza::PermissionPrompt>(env.session->modal());
    CHECK(request.name.find("shell") != std::string::npos);
    imza::resolve_modal(
        *env.state, imza::ToolVerdict { imza::ToolDecision::ACCEPT_ONCE, "" });
    REQUIRE(env.pump.wait_for([&] {
        return imza::test::idle(*env.session) && env.pending_tool() != nullptr;
    }));
    const imza::ToolCall* call = env.pending_tool();
    REQUIRE(call != nullptr);
    REQUIRE(call->result.has_value());
    REQUIRE(call->subagent_chats.size() == 1);
    CHECK(call->subagent_chats[0].transcript.find("child approved")
        != std::string::npos);
}

TEST_CASE("subagent failure reports preserve the last completed tool output")
{
    AgentEnv env;
    env.stream = [](const imza::ChatRequest& req,
                     const imza::StreamCallback& cb) {
        const bool child = std::any_of(req.messages.begin(), req.messages.end(),
            [](const imza::Message& message) {
                return message.type == imza::Message::Type::USER
                    && message.content.starts_with("failing child");
            });
        const bool has_tool_result = std::any_of(req.messages.begin(),
            req.messages.end(), [](const imza::Message& message) {
                return message.type == imza::Message::Type::TOOL;
            });
        if (!child && !has_tool_result) {
            imza::JsonValue args = imza::JsonValue::object_t { };
            args.get<imza::JsonValue::object_t>()["script"] = imza::JsonValue(
                "local h = imza.subagent.create({ { mode = 'research', "
                "prompt = 'failing child' } })\n"
                "imza.subagent.read(h, -1)\n");
            cb(imza::make_tool_call_event({ "lua", imza::json_dump(args),
                "delegate failing child", "delegate-failure" }));
        } else if (child && !has_tool_result) {
            cb(imza::make_tool_call_event({ "lua",
                R"json({"script":"pcall(imza.shell, 'custom child') print('child-output')"})json",
                "run command", "child-lua" }));
        } else if (child) {
            cb(imza::make_error_event(
                imza::Status::API_ERROR, "follow-up failed"));
        } else {
            cb(imza::make_delta_event("main complete"));
        }
        cb(imza::make_done_event());
        return imza::Status::OK;
    };

    imza::submit(*env.state, "delegate failure");
    REQUIRE(env.pump.wait_for([&] { return showing_tool_ask(*env.session); }));
    imza::resolve_modal(
        *env.state, imza::ToolVerdict { imza::ToolDecision::ACCEPT_ONCE, "" });
    REQUIRE(env.pump.wait_for([&] {
        return imza::test::idle(*env.session) && env.pending_tool() != nullptr;
    }));
    const imza::ToolCall& call = *env.pending_tool();
    REQUIRE(call.result.has_value());
    REQUIRE(call.subagent_chats.size() == 1);
    CHECK(call.subagent_chats[0].transcript.find("child-output")
        != std::string::npos);
}

TEST_CASE("subagent tool rejects build tasks while main agent is planning")
{
    AgentEnv env;
    env.stream = [](const imza::ChatRequest& req,
                     const imza::StreamCallback& cb) {
        if (!req.messages.empty()
            && imza::test::last_turn_message(req).content.starts_with(
                "delegate")) {
            imza::JsonValue args = imza::JsonValue::object_t { };
            args.get<imza::JsonValue::object_t>()["script"] = imza::JsonValue(
                "imza.subagent.create({ { mode = 'build', prompt = "
                "'change it' } })");
            cb(imza::make_tool_call_event({ "lua", imza::json_dump(args),
                "delegate change", "delegate-1" }));
        } else {
            cb(imza::make_delta_event("main complete"));
        }
        cb(imza::make_done_event());
        return imza::Status::OK;
    };

    imza::submit(*env.state, "delegate");
    const bool finished = env.pump.wait_for([&] {
        return imza::test::idle(*env.session) && env.pending_tool() != nullptr;
    });
    REQUIRE(finished);
    const imza::ToolCall* call = env.pending_tool();
    REQUIRE(call != nullptr);
    REQUIRE(call->result.has_value());
    CHECK(call->result->kind == imza::ToolCall::Result::Kind::ERROR);
    CHECK(call->result->text.find("require main-agent build mode")
        != std::string::npos);
    CHECK(env.state->session->queue.size() == 0);
}

TEST_CASE("tool accept: output fills result, request half byte-stable")
{
    AgentEnv env;
    env.session->set_mode(imza::Session::Mode::BUILD);
    auto round = std::make_shared<int>(0);
    env.stream = [&env, round](const imza::ChatRequest& req,
                     const imza::StreamCallback& cb) {
        env.requests.push_back(req);
        if ((*round)++ == 0) {
            cb(imza::make_tool_call_event({ "lua",
                R"json({"script":"local r = imza.shell('inspect -la') print(r.output) print('shell-complete')"})json",
                "list files" }));
        }
        cb(imza::make_done_event());
        return imza::Status::OK;
    };

    imza::submit(*env.state, "go");
    REQUIRE(env.pump.wait_for([&] { return showing_tool_ask(*env.session); }));

    const imza::ToolCall* pending = env.pending_tool();
    REQUIRE(pending != nullptr);
    CHECK(pending->name == "lua");
    CHECK_FALSE(pending->result.has_value());

    imza::resolve_modal(*env.state,
        imza::ModalResult {
            imza::ToolVerdict { imza::ToolDecision::ACCEPT_ONCE, "" } });

    REQUIRE(env.pump.wait_for([&] { return imza::test::idle(*env.session); }));
    const imza::ToolCall* done = env.pending_tool();
    REQUIRE(done != nullptr);
    REQUIRE(done->result.has_value());
    CHECK(done->result->kind == imza::ToolCall::Result::Kind::OUTPUT);
    CHECK(done->name == "lua");

    const auto& msgs = env.last_request().messages;
    REQUIRE(msgs.size() >= 3);
    const auto& tool = imza::test::last_turn_message(env.last_request());
    CHECK(tool.type == imza::Message::Type::TOOL);
    CHECK(tool.content.find("shell-complete") != std::string::npos);
    const auto& prev = msgs[msgs.size() - 3];
    CHECK(prev.type == imza::Message::Type::ASSISTANT);
    REQUIRE(prev.tool_calls.size() == 1);
    CHECK(prev.tool_calls[0].name == "lua");

    CHECK_FALSE(env.last_request().tools.empty());
    CHECK(env.user_turn_count() == 1);
}

TEST_CASE("reject with reason reaches transcript and injected result")
{
    AgentEnv env;
    auto round = std::make_shared<int>(0);
    env.stream = [&env, round](const imza::ChatRequest& req,
                     const imza::StreamCallback& cb) {
        env.requests.push_back(req);
        if ((*round)++ == 0) {
            cb(imza::make_tool_call_event({ "lua",
                R"json({"script":"imza.shell('git push origin main')"})json",
                "danger" }));
        }
        cb(imza::make_done_event());
        return imza::Status::OK;
    };

    imza::submit(*env.state, "go");
    REQUIRE(env.pump.wait_for([&] { return showing_tool_ask(*env.session); }));

    imza::resolve_modal(*env.state,
        imza::ModalResult { imza::ToolVerdict {
            imza::ToolDecision::REJECT, "needs approval first" } });

    REQUIRE(env.pump.wait_for([&] { return imza::test::idle(*env.session); }));

    const imza::ToolCall* tc = env.pending_tool();
    REQUIRE(tc != nullptr);
    REQUIRE(tc->result.has_value());
    CHECK(tc->result->kind == imza::ToolCall::Result::Kind::ERROR);
    CHECK(tc->result->text.find("shell: needs approval first")
        != std::string::npos);

    CHECK(imza::test::last_turn_message(env.last_request()).type
        == imza::Message::Type::TOOL);
    CHECK(imza::test::last_turn_message(env.last_request())
              .content.find("shell: needs approval first")
        != std::string::npos);
}

TEST_CASE("esc on tool injects generic denial, appends nothing to transcript")
{
    AgentEnv env;
    auto round = std::make_shared<int>(0);
    env.stream = [&env, round](const imza::ChatRequest& req,
                     const imza::StreamCallback& cb) {
        env.requests.push_back(req);
        if ((*round)++ == 0) {
            cb(imza::make_tool_call_event({ "lua",
                R"json({"script":"imza.shell('inspect')"})json", "" }));
        }
        cb(imza::make_done_event());
        return imza::Status::OK;
    };

    imza::submit(*env.state, "go");
    REQUIRE(env.pump.wait_for([&] { return showing_tool_ask(*env.session); }));

    imza::close_modal(*env.state);

    REQUIRE(env.pump.wait_for([&] { return imza::test::idle(*env.session); }));

    const imza::ToolCall* tc = env.pending_tool();
    REQUIRE(tc != nullptr);
    REQUIRE(tc->result.has_value());
    CHECK(tc->result->kind == imza::ToolCall::Result::Kind::ERROR);
    CHECK(tc->result->text.find("shell: permission dismissed")
        != std::string::npos);
    CHECK(env.user_turn_count() == 1);

    REQUIRE(env.requests.size() == 1);
    CHECK(env.state->session->queue.size() == 0);
}

TEST_CASE("an overlay queues behind a pending tool prompt")
{
    AgentEnv env;
    auto round = std::make_shared<int>(0);
    env.stream = [&env, round](const imza::ChatRequest& req,
                     const imza::StreamCallback& cb) {
        env.requests.push_back(req);
        if ((*round)++ < 2) {
            cb(imza::make_tool_call_event({ "lua",
                R"json({"script":"local r = imza.shell('cmake --build build') print(r.code)"})json",
                "" }));
        }
        cb(imza::make_done_event());
        return imza::Status::OK;
    };

    imza::submit(*env.state, "go");
    REQUIRE(env.pump.wait_for([&] { return showing_tool_ask(*env.session); }));

    imza::enqueue_user_modal(
        *env.state, imza::ViewerModal { "Queued", "content" });
    env.pump.pump();
    CHECK(env.state->session->queue.size() == 2);

    imza::resolve_modal(*env.state,
        imza::ModalResult {
            imza::ToolVerdict { imza::ToolDecision::ACCEPT_ONCE, "" } });
    REQUIRE(env.pump.wait_for([&] {
        return std::holds_alternative<imza::ViewerModal>(env.session->modal())
            && env.state->session->queue.size() == 2;
    }));
    CHECK(env.state->session->queue.size() == 2);

    imza::close_modal(*env.state);
    REQUIRE(env.pump.wait_for([&] { return showing_tool_ask(*env.session); }));
    CHECK(env.state->session->queue.size() == 1);

    imza::close_modal(*env.state);
    REQUIRE(env.pump.wait_for([&] { return imza::test::idle(*env.session); }));
    CHECK(env.state->session->queue.size() == 0);
}
TEST_CASE("one-time shell approval does not authorize later calls")
{
    AgentEnv env;
    auto round = std::make_shared<int>(0);
    env.stream = [&env, round](const imza::ChatRequest& req,
                     const imza::StreamCallback& cb) {
        env.requests.push_back(req);
        switch ((*round)++) {
        case 0:
            cb(imza::make_tool_call_event({ "lua",
                R"json({"script":"pcall(imza.shell, 'custom one') print('ran one')"})json",
                "" }));
            break;
        case 1:
            cb(imza::make_tool_call_event({ "lua",
                R"json({"script":"print(select(2, pcall(imza.shell, 'custom two')))"})json",
                "" }));
            break;
        default: break;
        }
        cb(imza::make_done_event());
        return imza::Status::OK;
    };

    imza::submit(*env.state, "go");
    REQUIRE(env.pump.wait_for([&] { return showing_tool_ask(*env.session); }));

    imza::resolve_modal(*env.state,
        imza::ModalResult {
            imza::ToolVerdict { imza::ToolDecision::ACCEPT_ONCE, "" } });

    REQUIRE(env.pump.wait_for([&] { return showing_tool_ask(*env.session); }));
    CHECK(env.state->session->queue.size() == 1);
    imza::resolve_modal(*env.state,
        imza::ModalResult {
            imza::ToolVerdict { imza::ToolDecision::REJECT, "" } });
    REQUIRE(env.pump.wait_for([&] { return imza::test::idle(*env.session); }));

    std::vector<imza::ToolCall::Result> results;
    const auto items = env.session->items();
    for (const auto& it : *items) {
        if (const auto* tc = std::get_if<imza::ToolCall>(&it)) {
            REQUIRE(tc->result.has_value());
            results.push_back(*tc->result);
        }
    }
    REQUIRE(results.size() == 2);
    CHECK(results[0].kind == imza::ToolCall::Result::Kind::OUTPUT);
    CHECK(results[1].kind == imza::ToolCall::Result::Kind::OUTPUT);
    CHECK(results[1].text.find("shell: rejected") != std::string::npos);
    CHECK(env.user_turn_count() == 1);
}

TEST_CASE("filesystem session approval installs an exact reusable grant")
{
    AgentEnv env;
    env.session->set_mode(imza::Session::Mode::BUILD);
    imza::test::TempDir directory;
    const std::filesystem::path path = directory.file("approved.txt");
    auto round                       = std::make_shared<int>(0);
    env.stream = [path, round](
                     const imza::ChatRequest&, const imza::StreamCallback& cb) {
        if ((*round)++ < 2) {
            imza::JsonValue arguments = imza::JsonValue::object_t { };
            arguments["script"] = "assert(not imza.fs.write([[" + path.string()
                + "]], 'approved'))";
            cb(imza::make_tool_call_event(
                { "lua", imza::json_dump(arguments), "", "lua-call" }));
        }
        cb(imza::make_done_event());
        return imza::Status::OK;
    };

    imza::submit(*env.state, "go");
    REQUIRE(env.pump.wait_for([&] { return showing_tool_ask(*env.session); }));
    const auto prompt = std::get<imza::PermissionPrompt>(env.session->modal());
    CHECK(prompt.name == "write");
    CHECK(prompt.allow_for_session);
    CHECK(prompt.target == path.string());
    imza::resolve_modal(*env.state,
        imza::ToolVerdict { imza::ToolDecision::ACCEPT_FOR_SESSION, "" });

    REQUIRE(env.pump.wait_for([&] { return imza::test::idle(*env.session); }));
    CHECK(env.state->session->queue.size() == 0);
    CHECK(env.state->permissions->snapshot()->size() == 1);
    const auto lua_items = env.session->items();
    for (const auto& item : *lua_items) {
        if (const auto* call = std::get_if<imza::ToolCall>(&item);
            call != nullptr && call->name == "lua" && call->result) {
            CHECK(call->result->kind == imza::ToolCall::Result::Kind::OUTPUT);
        }
    }
    CHECK(std::filesystem::is_regular_file(path));
}

TEST_CASE("dangerous skip accepts permission-gated tools without a modal")
{
    AgentEnv env(static_cast<imza::RuntimeFlag>(
        imza::ATTENDED | imza::SHELL | imza::SKIP_PERMISSIONS));
    env.stream = [](const imza::ChatRequest& req,
                     const imza::StreamCallback& cb) {
        if (imza::test::last_turn_message(req).type
            == imza::Message::Type::USER) {
            cb(imza::make_tool_call_event({ "lua",
                R"json({"script":"local r = imza.shell('true') print(r.code)"})json",
                "", "call" }));
        }
        cb(imza::make_done_event());
        return imza::Status::OK;
    };
    imza::submit(*env.state, "go");
    REQUIRE(env.pump.wait_for([&] { return imza::test::idle(*env.session); }));
    const imza::ToolCall* call = env.pending_tool();
    REQUIRE(call != nullptr);
    REQUIRE(call->result.has_value());
    CHECK(call->result->kind == imza::ToolCall::Result::Kind::OUTPUT);
    CHECK(env.state->session->queue.size() == 0);
    CHECK_FALSE(env.state->runner->blocked_permission());
}

TEST_CASE("dangerous skip does not weaken hard rejection")
{
    AgentEnv env(
        static_cast<imza::RuntimeFlag>(imza::SHELL | imza::SKIP_PERMISSIONS));
    env.stream
        = [](const imza::ChatRequest& req, const imza::StreamCallback& cb) {
              if (imza::test::last_turn_message(req).type
                  == imza::Message::Type::USER) {
                  cb(imza::make_tool_call_event({ "lua",
                      R"json({"script":"imza.shell('')"})json", "", "call" }));
              }
              cb(imza::make_done_event());
              return imza::Status::OK;
          };
    imza::submit(*env.state, "go");
    REQUIRE(env.pump.wait_for([&] { return imza::test::idle(*env.session); }));
    CHECK(env.state->session->queue.size() == 0);
    const imza::ToolCall* call = env.pending_tool();
    REQUIRE(call != nullptr);
    REQUIRE(call->result.has_value());
    CHECK(call->result->kind == imza::ToolCall::Result::Kind::ERROR);
    CHECK(call->result->text.find("empty command") != std::string::npos);
}

TEST_CASE("tools with an automatic policy run without an approval modal")
{
    // A read inside the workspace is auto-allowed: the point is that no
    // modal appears, not that any particular binding runs. The scratch
    // directory is the cwd, so the environment scan adopts it as the
    // workspace and the read stays off the approval path.
    const imza::test::TempDir workspace;
    imza::test::write_file(workspace.file("CMakeLists.txt"), "cmake\n");
    const imza::test::CurrentDirectory original;
    std::error_code error;
    std::filesystem::current_path(workspace.path, error);
    REQUIRE_FALSE(error);

    AgentEnv env(static_cast<imza::RuntimeFlag>(
        imza::interactive_runtime_flags() | imza::RuntimeFlag::WEB));
    auto round = std::make_shared<int>(0);
    const std::string script
        = "print(imza.fs.read([[CMakeLists.txt]]):sub(1, 40))";
    env.stream = [&env, round, script](const imza::ChatRequest& req,
                     const imza::StreamCallback& cb) {
        env.requests.push_back(req);
        if ((*round)++ == 0) {
            imza::JsonValue args = imza::JsonValue::object_t { };
            args.get<imza::JsonValue::object_t>()["script"]
                = imza::JsonValue(script);
            cb(imza::make_tool_call_event(
                { "lua", imza::json_dump(args), "", "" }));
        }
        cb(imza::make_done_event());
        return imza::Status::OK;
    };

    imza::submit(*env.state, "go");
    REQUIRE(env.pump.wait_for([&] { return imza::test::idle(*env.session); }));

    CHECK(env.state->session->queue.size() == 0);

    const imza::ToolCall* tc = env.pending_tool();
    REQUIRE(tc != nullptr);
    REQUIRE(tc->result.has_value());
    CHECK(tc->result->kind == imza::ToolCall::Result::Kind::OUTPUT);
    CHECK(tc->result->text.find("cmake") != std::string::npos);

    CHECK(imza::test::last_turn_message(env.last_request()).type
        == imza::Message::Type::TOOL);
    CHECK(
        imza::test::last_turn_message(env.last_request()).content.find("cmake")
        != std::string::npos);
}

TEST_CASE("unknown tools error back to the model without a modal")
{
    AgentEnv env;
    auto round = std::make_shared<int>(0);
    env.stream = [&env, round](const imza::ChatRequest& req,
                     const imza::StreamCallback& cb) {
        env.requests.push_back(req);
        if ((*round)++ == 0) {
            cb(imza::make_tool_call_event({ "nope", "{}", "", "" }));
        }
        cb(imza::make_done_event());
        return imza::Status::OK;
    };

    imza::submit(*env.state, "go");
    REQUIRE(env.pump.wait_for([&] { return imza::test::idle(*env.session); }));

    CHECK(env.state->session->queue.size() == 0);

    const imza::ToolCall* tc = env.pending_tool();
    REQUIRE(tc != nullptr);
    REQUIRE(tc->result.has_value());
    CHECK(tc->result->kind == imza::ToolCall::Result::Kind::ERROR);
    CHECK(tc->result->text.find("unknown tool: nope") != std::string::npos);

    CHECK(imza::test::last_turn_message(env.last_request()).type
        == imza::Message::Type::TOOL);
    CHECK(imza::test::last_turn_message(env.last_request())
              .content.find("unknown tool: nope")
        != std::string::npos);
}
TEST_CASE("skill approval modal shows the skill identity and its choices")
{
    AgentEnv env;
    imza::PermissionPrompt prompt;
    prompt.name              = "load_skill";
    prompt.description       = "Load skill docs";
    prompt.reason            = "skill instructions require approval";
    prompt.allow_for_session = true;
    prompt.id                = "manual-skill";
    prompt.request           = imza::SkillRequest { "docs", "project",
        "/tmp/imza-skill-baseline/SKILL.md" };

    imza::enqueue_user_modal(*env.state, prompt);
    REQUIRE(env.pump.wait_for([&] {
        return std::holds_alternative<imza::PermissionPrompt>(
            env.session->modal());
    }));

    ftxui::Component modal = imza::make_modal(env.state);
    const std::string flat = imza::test::collapse_whitespace(
        imza::test::without_ansi(imza::test::to_text(modal->Render(), 60, 14)));
    imza::close_modal(*env.state);

    // The dialog names what is approved and offers every decision; exact
    // padding and ordering are presentation, not contract.
    CHECK(flat.find("Load skill docs") != std::string::npos);
    CHECK(
        flat.find("skill instructions require approval") != std::string::npos);
    CHECK(flat.find("Load Skill") != std::string::npos);
    CHECK(flat.find("docs") != std::string::npos);
    // The session-wide choice is offered because the prompt allows it.
    CHECK(flat.find("session") != std::string::npos);
}
TEST_CASE("a modal owns the keyboard until it closes")
{
    AgentEnv env;
    env.session->begin_send("hello");

    imza::PermissionPrompt prompt;
    prompt.name        = "shell";
    prompt.description = "Run it";
    prompt.reason      = "needs approval";
    prompt.id          = "call-1";
    prompt.request
        = imza::ShellRequest { "echo hi", std::chrono::seconds(10), { } };
    imza::enqueue_user_modal(*env.state, prompt);

    // The real composition root, not a hand-built copy.
    ftxui::ScreenInteractive screen
        = ftxui::ScreenInteractive::FixedSize(100, 40);
    auto root = imza::make_repl_root(env.state, &screen);
    (void)root->Render();

    for (const char character : std::string_view("zzblocked")) {
        (void)root->OnEvent(ftxui::Event::Character(character));
    }
    CHECK(imza::test::without_ansi(imza::test::to_text(root->Render(), 100, 40))
              .find("zzblocked")
        == std::string::npos);

    imza::close_modal(*env.state);
    (void)root->Render();

    // Once it closes the chat takes keystrokes again. The marker is
    // distinctive because the placeholder already contains ordinary letters.
    for (const char character : std::string_view("zzmarker")) {
        REQUIRE(root->OnEvent(ftxui::Event::Character(character)));
    }
    CHECK(imza::test::without_ansi(imza::test::to_text(root->Render(), 100, 40))
              .find("zzmarker")
        != std::string::npos);
}

TEST_CASE("mcp connect approval omits the session-wide choice")
{
    AgentEnv env;
    imza::PermissionPrompt prompt;
    prompt.name              = "load_mcp";
    prompt.description       = "Connect and load MCP server 'cloudflare'";
    prompt.reason            = "connecting to an MCP server requires approval";
    prompt.allow_for_session = false;
    prompt.id                = "call-1";
    prompt.request = imza::McpRequest { "cloudflare", "Cloudflare", "" };

    imza::enqueue_user_modal(*env.state, prompt);
    REQUIRE(env.pump.wait_for([&] {
        return std::holds_alternative<imza::PermissionPrompt>(
            env.session->modal());
    }));

    ftxui::Component modal = imza::make_modal(env.state);
    const std::string flat = imza::test::collapse_whitespace(
        imza::test::without_ansi(imza::test::to_text(modal->Render(), 60, 14)));
    imza::close_modal(*env.state);

    CHECK(flat.find("Connect and load MCP server 'cloudflare'")
        != std::string::npos);
    CHECK(flat.find("cloudflare") != std::string::npos);
    // No session-wide choice: a connect approval is one-shot.
    CHECK(flat.find("session") == std::string::npos);
}
namespace {

// A repository with a seed commit and one staged file, plus an
// environment rooted there. The two commit-dialog tests share it.
struct CommitFixture {
    explicit CommitFixture(std::string remote = { })
        : state(imza::test::make_test_state(pump.fn()))
    {
        imza::test::init_test_repo(scratch.path, true);
        const auto git = [this](const std::string& arguments) {
            REQUIRE(imza::command_ok(
                imza::run_command(imza::git_command(scratch.path, arguments),
                    std::chrono::seconds { 10 })));
        };
        if (!remote.empty()) {
            git("remote add origin " + remote);
        }
        imza::test::write_file(scratch.file("feature.txt"), "feature\n");
        git("add feature.txt");

        std::filesystem::current_path(scratch.path);
        REQUIRE(state->environment->chdir(scratch.path)
            == imza::Environment::ChdirResult::CHANGED);
        imza::test::wait_for_environment(*state);
        REQUIRE(pump.wait_for([&] {
            const auto repository = state->environment->repository();
            return repository && repository->changed_files.size() == 1;
        }));
    }

    ~CommitFixture() { std::filesystem::current_path(keep.original); }

    imza::test::TempDir scratch;
    imza::test::CurrentDirectory keep;
    imza::test::PostPump pump;
    std::shared_ptr<imza::ApplicationState> state;
};

} // namespace

TEST_CASE("commit modal commits on Enter and keeps Push reachable")
{
    if (!imza::test::git_available()) {
        SKIP_TEST("git is not on PATH");
    }
    CommitFixture fixture;
    imza::open_commit_modal(*fixture.state);
    REQUIRE(std::holds_alternative<imza::CommitModal>(
        fixture.state->session->modal()));
    ftxui::Component modal = imza::make_modal(fixture.state);
    // The staged diffstat and remote are read off the UI thread, so the
    // footer fills in a moment after the dialog opens.
    REQUIRE(fixture.pump.wait_for([&] {
        return imza::test::collapse_whitespace(
                   imza::test::without_ansi(
                       imza::test::to_text(modal->Render(), 70, 16)))
                   .find("1 file changed")
            != std::string::npos;
    }));
    const std::string flat = imza::test::collapse_whitespace(
        imza::test::without_ansi(imza::test::to_text(modal->Render(), 70, 16)));
    CHECK(flat.find("will be committed to:") != std::string::npos);
    CHECK(flat.find("main") != std::string::npos);
    CHECK(flat.find("Commit") != std::string::npos);

    // An empty message is refused inline instead of reaching git.
    modal->OnEvent(ftxui::Event::Return);
    CHECK(std::holds_alternative<imza::CommitModal>(
        fixture.state->session->modal()));
    fixture.pump.pump();
    const std::string refused = imza::test::collapse_whitespace(
        imza::test::without_ansi(imza::test::to_text(modal->Render(), 70, 16)));
    CHECK(refused.find("Write a commit title first.") != std::string::npos);

    imza::test::type(modal, "Add feature");
    fixture.pump.pump();
    const std::string typed = imza::test::collapse_whitespace(
        imza::test::without_ansi(imza::test::to_text(modal->Render(), 70, 16)));
    CHECK(typed.find("Add feature") != std::string::npos);

    // Enter commits without closing: the dialog reports the landed
    // commit and Push stays reachable.
    modal->OnEvent(ftxui::Event::Return);
    CHECK(std::holds_alternative<imza::CommitModal>(
        fixture.state->session->modal()));
    REQUIRE(fixture.pump.wait_for([&] {
        return fixture.state->notifications->notifications()->size() == 1;
    }));
    const auto notes = fixture.state->notifications->notifications();
    CHECK_FALSE(notes->front().error);
    CHECK(notes->front().description.find("Committed ") == 0);
    CHECK(notes->front().description.find("Add feature") != std::string::npos);

    const std::string committed = imza::test::collapse_whitespace(
        imza::test::without_ansi(imza::test::to_text(modal->Render(), 70, 16)));
    CHECK(committed.find("Committed") != std::string::npos);
    CHECK(committed.find("Push") != std::string::npos);
    CHECK(committed.find("will be committed to:") == std::string::npos);

    const imza::CommandResult log = imza::run_command("git -C "
            + imza::shell_quote(fixture.scratch.path.string())
            + " log -1 --format=%s",
        std::chrono::seconds { 10 });
    CHECK(imza::trim(log.output) == "Add feature");

    // Push publishes the landed commit and closes the dialog.
    REQUIRE(imza::test::click_label(modal, "Push", 70, 16));
    CHECK(fixture.state->session->modal().index() == 0);
    REQUIRE(fixture.pump.wait_for([&] {
        return fixture.state->notifications->notifications()->size() == 2;
    }));
    CHECK(fixture.state->notifications->notifications()->back().error);
}

TEST_CASE("commit modal names the origin remote when one is configured")
{
    if (!imza::test::git_available()) {
        SKIP_TEST("git is not on PATH");
    }
    CommitFixture fixture("https://example.test/repo.git");

    imza::open_commit_modal(*fixture.state);
    ftxui::Component modal = imza::make_modal(fixture.state);
    REQUIRE(fixture.pump.wait_for([&] {
        const std::string flat
            = imza::test::collapse_whitespace(imza::test::without_ansi(
                imza::test::to_text(modal->Render(), 70, 16)));
        return flat.find("https://example.test/repo.git") != std::string::npos;
    }));
}

TEST_CASE("open_commit_modal refuses when nothing is staged")
{
    const imza::test::CurrentDirectory keep;
    const imza::test::TempDir scratch;
    auto state = imza::test::make_test_state();
    REQUIRE(state->environment->chdir(scratch.path)
        == imza::Environment::ChdirResult::CHANGED);
    imza::test::wait_for_environment(*state);
    imza::open_commit_modal(*state);
    CHECK(state->session->modal().index() == 0);
    CHECK(state->session->error().find("Stage at least one file")
        != std::string::npos);
}

TEST_CASE("modal lifecycle rebuilds, preserves drafts, and tears down on close")
{
    AgentEnv env;
    ftxui::ScreenInteractive screen
        = ftxui::ScreenInteractive::FixedSize(100, 40);
    auto root = imza::make_repl_root(env.state, &screen);

    const auto render_flat = [&] {
        return imza::test::collapse_whitespace(imza::test::without_ansi(
            imza::test::to_text(root->Render(), 100, 40)));
    };

    // 1. Open skill PermissionPrompt, enter REASON phase, and verify a
    // background modal_serial bump keeps the typed rejection reason intact.
    imza::PermissionPrompt prompt;
    prompt.name              = "load_skill";
    prompt.description       = "Load skill docs";
    prompt.reason            = "skill instructions require approval";
    prompt.allow_for_session = true;
    prompt.id                = "manual-skill";
    prompt.request           = imza::SkillRequest { "docs", "project",
        "/tmp/imza-skill-regression/SKILL.md" };
    imza::enqueue_user_modal(*env.state, prompt);
    CHECK(render_flat().find("Allow for this session") != std::string::npos);
    REQUIRE(imza::test::click_label(root, "Reject", 100, 40));
    imza::test::type(root, "not safe");
    env.session->bump_modal_serial();
    const std::string after_bump = render_flat();
    CHECK(after_bump.find("Reason for rejecting") != std::string::npos);
    CHECK(after_bump.find("not safe") != std::string::npos);

    imza::close_modal(*env.state);
    (void)root->Render();

    // 2. Opening Settings after a prior modal rebuilds SettingsView instead of
    // rendering the stale prompt buttons, handles Escape cleanly, and tears
    // down tab subscriptions on close.
    imza::enqueue_user_modal(
        *env.state, imza::SettingsModal::on(imza::SettingsTabId::MCP));
    const std::string after_skill = render_flat();
    CHECK(after_skill.find("Settings") != std::string::npos);
    CHECK(after_skill.find("Allow for this session") == std::string::npos);

    REQUIRE(env.state->mcp != nullptr);
    imza::McpServerConfig dummy;
    dummy.id      = "test-srv";
    dummy.enabled = false;
    const std::uint64_t serial_while_open = env.session->modal_serial();
    env.state->mcp->reload({ { dummy.id, dummy } });
    env.pump.pump();
    CHECK(env.session->modal_serial() > serial_while_open);

    REQUIRE(root->OnEvent(ftxui::Event::Escape));
    REQUIRE(env.session->modal_kind() == 0);
    (void)root->Render();
    const std::uint64_t serial_after_close = env.session->modal_serial();
    env.state->mcp->reload({ });
    env.pump.pump();
    CHECK(env.session->modal_serial() == serial_after_close);

    // 3. ViewerModal (which leaves _body null) -> SettingsModal does not crash
    // and still closes on Escape.
    imza::ViewerModal viewer;
    viewer.title   = "Preview";
    viewer.content = "hello world";
    imza::enqueue_user_modal(*env.state, viewer);
    CHECK(render_flat().find("Preview") != std::string::npos);
    imza::close_modal(*env.state);
    (void)root->Render();

    imza::enqueue_user_modal(
        *env.state, imza::SettingsModal::on(imza::SettingsTabId::SKILLS));
    CHECK(render_flat().find("Settings") != std::string::npos);
    REQUIRE(root->OnEvent(ftxui::Event::Escape));
    CHECK(env.session->modal_kind() == 0);
}
