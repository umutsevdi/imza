#include "providers/migration.h"

#include "common/util.h"
#include "common/json.h"
#include "platform/command_runner.h"
#include "platform/json_file.h"
#include "providers/catalog.h"
#include "providers/subscriptions.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace imza {

namespace {

    constexpr std::chrono::seconds EXPORT_TIMEOUT { 20 };

    const JsonValue* member(const JsonValue& value, std::string_view key)
    {
        return find_member(value, key);
    }

    // json_t::as<bool>() resolves to the numeric overload and throws on a
    // boolean; get_boolean() is the type-correct accessor.
    bool flag(const JsonValue& value, std::string_view key, bool fallback)
    {
        const JsonValue* found = member(value, key);
        return found != nullptr && found->is_boolean() ? found->get_boolean()
                                                       : fallback;
    }

    const JsonValue::object_t& entries(const JsonValue& value)
    {
        static const JsonValue::object_t empty;
        return value.is_object() ? value.get<JsonValue::object_t>() : empty;
    }

    const JsonValue::object_t& entries(const JsonValue* value)
    {
        return value != nullptr ? entries(*value) : entries(JsonValue { });
    }

    std::vector<std::string> strings(const JsonValue* value)
    {
        std::vector<std::string> out;
        if (value != nullptr && value->is_array()) {
            for (const JsonValue& item : value->get<JsonValue::array_t>()) {
                if (item.is_string()) {
                    out.push_back(item.as<std::string>());
                }
            }
        }
        return out;
    }

    std::map<std::string, std::string> string_map(const JsonValue* value)
    {
        std::map<std::string, std::string> out;
        for (const auto& [key, item] : entries(value)) {
            if (item.is_string()) {
                out[key] = item.as<std::string>();
            }
        }
        return out;
    }

    std::optional<JsonValue> parse_json_text(std::string_view text)
    {
        JsonValue root;
        constexpr auto JSONC_READ = [] {
            glz::opts opts = JSON_READ;
            opts.comments  = true;
            return opts;
        }();
        if (glz::read<JSONC_READ>(root, text) || !root.is_object()) {
            return std::nullopt;
        }
        return root;
    }

    // JSONC text without its comments. Glaze reads comments itself, but
    // a trailing comma must be judged by what follows it, comments
    // included, so they are removed first.
    std::string strip_comments(std::string_view text)
    {
        std::string out;
        out.reserve(text.size());
        for (std::size_t i = 0; i < text.size(); ++i) {
            const char c = text[i];
            if (c == '"') {
                std::size_t j = i + 1;
                while (j < text.size() && text[j] != '"') {
                    j += text[j] == '\\' ? 2 : 1;
                }
                out.append(text.substr(i, std::min(j + 1, text.size()) - i));
                i = j;
            } else if (c == '/' && text.substr(i, 2) == "//") {
                const std::size_t nl = text.find('\n', i);
                i = nl == std::string_view::npos ? text.size() : nl - 1;
            } else if (c == '/' && text.substr(i, 2) == "/*") {
                const std::size_t close = text.find("*/", i + 2);
                i = close == std::string_view::npos ? text.size() : close + 1;
            } else {
                out += c;
            }
        }
        return out;
    }

    // Drops a comma followed by whitespace and a closing bracket (ignoring
    // commas inside JSON string literals).
    std::string drop_trailing_commas(std::string_view text)
    {
        std::string out;
        out.reserve(text.size());
        bool in_string = false;
        bool escaped   = false;
        for (std::size_t i = 0; i < text.size(); ++i) {
            const char ch = text[i];
            if (in_string) {
                out += ch;
                if (escaped) {
                    escaped = false;
                } else if (ch == '\\') {
                    escaped = true;
                } else if (ch == '"') {
                    in_string = false;
                }
                continue;
            }
            if (ch == '"') {
                in_string = true;
                out += ch;
                continue;
            }
            if (ch != ',') {
                out += ch;
                continue;
            }
            std::size_t j = i + 1;
            while (j < text.size()
                && std::isspace(static_cast<unsigned char>(text[j]))) {
                ++j;
            }
            if (j >= text.size() || (text[j] != '}' && text[j] != ']')) {
                out += ',';
            }
        }
        return out;
    }

    std::optional<JsonValue> read_jsonc(const std::filesystem::path& path)
    {
        const std::optional<std::string> text = read_text_file(path);
        if (!text) {
            return std::nullopt;
        }
        std::string_view body = *text;
        if (body.size() >= 3 && static_cast<unsigned char>(body[0]) == 0xEF) {
            body.remove_prefix(3);
        }
        return parse_json_text(drop_trailing_commas(strip_comments(body)));
    }

    // OpenCode substitutes {env:NAME} and {file:path} in its raw text
    // before parsing. Files resolve against the config directory with ~/
    // expanded; a missing source becomes empty, which OpenCode reads as no
    // credential.
    std::string substitute(
        std::string_view text, const std::filesystem::path& config_dir)
    {
        constexpr std::string_view ENV  = "{env:";
        constexpr std::string_view FILE = "{file:";
        std::string out;
        std::size_t pos = 0;
        while (pos < text.size()) {
            const std::size_t open  = text.find('{', pos);
            const std::size_t close = open == std::string_view::npos
                ? std::string_view::npos
                : text.find('}', open);
            if (close == std::string_view::npos) {
                out.append(text.substr(pos));
                break;
            }
            out.append(text.substr(pos, open - pos));
            const std::string_view token = text.substr(open, close - open + 1);
            const std::string_view arg
                = token.substr(ENV.size(), token.size() - ENV.size() - 1);
            if (token.starts_with(ENV)) {
                out += env_or_empty(std::string(arg).c_str());
            } else if (token.starts_with(FILE)) {
                const std::string_view path_arg
                    = token.substr(FILE.size(), token.size() - FILE.size() - 1);
                std::filesystem::path file(expand_user_path(path_arg));
                if (file.is_relative()) {
                    file = config_dir / file;
                }
                const std::optional<std::string> content = read_text_file(file);
                out += content ? std::string(trim(*content)) : std::string { };
            } else {
                out += token;
            }
            pos = close + 1;
        }
        return out;
    }

    struct Credential {
        enum class Kind { KEY, OAUTH } kind = Kind::KEY;
        std::string key;
        std::string refresh;
        std::int64_t expires = 0;
    };

    // Both of OpenCode's credential stores: the legacy auth.json (a map of
    // provider id to {type: api|wellknown|oauth}) and the `auth export`
    // dump (an array of {integrationID, active, value}). Later entries win.
    void read_credential(const JsonValue& entry, Credential& out)
    {
        const std::string type = json_string_member(entry, "type");
        if (type == "oauth") {
            out.kind                 = Credential::Kind::OAUTH;
            out.key                  = json_string_member(entry, "access");
            out.refresh              = json_string_member(entry, "refresh");
            const JsonValue* expires = member(entry, "expires");
            out.expires = expires != nullptr && expires->is_number()
                ? static_cast<std::int64_t>(expires->as<double>())
                : 0;
        } else if (type == "api" || type == "key") {
            out.kind = Credential::Kind::KEY;
            out.key  = json_string_member(entry, "key");
        } else if (type == "wellknown") {
            out.kind = Credential::Kind::KEY;
            out.key  = json_string_member(entry, "token");
        }
    }

    std::map<std::string, Credential> opencode_credentials(
        const MigrationFiles& files)
    {
        std::map<std::string, Credential> out;
        if (const std::optional<JsonValue> legacy
            = read_json_file(files.auth_file)) {
            for (const auto& [id, entry] : entries(*legacy)) {
                read_credential(entry, out[strip_slash(id)]);
            }
        }
        if (files.credentials_json.empty()) {
            return out;
        }
        JsonValue dump;
        if (glz::read<JSON_READ>(dump, files.credentials_json)
            || !dump.is_array()) {
            return out;
        }
        for (const JsonValue& item : dump.get<JsonValue::array_t>()) {
            const std::string id
                = strip_slash(json_string_member(item, "integrationID"));
            const JsonValue* value = member(item, "value");
            if (id.empty() || value == nullptr
                || json_string_member(*value, "type") == "external") {
                continue;
            }
            Credential credential;
            read_credential(*value, credential);
            // An integration may list several logins; its active one wins.
            if (flag(item, "active", false) || !out.contains(id)) {
                out[id] = std::move(credential);
            }
        }
        return out;
    }

    JsonValue& toml_object(JsonValue& node)
    {
        if (!node.is_object()) {
            node = json_object();
        }
        return node;
    }

    struct Toml {
        JsonValue root = json_object();
        std::vector<std::string> prefix;
        bool malformed = false;

        JsonValue& table(const std::vector<std::string>& path)
        {
            JsonValue* node = &root;
            for (const std::string& name : path) {
                node = &toml_object((*node)[name]);
            }
            return *node;
        }

        static std::string_view unquote(std::string_view raw)
        {
            if (raw.size() >= 2
                && (raw.front() == '"' || raw.front() == '\'')) {
                raw.remove_prefix(1);
                raw.remove_suffix(1);
            }
            return raw;
        }

        static std::vector<std::string> split_key(std::string_view text)
        {
            std::vector<std::string> parts;
            std::string part;
            char quote = 0;
            for (const char c : text) {
                if (quote != 0) {
                    part += c;
                    if (c == quote) {
                        quote = 0;
                    }
                } else if (c == '"' || c == '\'') {
                    quote = c;
                    part += c;
                } else if (c == '.') {
                    parts.push_back(std::string(unquote(trim(part))));
                    part.clear();
                } else {
                    part += c;
                }
            }
            parts.push_back(std::string(unquote(trim(part))));
            return parts;
        }

        // A single-line string starting at text[0]. Basic strings resolve
        // their escapes; any other escape is kept as written.
        static std::string read_string(std::string_view& text)
        {
            const char quote = text.front();
            std::size_t pos  = 1;
            std::string out;
            while (
                pos < text.size() && text[pos] != quote && text[pos] != '\n') {
                if (quote == '"' && text[pos] == '\\'
                    && pos + 1 < text.size()) {
                    ++pos;
                    out += text[pos] == 'n' ? '\n'
                        : text[pos] == 't'  ? '\t'
                                            : text[pos];
                } else {
                    out += text[pos];
                }
                ++pos;
            }
            if (pos < text.size() && text[pos] == quote) {
                ++pos;
            }
            text = text.substr(pos);
            return out;
        }

        JsonValue value(std::string_view& text)
        {
            text = trim(text);
            if (text.empty()) {
                malformed = true;
                return JsonValue(std::string { });
            }
            if (text.front() == '"' || text.front() == '\'') {
                return JsonValue(read_string(text));
            }
            if (text.front() == '[') {
                text.remove_prefix(1);
                JsonValue::array_t items;
                for (;;) {
                    text = trim(text);
                    if (text.empty() || text.front() == ']') {
                        if (!text.empty()) {
                            text.remove_prefix(1);
                        }
                        break;
                    }
                    items.push_back(value(text));
                    text = trim(text);
                    if (!text.empty() && text.front() == ',') {
                        text.remove_prefix(1);
                    }
                }
                return JsonValue(std::move(items));
            }
            if (text.starts_with("true")) {
                text.remove_prefix(4);
                return JsonValue(true);
            }
            if (text.starts_with("false")) {
                text.remove_prefix(5);
                return JsonValue(false);
            }
            std::size_t end = text.find_first_of("#\n");
            end             = end == std::string_view::npos ? text.size() : end;
            const std::string scalar(trim(text.substr(0, end)));
            text = text.substr(std::min(end, text.size()));
            if (scalar.empty() || scalar == "=") {
                malformed = true;
            }
            return JsonValue(scalar);
        }

        static std::size_t assignment_at(std::string_view line)
        {
            char quote = 0;
            for (std::size_t i = 0; i < line.size(); ++i) {
                const char c = line[i];
                if (quote != 0) {
                    if (c == '\\') {
                        ++i;
                    } else if (c == quote) {
                        quote = 0;
                    }
                } else if (c == '"' || c == '\'') {
                    quote = c;
                } else if (c == '=') {
                    return i;
                }
            }
            return std::string_view::npos;
        }

        void line(std::string_view line)
        {
            line = trim(line);
            if (line.empty() || line.front() == '#') {
                return;
            }
            if (line.front() == '[') {
                if (line.starts_with("[[")) {
                    line.remove_prefix(
                        1); // arrays of tables: read as one table
                }
                line.remove_prefix(1);
                const std::size_t close = line.rfind(']');
                if (close == std::string_view::npos) {
                    malformed = true;
                    return;
                }
                prefix = split_key(line.substr(0, close));
                table(prefix);
                return;
            }
            const std::size_t eq = assignment_at(line);
            if (eq == std::string_view::npos) {
                malformed = true;
                return;
            }
            std::string_view key_text                = line.substr(0, eq);
            std::string_view val_text                = line.substr(eq + 1);
            const std::vector<std::string> key_parts = split_key(key_text);
            std::vector<std::string> full            = prefix;
            full.insert(full.end(), key_parts.begin(), key_parts.end() - 1);
            table(full)[key_parts.back()] = value(val_text);
        }
    };

    std::string_view next_line(std::string_view& text, std::string& line)
    {
        const std::size_t nl = text.find('\n');
        line                 = std::string(text.substr(
            0, nl == std::string_view::npos ? std::string_view::npos : nl));
        return nl == std::string_view::npos ? std::string_view { }
                                            : text.substr(nl + 1);
    }

    std::string_view value_part(std::string_view line)
    {
        const std::size_t eq = Toml::assignment_at(line);
        return eq == std::string_view::npos ? std::string_view { }
                                            : trim(line.substr(eq + 1));
    }

    std::optional<JsonValue> parse_toml(std::string_view text)
    {
        Toml toml;
        std::string line;
        while (!text.empty()) {
            text                   = next_line(text, line);
            std::string_view value = value_part(line);
            // A multiline string that does not close on its own line swallows
            // the following lines; no key imza reads uses one, so the block
            // is skipped and the assignment becomes an empty string.
            if (value.size() >= 3 && (value[0] == '"' || value[0] == '\'')
                && value[1] == value[0] && value[2] == value[0]
                && value.find(std::string(3, value[0]), 3)
                    == std::string_view::npos) {
                const std::string triple(3, value[0]);
                std::string swallowed;
                while (!text.empty()) {
                    text = next_line(text, swallowed);
                    if (swallowed.find(triple) != std::string::npos) {
                        break;
                    }
                }
                line.resize(line.size() - value.size());
                toml.line(line + "\"\"");
                continue;
            }
            toml.line(line);
        }
        return toml.malformed ? std::nullopt
                              : std::optional<JsonValue>(toml.root);
    }

    struct Builder {
        MigrationBundle bundle;
        const std::set<std::string> known;

        // Resolves the id against the catalog first: an unknown provider
        // needs an endpoint to be worth a custom connection.
        void connection(std::string id, Connection connection)
        {
            if (!known.contains(id)) {
                connection.id    = std::string(CUSTOM_PROVIDER_ID);
                connection.label = id;
            } else {
                connection.id = std::move(id);
            }
            if (!connection.has_secret()
                || (connection.id == CUSTOM_PROVIDER_ID
                    && connection.endpoint.empty())) {
                return;
            }
            const std::string key = connection_key(connection);
            if (std::ranges::any_of(
                    bundle.connections, [&](const Connection& c) {
                        return connection_key(c) == key;
                    })) {
                return;
            }
            bundle.connections.push_back(std::move(connection));
        }

        void default_model(LastUsed used)
        {
            for (const Connection& connection : bundle.connections) {
                const std::string& imported = connection.label.empty()
                    ? connection.id
                    : connection.label;
                if (imported == used.provider) {
                    bundle.default_model = std::move(used);
                    return;
                }
            }
        }
    };

    McpServerConfig mcp_local(const JsonValue& server)
    {
        McpServerConfig config;
        config.type = "stdio";
        const std::vector<std::string> command
            = strings(member(server, "command"));
        if (!command.empty()) {
            config.command = command.front();
            config.args.assign(command.begin() + 1, command.end());
        }
        config.env               = string_map(member(server, "environment"));
        config.working_directory = json_string_member(server, "cwd");
        config.enabled
            = flag(server, "enabled", !flag(server, "disabled", false));
        return config;
    }

    McpServerConfig mcp_remote(const JsonValue& server)
    {
        McpServerConfig config;
        config.type    = "http";
        config.url     = json_string_member(server, "url");
        config.headers = string_map(member(server, "headers"));
        for (auto it = config.headers.begin(); it != config.headers.end();
            ++it) {
            constexpr std::string_view BEARER = "Bearer ";
            const std::string_view value(it->second);
            if (iequal(it->first, "Authorization")
                && value.starts_with(BEARER)) {
                config.bearer_token = std::string(value.substr(BEARER.size()));
                config.headers.erase(it);
                break;
            }
        }
        config.enabled
            = flag(server, "enabled", !flag(server, "disabled", false));
        return config;
    }

    void opencode_providers(const JsonValue& config,
        const std::filesystem::path& config_dir,
        const std::map<std::string, Credential>& credentials, Builder& build)
    {
        // V1 wrote provider.<id>.options; V2 writes providers.<id>.settings.
        for (const std::string_view section : { "provider", "providers" }) {
            const JsonValue* providers = member(config, section);
            if (providers == nullptr) {
                continue;
            }
            for (const auto& [id, entry] : entries(*providers)) {
                const JsonValue* settings = member(entry, "settings");
                if (settings == nullptr) {
                    settings = member(entry, "options");
                }
                Connection connection;
                if (settings != nullptr) {
                    connection.api_key = substitute(
                        json_string_member(*settings, "apiKey"), config_dir);
                    connection.endpoint = substitute(
                        json_string_member(*settings, "baseURL"), config_dir);
                }
                if (connection.endpoint.empty()) {
                    connection.endpoint = substitute(
                        json_string_member(entry, "api"), config_dir);
                }
                const auto credential = credentials.find(id);
                if (credential != credentials.end()) {
                    connection.api_key       = credential->second.key;
                    connection.refresh_token = credential->second.refresh;
                    connection.expires_at    = credential->second.expires;
                }
                build.connection(id, std::move(connection));
            }
        }
    }

    void opencode_mcp(const JsonValue& config, Builder& build)
    {
        const JsonValue* mcp = member(config, "mcp");
        if (mcp == nullptr) {
            return;
        }
        // V2 nests under `servers`; V1 was a flat map with a `timeout` sibling.
        const JsonValue* servers = member(*mcp, "servers");
        if (servers == nullptr) {
            servers = mcp;
        }
        for (const auto& [id, server] : entries(*servers)) {
            if (id == "timeout" || !server.is_object()) {
                continue;
            }
            const std::string type = json_string_member(server, "type");
            if (type == "local") {
                build.bundle.mcp_servers[id] = mcp_local(server);
            } else if (type == "remote") {
                build.bundle.mcp_servers[id] = mcp_remote(server);
            }
        }
    }

    void opencode_instructions(const JsonValue& config, Builder& build)
    {
        for (const std::string& entry :
            strings(member(config, "instructions"))) {
            const std::string path(trim(entry));
            if (path.empty() || path.starts_with("http")
                || path.find('*') != std::string::npos) {
                continue;
            }
            if (std::ranges::find(build.bundle.instructions, path)
                == build.bundle.instructions.end()) {
                build.bundle.instructions.push_back(path);
            }
        }
    }

    bool codex_reserved(std::string_view id)
    {
        return id == "openai" || id == "amazon-bedrock"
            || id == "amazon-bedrock-runtime" || id == "gcp" || id == "ollama"
            || id == "lmstudio";
    }

    void codex_providers(const JsonValue& config, Builder& build)
    {
        const JsonValue* providers = member(config, "model_providers");
        for (const auto& [id, entry] : entries(providers)) {
            if (codex_reserved(id)) {
                continue;
            }
            Connection connection;
            connection.endpoint       = json_string_member(entry, "base_url");
            const std::string env_key = json_string_member(entry, "env_key");
            connection.api_key        = env_key.empty()
                ? std::string { }
                : env_or_empty(env_key.c_str());
            build.connection(id, std::move(connection));
        }
        const std::string base_url
            = json_string_member(config, "openai_base_url");
        for (Connection& connection : build.bundle.connections) {
            if (connection.id == "openai" && connection.endpoint.empty()) {
                connection.endpoint = base_url;
            }
        }
    }

    void codex_mcp(const JsonValue& config, Builder& build)
    {
        const JsonValue* servers = member(config, "mcp_servers");
        for (const auto& [id, server] : entries(servers)) {
            McpServerConfig mcp;
            mcp.url     = json_string_member(server, "url");
            mcp.command = json_string_member(server, "command");
            if (!mcp.url.empty()) {
                mcp.type    = "http";
                mcp.headers = string_map(member(server, "http_headers"));
                const std::string bearer_env
                    = json_string_member(server, "bearer_token_env_var");
                mcp.bearer_token = bearer_env.empty()
                    ? std::string { }
                    : env_or_empty(bearer_env.c_str());
            } else if (!mcp.command.empty()) {
                mcp.type = "stdio";
                mcp.args = strings(member(server, "args"));
                mcp.env  = string_map(member(server, "env"));
            } else {
                continue;
            }
            build.bundle.mcp_servers[id] = std::move(mcp);
        }
    }

    void codex_auth(const JsonValue& auth, Builder& build)
    {
        const JsonValue* tokens = member(auth, "tokens");
        if (tokens != nullptr
            && !json_string_member(*tokens, "access_token").empty()) {
            Connection connection;
            connection.id      = std::string(OPENAI_SUBSCRIPTION_ID);
            connection.api_key = json_string_member(*tokens, "access_token");
            connection.refresh_token
                = json_string_member(*tokens, "refresh_token");
            connection.account_id = json_string_member(*tokens, "account_id");
            std::string claimed_account;
            std::int64_t expires = 0;
            parse_openai_token_claims(
                !json_string_member(*tokens, "id_token").empty()
                    ? json_string_member(*tokens, "id_token")
                    : connection.api_key,
                claimed_account, expires);
            if (connection.account_id.empty()) {
                connection.account_id = claimed_account;
            }
            connection.expires_at = expires;
            build.bundle.connections.push_back(std::move(connection));
        }
        Connection key;
        key.id      = "openai";
        key.api_key = json_string_member(auth, "OPENAI_API_KEY");
        build.connection("openai", std::move(key));
    }

    // Codex keeps provider and model in separate keys; `model_provider`
    // defaults to openai, which a ChatGPT login satisfies.
    void codex_default_model(const JsonValue& config, Builder& build)
    {
        LastUsed used;
        used.model    = json_string_member(config, "model");
        used.provider = json_string_member(config, "model_provider");
        if (used.model.empty()) {
            return;
        }
        if (const std::size_t slash = used.model.find('/');
            slash != std::string::npos) {
            if (used.provider.empty()) {
                used.provider = used.model.substr(0, slash);
            }
            if (used.model.starts_with(used.provider + "/")) {
                used.model = used.model.substr(slash + 1);
            }
        }
        if (used.provider.empty()) {
            used.provider = "openai";
        }
        const bool subscription = used.provider == "openai"
            && std::ranges::any_of(
                build.bundle.connections, [](const Connection& c) {
                    return c.id == OPENAI_SUBSCRIPTION_ID;
                });
        for (Connection& connection : build.bundle.connections) {
            const std::string imported
                = connection.label.empty() ? connection.id : connection.label;
            if (imported != used.provider
                && !(subscription && connection.id == OPENAI_SUBSCRIPTION_ID)) {
                continue;
            }
            if (connection.id == CUSTOM_PROVIDER_ID) {
                const JsonValue* providers = member(config, "model_providers");
                const JsonValue* entry     = providers
                    ? find_member(*providers, used.provider)
                    : nullptr;
                connection.dialects[used.model] = entry != nullptr
                        && json_string_member(*entry, "wire_api") == "chat"
                    ? ApiStandard::OPENAI
                    : ApiStandard::OPENAI_RESPONSES;
            }
            build.bundle.default_model = std::move(used);
            return;
        }
    }

    struct Adapter {
        std::string_view id;
        std::string_view label;
        MigrationFiles (*resolve)();
        MigrationBundle (*parse)(
            const MigrationFiles&, const std::set<std::string>&);
    };

    MigrationFiles resolve_opencode()
    {
        return find_opencode_files(opencode_config_dir(), opencode_data_dir());
    }

    MigrationFiles resolve_codex()
    {
        return find_codex_files(codex_config_dir());
    }

    const Adapter ADAPTERS[] = {
        { OPENCODE_SOURCE_ID, "OpenCode", resolve_opencode, parse_opencode },
        { CODEX_SOURCE_ID, "Codex", resolve_codex, parse_codex },
    };

} // namespace

MigrationBundle parse_opencode(
    const MigrationFiles& files, const std::set<std::string>& known)
{
    Builder build { { }, known };
    const std::filesystem::path config_dir = files.config_file.empty()
        ? std::filesystem::path { }
        : files.config_file.parent_path();
    const std::map<std::string, Credential> credentials
        = opencode_credentials(files);
    std::optional<JsonValue> config;
    if (!files.config_file.empty()) {
        config = read_jsonc(files.config_file);
        if (!config) {
            build.bundle.error = "Could not read "
                + files.config_file.filename().string() + ".";
        }
    }
    if (config) {
        opencode_providers(*config, config_dir, credentials, build);
    }
    for (const auto& [id, credential] : credentials) {
        const JsonValue* providers
            = config ? member(*config, "providers") : nullptr;
        const JsonValue* legacy
            = config ? member(*config, "provider") : nullptr;
        if ((providers != nullptr && find_member(*providers, id) != nullptr)
            || (legacy != nullptr && find_member(*legacy, id) != nullptr)) {
            continue;
        }
        Connection connection;
        connection.api_key       = credential.key;
        connection.refresh_token = credential.refresh;
        connection.expires_at    = credential.expires;
        build.connection(id, std::move(connection));
    }
    // auth.json alone is a valid source: the config file may be absent, and
    // these three read from it, so they must not run on a disengaged
    // optional (the dereference is UB that -O3 happened to survive).
    if (config) {
        opencode_mcp(*config, build);
        opencode_instructions(*config, build);
        const std::string model = json_string_member(*config, "model");
        const std::size_t slash = model.find('/');
        if (slash != std::string::npos && slash + 1 < model.size()
            && slash > 0) {
            std::string rest = model.substr(slash + 1);
            rest.resize(rest.find('#') != std::string::npos ? rest.find('#')
                                                            : rest.size());
            build.default_model({ model.substr(0, slash), rest });
        }
    }
    return std::move(build.bundle);
}

MigrationBundle parse_codex(
    const MigrationFiles& files, const std::set<std::string>& known)
{
    Builder build { { }, known };
    std::optional<JsonValue> config;
    if (!files.config_file.empty()) {
        const std::optional<std::string> text
            = read_text_file(files.config_file);
        config = text ? parse_toml(*text) : std::nullopt;
        if (!config) {
            build.bundle.error = "Could not read "
                + files.config_file.filename().string() + ".";
        }
    }
    if (const std::optional<JsonValue> auth = read_json_file(files.auth_file)) {
        codex_auth(*auth, build);
    }
    if (config) {
        codex_providers(*config, build);
        codex_mcp(*config, build);
        codex_default_model(*config, build);
    }
    return std::move(build.bundle);
}

std::filesystem::path opencode_home() { return { home_dir() }; }

std::filesystem::path opencode_config_dir()
{
    if (const char* override_dir = std::getenv("OPENCODE_CONFIG_DIR");
        override_dir && *override_dir) {
        return { override_dir };
    }
    if (const std::string xdg = env_or_empty("XDG_CONFIG_HOME"); !xdg.empty()) {
        return std::filesystem::path(xdg) / "opencode";
    }
    return opencode_home() / ".config" / "opencode";
}

std::filesystem::path opencode_data_dir()
{
    if (const std::string xdg = env_or_empty("XDG_DATA_HOME"); !xdg.empty()) {
        return std::filesystem::path(xdg) / "opencode";
    }
    return opencode_home() / ".local" / "share" / "opencode";
}

std::filesystem::path codex_config_dir()
{
    if (const char* override_dir = std::getenv("CODEX_HOME");
        override_dir && *override_dir) {
        return { override_dir };
    }
    return opencode_home() / ".codex";
}

MigrationFiles find_opencode_files(const std::filesystem::path& config_dir,
    const std::filesystem::path& data_dir)
{
    MigrationFiles files;
    for (const char* name : { "opencode.jsonc", "opencode.json" }) {
        const std::filesystem::path candidate = config_dir / name;
        if (std::filesystem::is_regular_file(candidate)) {
            files.config_file = candidate;
            break;
        }
    }
    const std::filesystem::path auth = data_dir / "auth.json";
    if (std::filesystem::is_regular_file(auth)) {
        files.auth_file = auth;
    }
    return files;
}

MigrationFiles find_codex_files(const std::filesystem::path& config_home)
{
    MigrationFiles files;
    if (std::filesystem::is_regular_file(config_home / "config.toml")) {
        files.config_file = config_home / "config.toml";
    }
    if (std::filesystem::is_regular_file(config_home / "auth.json")) {
        files.auth_file = config_home / "auth.json";
    }
    return files;
}

std::string opencode_auth_export(
    std::chrono::seconds timeout, std::string& error)
{
    // stdout is the JSON payload; the TTY warning and failures go to
    // stderr, which must not be merged into the parse input.
    const CommandResult result = run_command(
        "opencode auth export", timeout, { }, { }, StderrCapture::STDOUT_ONLY);
    if (!result.spawned) {
        error = "opencode is not on PATH; only its legacy auth.json was read.";
        return { };
    }
    if (result.timed_out) {
        error = "opencode auth export timed out; only its legacy auth.json was "
                "read.";
        return { };
    }
    if (result.exit_code != 0) {
        error = "opencode auth export failed (exit "
            + std::to_string(result.exit_code)
            + "); only its legacy auth.json was read.";
        return { };
    }
    std::string json(trim(result.output));
    if (json.empty()) {
        error = "opencode auth export returned no credentials.";
    }
    return json;
}

std::vector<MigrationSource> migration_sources()
{
    std::vector<MigrationSource> sources;
    for (const Adapter& adapter : ADAPTERS) {
        if (!adapter.resolve().empty()) {
            sources.push_back(
                { std::string(adapter.id), std::string(adapter.label) });
        }
    }
    return sources;
}

MigrationBundle parse_migration_source(const std::string& source_id,
    const std::vector<std::string>& known_providers)
{
    const std::set<std::string> known(
        known_providers.begin(), known_providers.end());
    for (const Adapter& adapter : ADAPTERS) {
        if (adapter.id != source_id) {
            continue;
        }
        MigrationFiles files = adapter.resolve();
        MigrationBundle bundle;
        // Detection never spawns the CLI; only a chosen import does.
        if (adapter.id == OPENCODE_SOURCE_ID) {
            files.credentials_json
                = opencode_auth_export(EXPORT_TIMEOUT, bundle.export_error);
        }
        MigrationBundle parsed = adapter.parse(files, known);
        parsed.export_error    = bundle.export_error;
        return parsed;
    }
    return MigrationBundle { };
}

MigrationApplied apply_migration(Config& config, MigrationBundle& bundle)
{
    MigrationApplied applied;
    for (Connection& connection : bundle.connections) {
        if (find_connection(config.providers, connection_key(connection))
            != nullptr) {
            continue;
        }
        config.providers.push_back(std::move(connection));
        ++applied.connections;
    }
    bundle.connections.clear();

    for (auto& [id, server] : bundle.mcp_servers) {
        if (!config.mcp_servers.contains(id)) {
            config.mcp_servers[id] = std::move(server);
            ++applied.mcp_servers;
        }
    }
    bundle.mcp_servers.clear();

    for (std::string& entry : bundle.instructions) {
        if (std::ranges::find(config.instructions, entry)
            == config.instructions.end()) {
            config.instructions.push_back(std::move(entry));
            ++applied.instructions;
        }
    }
    bundle.instructions.clear();

    if (bundle.default_model && !config.last_used) {
        config.last_used = std::move(bundle.default_model);
        bundle.default_model.reset();
        applied.default_model = true;
    }
    return applied;
}

} // namespace imza
