#include "platform/config.h"

#include "common/shell_policy.h"
#include "common/url.h"
#include "platform/credential_subsystem.h"
#include "platform/file_lock.h"
#include "platform/json_file.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <optional>
#include <set>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace imza {

// Glaze-reflected: must have external linkage (Clang/MSVC requirement).
// The keychain payload of a subscription connection, whose credential is a
// token pair rather than a single key.
struct CredentialBlob {
    std::string access_token;
    std::string refresh_token;
};

std::filesystem::path data_dir() { return xdg_data_dir() / "imza"; }

namespace {
#if defined(_WIN32)
    std::filesystem::path current_executable_path()
    {
        wchar_t buffer[MAX_PATH];
        const DWORD size = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
        if (size == 0 || size >= MAX_PATH) {
            return { };
        }
        return std::filesystem::path(buffer);
    }
#endif
} // namespace

std::filesystem::path bundled_skills_directory()
{
    // Override for tests and portable installations.
    if (const char* override_dir = std::getenv("IMZA_BUNDLED_SKILLS");
        override_dir && *override_dir) {
        return { override_dir };
    }
#if defined(_WIN32)
    const std::filesystem::path executable = current_executable_path();
    if (executable.empty()) {
        return { };
    }
    return executable.parent_path() / "skills";
#else
    return std::filesystem::path { IMZA_INSTALL_PREFIX } / IMZA_INSTALL_DOCDIR
        / "skills";
#endif
}

std::optional<std::string> read_changelog()
{
    const std::filesystem::path path
        = bundled_skills_directory() / "imza-docs" / "CHANGELOG.md";
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error) || error) {
        return std::nullopt;
    }
    std::optional<std::string> content = read_text_file(path);
    if (!content || content->empty()) {
        return std::nullopt;
    }
    return content;
}

namespace {

    template <typename Enum, std::size_t N>
    bool parse_enum(const std::array<std::pair<const char*, Enum>, N>& table,
        const std::string& text, Enum& out)
    {
        const auto found = std::find_if(table.begin(), table.end(),
            [&](const auto& entry) { return text == entry.first; });
        if (found == table.end()) {
            return false;
        }
        out = found->second;
        return true;
    }

    template <typename Enum, std::size_t N>
    const char* enum_str(
        const std::array<std::pair<const char*, Enum>, N>& table, Enum value,
        const char* fallback)
    {
        for (const auto& entry : table) {
            if (entry.second == value) {
                return entry.first;
            }
        }
        return fallback;
    }

    constexpr std::array<std::pair<const char*, ApiStandard>, 3> DIALECT_NAMES
        = { {
            { "openai", ApiStandard::OPENAI },
            { "openai-responses", ApiStandard::OPENAI_RESPONSES },
            { "anthropic", ApiStandard::ANTHROPIC },
        } };

    constexpr std::array<std::pair<const char*, SkillPolicy>, 3>
        SKILL_POLICY_NAMES = { {
            { "allow", SkillPolicy::ALLOW },
            { "ask", SkillPolicy::ASK },
            { "deny", SkillPolicy::DENY },
        } };

    constexpr std::array<std::pair<const char*, Preferences::Credentials>, 2>
        CREDENTIALS_NAMES = { {
            { "os", Preferences::Credentials::OS },
            { "plaintext", Preferences::Credentials::PLAINTEXT },
        } };

    constexpr std::array<std::pair<const char*, Preferences::UpdateChecks>, 3>
        UPDATE_CHECKS_NAMES = { {
            { "daily", Preferences::UpdateChecks::DAILY },
            { "weekly", Preferences::UpdateChecks::WEEKLY },
            { "off", Preferences::UpdateChecks::OFF },
        } };

    constexpr std::array<std::pair<const char*, Preferences::TrimFrequency>, 3>
        TRIM_FREQUENCY_NAMES = { {
            { "never", Preferences::TrimFrequency::NEVER },
            { "weekly", Preferences::TrimFrequency::WEEKLY },
            { "monthly", Preferences::TrimFrequency::MONTHLY },
        } };

    constexpr std::array<std::pair<const char*, Preferences::Sidebar>, 3>
        SIDEBAR_NAMES = { {
            { "always_on", Preferences::Sidebar::ALWAYS_ON },
            { "adaptive", Preferences::Sidebar::ADAPTIVE },
            { "off", Preferences::Sidebar::OFF },
        } };

    constexpr std::array<std::pair<const char*, Preferences::StartMode>, 3>
        START_MODE_NAMES = { {
            { "plan", Preferences::StartMode::PLAN },
            { "build", Preferences::StartMode::BUILD },
            { "review", Preferences::StartMode::REVIEW },
        } };

    constexpr std::array<std::pair<const char*, WebAccessMode>, 4>
        WEB_ACCESS_NAMES = { {
            { "no_protection", WebAccessMode::NO_PROTECTION },
            { "relaxed", WebAccessMode::RELAXED },
            { "strict", WebAccessMode::STRICT_MODE },
            { "off", WebAccessMode::OFF },
        } };

    template <typename Container>
    void set_if_nonempty(std::optional<Container>& dst, const Container& src)
    {
        if (!src.empty()) {
            dst = src;
        }
    }

    bool parse_dialect(const std::string& text, ApiStandard& out)
    {
        return parse_enum(DIALECT_NAMES, text, out);
    }

    const char* dialect_str(ApiStandard standard)
    {
        return enum_str(DIALECT_NAMES, standard, "openai");
    }

    bool parse_skill_policy(const std::string& text, SkillPolicy& out)
    {
        return parse_enum(SKILL_POLICY_NAMES, text, out);
    }

    const char* skill_policy_str(SkillPolicy policy)
    {
        return enum_str(SKILL_POLICY_NAMES, policy, "ask");
    }

} // namespace

// Glaze-reflected: must have external linkage (Clang/MSVC requirement).
// Wire-shaped mirrors of the config document: enums stay strings on
// the wire, so the stored structs carry the names and validation maps
// them after the parse (keeps per-field error messages).
struct StoredConnection {
    std::optional<std::string> id;
    // Legacy key superseded by "id"; used only when "id" is absent.
    std::optional<std::string> provider_id;
    std::optional<std::string> endpoint;
    std::optional<std::string> api_key;
    std::optional<std::string> refresh_token;
    std::optional<std::int64_t> expires_at;
    std::optional<std::string> account_id;
    std::optional<std::string> label;
    std::optional<std::map<std::string, std::string>> dialects;
};

struct StoredModelChoice {
    std::optional<std::string> provider;
    std::optional<std::string> model;
    std::optional<std::string> reasoning_effort;
};

struct StoredModels {
    std::optional<StoredModelChoice> main;
    std::optional<StoredModelChoice> builder;
    std::optional<StoredModelChoice> researcher;
    std::optional<StoredModelChoice> basic;
    // Legacy alias for `basic`; read only when `basic` is absent.
    std::optional<StoredModelChoice> reviewer;
};

struct StoredSkills {
    std::optional<std::map<std::string, std::string>> global;
    std::optional<std::map<std::string, std::map<std::string, std::string>>>
        projects;
};

struct StoredMcpOauth {
    std::optional<std::string> client_id;
    std::optional<std::string> client_secret;
    std::optional<std::string> issuer;
    std::optional<std::string> authorization_endpoint;
    std::optional<std::string> token_endpoint;
    std::optional<std::string> registration_endpoint;
    std::optional<std::string> scopes;
    std::optional<std::string> access_token;
    std::optional<std::string> refresh_token;
    std::optional<std::int64_t> expires_at;
};

struct StoredMcpServer {
    std::optional<std::string> label;
    std::optional<std::string> description;
    std::optional<std::string> type;
    std::optional<std::string> catalog_id;
    std::optional<std::string> url;
    std::optional<std::map<std::string, std::string>> headers;
    std::optional<std::string> bearer_token;
    std::optional<StoredMcpOauth> oauth;
    std::optional<std::string> command;
    std::optional<std::vector<std::string>> args;
    std::optional<std::map<std::string, std::string>> env;
    std::optional<std::string> working_directory;
    std::optional<bool> enabled;
    std::optional<bool> autoload;
    std::optional<long> timeout_secs;
};

struct StoredCommandGrant {
    std::optional<std::string> program;
    std::optional<std::string> subcommand;
};

struct StoredAllow {
    std::optional<std::vector<std::string>> directories;
    std::optional<std::vector<StoredCommandGrant>> commands;
    std::optional<std::vector<std::string>> domains;
};

struct StoredDeny {
    std::optional<std::vector<std::string>> domains;
};

struct StoredPreferences {
    std::optional<std::string> credentials;
    std::optional<std::string> update_checks;
    std::optional<std::string> trim_frequency;
    std::optional<std::string> sidebar;
    std::optional<std::string> start_mode;
};

struct StoredCapabilities {
    std::optional<JsonValue> web;
    std::optional<int> subagents;
};

struct StoredConfig {
    std::optional<std::string> schema_url;
    std::optional<StoredPreferences> preferences;
    std::optional<StoredCapabilities> capabilities;
    std::optional<std::vector<StoredConnection>> providers;
    std::optional<StoredModels> models;
    std::optional<StoredSkills> skills;
    std::optional<std::map<std::string, StoredMcpServer>> mcp_servers;
    std::optional<StoredAllow> allow;
    std::optional<StoredDeny> deny;
    std::optional<std::vector<std::string>> instructions;
};

bool parse_start_mode(std::string_view text, Preferences::StartMode& out)
{
    return parse_enum(START_MODE_NAMES, std::string(text), out);
}

bool parse_web_access_mode(std::string_view text, WebAccessMode& out)
{
    if (text == "true") {
        out = WebAccessMode::RELAXED;
        return true;
    }
    if (text == "false") {
        out = WebAccessMode::OFF;
        return true;
    }
    return parse_enum(WEB_ACCESS_NAMES, std::string(text), out);
}

const char* web_access_mode_str(WebAccessMode mode)
{
    return enum_str(WEB_ACCESS_NAMES, mode, "relaxed");
}

Status load_config(
    const std::filesystem::path& path, Config& out, std::string* error)
{
    const auto fail = [&](Status st, const std::string& msg) {
        if (error != nullptr) {
            *error = msg;
        }
        return st;
    };

    out = Config { };

    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        return Status::OK;
    }
    const std::optional<std::string> text = read_text_file(path);
    if (!text) {
        return fail(Status::CONFIG_ERROR, "failed to read " + path.string());
    }

    StoredConfig stored;
    if (glz::error_ctx parse_error = json_parse_checked(*text, stored)) {
        return fail(Status::CONFIG_ERROR,
            "invalid JSON: " + imza::json_parse_error(*text, parse_error));
    }

    if (stored.preferences) {
        const auto& prefs = *stored.preferences;
        if (prefs.credentials
            && !parse_enum(CREDENTIALS_NAMES, *prefs.credentials,
                out.preferences.credentials)) {
            return fail(Status::CONFIG_ERROR,
                "unknown 'preferences.credentials' value '" + *prefs.credentials
                    + "'");
        }
        if (prefs.update_checks
            && !parse_enum(UPDATE_CHECKS_NAMES, *prefs.update_checks,
                out.preferences.update_checks)) {
            return fail(Status::CONFIG_ERROR,
                "unknown 'preferences.update_checks' value '"
                    + *prefs.update_checks + "'");
        }
        if (prefs.trim_frequency
            && !parse_enum(TRIM_FREQUENCY_NAMES, *prefs.trim_frequency,
                out.preferences.trim_frequency)) {
            return fail(Status::CONFIG_ERROR,
                "unknown 'preferences.trim_frequency' value '"
                    + *prefs.trim_frequency + "'");
        }
        if (prefs.sidebar
            && !parse_enum(
                SIDEBAR_NAMES, *prefs.sidebar, out.preferences.sidebar)) {
            return fail(Status::CONFIG_ERROR,
                "unknown 'preferences.sidebar' value '" + *prefs.sidebar + "'");
        }
        if (prefs.start_mode
            && !parse_enum(START_MODE_NAMES, *prefs.start_mode,
                out.preferences.start_mode)) {
            return fail(Status::CONFIG_ERROR,
                "unknown 'preferences.start_mode' value '" + *prefs.start_mode
                    + "'");
        }
    }

    if (stored.capabilities) {
        if (stored.capabilities->web.has_value()) {
            const JsonValue& raw = *stored.capabilities->web;
            if (raw.is_boolean()) {
                out.capabilities.web = raw.get<bool>()
                    ? WebAccessMode::RELAXED
                    : WebAccessMode::OFF;
            } else if (raw.is_string()) {
                const std::string& text = raw.get<std::string>();
                if (!parse_web_access_mode(text, out.capabilities.web)) {
                    return fail(Status::CONFIG_ERROR,
                        "unknown 'capabilities.web' value '" + text + "'");
                }
            } else {
                return fail(Status::CONFIG_ERROR,
                    "'capabilities.web' must be a mode string or boolean");
            }
        }
        if (stored.capabilities->subagents.has_value()) {
            const int subagents = *stored.capabilities->subagents;
            if (subagents < 0 || subagents > MAX_SUBAGENT_TASKS) {
                return fail(Status::CONFIG_ERROR,
                    "'capabilities.subagents' must be between 0 and "
                        + std::to_string(MAX_SUBAGENT_TASKS));
            }
            out.capabilities.subagents = subagents;
        }
    }

    if (stored.providers) {
        for (StoredConnection& entry : *stored.providers) {
            Connection conn;
            conn.id = entry.id.value_or("");
            if (conn.id.empty() && !entry.id.has_value()) {
                conn.id = entry.provider_id.value_or("");
            }
            conn.endpoint      = entry.endpoint.value_or("");
            conn.api_key       = entry.api_key.value_or("");
            conn.refresh_token = entry.refresh_token.value_or("");
            conn.expires_at    = entry.expires_at.value_or(0);
            conn.account_id    = entry.account_id.value_or("");
            conn.label         = entry.label.value_or("");
            if (conn.id.empty()) {
                return fail(Status::CONFIG_ERROR,
                    "provider entry requires a non-empty 'id'");
            }
            if (entry.dialects) {
                for (const auto& [model, name] : *entry.dialects) {
                    ApiStandard standard;
                    if (!parse_dialect(name, standard)) {
                        return fail(Status::CONFIG_ERROR,
                            "unknown dialect for model '" + model + "'");
                    }
                    conn.dialects[model] = standard;
                }
            }
            out.providers.push_back(std::move(conn));
        }
        std::set<std::string> seen;
        for (Connection& connection : out.providers) {
            if (seen.insert(connection_key(connection)).second) {
                continue;
            }
            const std::string base
                = connection.label.empty() ? "" : connection.label + " ";
            int suffix = 2;
            while (true) {
                connection.label = base + std::to_string(suffix);
                if (seen.insert(connection_key(connection)).second) {
                    break;
                }
                ++suffix;
            }
        }
    }

    const auto connection_exists = [&](const std::string& id) {
        return find_connection(out.providers, id) != nullptr;
    };
    if (stored.models && stored.models->main) {
        const StoredModelChoice& main = *stored.models->main;
        const std::string provider    = main.provider.value_or("");
        const std::string model       = main.model.value_or("");
        if (provider.empty() && !model.empty()) {
            return fail(Status::CONFIG_ERROR,
                "'models.main.model' requires a provider");
        }
        if (!provider.empty() && !connection_exists(provider)) {
            return fail(Status::CONFIG_ERROR,
                "'models.main.provider' does not resolve to a connection");
        }
        if (!provider.empty()) {
            out.last_used = LastUsed { provider, model };
        }
        const std::string reasoning = main.reasoning_effort.value_or("");
        out.reasoning_effort        = reasoning.empty()
            ? std::optional<std::string> { }
            : std::optional<std::string> { reasoning };
    }
    if (stored.models) {
        const auto parse_model = [&](std::optional<StoredModelChoice>& value,
                                     SubagentRole role) {
            if (!value) {
                return true;
            }
            SubagentModelConfig config;
            config.provider = value->provider.value_or("");
            config.model    = value->model.value_or("");
            config.variant  = value->reasoning_effort.value_or("");
            if (config.provider.empty() != config.model.empty()) {
                return false;
            }
            if (!config.provider.empty()
                && !connection_exists(config.provider)) {
                return false;
            }
            if (!config.variant.empty()
                && !std::ranges::contains(REASONING_EFFORTS, config.variant)) {
                return false;
            }
            out.subagents[role] = std::move(config);
            return true;
        };
        if (!stored.models->basic && stored.models->reviewer) {
            stored.models->basic = stored.models->reviewer;
        }
        if (!parse_model(stored.models->builder, SubagentRole::BUILDER)
            || !parse_model(stored.models->researcher, SubagentRole::RESEARCH)
            || !parse_model(stored.models->basic, SubagentRole::BASIC)) {
            return fail(Status::CONFIG_ERROR, "invalid models configuration");
        }
    }

    if (stored.skills) {
        const auto parse_map
            = [&](const std::map<std::string, std::string>* value,
                  std::map<std::string, SkillPolicy>& target) {
                  if (value == nullptr) {
                      return true;
                  }
                  for (const auto& [name, policy_name] : *value) {
                      SkillPolicy policy;
                      if (!parse_skill_policy(policy_name, policy)) {
                          return false;
                      }
                      target[name] = policy;
                  }
                  return true;
              };
        if (!parse_map(
                stored.skills->global ? &*stored.skills->global : nullptr,
                out.global_skills)) {
            return fail(Status::CONFIG_ERROR, "invalid global skill policy");
        }
        if (stored.skills->projects) {
            for (auto& [project_path, policies] : *stored.skills->projects) {
                if (!parse_map(&policies, out.project_skills[project_path])) {
                    return fail(
                        Status::CONFIG_ERROR, "invalid project skill policy");
                }
            }
        }
    }

    if (stored.mcp_servers) {
        for (auto& [id, entry] : *stored.mcp_servers) {
            McpServerConfig server;
            server.id           = id;
            server.label        = entry.label.value_or("");
            server.description  = entry.description.value_or("");
            server.bearer_token = entry.bearer_token.value_or("");
            server.enabled      = entry.enabled.value_or(true);
            server.autoload     = entry.autoload.value_or(false);
            server.timeout_secs = entry.timeout_secs.value_or(0);
            server.type         = entry.type.value_or("http");
            if (server.type != "http" && server.type != "stdio") {
                return fail(Status::CONFIG_ERROR,
                    "mcp server '" + id + "': unknown type '" + server.type
                        + "'");
            }
            if (server.timeout_secs < 0) {
                return fail(Status::CONFIG_ERROR,
                    "mcp server '" + id + "': negative timeout");
            }
            if (entry.headers) {
                for (const auto& [name, value] : *entry.headers) {
                    if (name.empty() || name.contains(':')) {
                        return fail(Status::CONFIG_ERROR,
                            "mcp server '" + id + "': invalid header name '"
                                + name + "'");
                    }
                    server.headers[name] = value;
                }
            }
            if (entry.oauth) {
                if (server.is_stdio()) {
                    return fail(Status::CONFIG_ERROR,
                        "mcp server '" + id
                            + "': oauth is only valid for http servers");
                }
                McpOauthCredentials& oauth = server.oauth;
                oauth.client_id     = entry.oauth->client_id.value_or("");
                oauth.client_secret = entry.oauth->client_secret.value_or("");
                oauth.issuer        = entry.oauth->issuer.value_or("");
                oauth.authorization_endpoint
                    = entry.oauth->authorization_endpoint.value_or("");
                oauth.token_endpoint = entry.oauth->token_endpoint.value_or("");
                oauth.registration_endpoint
                    = entry.oauth->registration_endpoint.value_or("");
                oauth.scopes        = entry.oauth->scopes.value_or("");
                oauth.access_token  = entry.oauth->access_token.value_or("");
                oauth.refresh_token = entry.oauth->refresh_token.value_or("");
                oauth.expires_at    = entry.oauth->expires_at.value_or(0);
                const std::pair<const char*, std::string> checks[] = {
                    { "issuer", oauth.issuer },
                    { "authorization_endpoint", oauth.authorization_endpoint },
                    { "token_endpoint", oauth.token_endpoint },
                    { "registration_endpoint", oauth.registration_endpoint }
                };
                for (const auto& [name, url] : checks) {
                    if (url.empty() || is_https_or_loopback_url(url)) {
                        continue;
                    }
                    return fail(Status::CONFIG_ERROR,
                        "mcp server '" + id + "': oauth " + name
                            + " must be https");
                }
            }
            if (server.is_stdio()) {
                server.command = entry.command.value_or("");
                if (server.command.empty()) {
                    return fail(Status::CONFIG_ERROR,
                        "mcp server '" + id
                            + "' requires a command for the stdio transport");
                }
                if (entry.args) {
                    server.args = *entry.args;
                }
                if (entry.env) {
                    server.env = *entry.env;
                }
                server.working_directory = entry.working_directory.value_or("");
                out.mcp_servers[id]      = std::move(server);
                continue;
            }
            // A catalogue reference or an explicit url; both absent is
            // unusable. An explicit url wins over the reference.
            server.catalog_id         = entry.catalog_id.value_or("");
            const std::string raw_url = entry.url.value_or("");
            if (!raw_url.empty()) {
                std::string url;
                if (normalize_web_url(raw_url, url) != Status::OK) {
                    return fail(Status::CONFIG_ERROR,
                        "mcp server '" + id + "' requires an http(s) url");
                }
                server.url = std::move(url);
            } else if (server.catalog_id.empty()) {
                return fail(Status::CONFIG_ERROR,
                    "mcp server '" + id
                        + "' requires an http(s) url or a catalog id");
            }
            out.mcp_servers[id] = std::move(server);
        }
    }

    if (stored.allow) {
        if (stored.allow->directories) {
            for (const std::string& entry : *stored.allow->directories) {
                if (entry.empty()) {
                    return fail(Status::CONFIG_ERROR,
                        "'allow.directories' entry must not be empty");
                }
                out.allow.directories.emplace_back(entry);
            }
        }
        if (stored.allow->commands) {
            for (const StoredCommandGrant& entry : *stored.allow->commands) {
                ShellCommandGrant grant;
                grant.program = entry.program.value_or("");
                if (grant.program.empty()) {
                    return fail(Status::CONFIG_ERROR,
                        "'allow.commands' entry requires a non-empty"
                        " 'program'");
                }
                if (shell_deletion_denied(grant.program)
                    || shell_http_denied(grant.program)
                    || shell_launcher_denied(grant.program)) {
                    return fail(Status::CONFIG_ERROR,
                        "'allow.commands' entry for '" + grant.program
                            + "' cannot be granted");
                }
                if (entry.subcommand.has_value()) {
                    if (entry.subcommand->empty()) {
                        return fail(Status::CONFIG_ERROR,
                            "'allow.commands' entry for '" + grant.program
                                + "' has an empty 'subcommand'");
                    }
                    grant.subcommand = entry.subcommand;
                }
                out.allow.commands.push_back(std::move(grant));
            }
        }
        if (stored.allow->domains) {
            for (const std::string& entry : *stored.allow->domains) {
                std::string normalized;
                if (!domain_pattern_valid(entry, normalized)) {
                    return fail(Status::CONFIG_ERROR,
                        "invalid 'allow.domains' entry '" + entry + "'");
                }
                out.allow.domains.push_back(std::move(normalized));
            }
        }
    }

    if (stored.deny && stored.deny->domains) {
        for (const std::string& entry : *stored.deny->domains) {
            std::string normalized;
            if (!domain_pattern_valid(entry, normalized)) {
                return fail(Status::CONFIG_ERROR,
                    "invalid 'deny.domains' entry '" + entry + "'");
            }
            out.deny.domains.push_back(std::move(normalized));
        }
    }

    if (stored.instructions) {
        for (const std::string& entry : *stored.instructions) {
            if (entry.empty()) {
                return fail(Status::CONFIG_ERROR,
                    "'instructions' entry must not be empty");
            }
            out.instructions.push_back(entry);
        }
    }

    return Status::OK;
}

std::string Connection::encode_secret() const
{
    if (id != OPENAI_SUBSCRIPTION_ID) {
        return api_key;
    }
    if (!has_secret()) {
        return { };
    }
    return json_dump(CredentialBlob { api_key, refresh_token });
}

bool Connection::decode_secret(std::string_view stored)
{
    if (id != OPENAI_SUBSCRIPTION_ID) {
        api_key = std::string(stored);
        return true;
    }
    CredentialBlob tokens;
    if (json_parse_checked(stored, tokens)) {
        return false;
    }
    api_key       = std::move(tokens.access_token);
    refresh_token = std::move(tokens.refresh_token);
    return true;
}

std::vector<std::string> credential_prefetch_keys(
    const std::vector<Connection>& connections)
{
    std::vector<std::string> keys;
    keys.reserve(connections.size());
    for (const Connection& connection : connections) {
        keys.push_back(credential_key(connection));
    }
    return keys;
}

void adopt_config_credentials(
    const std::filesystem::path& path, CredentialSubsystem& store)
{
    if (path.empty()) {
        return;
    }
    Config document;
    if (load_config(path, document) == Status::OK) {
        resolve_credentials(document, store);
        adopt_legacy_credentials(path, document, store);
    }
}

void apply_skill_policies(Config& config, const SkillPolicyChanges& changes)
{
    for (const auto& entry : changes.entries) {
        if (entry.project_root.empty())
            config.global_skills[entry.name] = entry.policy;
        else
            config.project_skills[entry.project_root][entry.name]
                = entry.policy;
    }
}

namespace {

    Status save_config_unlocked(const std::filesystem::path& path,
        const Config& cfg, bool plaintext_credentials)
    {
        StoredConfig stored;
        stored.schema_url = std::string(CONFIG_SCHEMA_URL);
        StoredPreferences preferences;
        // Echoed verbatim: a degraded run keeps "os", so the keychain is
        // probed again on the next start.
        preferences.credentials
            = enum_str(CREDENTIALS_NAMES, cfg.preferences.credentials, "os");
        if (cfg.preferences.update_checks != Preferences::UpdateChecks::DAILY) {
            preferences.update_checks = enum_str(
                UPDATE_CHECKS_NAMES, cfg.preferences.update_checks, "daily");
        }
        if (cfg.preferences.trim_frequency
            != Preferences::TrimFrequency::MONTHLY) {
            preferences.trim_frequency = enum_str(TRIM_FREQUENCY_NAMES,
                cfg.preferences.trim_frequency, "monthly");
        }
        if (cfg.preferences.sidebar != Preferences::Sidebar::ADAPTIVE) {
            preferences.sidebar
                = enum_str(SIDEBAR_NAMES, cfg.preferences.sidebar, "adaptive");
        }
        if (cfg.preferences.start_mode != Preferences::StartMode::PLAN) {
            preferences.start_mode = enum_str(
                START_MODE_NAMES, cfg.preferences.start_mode, "plan");
        }
        stored.preferences = std::move(preferences);
        {
            StoredCapabilities capabilities;
            const CapabilitiesConfig defaults = CapabilitiesConfig { };
            if (cfg.capabilities.web != defaults.web) {
                capabilities.web = JsonValue(
                    std::string(web_access_mode_str(cfg.capabilities.web)));
            }
            if (cfg.capabilities.subagents != defaults.subagents) {
                capabilities.subagents = cfg.capabilities.subagents;
            }
            if (capabilities.web.has_value()
                || capabilities.subagents.has_value()) {
                stored.capabilities = std::move(capabilities);
            }
        }
        std::vector<StoredConnection> providers;
        providers.reserve(cfg.providers.size());
        for (const Connection& conn : cfg.providers) {
            StoredConnection entry;
            entry.id = conn.id;
            if (!conn.endpoint.empty()) {
                entry.endpoint = conn.endpoint;
            }
            if (plaintext_credentials && !conn.api_key.empty()) {
                entry.api_key = conn.api_key;
            }
            if (plaintext_credentials && !conn.refresh_token.empty()) {
                entry.refresh_token = conn.refresh_token;
            }
            if (conn.expires_at != 0) {
                entry.expires_at = conn.expires_at;
            }
            if (!conn.account_id.empty()) {
                entry.account_id = conn.account_id;
            }
            if (!conn.label.empty()) {
                entry.label = conn.label;
            }
            if (!conn.dialects.empty()) {
                std::map<std::string, std::string> dialects;
                for (const auto& [model, standard] : conn.dialects) {
                    dialects[model] = dialect_str(standard);
                }
                entry.dialects = std::move(dialects);
            }
            providers.push_back(std::move(entry));
        }
        stored.providers = std::move(providers);

        StoredModels models;
        StoredModelChoice main;
        if (cfg.last_used) {
            main.provider = cfg.last_used->provider;
            main.model    = cfg.last_used->model;
        }
        // An unset effort stays unset: materializing "off" here would
        // turn the implicit default into a persisted value on the first
        // unrelated save.
        main.reasoning_effort     = cfg.reasoning_effort;
        models.main               = std::move(main);
        const auto write_subagent = [&](SubagentRole role) {
            StoredModelChoice value;
            const auto found = cfg.subagents.find(role);
            if (found != cfg.subagents.end()
                && !found->second.provider.empty()) {
                value.provider = found->second.provider;
                value.model    = found->second.model;
            }
            value.reasoning_effort = to_config_effort(
                found == cfg.subagents.end() || found->second.variant.empty()
                    ? subagent_default_variant(role)
                    : found->second.variant);
            return value;
        };
        models.builder    = write_subagent(SubagentRole::BUILDER);
        models.researcher = write_subagent(SubagentRole::RESEARCH);
        models.basic      = write_subagent(SubagentRole::BASIC);
        stored.models     = std::move(models);

        StoredSkills skills;
        std::map<std::string, std::string> global;
        for (const auto& [name, policy] : cfg.global_skills) {
            global[name] = skill_policy_str(policy);
        }
        skills.global = std::move(global);
        std::map<std::string, std::map<std::string, std::string>> projects;
        for (const auto& [project_path, policies] : cfg.project_skills) {
            std::map<std::string, std::string> entry;
            for (const auto& [name, policy] : policies) {
                entry[name] = skill_policy_str(policy);
            }
            projects[project_path] = std::move(entry);
        }
        skills.projects = std::move(projects);
        stored.skills   = std::move(skills);

        if (!cfg.mcp_servers.empty()) {
            std::map<std::string, StoredMcpServer> servers;
            for (const auto& [id, server] : cfg.mcp_servers) {
                StoredMcpServer entry;
                set_if_nonempty(entry.label, server.label);
                set_if_nonempty(entry.description, server.description);
                if (server.type != "http") {
                    entry.type = server.type;
                }
                set_if_nonempty(entry.catalog_id, server.catalog_id);
                set_if_nonempty(entry.url, server.url);
                set_if_nonempty(entry.headers, server.headers);
                set_if_nonempty(entry.bearer_token, server.bearer_token);
                if (server.oauth.has_tokens()
                    || !server.oauth.client_id.empty()) {
                    StoredMcpOauth oauth;
                    set_if_nonempty(oauth.client_id, server.oauth.client_id);
                    set_if_nonempty(
                        oauth.client_secret, server.oauth.client_secret);
                    set_if_nonempty(oauth.issuer, server.oauth.issuer);
                    set_if_nonempty(oauth.authorization_endpoint,
                        server.oauth.authorization_endpoint);
                    set_if_nonempty(
                        oauth.token_endpoint, server.oauth.token_endpoint);
                    set_if_nonempty(oauth.registration_endpoint,
                        server.oauth.registration_endpoint);
                    set_if_nonempty(oauth.scopes, server.oauth.scopes);
                    set_if_nonempty(
                        oauth.access_token, server.oauth.access_token);
                    set_if_nonempty(
                        oauth.refresh_token, server.oauth.refresh_token);
                    if (server.oauth.expires_at > 0) {
                        oauth.expires_at = server.oauth.expires_at;
                    }
                    entry.oauth = std::move(oauth);
                }
                set_if_nonempty(entry.command, server.command);
                set_if_nonempty(entry.args, server.args);
                set_if_nonempty(entry.env, server.env);
                set_if_nonempty(
                    entry.working_directory, server.working_directory);
                if (!server.enabled) {
                    entry.enabled = server.enabled;
                }
                if (server.autoload) {
                    entry.autoload = server.autoload;
                }
                if (server.timeout_secs > 0) {
                    entry.timeout_secs = server.timeout_secs;
                }
                servers[id] = std::move(entry);
            }
            stored.mcp_servers = std::move(servers);
        }

        if (!cfg.allow.directories.empty() || !cfg.allow.commands.empty()
            || !cfg.allow.domains.empty()) {
            StoredAllow allow;
            if (!cfg.allow.directories.empty()) {
                std::vector<std::string> directories;
                for (const std::filesystem::path& entry :
                    cfg.allow.directories) {
                    directories.push_back(entry.string());
                }
                allow.directories = std::move(directories);
            }
            if (!cfg.allow.commands.empty()) {
                std::vector<StoredCommandGrant> commands;
                for (const ShellCommandGrant& entry : cfg.allow.commands) {
                    StoredCommandGrant command;
                    command.program = entry.program;
                    if (entry.subcommand) {
                        command.subcommand = entry.subcommand;
                    }
                    commands.push_back(std::move(command));
                }
                allow.commands = std::move(commands);
            }
            if (!cfg.allow.domains.empty()) {
                allow.domains = cfg.allow.domains;
            }
            stored.allow = std::move(allow);
        }

        if (!cfg.deny.domains.empty()) {
            StoredDeny deny;
            deny.domains = cfg.deny.domains;
            stored.deny  = std::move(deny);
        }

        if (!cfg.instructions.empty()) {
            stored.instructions = cfg.instructions;
        }

        auto serialized = json_dump_pretty_checked(stored);
        if (!serialized) {
            return Status::JSON_ERROR;
        }
        return write_json_file(path, *serialized);
    }

} // namespace

namespace {

    bool plaintext_mode(const CredentialSubsystem* credentials)
    {
        return credentials == nullptr || !credentials->is_keychain_available();
    }

} // namespace

Status resolve_credentials(Config& cfg, const CredentialSubsystem& credentials)
{
    if (!credentials.is_keychain_available()) {
        return Status::OK;
    }
    for (Connection& connection : cfg.providers) {
        Status status = Status::OK;
        // lookup() serves the worker's already-resolved value, so a start
        // pays one keychain round trip per provider, not one per call.
        const std::string stored
            = credentials.lookup(credential_key(connection), status);
        if (status == Status::NOT_FOUND) {
            continue;
        }
        if (status != Status::OK) {
            return Status::CONFIG_ERROR;
        }
        if (!connection.decode_secret(stored)) {
            return Status::CONFIG_ERROR;
        }
    }
    return Status::OK;
}

bool adopt_legacy_credentials(const std::filesystem::path& path, Config& cfg,
    CredentialSubsystem& credentials)
{
    if (!credentials.is_keychain_available()) {
        return false;
    }
    // resolve_credentials has already filled every entry the keychain knows
    // about, so only genuine leftovers reach the locked read-modify-write.
    // A document with no plaintext secret left is the common case, and the
    // one that must not pay for the lock and the rewrite.
    if (std::ranges::none_of(cfg.providers, [](const Connection& connection) {
            return connection.has_secret();
        })) {
        return false;
    }
    const ConfigUpdateResult result = update_config(
        path, cfg,
        [&credentials](Config& candidate) {
            bool moved = false;
            for (Connection& connection : candidate.providers) {
                if (!connection.has_secret()) {
                    continue;
                }
                const std::string key = credential_key(connection);
                if (credentials.has(key) == Status::OK) {
                    continue;
                }
                if (credentials.set(key, connection.encode_secret())
                    != Status::OK) {
                    continue;
                }
                moved = true;
            }
            return moved;
        },
        &cfg, &credentials);
    return result == ConfigUpdateResult::UPDATED;
}

namespace {

    std::string secret_of(const Connection& connection)
    {
        return connection.api_key + '\n' + connection.refresh_token;
    }

    // Writes one connection's secret, or drops the entry when it carries none.
    Status sync_credential(
        const Connection& connection, CredentialSubsystem& credentials)
    {
        const std::string key = credential_key(connection);
        if (!connection.has_secret()) {
            const Status removed = credentials.remove(key);
            return removed == Status::NOT_FOUND ? Status::OK : removed;
        }
        return credentials.set(key, connection.encode_secret());
    }

    // Drops the entry of a connection that no longer exists.
    Status remove_credential(
        std::string_view connection_id, CredentialSubsystem& credentials)
    {
        const Status removed
            = credentials.remove("provider/" + std::string(connection_id));
        return removed == Status::NOT_FOUND ? Status::OK : removed;
    }

} // namespace

Status sync_credentials(
    const Config& before, const Config& after, CredentialSubsystem& credentials)
{
    if (!credentials.is_keychain_available()) {
        return Status::OK;
    }
    for (const Connection& connection : after.providers) {
        const Connection* previous
            = find_connection(before.providers, connection_key(connection));
        if (previous != nullptr
            && secret_of(*previous) == secret_of(connection)) {
            // A fresh connect arrives carrying its key but no entry yet.
            if (!connection.has_secret()
                || credentials.has("provider/" + connection_key(connection))
                    == Status::OK) {
                continue;
            }
        }
        const Status status = sync_credential(connection, credentials);
        if (status != Status::OK) {
            return status;
        }
    }
    for (const Connection& connection : before.providers) {
        if (find_connection(after.providers, connection_key(connection))
            == nullptr) {
            const Status status
                = remove_credential(connection_key(connection), credentials);
            if (status != Status::OK) {
                return status;
            }
        }
    }
    return Status::OK;
}

Status save_config(const std::filesystem::path& path, const Config& cfg,
    CredentialSubsystem* credentials)
{
    auto lock = acquire_file_lock(lock_path_for(path));
    if (!std::holds_alternative<FileLock>(lock)) {
        return Status::CONFIG_ERROR;
    }
    return save_config_unlocked(path, cfg, plaintext_mode(credentials));
}

ConfigUpdateResult update_config(const std::filesystem::path& path,
    const Config& initial, const ConfigMutator& mutate, Config* result,
    CredentialSubsystem* credentials)
{
    auto lock = acquire_file_lock(lock_path_for(path));
    if (!std::holds_alternative<FileLock>(lock)) {
        return ConfigUpdateResult::FAILURE;
    }
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) {
        return ConfigUpdateResult::FAILURE;
    }
    Config candidate = initial;
    if (exists && load_config(path, candidate) != Status::OK) {
        return ConfigUpdateResult::FAILURE;
    }
    if (credentials != nullptr) {
        if (resolve_credentials(candidate, *credentials) != Status::OK) {
            return ConfigUpdateResult::FAILURE;
        }
    }
    const Config before = candidate;
    if (!mutate(candidate)) {
        if (result != nullptr) {
            *result = std::move(candidate);
        }
        return ConfigUpdateResult::UNCHANGED;
    }
    // Store the secret before replacing the document that used to carry it.
    // A refused write has degraded the store, so falling through saves in
    // plaintext; a failure without degradation still aborts.
    if (credentials != nullptr
        && sync_credentials(before, candidate, *credentials) != Status::OK
        && credentials->is_keychain_available()) {
        return ConfigUpdateResult::FAILURE;
    }
    if (save_config_unlocked(path, candidate, plaintext_mode(credentials))
        != Status::OK) {
        return ConfigUpdateResult::FAILURE;
    }
    if (result != nullptr) {
        *result = std::move(candidate);
    }
    return ConfigUpdateResult::UPDATED;
}

} // namespace imza

template <> struct glz::meta<imza::CredentialBlob> {
    using T                     = imza::CredentialBlob;
    static constexpr auto value = glz::object(
        "access_token", &T::access_token, "refresh_token", &T::refresh_token);
};

template <> struct glz::meta<imza::StoredConfig> {
    using T                     = imza::StoredConfig;
    static constexpr auto value = glz::object("$schema", &T::schema_url,
        "preferences", &T::preferences, "capabilities", &T::capabilities,
        "providers", &T::providers, "models", &T::models, "skills", &T::skills,
        "mcp_servers", &T::mcp_servers, "allow", &T::allow, "deny", &T::deny,
        "instructions", &T::instructions);
};
