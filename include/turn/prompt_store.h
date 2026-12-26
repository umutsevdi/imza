#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "common/subsystem.h"
#include "common/types.h"
#include "conversation/session.h"
#include "platform/config.h"
#include "workspace/environment.h"
#include "workspace/git.h"

namespace imza {

class McpSubsystem;
class ProviderStore;
class Session;

// Immutable prompt catalog loaded once at startup. A value type, not
// an Subsystem: no mutation, no threads, no notification.
class PromptStore {
public:
    explicit PromptStore(const std::filesystem::path& overrides = { });

    const std::string& system() const { return _system; }
    const std::string& subagent() const { return _subagent; }
    const std::string& subagent_research() const { return _subagent_research; }
    const std::string& subagent_build() const { return _subagent_build; }
    const std::string& title() const { return _title; }
    const std::string& compaction() const { return _compaction; }
    const std::string& make_skill() const { return _make_skill; }
    const std::string& review() const { return _review; }
    const std::string& review_plan() const { return _review_plan; }
    const std::string& handoff() const { return _handoff; }

private:
    std::string _system;
    std::string _subagent;
    std::string _subagent_research;
    std::string _subagent_build;
    std::string _title;
    std::string _compaction;
    std::string _make_skill;
    std::string _review;
    std::string _review_plan;
    std::string _handoff;
};

std::string build_system_prompt(const PromptStore& prompts,
    const SystemEnvironment* sys, const WorkspaceEnvironment* ws,
    const Config* config = nullptr);
std::string build_subagent_system_prompt(const PromptStore& prompts,
    const SystemEnvironment* sys, const WorkspaceEnvironment* ws,
    SubagentRole role, const Config* config = nullptr,
    const McpSubsystem* mcp = nullptr);
std::string title_prompt(const PromptStore& prompts, std::string_view request);
std::string current_mode_prompt(Session::Mode mode);
// Stable across a session's turns, changing only with configuration and
// loaded skills, so prefix-caching providers keep the conversation cached.
// Date and mode ride after the history in volatile_context_prompt.
std::string stable_system_prompt(const PromptStore& prompts,
    const Environment& environment, const ProviderStore& providers,
    const McpSubsystem* mcp, const Session& session);
std::string volatile_context_prompt(Session::Mode mode, std::string_view today);
// One plan-mode revise turn for the annotator: a fixed lead-in plus one
// bullet per note, located by the nearest heading above the pinned line and
// the current text of that line ("section > anchor" backticks). Notes whose
// line no longer exists are marked stale. Empty when there are no notes.
std::string format_plan_annotations_prompt(
    const std::vector<PlanNote>& notes, std::string_view document);
// One handoff-report turn: `instructions` plus a JSON payload carrying the
// latest plan, earlier revisions, user messages, build logs, and the final
// diff.
std::string format_handoff_prompt(std::string_view instructions,
    const SessionSnapshot& snapshot, const RepositoryReview& review);

} // namespace imza
