#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/permission_request.h"
#include "common/types.h"

namespace imza {

class CredentialSubsystem;

struct Connection {
    std::string id;
    std::string endpoint;
    std::string api_key;
    std::string refresh_token;
    std::int64_t expires_at = 0;
    std::string account_id;
    std::string label;
    std::map<std::string, ApiStandard> dialects;

    bool has_secret() const
    {
        return !api_key.empty() || !refresh_token.empty();
    }

    // Subscription connections pack access+refresh tokens into one JSON blob.
    std::string encode_secret() const;
    bool decode_secret(std::string_view stored);
};

inline std::string connection_key_for(
    std::string_view id, std::string_view label)
{
    return label.empty() ? std::string(id)
                         : std::string(id) + "/" + std::string(label);
}

inline std::string connection_key(const Connection& connection)
{
    return connection_key_for(connection.id, connection.label);
}

inline std::string credential_key(const Connection& connection)
{
    return "provider/" + connection_key(connection);
}

inline const Connection* find_connection(
    const std::vector<Connection>& connections, std::string_view key)
{
    for (const Connection& connection : connections) {
        if (connection_key(connection) == key) {
            return &connection;
        }
    }
    return nullptr;
}

struct LastUsed {
    std::string provider;
    std::string model;
};

struct McpOauthCredentials {
    std::string client_id;
    std::string client_secret;
    std::string issuer;
    std::string authorization_endpoint;
    std::string token_endpoint;
    std::string registration_endpoint;
    std::string scopes;
    std::string access_token;
    std::string refresh_token;
    std::int64_t expires_at = 0;

    bool has_tokens() const { return !access_token.empty(); }
    bool operator==(const McpOauthCredentials&) const = default;
};

struct McpServerConfig {
    std::string id = { };
    std::string label = { };
    std::string description = { };
    std::string type = "http";
    std::string catalog_id = { };
    std::string url = { };
    std::map<std::string, std::string> headers = { };
    std::string bearer_token = { };
    McpOauthCredentials oauth = { };
    std::string command = { };
    std::vector<std::string> args = { };
    std::map<std::string, std::string> env = { };
    std::string working_directory = { };
    bool enabled      = true;
    bool autoload     = false;
    long timeout_secs = 0;

    bool is_stdio() const { return type == "stdio"; }
};

enum class SubagentRole { BUILDER, RESEARCH, BASIC };

inline constexpr int MAX_SUBAGENT_TASKS = 8;

struct SubagentModelConfig {
    std::string provider;
    std::string model;
    std::string variant;
};

struct AllowConfig {
    std::vector<std::filesystem::path> directories;
    std::vector<ShellCommandGrant> commands;
    std::vector<std::string> domains;
};

struct DenyConfig {
    std::vector<std::string> domains;
};

struct Preferences {
    enum class Credentials { OS, PLAINTEXT };
    Credentials credentials = Credentials::OS;
    enum class UpdateChecks { DAILY, WEEKLY, OFF };
    UpdateChecks update_checks = UpdateChecks::DAILY;
    enum class TrimFrequency { NEVER, WEEKLY, MONTHLY };
    TrimFrequency trim_frequency = TrimFrequency::MONTHLY;
    enum class Sidebar { ALWAYS_ON, ADAPTIVE, OFF };
    Sidebar sidebar = Sidebar::ADAPTIVE;
    enum class StartMode { PLAN, BUILD, REVIEW };
    StartMode start_mode = StartMode::PLAN;
};

bool parse_start_mode(std::string_view text, Preferences::StartMode& out);

inline SessionMode initial_session_mode(Preferences::StartMode mode)
{
    return mode == Preferences::StartMode::BUILD ? SessionMode::BUILD
                                                 : SessionMode::PLAN;
}

inline std::chrono::days trim_age_days(Preferences::TrimFrequency frequency)
{
    switch (frequency) {
    case Preferences::TrimFrequency::NEVER: return std::chrono::days { 0 };
    case Preferences::TrimFrequency::WEEKLY: return std::chrono::days { 7 };
    case Preferences::TrimFrequency::MONTHLY: return std::chrono::days { 30 };
    }
    return std::chrono::days { 0 };
}

struct CapabilitiesConfig {
    WebAccessMode web = WebAccessMode::RELAXED;
    int subagents     = MAX_SUBAGENT_TASKS;
};

bool parse_web_access_mode(std::string_view text, WebAccessMode& out);
const char* web_access_mode_str(WebAccessMode mode);

struct Config {
    Preferences preferences;
    CapabilitiesConfig capabilities;
    std::vector<Connection> providers;
    std::optional<LastUsed> last_used;
    std::optional<std::string> reasoning_effort;
    std::map<SubagentRole, SubagentModelConfig> subagents;
    std::map<std::string, SkillPolicy> global_skills;
    std::map<std::string, std::map<std::string, SkillPolicy>> project_skills;
    std::map<std::string, McpServerConfig> mcp_servers;
    AllowConfig allow;
    DenyConfig deny;
    std::vector<std::string> instructions;
};

enum class ConfigUpdateResult { UPDATED, UNCHANGED, FAILURE };
using ConfigMutator = std::function<bool(Config&)>;

constexpr std::string_view subagent_default_variant(SubagentRole role)
{
    if (role == SubagentRole::BUILDER) {
        return "medium";
    }
    if (role == SubagentRole::RESEARCH) {
        return "low";
    }
    return "off";
}

Status load_config(const std::filesystem::path& path, Config& out,
    std::string* error = nullptr);
Status save_config(const std::filesystem::path& path, const Config& cfg,
    CredentialSubsystem* credentials = nullptr);
ConfigUpdateResult update_config(const std::filesystem::path& path,
    const Config& initial, const ConfigMutator& mutate,
    Config* result = nullptr, CredentialSubsystem* credentials = nullptr);

Status resolve_credentials(Config& cfg, const CredentialSubsystem& credentials);
// Must run before writing config.json so keychain saves never drop secrets.
Status sync_credentials(const Config& before, const Config& after,
    CredentialSubsystem& credentials);
bool adopt_legacy_credentials(const std::filesystem::path& path, Config& cfg,
    CredentialSubsystem& credentials);
void apply_skill_policies(Config& config, const SkillPolicyChanges& changes);

inline constexpr std::string_view CONFIG_SCHEMA_URL
    = "https://imza.run/config.schema.json";

std::filesystem::path data_dir(void);
inline std::filesystem::path config_path()
{
    return data_dir() / "config.json";
}
inline std::filesystem::path presets_path()
{
    return data_dir() / "presets.json";
}
inline std::filesystem::path sessions_dir() { return data_dir() / "sessions"; }
inline std::filesystem::path input_history_path()
{
    return data_dir() / "input-history.json";
}
inline std::filesystem::path update_state_path()
{
    return data_dir() / "update.json";
}
inline std::filesystem::path unattended_dir()
{
    return data_dir() / "unattended";
}
inline std::filesystem::path prompts_dir() { return data_dir() / "prompts"; }
std::optional<std::string> read_changelog(void);

std::vector<std::string> credential_prefetch_keys(
    const std::vector<Connection>& connections);
void adopt_config_credentials(
    const std::filesystem::path& path, CredentialSubsystem& store);

std::filesystem::path bundled_skills_directory(void);

} // namespace imza
