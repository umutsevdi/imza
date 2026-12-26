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

struct MigrationSource {
    std::string id;
    std::string label;
    bool operator==(const MigrationSource&) const = default;
};

struct MigrationBundle {
    std::vector<Connection> connections;
    std::map<std::string, McpServerConfig> mcp_servers;
    std::vector<std::string> instructions;
    std::optional<LastUsed> default_model;
    std::string error;
    // Set when `opencode auth export` failed and only legacy auth.json was read.
    std::string export_error;
};

struct MigrationFiles {
    std::filesystem::path config_file;
    std::filesystem::path auth_file;
    // `opencode auth export` dump; wins over auth.json per provider id.
    std::string credentials_json;

    bool empty() const { return config_file.empty() && auth_file.empty(); }
};

std::filesystem::path opencode_config_dir();
std::filesystem::path opencode_data_dir();
std::filesystem::path codex_config_dir();

// opencode.jsonc outranks opencode.json, matching OpenCode's load order.
MigrationFiles find_opencode_files(const std::filesystem::path& config_dir,
    const std::filesystem::path& data_dir);

// OpenCode 2 stores credentials in a database readable only via its CLI.
std::string opencode_auth_export(
    std::chrono::seconds timeout, std::string& error);

MigrationFiles find_codex_files(const std::filesystem::path& config_home);
MigrationBundle parse_opencode(
    const MigrationFiles& files, const std::set<std::string>& known);
MigrationBundle parse_codex(
    const MigrationFiles& files, const std::set<std::string>& known);

std::vector<MigrationSource> migration_sources();
MigrationBundle parse_migration_source(const std::string& source_id,
    const std::vector<std::string>& known_providers);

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

MigrationApplied apply_migration(Config& config, MigrationBundle& bundle);

} // namespace imza
