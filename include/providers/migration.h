#pragma once

#include <chrono>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "platform/config.h"

namespace imza {

inline constexpr std::string_view OPENCODE_SOURCE_ID = "opencode";
inline constexpr std::string_view CODEX_SOURCE_ID    = "codex";

// One foreign tool whose on-disk state imza can import on first launch.
// Detection only answers "is it installed"; parsing happens after the user
// picks a source in the wizard.
struct MigrationSource {
    std::string id;
    std::string label;
    bool operator==(const MigrationSource&) const = default;
};

// What one import found and can carry over. Entries the parser cannot use
// are left out rather than reported.
struct MigrationBundle {
    std::vector<Connection> connections;
    std::map<std::string, McpServerConfig> mcp_servers;
    std::vector<std::string> instructions;
    // OpenCode's `model` setting, when its provider is among the imported
    // connections.
    std::optional<LastUsed> default_model;
    // A file exists but could not be read.
    std::string error;
    // `opencode auth export` could not run, so only the legacy auth.json was
    // consulted.
    std::string export_error;
};

// The files a parse reads; an empty path is absent.
struct MigrationFiles {
    std::filesystem::path config_file;
    std::filesystem::path auth_file;
    // An `opencode auth export` dump; its entries win over auth.json per
    // provider id.
    std::string credentials_json;

    bool empty() const { return config_file.empty() && auth_file.empty(); }
};

// OpenCode's roots follow XDG on every platform. OPENCODE_CONFIG_DIR
// replaces the config root only. Empty when the home is unset.
std::filesystem::path opencode_config_dir();
std::filesystem::path opencode_data_dir();

// OpenAI Codex CLI's home, honouring CODEX_HOME. Empty when the platform
// home is unset.
std::filesystem::path codex_config_dir();

// Resolves the config and auth.json under the roots; either may be
// absent. opencode.jsonc outranks opencode.json, matching OpenCode's load
// order.
MigrationFiles find_opencode_files(const std::filesystem::path& config_dir,
    const std::filesystem::path& data_dir);

// Runs `opencode auth export` and returns its JSON for
// MigrationFiles::credentials_json; OpenCode 2 keeps credentials in its
// database and its CLI is the only reader that does not link one. Empty
// output sets `error` to a one-line reason.
std::string opencode_auth_export(
    std::chrono::seconds timeout, std::string& error);

// Resolves config.toml and auth.json under Codex's home; either may be
// absent.
MigrationFiles find_codex_files(const std::filesystem::path& config_home);

// Reads OpenCode's config and credentials into a bundle. `known` are the
// ids imza's catalog serves; a provider outside that set needs an endpoint
// to be imported as a custom connection. Unreadable input is recorded in
// `error`, never thrown.
MigrationBundle parse_opencode(
    const MigrationFiles& files, const std::set<std::string>& known);

// Reads Codex's config.toml and auth.json under the same contract. A
// ChatGPT login imports as the built-in subscription connection.
MigrationBundle parse_codex(
    const MigrationFiles& files, const std::set<std::string>& known);

// Sources whose files exist on this machine.
std::vector<MigrationSource> migration_sources();

// Resolves and parses the named source through the adapter registry.
// Unknown ids yield an empty bundle.
MigrationBundle parse_migration_source(const std::string& source_id,
    const std::vector<std::string>& known_providers);

// What apply_migration actually added to the config.
struct MigrationApplied {
    std::size_t connections  = 0;
    std::size_t mcp_servers  = 0;
    std::size_t instructions = 0;
    bool default_model       = false;

    bool any() const
    {
        return connections != 0 || mcp_servers != 0 || instructions != 0
            || default_model;
    }
};

// Folds a bundle into the config: connections appended, MCP servers added
// when their id is free, instructions appended without duplicates, and the
// default model adopted when there is none. Conflicts are dropped; accepted
// entries are moved out of the bundle so a mutator that returns false
// writes nothing.
MigrationApplied apply_migration(Config& config, MigrationBundle& bundle);

} // namespace imza
