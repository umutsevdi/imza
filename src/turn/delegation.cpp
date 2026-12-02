#include "turn/delegation.h"
#include "app/application_state.h"
#include "common/types.h"
#include "common/util.h"
#include "network/json.h"
#include "tools/tool_args.h"
#include "turn/prompt_store.h"

#include <iterator>
#include <memory>
#include <thread>
#include <utility>

namespace imza {

namespace {

    std::string agent_label(std::size_t index, std::string_view mode_name)
    {
        std::string label = "Agent " + std::to_string(index + 1) + " (";
        label += mode_name;
        label += ")";
        return label;
    }

    std::string session_transcript(const Session& session)
    {
        const auto items  = session.items();
        std::size_t total = 0;
        for (const ConversationItem& item : *items) {
            if (const auto* user = std::get_if<UserTurn>(&item)) {
                total += user->text.size();
            } else if (const auto* assistant
                = std::get_if<AssistantTurn>(&item)) {
                total
                    += assistant->reasoning.size() + assistant->markdown.size();
            } else if (const auto* tool = std::get_if<ToolCall>(&item)) {
                total += tool->args.size();
                if (tool->result) {
                    total += tool->result->text.size();
                }
            }
        }
        std::string transcript;
        transcript.reserve(total + 64 * items->size());
        for (const ConversationItem& item : *items) {
            if (const auto* user = std::get_if<UserTurn>(&item)) {
                transcript += "## User\n\n" + user->text + "\n\n";
            } else if (const auto* assistant
                = std::get_if<AssistantTurn>(&item)) {
                if (!assistant->reasoning.empty()) {
                    transcript
                        += "## Reasoning\n\n" + assistant->reasoning + "\n\n";
                }
                if (!assistant->markdown.empty()) {
                    transcript
                        += "## Assistant\n\n" + assistant->markdown + "\n\n";
                }
            } else if (const auto* tool = std::get_if<ToolCall>(&item)) {
                transcript += "## Tool: " + tool->name + "\n\n";
                transcript += "```json\n" + tool->args + "\n```\n\n";
                if (tool->result) {
                    transcript
                        += "```text\n" + tool->result->text + "\n```\n\n";
                }
            }
        }
        return transcript;
    }

    std::string last_useful_output(const Session& session)
    {
        const auto items = session.items();
        for (auto it = items->rbegin(); it != items->rend(); ++it) {
            if (const auto* assistant = std::get_if<AssistantTurn>(&*it);
                assistant != nullptr && !assistant->markdown.empty()) {
                return assistant->markdown;
            }
            if (const auto* tool = std::get_if<ToolCall>(&*it); tool != nullptr
                && tool->result.has_value() && !tool->result->text.empty()) {
                return "Last completed tool output:\n\n```text\n"
                    + tool->result->text + "\n```";
            }
        }
        return { };
    }

} // namespace

Delegation::Delegation(ApplicationState& state, PostFn post,
    ModalRequestFn modal_request, TurnRunner& runner)
    : _state(&state)
    , _post(std::move(post))
    , _modal_request(std::move(modal_request))
    , _runner(runner)
{
}

void Delegation::submit_delegated(
    std::string text, const ProviderSelection& selection, Session::Mode mode)
{
    TurnSettings settings = make_turn_settings(selection, mode);
    _state->session->set_mode(mode);
    _state->session->clear_interrupt();
    const std::string task = text;
    _state->session->begin_send(std::move(text));
    const std::shared_ptr<Environment> env = _state->environment;
    const Config config                    = _state->providers->config();
    const SubagentRole role                = mode == Session::Mode::PLAN
        ? SubagentRole::RESEARCH
        : SubagentRole::BUILDER;
    std::vector<Message> history {
        { Message::Type::SYSTEM,
            build_subagent_system_prompt(*_state->prompts, env->system().get(),
                env->workspace().get(), role, &config, _state->mcp.get()) },
        { Message::Type::USER, task },
    };
    _runner.spawn(std::move(history), std::move(settings));
}

std::vector<SubagentHandle> Delegation::spawn_subagents(
    const std::vector<SubagentTaskRequest>& tasks, const ToolCallRequest& req)
{
    _state->subagents->supersede();
    std::vector<SubagentHandle> handles;
    handles.reserve(tasks.size());

    for (std::size_t index = 0; index < tasks.size(); ++index) {
        const SubagentTaskRequest& task = tasks[index];
        const std::string mode_name     = to_lower(task.mode);
        const Session::Mode mode
            = mode_name == "build" ? Session::Mode::BUILD : Session::Mode::PLAN;
        const SubagentRole role = mode == Session::Mode::BUILD
            ? SubagentRole::BUILDER
            : SubagentRole::RESEARCH;
        const auto selection    = _state->providers->subagent_selection(role);
        if (!selection) {
            break;
        }
        const std::string label           = agent_label(index, mode_name);
        const ProviderSelection& selected = *selection;
        const std::string prompt          = task.prompt;
        auto child_state                  = make_child_application_state(
            *_state, [](const std::function<void()>& action) { action(); },
            _runner.has_stream_override() ? _runner.stream_fn() : StreamFn { },
            [modal_request = _modal_request](ModalPayload payload) {
                return modal_request(std::move(payload));
            },
            label);
        std::shared_ptr<Session> child_session = child_state->session;
        handles.push_back(_state->subagents->start(
            prompt, selected.model, selected.reasoning_effort, true,
            [this, child_state, selected, prompt, mode](
                const std::stop_token& stop) mutable {
                child_state->delegation->submit_delegated(
                    prompt, selected, mode);
                using namespace std::chrono_literals;
                while (child_state->session->phase() != Session::Phase::IDLE) {
                    if (stop.stop_requested()
                        || _state->session->interrupt_requested()) {
                        child_state->session->request_interrupt();
                    }
                    std::this_thread::sleep_for(20ms);
                }
                const std::optional<AssistantTurn> answer
                    = child_state->session->last_assistant();
                const std::string error = child_state->session->error();
                if (!error.empty()) {
                    return SubagentResult { Status::API_ERROR,
                        last_useful_output(*child_state->session) };
                }
                return SubagentResult { Status::OK,
                    answer ? answer->markdown : std::string { } };
            },
            { }, child_session, label));
    }

    if (!handles.empty()) {
        std::vector<std::size_t> ids;
        ids.reserve(handles.size());
        for (const SubagentHandle& handle : handles) {
            ids.push_back(handle.id);
        }
        _post([this, req, ids] {
            _state->session->set_tool_subagents(req, ids);
        });
    }
    return handles;
}

std::vector<SubagentReport> Delegation::collect_subagents(
    const ToolCallRequest& req, const std::vector<SubagentHandle>& handles,
    long timeout)
{
    std::vector<SubagentReport> reports;
    std::vector<SubagentChat> chats;
    std::vector<FileChange> changes;
    reports.reserve(handles.size());

    const auto deadline = timeout < 0
        ? std::optional<std::chrono::steady_clock::time_point> { }
        : std::optional { std::chrono::steady_clock::now()
              + std::chrono::seconds(timeout) };

    // Folds a finished agent's edits and usage exactly once, so a later
    // read does not double-count.
    const auto fold_finished = [&](std::size_t id) {
        const auto task = _state->subagents->task(id);
        if (!task || !task->session) {
            return;
        }
        std::vector<FileChange> child_changes = task->session->drain_undo();
        changes.insert(changes.end(),
            std::make_move_iterator(child_changes.begin()),
            std::make_move_iterator(child_changes.end()));
        _state->session->add_usage(task->session->drain_usage());
        chats.push_back(SubagentChat {
            task->label.empty() ? "Agent " + std::to_string(id) : task->label,
            session_transcript(*task->session) });
    };

    for (const SubagentHandle& handle : handles) {
        SubagentReport report;
        report.id = handle.id;

        const bool finished
            = handle.completion.wait_for(std::chrono::seconds(0))
            == std::future_status::ready;
        if (!finished && timeout != 0
            && (!deadline || std::chrono::steady_clock::now() < *deadline)) {
            handle.completion.wait();
        }

        const bool done = handle.completion.wait_for(std::chrono::seconds(0))
            == std::future_status::ready;
        const auto task = _state->subagents->task(handle.id);
        if (!done) {
            report.status = "RUNNING";
            report.output = task && task->session
                ? last_useful_output(*task->session)
                : std::string { };
            reports.push_back(std::move(report));
            continue;
        }
        const SubagentResult result = handle.completion.get();
        report.status = result.status == Status::OK ? "OK" : "ERROR";
        report.output = result.output;
        reports.push_back(std::move(report));
        fold_finished(handle.id);
    }

    if (!changes.empty()) {
        _state->session->push_undo(std::move(changes));
    }
    if (!chats.empty()) {
        _post([this, req, chats = std::move(chats)]() mutable {
            _state->session->set_tool_subagent_chats(req, std::move(chats));
        });
    }
    return reports;
}

std::optional<SubagentReport> Delegation::stop_subagent(std::size_t id)
{
    const auto task = _state->subagents->task(id);
    if (!task) {
        return std::nullopt;
    }
    _state->subagents->cancel(id);
    SubagentReport report;
    report.id     = id;
    report.status = "STOPPED";
    report.output
        = task->session ? last_useful_output(*task->session) : task->output;
    return report;
}

SubagentChat Delegation::subagent_chat(std::size_t id, std::string title) const
{
    const auto found = _state->subagents->task(id);
    if (found == nullptr) {
        return { std::move(title), "No delegated-agent history is available." };
    }
    std::string transcript = "**Task:** " + found->prompt + "\n\n";
    if (found->session) {
        transcript += session_transcript(*found->session);
    } else {
        transcript += found->output;
    }
    if (found->state == SubagentTask::State::RUNNING) {
        transcript += "_Agent is still running._\n";
    }
    return { std::move(title), std::move(transcript) };
}

SubagentHandle Delegation::run_subagent(std::string prompt, std::string model,
    std::string variant, SubagentOptions options, SubagentCompleteFn complete)
{
    const auto selection = _state->providers->active_selection();
    Route route          = selection ? selection->route : Route { };
    const std::string connection_id
        = selection ? selection->connection_id : std::string { };
    if (model.empty() && selection) {
        model = selection->model;
    }
    if (variant.empty() && selection) {
        variant = selection->reasoning_effort;
    }
    const std::string task_prompt = prompt;
    const Config config           = _state->providers->config();
    if (options.transcript) {
        options.transcript->begin_send(task_prompt);
        options.transcript->append_assistant(model, variant);
    }
    const auto deadline = options.timeout > std::chrono::seconds { 0 }
        ? std::optional { std::chrono::steady_clock::now() + options.timeout }
        : std::nullopt;
    auto transcript     = options.transcript;
    return _state->subagents->start(
        std::move(prompt), model, variant, options.visible,
        [this, task_prompt, model, variant, route = std::move(route),
            connection_id, transcript, deadline, config,
            max_output_tokens = options.max_output_tokens,
            bare_system       = options.bare_system](
            const std::stop_token& stop) mutable {
            if (!connection_id.empty()) {
                route
                    = _state->providers->authenticated_route_for(connection_id,
                        route.dialect, _state->session->session_id());
            }
            if (model.empty() || route.api.empty()) {
                if (transcript) {
                    transcript->finish_session(
                        error_text(Status::CONFIG_ERROR));
                }
                return SubagentResult { Status::CONFIG_ERROR, { } };
            }
            ChatRequest req;
            req.model             = model;
            req.max_output_tokens = max_output_tokens;
            req.interrupted       = [stop, deadline] {
                return stop.stop_requested()
                    || (deadline
                        && std::chrono::steady_clock::now() >= *deadline);
            };
            // A bare pass carries its own instructions; the workspace
            // context in the full subagent prompt would be dead weight.
            if (bare_system) {
                req.messages = { { Message::Type::USER, task_prompt } };
            } else {
                req.messages
                    = { { Message::Type::SYSTEM,
                            build_subagent_system_prompt(*_state->prompts,
                                _state->environment->system().get(),
                                _state->environment->workspace().get(),
                                SubagentRole::RESEARCH, &config) },
                          { Message::Type::USER, task_prompt } };
            }
            apply_reasoning(
                req, route.dialect, variant, *_state->providers, connection_id);
            std::string output;
            // The stream reports terminal failures (truncation, provider
            // errors) through the callback, not the return status; capture
            // them so a cut-off reply is not parsed as a valid document.
            Status stream_error           = Status::OK;
            const StreamCallback callback = [&](const StreamEvent& event) {
                if (transcript) {
                    transcript->apply(event, ModelPricing { });
                }
                if (event.kind == StreamEvent::Kind::ERROR) {
                    stream_error = event.error;
                    return;
                }
                if (event.kind == StreamEvent::Kind::CONTENT_DELTA) {
                    output += event.text;
                }
            };
            Status status = _runner.run_stream(req, route, callback);
            if (status == Status::OK && stream_error != Status::OK) {
                status = stream_error;
            }
            if (stop.stop_requested()) {
                status = Status::CANCELLED;
            } else if (deadline
                && std::chrono::steady_clock::now() >= *deadline) {
                status = Status::TIMEOUT;
            }
            if (transcript) {
                transcript->finish_session(
                    status == Status::OK ? "" : error_text(status));
            }
            return SubagentResult { status, std::move(output) };
        },
        std::move(complete), std::move(transcript));
}

void Delegation::spawn_title(std::string input, TurnSettings settings)
{
    const std::string prompt = title_prompt(*_state->prompts, input);
    _state->subagents->start(
        prompt, settings.model, settings.reasoning_effort, false,
        [this, prompt, settings = std::move(settings)](
            const std::stop_token& stop) {
            ChatRequest req;
            req.model       = settings.model;
            req.temperature = 0.2;
            req.interrupted = [stop] { return stop.stop_requested(); };
            req.messages    = { { Message::Type::USER, prompt } };
            // A 3-7 word title needs no hidden thinking tokens.
            apply_reasoning(req, settings.route.dialect, "off",
                *_state->providers, settings.connection_id);
            std::string title;
            const StreamCallback cb = [&](const StreamEvent& event) {
                if (event.kind == StreamEvent::Kind::CONTENT_DELTA
                    && title.size() < 200) {
                    title += event.text;
                }
            };
            const Route route = _state->providers->authenticated_route_for(
                settings.connection_id, settings.route.dialect,
                _state->session->session_id());
            const Status status = stream(route, req, cb, nullptr);
            if (status != Status::OK) {
                return SubagentResult { status, { } };
            }
            return SubagentResult { Status::OK, std::move(title) };
        },
        [this](const SubagentResult& result) {
            if (result.status != Status::OK) {
                return;
            }
            std::string title         = std::string(trim(result.output));
            const std::size_t newline = title.find_first_of("\r\n");
            if (newline != std::string::npos) {
                title.erase(newline);
            }
            if (title.size() >= 2
                && ((title.front() == '"' && title.back() == '"')
                    || (title.front() == '\'' && title.back() == '\''))) {
                title = title.substr(1, title.size() - 2);
            }
            if (title.empty()) {
                return;
            }
            _post([this, title = std::move(title)]() mutable {
                _state->session->set_title(std::move(title));
            });
        });
}

} // namespace imza
