#include "flow_internal.h"

#include "common/util.h"
#include "conversation/transcript.h"
#include "permissions/filesystem_gate.h"
#include "platform/command_runner.h"
#include "turn/delegation.h"
#include "turn/prompt_store.h"
#include "workspace/file_ops.h"
#include "workspace/review_subsystem.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace imza {
namespace {

    constexpr std::size_t FALLBACK_REVIEW_PASS_PROMPT_BYTES = 200 * 1024;
    constexpr std::uint64_t MIN_REVIEW_CONTEXT_LIMIT        = 16384;
    constexpr std::size_t BYTES_PER_TOKEN                   = 3;
    constexpr std::chrono::seconds REVIEW_PASS_TIMEOUT { 300 };

    void notify_review_pass(
        ApplicationState& state, ReviewPass pass, bool success)
    {
        detail::notify_user(state,
            detail::AgentNotification::REVIEW_PASS_FINISHED,
            pass == ReviewPass::HANDOFF
                ? (success ? "Handoff report ready" : "Handoff report failed")
                : (success ? "AI review finished" : "AI review failed"));
    }

    std::size_t review_input_limit(
        const ProviderStore& providers, const ProviderSelection& selection)
    {
        const std::uint64_t window = providers.context_limit_for(
            selection.model, selection.connection_id);
        if (window < MIN_REVIEW_CONTEXT_LIMIT) {
            return FALLBACK_REVIEW_PASS_PROMPT_BYTES;
        }
        return static_cast<std::size_t>(window / 2 * BYTES_PER_TOKEN);
    }

    std::string export_slug(std::string_view title)
    {
        std::string slug;
        bool pending_dash = false;
        for (const unsigned char ch : title) {
            if (!std::isalnum(ch)) {
                pending_dash = !slug.empty();
                continue;
            }
            if (pending_dash) {
                slug += '-';
                pending_dash = false;
            }
            slug += static_cast<char>(std::tolower(ch));
            if (slug.size() >= 60) {
                break;
            }
        }
        return slug;
    }

    std::string editor_command(const std::filesystem::path& path)
    {
#if defined(_WIN32)
        return "cmd /c start \"\" " + shell_quote(path.string());
#elif defined(__APPLE__)
        return "open -t " + shell_quote(path.string());
#else
        return "xdg-open " + shell_quote(path.string());
#endif
    }

    std::string git_error_line(std::string_view output)
    {
        for (const std::string& line : split_lines(output)) {
            if (!trim(line).empty()) {
                return line;
            }
        }
        return "git did not explain the failure.";
    }

    void report_git_action(ApplicationState& state,
        const GitActionResult& result, std::string_view success_prefix,
        std::string_view failure_prefix,
        std::string_view up_to_date_message = { })
    {
        if (state.notifications == nullptr) {
            return;
        }
        if (result.ok && result.up_to_date) {
            state.notifications->publish(
                false, std::string(up_to_date_message));
            return;
        }
        state.notifications->publish(!result.ok,
            result.ok
                ? std::string(success_prefix) + result.output + "."
                : std::string(failure_prefix) + git_error_line(result.output));
    }

} // namespace

std::optional<std::size_t> run_review_pass(
    ApplicationState& state, ReviewPassRequest request, std::string& error)
{
    const ReviewSubsystem::Snapshot snapshot = state.review->snapshot();
    const bool running = request.pass == ReviewPass::HANDOFF
        ? snapshot.handoff.task_id.has_value()
        : snapshot.findings.task_id.has_value();
    if (running) {
        error = request.label + " is already running.";
        return std::nullopt;
    }
    if (snapshot.status != ReviewSubsystem::LoadStatus::LOADED
        || !snapshot.review || snapshot.review->files.empty()) {
        error = "There are no changes to review.";
        return std::nullopt;
    }
    auto selection = state.providers->subagent_selection(SubagentRole::BASIC);
    if (!selection) {
        selection = state.providers->active_selection();
    }
    if (!selection) {
        error = NO_MODEL_SELECTED;
        return std::nullopt;
    }
    const std::size_t input_limit
        = review_input_limit(*state.providers, *selection);
    if (request.prompt.size() > input_limit) {
        error = request.label
            + " is too large (limit: " + std::to_string(input_limit / 1024)
            + " KiB). Reduce the diff or review it in smaller commits.";
        return std::nullopt;
    }
    auto transcript                 = std::make_shared<Session>();
    std::string retry_prompt        = request.prompt;
    ProviderSelection pass_selection = *selection;
    if (!request.retry || pass_selection.reasoning_effort.empty()) {
        pass_selection.reasoning_effort = "off";
    }
    const SubagentHandle handle = state.delegation->run_subagent(
        std::move(request.prompt), std::move(pass_selection),
        SubagentOptions { .visible = false,
            .bare_system           = true,
            .timeout               = REVIEW_PASS_TIMEOUT,
            .transcript            = std::move(transcript) },
        [state_ptr = &state, pass = request.pass, label = request.label,
            prompt = std::move(retry_prompt), retry = request.retry,
            complete = std::move(request.complete)](
            const SubagentResult& result) mutable {
            state_ptr->post([state_ptr, pass] {
                state_ptr->review->set_pass_task(pass, std::nullopt);
            });
            if (result.status == Status::CANCELLED) {
                return;
            }
            const bool truncated = result.status == Status::TRUNCATED;
            if (result.status != Status::OK && !truncated) {
                state_ptr->session->set_error(
                    label + " failed: " + error_text(result.status));
                notify_review_pass(*state_ptr, pass, false);
                return;
            }
            std::string parse_error;
            if (!truncated) {
                parse_error = complete(result.output);
                if (parse_error.empty()) {
                    notify_review_pass(*state_ptr, pass, true);
                    return;
                }
            }
            if (!retry) {
                state_ptr->session->set_error(
                    truncated ? error_text(Status::TRUNCATED) : parse_error);
                notify_review_pass(*state_ptr, pass, false);
                return;
            }
            const std::string failure_message
                = truncated ? error_text(Status::TRUNCATED) : parse_error;
            state_ptr->post([state_ptr, pass, label, prompt,
                                complete = std::move(complete),
                                failure_message]() mutable {
                std::string retry_error;
                const std::optional<std::size_t> rerun
                    = run_review_pass(*state_ptr,
                        ReviewPassRequest { .pass = pass,
                            .prompt               = prompt,
                            .label                = label,
                            .complete             = std::move(complete),
                            .retry                = false },
                        retry_error);
                if (!rerun) {
                    state_ptr->session->set_error(
                        retry_error.empty() ? failure_message : retry_error);
                    notify_review_pass(*state_ptr, pass, false);
                }
            });
        });
    state.review->set_pass_task(request.pass, handle.id);
    return handle.id;
}

bool cancel_review_pass(ApplicationState& state, ReviewPass pass)
{
    const ReviewSubsystem::Snapshot snapshot = state.review->snapshot();
    const ReviewPassState& current
        = pass == ReviewPass::HANDOFF ? snapshot.handoff : snapshot.findings;
    if (!current.task_id) {
        return false;
    }
    return state.subagents->cancel(*current.task_id);
}

void run_ai_review(ApplicationState& state)
{
    const ReviewSubsystem::Snapshot snapshot = state.review->snapshot();
    if (snapshot.status != ReviewSubsystem::LoadStatus::LOADED
        || snapshot.review->files.empty()) {
        state.session->set_error("There are no changes to review.");
        return;
    }
    std::string prompt = format_ai_review_prompt(
        state.prompts->review(), *snapshot.review, snapshot.comments);
    std::string error;
    (void)run_review_pass(state,
        ReviewPassRequest { .pass = ReviewPass::FINDINGS,
            .prompt               = std::move(prompt),
            .label                = "AI review",
            .complete =
                [state_ptr = &state](std::string output) {
                    const ReviewSubsystem::Snapshot current
                        = state_ptr->review->snapshot();
                    if (!current.review) {
                        return std::string { };
                    }
                    AiReviewParseResult parsed
                        = parse_ai_review_response(output, *current.review);
                    if (auto* parse_error
                        = std::get_if<std::string>(&parsed)) {
                        return std::move(*parse_error);
                    }
                    std::vector<ReviewCommentDraft> drafts = std::move(
                        std::get<std::vector<ReviewCommentDraft>>(parsed));
                    const std::size_t count = drafts.size();
                    state_ptr->review->add_comments(std::move(drafts));
                    if (state_ptr->notifications) {
                        state_ptr->notifications->publish(false,
                            count == 1 ? "AI review found 1 finding."
                                       : "AI review found "
                                    + std::to_string(count) + " findings.");
                    }
                    return std::string { };
                } },
        error);
    if (!error.empty()) {
        state.session->set_error(std::move(error));
    }
}

bool send_review_comments_to_plan(
    ApplicationState& state, std::function<void()> before_submit)
{
    if (state.review->snapshot().findings.task_id) {
        return false;
    }
    const std::vector<ReviewComment> comments = state.review->comments();
    if (comments.empty()) {
        state.session->set_error("Add a review comment before sending.");
        return false;
    }
    if (!state.providers->active_selection()) {
        state.session->set_error(NO_MODEL_SELECTED);
        return false;
    }
    std::string prompt = format_review_plan_prompt(
        state.prompts->review_plan(), comments);
    if (before_submit) {
        before_submit();
    }
    submit(state, std::move(prompt));
    state.review->clear_comments();
    return true;
}

void run_handoff(ApplicationState& state)
{
    const ReviewSubsystem::Snapshot snapshot = state.review->snapshot();
    if (!snapshot.review) {
        state.session->set_error("There are no changes to report on.");
        return;
    }
    const SessionSnapshot session = state.session->snapshot();
    const std::string prompt      = format_handoff_prompt(
        state.prompts->handoff(), session, *snapshot.review);
    std::string error;
    (void)run_review_pass(state,
        ReviewPassRequest { .pass = ReviewPass::HANDOFF,
            .prompt               = std::move(prompt),
            .label                = "Handoff report",
            .complete
            = [state_ptr = &state](std::string output) -> std::string {
                std::string report { trim(std::move(output)) };
                if (report.empty()) {
                    return std::string(
                        "The handoff document came back empty.");
                }
                report += "\n";
                state_ptr->session->append_handoff_report(std::move(report));
                if (state_ptr->notifications) {
                    state_ptr->notifications->publish(
                        false, "Handoff report saved.");
                }
                return std::string { };
            } },
        error);
    if (!error.empty()) {
        state.session->set_error(std::move(error));
    }
}

void stage_file(ApplicationState& state, std::string path, bool staged,
    std::function<void()> on_failed)
{
    state.environment->stage(path, staged, state.post,
        [&state, on_failed = std::move(on_failed)](GitActionResult result) {
            if (result.ok) {
                return;
            }
            if (on_failed) {
                on_failed();
            }
            state.session->set_error(
                "Could not update the index: " + result.output);
        });
}

void stage_many_files(ApplicationState& state, std::vector<std::string> paths,
    bool staged, std::function<void()> on_failed)
{
    state.environment->stage_many(std::move(paths), staged, state.post,
        [&state, verb = staged ? "stage" : "unstage",
            on_failed = std::move(on_failed)](GitActionResult result) {
            if (result.ok) {
                return;
            }
            if (on_failed) {
                on_failed();
            }
            state.session->set_error(std::string("Could not ") + verb
                + " the changes: " + result.output);
        });
}

void open_subagent_viewer(
    ApplicationState& state, std::size_t id, std::string label)
{
    if (!state.delegation) {
        return;
    }
    SubagentChat chat = state.delegation->subagent_chat(id, std::move(label));
    ViewerModal vm;
    vm.title        = std::move(chat.title);
    vm.content      = std::move(chat.transcript);
    vm.lang         = "markdown";
    vm.start_line   = 1;
    vm.line_numbers = true;
    vm.save_name    = "subagent";
    enqueue_user_modal(state, std::move(vm));
}

void jump_to_review_file(ApplicationState& state, std::string path)
{
    if (state.review) {
        state.review->request_file_jump(std::move(path));
    }
}

void jump_to_review_comment(ApplicationState& state, std::size_t id)
{
    if (state.review) {
        state.review->request_jump(id);
    }
}

void export_viewer_and_notify(
    ApplicationState& state, const ViewerModal& payload)
{
    std::string error;
    const std::string path = export_viewer_content(state, payload, error);
    if (!state.notifications) {
        return;
    }
    if (!error.empty()) {
        state.notifications->publish(true, std::move(error));
        return;
    }
    state.notifications->publish(false, "Exported to " + path);
}

void open_commit_modal(ApplicationState& state)
{
    if (state.is_sidechat) {
        open_commit_modal(*state.parent_state);
        return;
    }
    const auto repository = state.environment->repository();
    const bool has_staged = repository
        && std::ranges::any_of(repository->changed_files,
            [](const ChangedFile& file) { return is_staged(file); });
    if (!has_staged) {
        state.session->set_error("Stage at least one file before committing.");
        return;
    }
    enqueue_user_modal(state, CommitModal { });
}

void push_and_notify(ApplicationState& state)
{
    state.environment->push(state.post, [&state](GitActionResult result) {
        report_git_action(
            state, result, "Pushed ", "Push failed: ", "Already up to date.");
    });
}

void commit_and_notify(ApplicationState& state, std::string message, bool push,
    std::function<void(bool)> on_committed)
{
    state.environment->commit(std::move(message), state.post,
        [&state, post = state.post, push,
            on_committed = std::move(on_committed)](GitActionResult committed) {
            report_git_action(
                state, committed, "Committed ", "Commit failed: ");
            if (on_committed) {
                on_committed(committed.ok);
            }
            if (!committed.ok || !push) {
                return;
            }
            state.environment->push(post, [&state](GitActionResult pushed) {
                report_git_action(state, pushed, "Pushed ",
                    "Push failed: ", "Already up to date.");
            });
        });
}

std::string export_viewer_content(
    ApplicationState& state, const ViewerModal& payload, std::string& error)
{
    const auto workspace = state.environment->workspace();
    if (!workspace) {
        error = "The workspace is not ready.";
        return { };
    }
    const std::filesystem::path root
        = workspace->project_root.value_or(workspace->working_directory);
    const std::string name = format_local_time("%Y%m%d-%H%M%S") + "-"
        + export_slug(
            payload.save_name.empty() ? payload.title : payload.save_name);
    const std::string path = (root / ".imza" / (name + ".md")).string();
    const WriteFileRequest request { path, payload.content };
    const FilesystemEvaluation evaluation = evaluate_filesystem_request(
        request, permission_context_for(state, SessionMode::BUILD));
    if (evaluation.decision.kind != PermissionDecision::Kind::ACCEPT) {
        error = "Cannot export: " + evaluation.decision.reason;
        return { };
    }
    std::string write_error;
    if (!save_text(filesystem_target(*evaluation.request).string(),
            payload.content, write_error)) {
        error = "Could not export: " + write_error;
        return { };
    }
    if (!spawn_detached_command(editor_command(path))) {
        error = "Exported to " + path + " but the editor could not start.";
        return { };
    }
    return path;
}

} // namespace imza
