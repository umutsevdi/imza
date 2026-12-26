#include "app/application_state.h"
#include "common/util.h"
#include "platform/credential_subsystem.h"
#include "providers/pricing.h"
#include "providers/provider_store.h"
#include "runtime/subagent_subsystem.h"
#include "ui/ui.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace imza {
using namespace ftxui;

namespace {

    constexpr std::size_t CONTEXT_BAR_CELLS  = 10;
    constexpr std::uint64_t CONTEXT_WARN_PCT = 60;
    // Mirrors the compaction trigger in turn_runner.cpp; kept as a separate
    // constant because the UI must not depend on turn internals.
    constexpr std::uint64_t CONTEXT_DANGER_PCT = 80;

    std::string context_bar(std::uint64_t pct)
    {
        const std::size_t filled = static_cast<std::size_t>(
            std::min(std::max<std::uint64_t>(pct * CONTEXT_BAR_CELLS / 100, 1),
                static_cast<std::uint64_t>(CONTEXT_BAR_CELLS)));
        std::string bar;
        for (std::size_t i = 0; i < CONTEXT_BAR_CELLS; ++i) {
            bar += i < filled ? "█" : "░";
        }
        return bar;
    }

    Color context_fill_color(std::uint64_t pct)
    {
        if (pct >= CONTEXT_DANGER_PCT) {
            return HL_RED;
        }
        return pct >= CONTEXT_WARN_PCT ? HL_YELLOW : PANEL_FG_DIM;
    }

    class StatusLine : public ComponentBase {
    public:
        StatusLine(std::shared_ptr<ApplicationState> state, LayoutFn layout,
            WorkflowFn workflow)
            : _state(std::move(state))
            , _layout(std::move(layout))
            , _workflow(std::move(workflow))
        {
            _workspace_subscription
                = _state->environment->subscribe_to_workspace_change([this] {
                      _cwd_dirty.store(true);
                      animation::RequestAnimationFrame();
                  });
            _repository_subscription
                = _state->environment->subscribe_to_repository_change(
                    [] { animation::RequestAnimationFrame(); });
            _subagent_subscription = _state->subagents->subscribe_to_change(
                [](const SubagentEvent&) {
                    animation::RequestAnimationFrame();
                });
            _compaction_subscription
                = _state->session->subscribe_to_compaction_change(
                    [] { animation::RequestAnimationFrame(); });
            _provider_subscription = _state->providers->subscribe_to_change(
                [this] {
                    _provider_dirty.store(true);
                    animation::RequestAnimationFrame();
                });
            _credential_subscription
                = _state->credentials->subscribe_to_change(
                    [] { animation::RequestAnimationFrame(); });
        }

        Element OnRender() override
        {
            _sync_provider_caches();
            const StatusConfigView config     = _state->providers->status();
            const Session::StatusView session = _state->session->status_view();
            const LayoutCtx ctx               = _layout();
            const bool wide           = ctx.kind == LayoutCtx::Kind::WIDE;
            const WorkflowPhase phase = _workflow();
            std::string mode_label;
            Color mode_color;
            switch (phase) {
            case WorkflowPhase::PLAN:
                mode_label = " PLAN ";
                mode_color = HL_GREEN;
                break;
            case WorkflowPhase::BUILD:
                mode_label = " BUILD ";
                mode_color = HL_RED;
                break;
            case WorkflowPhase::REVIEW:
                mode_label = " REVIEW ";
                mode_color = HL_CYAN;
                break;
            }
            Element mode = text(std::move(mode_label)) | bold
                | color(PANEL_COLOR_FOCUS) | bgcolor(mode_color);
            const std::string& active_model = config.active_model;

            const auto repository = _state->environment->repository();
            Elements bar;
            bar.push_back(std::move(mode));
            if (!active_model.empty()) {
                bar.push_back(text(" · " + active_model) | color(PANEL_FG_DIM));
                if (!config.reasoning_effort.empty()
                    && config.reasoning_effort != "off" && wide) {
                    const std::string shown
                        = to_config_effort(config.reasoning_effort);
                    const Color effort_color
                        = shown == "high" ? HL_GREEN : PANEL_FG;
                    bar.push_back(
                        text(" (" + shown + ")") | color(effort_color));
                }
            }
            if (session.last.prompt > 0 || session.totals.total > 0) {
                const std::uint64_t used = session.last.prompt;
                const std::uint64_t window
                    = _active_context_limit(active_model);
                if (window > 0) {
                    const std::uint64_t pct = used * 100 / window;
                    const std::string counts
                        = compact_number(used) + "/" + compact_number(window);
                    bar.push_back(text(wide ? " · " + counts + "  " : " · ")
                        | color(PANEL_FG_DIM));
                    bar.push_back(text(context_bar(pct))
                        | color(context_fill_color(pct)));
                } else {
                    bar.push_back(text(" · " + compact_number(used) + " tok")
                        | color(PANEL_FG_DIM));
                }
            }
            if (session.total_cost > 0) {
                bar.push_back(text(" · " + money_text(session.total_cost))
                    | color(PANEL_FG_DIM));
            }
            const std::string tags = capability_tags(_capabilities);
            if (!tags.empty()) {
                bar.push_back(text(" · " + tags) | color(PANEL_FG_DIM));
            }
            bar.push_back(filler());
            // The background-tasks spinner advances via OnAnimation
            // accumulation; the frame pulse keeps frames coming, so this
            // render must not re-request one.
            append_background_tasks(&bar, wide);
            if (wide) {
                bar.push_back(text(_cwd()) | color(PANEL_FG_DIM));
                if (repository && !repository->branch.empty()) {
                    bar.push_back(
                        text(" (" + repository->branch + ")") | italic);
                }
                bar.push_back(text("  "));
            }
            bar.push_back(text(wide ? " IMZA v" IMZA_VERSION " " : " IMZA ")
                | bold | bgcolor(PANEL_FG) | color(PANEL_COLOR));
            return hbox(std::move(bar)) | bgcolor(PANEL_COLOR_FOCUS)
                | color(PANEL_FG) | xflex;
        }

        void OnAnimation(animation::Params&) override
        {
            const auto now = std::chrono::steady_clock::now();
            // FTXUI's animation-request hysteresis rewrites its timing
            // reference whenever a request lands more than 33ms after the
            // previous animation, which the throttled wake loop always
            // does — callback durations are clipped, so steps accumulate
            // wall time instead. While nothing is shown, the reference
            // rebases without accumulating: the step freezes across the
            // gap rather than jumping by the hidden span.
            if (append_background_tasks(nullptr, false)) {
                _animation_ms
                    += std::chrono::duration_cast<std::chrono::milliseconds>(
                        now - _last_animation);
            }
            _last_animation = now;
        }

    private:
        struct BackgroundTask {
            std::string label;
            bool active;
        };

        // Spinner plus the active labels; returns true when anything is
        // shown, so the caller keeps the frame loop alive. Pass nullptr
        // to only ask.
        bool append_background_tasks(Elements* bar, bool wide) const
        {
            const std::size_t agents = _state->subagents->running_count(false);
            const BackgroundTask tasks[] = {
                { "Authenticating…", !_state->credentials->ready() },
                { "Caching…", !_state->environment->ready() },
                { "Compacting…", _state->session->compaction_running() },
                { std::to_string(agents) + (agents == 1 ? " agent" : " agents"),
                    agents > 0 },
            };
            bool any = false;
            std::string label;
            for (const BackgroundTask& task : tasks) {
                if (!task.active) {
                    continue;
                }
                if (any) {
                    label += " · ";
                }
                label += task.label;
                any = true;
            }
            if (!any || bar == nullptr) {
                return any;
            }
            bar->push_back(dim_spinner(
                static_cast<int>(_animation_ms.count() / SPINNER_FRAME_MS)));
            if (wide) {
                bar->push_back(text(" " + label) | color(PANEL_FG_DIM));
            }
            bar->push_back(text("  "));
            return true;
        }

        std::shared_ptr<ApplicationState> _state;
        LayoutFn _layout;
        WorkflowFn _workflow;
        std::chrono::steady_clock::time_point _last_animation
            = std::chrono::steady_clock::now();
        std::chrono::milliseconds _animation_ms { };
        std::string _last_model;
        ModelPricing _cached;
        std::optional<Capabilities> _capabilities;
        bool _capabilities_valid = false;
        std::atomic<bool> _provider_dirty { false };
        std::atomic<bool> _cwd_dirty { true };
        std::string _cwd_text;
        // Declared last so subscriptions disconnect before any state they
        // touch is destroyed.
        Signal<>::Subscription _workspace_subscription;
        Signal<>::Subscription _repository_subscription;
        Signal<const SubagentEvent&>::Subscription _subagent_subscription;
        Signal<>::Subscription _compaction_subscription;
        Signal<>::Subscription _provider_subscription;
        Signal<>::Subscription _credential_subscription;

        void _sync_provider_caches()
        {
            if (_provider_dirty.exchange(false)) {
                _last_model.clear();
                _capabilities_valid = false;
            }
            if (!_capabilities_valid) {
                _capabilities       = _compute_active_capabilities();
                _capabilities_valid = true;
            }
        }

        std::uint64_t _active_context_limit(const std::string& model)
        {
            const auto selection = _state->providers->active_selection();
            return selection ? _state->providers->context_limit_for(
                                   model, selection->connection_id)
                             : 0;
        }

        ModelPricing _cached_pricing(const std::string& model)
        {
            if (_last_model != model) {
                _last_model          = model;
                const auto selection = _state->providers->active_selection();
                _cached = selection ? _state->providers->pricing_for(
                                          model, selection->connection_id)
                                    : ModelPricing { };
            }
            return _cached;
        }

        std::optional<Capabilities> _compute_active_capabilities()
        {
            const auto selection = _state->providers->active_selection();
            if (!selection) {
                return std::nullopt;
            }
            return _state->providers
                ->model_metadata_for(selection->model, selection->connection_id)
                .capabilities;
        }

        std::string _abbreviate_home(const std::string& path)
        {
            const std::string home = home_dir();
            if (home.empty()) {
                return path;
            }
            if (path == home) {
                return "~";
            }
            if (path.rfind(home + "/", 0) == 0) {
                return "~" + path.substr(home.size());
            }
            return path;
        }

        std::string _cwd()
        {
            // current_path is a syscall: re-derive only when the workspace
            // changes (the only in-process source of chdir).
            if (_cwd_dirty.exchange(false)) {
                std::error_code ec;
                _cwd_text = _abbreviate_home(
                    std::filesystem::current_path(ec).string());
            }
            return _cwd_text;
        }
    };
} // namespace

ftxui::Component make_status_line(std::shared_ptr<ApplicationState> state,
    LayoutFn layout, WorkflowFn workflow)
{
    return ftxui::Make<StatusLine>(
        std::move(state), std::move(layout), std::move(workflow));
}
} // namespace imza
