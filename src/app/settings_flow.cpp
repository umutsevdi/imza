#include "flow_internal.h"

#include "common/url.h"
#include "common/util.h"
#include "permissions/permission_store.h"
#include "permissions/shell_analysis.h"
#include "platform/config.h"
#include "mcp/mcp_subsystem.h"
#include "workspace/skill_subsystem.h"
#include "workspace/skills.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace imza {
namespace {

    bool mutate_mcp_config(
        ApplicationState& state, const std::function<bool(Config&)>& mutate)
    {
        if (state.config->update(mutate) != ConfigUpdateResult::UPDATED) {
            return false;
        }
        if (state.mcp) {
            state.mcp->reload(state.config->snapshot()->mcp_servers);
        }
        return true;
    }

    std::vector<PermissionGrant> allow_grants_view(
        const ApplicationState& state)
    {
        std::vector<PermissionGrant> out;
        const auto config = state.config->snapshot();
        for (const std::filesystem::path& directory : config->allow.directories) {
            out.emplace_back(directory);
        }
        for (const ShellCommandGrant& command : config->allow.commands) {
            out.emplace_back(command);
        }
        for (const std::string& domain : config->allow.domains) {
            out.emplace_back(WebGrant { domain, WebGrant::Access::READ_WRITE });
        }
        return out;
    }

    template <typename T>
    bool allow_remove(
        ApplicationState& state, T AllowConfig::* member, std::size_t index)
    {
        const bool removed = state.config->update([member, index](Config& cfg) {
            auto& entries = cfg.allow.*member;
            if (index >= entries.size()) {
                return false;
            }
            entries.erase(
                entries.begin() + static_cast<std::ptrdiff_t>(index));
            return true;
        }) == ConfigUpdateResult::UPDATED;
        if (!removed) {
            state.session->set_error("Failed to save permission grants.");
            return false;
        }
        return true;
    }

} // namespace

namespace detail {

    SettingsModal settings_modal_for(
        const ApplicationState& state, SettingsTabId tab)
    {
        SettingsModal modal = SettingsModal::on(tab);
        if (tab == SettingsTabId::SKILLS) {
            modal.skills = skills_entries(state);
        }
        return modal;
    }

} // namespace detail

std::vector<SkillsEntry> skills_entries(const ApplicationState& state)
{
    std::vector<SkillsEntry> entries;
    const std::vector<Skill> catalog = state.environment->skills();
    const Config config              = state.providers->config();
    for (const Skill& skill : catalog) {
        const std::string root
            = skill.scope == Skill::Scope::PROJECT && skill.project_root
            ? skill.project_root->string()
            : std::string { };
        entries.push_back({ skill.name, skill.description, root,
            skill_policy(config, skill), skill.bundled });
    }
    return entries;
}

void mcp_add_server(ApplicationState& state, const McpServerConfig& server)
{
    if (!mutate_mcp_config(state, [&server](Config& cfg) {
            return cfg.mcp_servers.insert_or_assign(server.id, server).second;
        })) {
        return;
    }
    if (state.mcp) {
        state.mcp->connect(server.id);
    }
}

bool mcp_remove_server(ApplicationState& state, const std::string& id)
{
    return mutate_mcp_config(
        state, [&id](Config& cfg) { return cfg.mcp_servers.erase(id) != 0; });
}

bool mcp_set_server_autoload(
    ApplicationState& state, const std::string& id, bool autoload)
{
    return mutate_mcp_config(state, [id, autoload](Config& cfg) {
        const auto found = cfg.mcp_servers.find(id);
        if (found == cfg.mcp_servers.end()) {
            return false;
        }
        found->second.autoload = autoload;
        return true;
    });
}

bool mcp_begin_server_sign_in(
    ApplicationState& state, const McpServerConfig& server)
{
    if (!mutate_mcp_config(state, [&server](Config& cfg) {
            return cfg.mcp_servers.insert_or_assign(server.id, server).second;
        })) {
        return false;
    }
    if (state.mcp) {
        state.mcp->sign_in(server.id);
    }
    return true;
}

void mcp_connect(ApplicationState& state, const std::string& id)
{
    if (state.mcp) {
        state.mcp->connect(id);
    }
}

void mcp_disconnect(ApplicationState& state, const std::string& id)
{
    if (state.mcp) {
        state.mcp->disconnect(id);
    }
}

void mcp_sign_in(ApplicationState& state, const std::string& id)
{
    if (state.mcp) {
        state.mcp->sign_in(id);
    }
}

void mcp_cancel_sign_in(ApplicationState& state, const std::string& id)
{
    if (state.mcp) {
        state.mcp->cancel_sign_in(id);
    }
}

bool save_skill_policies(
    ApplicationState& state, const SkillPolicyChanges& changes)
{
    const ConfigUpdateResult updated
        = state.config->update([&changes](Config& config) {
              apply_skill_policies(config, changes);
              return true;
          });
    if (updated == ConfigUpdateResult::FAILURE) {
        state.session->set_error("Failed to save skill policies.");
        return false;
    }
    return true;
}

void remove_skill_by_name(ApplicationState& state, const std::string& name)
{
    if (!state.skill_subsystem) {
        return;
    }
    for (const Skill& skill : state.environment->skills()) {
        if (skill.name == name) {
            state.skill_subsystem->remove_path(skill.path);
            return;
        }
    }
}

void search_remote_skills(ApplicationState& state, const std::string& query)
{
    if (state.skill_subsystem) {
        state.skill_subsystem->search(query);
    }
}

void install_remote_skill(ApplicationState& state, const RemoteSkill& skill)
{
    if (state.skill_subsystem) {
        state.skill_subsystem->install(skill);
    }
}

MigrationApplied import_migration(
    ApplicationState& state, const std::string& source_id, std::string& error)
{
    std::vector<std::string> known;
    for (const auto& [id, label] : state.providers->provider_options()) {
        std::ignore = label;
        known.push_back(id);
    }
    MigrationBundle bundle = parse_migration_source(source_id, known);
    MigrationApplied applied;
    const ConfigUpdateResult result = state.config->update([&](Config& latest) {
        applied = apply_migration(latest, bundle);
        return applied.any();
    });
    if (result == ConfigUpdateResult::FAILURE) {
        error = "Could not write the configuration.";
    } else if (!bundle.error.empty()) {
        error = bundle.error;
    } else if (!bundle.export_error.empty()) {
        error = bundle.export_error;
    }
    state.providers->start_model_fetches();
    return applied;
}

bool allow_add_directory(
    ApplicationState& state, const std::string& path, std::string& error)
{
    const std::string trimmed(trim(path));
    if (trimmed.empty()) {
        error = "Enter a directory to allow.";
        return false;
    }
    std::filesystem::path directory = path_from_utf8(expand_user_path(trimmed));
    if (directory.is_relative()) {
        directory
            = state.environment->workspace()->working_directory / directory;
    }
    if (!std::filesystem::is_directory(directory)) {
        error = "Not a directory: " + trimmed;
        return false;
    }
    std::error_code fs_error;
    const std::filesystem::path canonical
        = std::filesystem::weakly_canonical(directory, fs_error);
    if (fs_error) {
        error = "Cannot resolve: " + trimmed;
        return false;
    }
    for (const PermissionGrant& grant : allow_grants_view(state)) {
        if (grant_covers(grant, ExternalGrant { canonical })) {
            error = "Already covered by an existing grant.";
            return false;
        }
    }
    if (state.config->update([&canonical](Config& cfg) {
            if (std::ranges::contains(cfg.allow.directories, canonical)) {
                return false;
            }
            cfg.allow.directories.push_back(canonical);
            return true;
        })
        != ConfigUpdateResult::UPDATED) {
        error = "Could not save the configuration.";
        return false;
    }
    state.permissions->install({ ExternalGrant { canonical } });
    return true;
}

bool allow_add_command(
    ApplicationState& state, const std::string& command, std::string& error)
{
    const std::string trimmed(trim(command));
    if (trimmed.empty()) {
        error = "Enter a command to allow.";
        return false;
    }
    ShellCommandGrant grant;
    if (!validate_shell_command_grant(trimmed, grant, error)) {
        return false;
    }
    for (const PermissionGrant& stored : allow_grants_view(state)) {
        if (grant_covers(stored, grant)) {
            error = "Already covered by an existing grant.";
            return false;
        }
    }
    if (state.config->update([&grant](Config& cfg) {
            if (std::ranges::contains(cfg.allow.commands, grant)) {
                return false;
            }
            cfg.allow.commands.push_back(grant);
            return true;
        })
        != ConfigUpdateResult::UPDATED) {
        error = "Could not save the configuration.";
        return false;
    }
    state.permissions->install({ grant });
    return true;
}

bool allow_add_domain(
    ApplicationState& state, const std::string& domain, std::string& error)
{
    const std::string trimmed(trim(domain));
    if (trimmed.empty()) {
        error = "Enter a domain or host:port to allow.";
        return false;
    }
    std::string normalized;
    if (!domain_pattern_valid(trimmed, normalized)) {
        error = "Invalid domain pattern: " + trimmed;
        return false;
    }
    const WebGrant grant { normalized, WebGrant::Access::READ_WRITE };
    for (const PermissionGrant& stored : allow_grants_view(state)) {
        if (grant_covers(stored, grant)) {
            error = "Already covered by an existing grant.";
            return false;
        }
    }
    if (state.config->update([&normalized](Config& cfg) {
            if (std::ranges::contains(cfg.allow.domains, normalized)) {
                return false;
            }
            cfg.allow.domains.push_back(normalized);
            return true;
        })
        != ConfigUpdateResult::UPDATED) {
        error = "Could not save the configuration.";
        return false;
    }
    state.permissions->install({ grant });
    return true;
}

bool allow_remove_directory(ApplicationState& state, std::size_t index)
{
    return allow_remove(state, &AllowConfig::directories, index);
}

bool allow_remove_command(ApplicationState& state, std::size_t index)
{
    return allow_remove(state, &AllowConfig::commands, index);
}

bool allow_remove_domain(ApplicationState& state, std::size_t index)
{
    return allow_remove(state, &AllowConfig::domains, index);
}

bool save_preferences(
    ApplicationState& state, const std::function<bool(Config&)>& mutate)
{
    return state.config->update(mutate) != ConfigUpdateResult::FAILURE;
}

} // namespace imza
