#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "common/types.h"
#include "permissions/permission_store.h"

namespace imza {

class Environment;
class McpSubsystem;
struct SystemEnvironment;
struct WorkspaceEnvironment;

struct PermissionContext {
    std::shared_ptr<const SystemEnvironment> system       = { };
    std::shared_ptr<const WorkspaceEnvironment> workspace = { };
    PermissionStore::Snapshot grants                      = { };
    SessionMode mode                                      = SessionMode::PLAN;
    // Loaded skills' directories: reading under one is implied by the
    // skill's approval; writing there is not.
    std::vector<std::filesystem::path> skill_directories = { };
    // MCP inventory for the load_mcp gate; null when the run has no MCP.
    const McpSubsystem* mcp = nullptr;
    // Model-facing subagent tool task ceiling; 0 disables delegation.
    int max_subagents                        = MAX_SUBAGENT_TASKS;
    WebAccessMode web_access                 = WebAccessMode::RELAXED;
    std::vector<std::string> denied_domains  = { };
};

struct PermissionDecision {
    enum class Kind { ACCEPT, ASK, REJECT };

    Kind kind          = Kind::REJECT;
    std::string reason = { };
};

// Uniform evaluation contract shared by every permission gate (filesystem,
// shell, web). `request` carries the canonicalized request to execute on
// ACCEPT/ASK (nullopt on uncanonicalizable filesystem REJECT); `session_grants`
// carries the grants to install when the user approves for the session.
template <typename Request> struct GateEvaluation {
    PermissionDecision decision            = { };
    std::optional<Request> request         = std::nullopt;
    PermissionStore::Grants session_grants = { };
};

PermissionContext make_permission_context(const Environment& environment,
    const PermissionStore& permissions, SessionMode mode,
    std::vector<std::filesystem::path> skill_directories = { },
    const McpSubsystem* mcp = nullptr, int max_subagents = MAX_SUBAGENT_TASKS,
    WebAccessMode web_access                = WebAccessMode::RELAXED,
    std::vector<std::string> denied_domains = { });

} // namespace imza
