#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

#include "platform/config.h"
#include "platform/config_store.h"
#include "providers/migration.h"
#include "test_fs.h"
#include "test_platform.h"

namespace {

using imza::test::TempDir;

// Catalog ids a typical imza install serves; the parser only needs the set.
std::set<std::string> catalog()
{
    return { "anthropic", "openai", "openrouter", "opencode", "github-copilot",
        "custom" };
}

imza::MigrationFiles write_opencode(const TempDir& dir,
    const std::string& config, const std::string& config_name,
    const std::string& auth)
{
    imza::test::write_file(dir.file("config/opencode/" + config_name), config);
    imza::test::write_file(dir.file("data/opencode/auth.json"), auth);
    imza::MigrationFiles files;
    files.config_file = dir.file("config/opencode/" + config_name);
    files.auth_file   = dir.file("data/opencode/auth.json");
    return files;
}

imza::MigrationFiles write_codex(
    const TempDir& dir, const std::string& config, const std::string& auth)
{
    imza::test::write_file(dir.file("codex/config.toml"), config);
    imza::test::write_file(dir.file("codex/auth.json"), auth);
    imza::MigrationFiles files;
    files.config_file = dir.file("codex/config.toml");
    files.auth_file   = dir.file("codex/auth.json");
    return files;
}

// The connection with this identity, or null when the import did not
// produce one; has() is the negative check.
const imza::Connection* find(const imza::MigrationBundle& bundle,
    const std::string& id, const std::string& label = "")
{
    for (const imza::Connection& connection : bundle.connections) {
        if (connection.id == id && connection.label == label) {
            return &connection;
        }
    }
    return nullptr;
}

bool has(const imza::MigrationBundle& bundle, const std::string& id,
    const std::string& label = "")
{
    return find(bundle, id, label) != nullptr;
}

const imza::McpServerConfig& mcp(
    const imza::MigrationBundle& bundle, const std::string& id)
{
    static const imza::McpServerConfig missing;
    const auto it = bundle.mcp_servers.find(id);
    return it == bundle.mcp_servers.end() ? missing : it->second;
}

} // namespace

TEST_CASE("detection")
{
    SUBCASE("finds each tool only when its files exist, jsonc outranking json")
    {
        TempDir dir;
        const auto config = dir.file("oc-config");
        const auto data   = dir.file("oc-data");
        CHECK(imza::find_opencode_files(config, data).empty());
        imza::test::write_file(config / "opencode.json", "{}");
        imza::test::write_file(config / "opencode.jsonc", "{ not even json");
        const imza::MigrationFiles files
            = imza::find_opencode_files(config, data);
        CHECK(files.config_file.filename() == "opencode.jsonc");
        CHECK(files.auth_file.empty());

        const auto home = dir.file("codex-home");
        CHECK(imza::find_codex_files(home).empty());
        imza::test::write_file(home / "auth.json", "{}");
        CHECK_FALSE(imza::find_codex_files(home).empty());
    }

    SUBCASE("roots follow XDG on every platform and honour the overrides")
    {
        TempDir dir;
        const std::filesystem::path home = dir.path;
#ifdef _WIN32
        imza::test::ScopedEnv home_env("USERPROFILE", home.string());
#else
        imza::test::ScopedEnv home_env("HOME", home.string());
#endif
        imza::test::ScopedEnv xdg_config("XDG_CONFIG_HOME", "");
        imza::test::ScopedEnv xdg_data("XDG_DATA_HOME", "");
        imza::test::ScopedEnv override_dir("OPENCODE_CONFIG_DIR", "");
        imza::test::ScopedEnv codex("CODEX_HOME", "");
        CHECK(imza::opencode_config_dir() == home / ".config" / "opencode");
        CHECK(imza::opencode_data_dir()
            == home / ".local" / "share" / "opencode");
        CHECK(imza::codex_config_dir() == home / ".codex");

        imza::test::set_env("XDG_DATA_HOME", (home / "xdg-data").string());
        imza::test::set_env("OPENCODE_CONFIG_DIR", "/custom/oc");
        imza::test::set_env("CODEX_HOME", "/custom/codex");
        CHECK(imza::opencode_config_dir().string() == "/custom/oc");
        CHECK(imza::opencode_data_dir() == home / "xdg-data" / "opencode");
        CHECK(imza::codex_config_dir().string() == "/custom/codex");
    }

    SUBCASE("aggregates every detected source without parsing")
    {
        TempDir dir;
        imza::test::ScopedEnv oc_config(
            "OPENCODE_CONFIG_DIR", dir.file("oc-config").string());
        imza::test::ScopedEnv xdg_data(
            "XDG_DATA_HOME", dir.file("xdg-data").string());
        imza::test::ScopedEnv codex_home(
            "CODEX_HOME", dir.file("codex-home").string());
        CHECK(imza::migration_sources().empty());

        imza::test::write_file(dir.file("codex-home/auth.json"), "{}");
        imza::test::write_file(dir.file("xdg-data/opencode/auth.json"), "{}");
        const auto sources = imza::migration_sources();
        REQUIRE(sources.size() == 2);
        CHECK(sources[0] == imza::MigrationSource { "opencode", "OpenCode" });
        CHECK(sources[1] == imza::MigrationSource { "codex", "Codex" });
    }
}

TEST_CASE("opencode config")
{
    SUBCASE("JSONC comments, trailing commas, a BOM and CRLF all parse")
    {
        TempDir dir;
        const std::string config
            = "\xEF\xBB\xBF{\r\n // schema\r\n \"$schema\": \"x\", /* block "
              "*/\r\n"
              "  \"providers\": {\r\n"
              "    \"anthropic\": { \"settings\": { \"apiKey\": \"sk-ant\", }, "
              "},\r\n"
              "    \"openai\": { \"settings\": { \"apiKey\": \"sk-oai\", /* "
              "tail */ }, },\r\n"
              "  },\r\n}\r\n";
        const imza::MigrationBundle bundle = imza::parse_opencode(
            write_opencode(dir, config, "opencode.jsonc", "{}"), catalog());
        REQUIRE(has(bundle, "anthropic"));
        CHECK(find(bundle, "anthropic")->api_key == "sk-ant");
        CHECK(find(bundle, "openai")->api_key == "sk-oai");
        CHECK(bundle.error.empty());
    }

    SUBCASE("an unreadable config is an error but credentials still import")
    {
        TempDir dir;
        const imza::MigrationBundle bundle = imza::parse_opencode(
            write_opencode(dir, "{ not json", "opencode.json",
                R"({"anthropic":{"type":"api","key":"sk-auth-only"}})"),
            catalog());
        REQUIRE(bundle.connections.size() == 1);
        CHECK(bundle.error == "Could not read opencode.json.");
    }

    SUBCASE("{env:} and {file:} are substituted the way OpenCode does")
    {
        TempDir dir;
        imza::test::ScopedEnv set("IMZA_OC_TEST_KEY", "sk-from-env");
        imza::test::ScopedEnv unset("IMZA_OC_TEST_UNSET", "");
#ifdef _WIN32
        imza::test::ScopedEnv home("USERPROFILE", dir.path.string());
#else
        imza::test::ScopedEnv home("HOME", dir.path.string());
#endif
        imza::test::write_file(
            dir.file("config/opencode/relative.key"), "  sk-relative\n");
        imza::test::write_file(dir.file("home.key"), "sk-home\n");
        const std::string config           = R"({
          "providers": {
            "anthropic": { "settings": { "apiKey": "{env:IMZA_OC_TEST_KEY}" } },
            "openrouter": { "settings": { "apiKey": "{file:relative.key}" } },
            "opencode": { "settings": { "apiKey": "{file:~/home.key}" } },
            "openai": { "settings": { "apiKey": "{env:IMZA_OC_TEST_UNSET}" } }
          }
        })";
        const imza::MigrationBundle bundle = imza::parse_opencode(
            write_opencode(dir, config, "opencode.json", "{}"), catalog());
        REQUIRE(has(bundle, "anthropic"));
        REQUIRE(has(bundle, "openrouter"));
        REQUIRE(has(bundle, "opencode"));
        CHECK(find(bundle, "anthropic")->api_key == "sk-from-env");
        CHECK(find(bundle, "openrouter")->api_key == "sk-relative");
        CHECK(find(bundle, "opencode")->api_key == "sk-home");
        // An unset variable leaves no credential, so no connection.
        CHECK_FALSE(has(bundle, "openai"));
    }

    SUBCASE("V1 provider.options entries read like V2 providers.settings")
    {
        TempDir dir;
        const std::string config           = R"({
          "provider": {
            "anthropic": { "options": { "apiKey": "sk-ant" } },
            "openai": { "options": { "apiKey": "sk-oai", "baseURL": "https://proxy.example/v1" } }
          }
        })";
        const imza::MigrationBundle bundle = imza::parse_opencode(
            write_opencode(dir, config, "opencode.json", "{}"), catalog());
        REQUIRE(has(bundle, "anthropic"));
        REQUIRE(has(bundle, "openai"));
        CHECK(find(bundle, "anthropic")->api_key == "sk-ant");
        CHECK(find(bundle, "openai")->endpoint == "https://proxy.example/v1");
    }

    SUBCASE("a provider without any credential is not imported")
    {
        TempDir dir;
        const imza::MigrationBundle bundle = imza::parse_opencode(
            write_opencode(dir,
                R"({ "providers": { "anthropic": { "settings": { "baseURL": "https://x.example" } } } })",
                "opencode.json", "{}"),
            catalog());
        CHECK(bundle.connections.empty());
    }
}

TEST_CASE("opencode credentials")
{
    SUBCASE("auth.json api, wellknown and oauth entries import; unknown types "
            "do not")
    {
        TempDir dir;
        const imza::MigrationBundle bundle = imza::parse_opencode(
            write_opencode(dir, "{}", "opencode.json",
                R"({"anthropic":{"type":"api","key":"sk-ant"},)"
                R"("opencode":{"type":"wellknown","key":"k","token":"t"},)"
                R"("github-copilot":{"type":"oauth","refresh":"rf-1","access":"ac-1","expires":1900000000},)"
                R"("weird":{"type":"saml","key":"k"}})"),
            catalog());
        REQUIRE(has(bundle, "anthropic"));
        REQUIRE(has(bundle, "opencode"));
        REQUIRE(has(bundle, "github-copilot"));
        CHECK(find(bundle, "anthropic")->api_key == "sk-ant");
        CHECK(find(bundle, "opencode")->api_key == "t");
        const imza::Connection& copilot = *find(bundle, "github-copilot");
        CHECK(copilot.api_key == "ac-1");
        CHECK(copilot.refresh_token == "rf-1");
        CHECK(copilot.expires_at == 1900000000);
        CHECK_FALSE(has(bundle, "custom", "weird"));
    }

    SUBCASE("a credential in the config wins over the same provider's "
            "auth.json entry only when set")
    {
        TempDir dir;
        const imza::MigrationBundle bundle = imza::parse_opencode(
            write_opencode(dir,
                R"({ "providers": { "anthropic": { "settings": { "apiKey": "sk-from-config" } } } })",
                "opencode.json",
                R"({"anthropic":{"type":"api","key":"sk-from-auth"}})"),
            catalog());
        REQUIRE(bundle.connections.size() == 1);
        CHECK(bundle.connections.front().api_key == "sk-from-auth");
    }

    SUBCASE("the auth export dump supplies OpenCode 2 credentials and wins "
            "over auth.json")
    {
        TempDir dir;
        imza::MigrationFiles files = write_opencode(dir, "{}", "opencode.json",
            R"({"anthropic":{"type":"api","key":"sk-legacy"}})");
        files.credentials_json     = R"([
          {"id":"cred_1","integrationID":"anthropic","label":"API key","active":true,
           "value":{"type":"key","key":"sk-export"}},
          {"id":"cred_2","integrationID":"github-copilot","label":"OAuth","active":true,
           "value":{"type":"oauth","refresh":"rf-exp","access":"ac-exp","expires":1900000000}},
          {"id":"cred_3","integrationID":"opencode","label":"Env","active":true,
           "value":{"type":"external","methodID":"env"}},
          {"id":"cred_4","integrationID":"openai","label":"Old","active":false,
           "value":{"type":"key","key":"sk-inactive"}},
          {"id":"cred_5","integrationID":"openai","label":"Live","active":true,
           "value":{"type":"key","key":"sk-active"}}
        ])";
        const imza::MigrationBundle bundle
            = imza::parse_opencode(files, catalog());
        REQUIRE(has(bundle, "anthropic"));
        REQUIRE(has(bundle, "github-copilot"));
        CHECK(find(bundle, "anthropic")->api_key == "sk-export");
        CHECK(find(bundle, "github-copilot")->refresh_token == "rf-exp");
        // external carries no secret and does not become a connection.
        CHECK_FALSE(has(bundle, "custom", "opencode"));
        // The active login of an integration wins over its inactive one.
        CHECK(find(bundle, "openai")->api_key == "sk-active");

        files.credentials_json.clear();
        const imza::MigrationBundle legacy
            = imza::parse_opencode(files, catalog());
        REQUIRE(has(legacy, "anthropic"));
        CHECK(find(legacy, "anthropic")->api_key == "sk-legacy");
    }

    SUBCASE(
        "a credential for a provider the config does not list still imports")
    {
        TempDir dir;
        const imza::MigrationBundle bundle = imza::parse_opencode(
            write_opencode(dir,
                R"({ "providers": { "openai": { "settings": { "apiKey": "k" } } } })",
                "opencode.json",
                R"({"anthropic/":{"type":"api","key":"sk-slash"}})"),
            catalog());
        REQUIRE(has(bundle, "anthropic"));
        CHECK(find(bundle, "anthropic")->api_key == "sk-slash");
    }
}

TEST_CASE("opencode ids, default model, mcp and instructions")
{
    SUBCASE(
        "an unknown provider needs an endpoint to become a custom connection")
    {
        TempDir dir;
        const std::string config           = R"({
          "providers": {
            "company": { "settings": { "apiKey": "gw-key", "baseURL": "https://gateway.example/v1" } },
            "mystery": { "settings": { "apiKey": "k" } }
          },
          "model": "company/coder"
        })";
        const imza::MigrationBundle bundle = imza::parse_opencode(
            write_opencode(dir, config, "opencode.json", "{}"), catalog());
        REQUIRE(bundle.connections.size() == 1);
        REQUIRE(has(bundle, "custom", "company"));
        CHECK(find(bundle, "custom", "company")->endpoint
            == "https://gateway.example/v1");
        REQUIRE(bundle.default_model.has_value());
        CHECK(bundle.default_model->provider == "company");
        CHECK(bundle.default_model->model == "coder");
    }

    SUBCASE("the default model splits on the first slash, drops the variant, "
            "and needs its provider")
    {
        TempDir dir;
        const imza::MigrationBundle bundle
            = imza::parse_opencode(write_opencode(dir, R"({
          "providers": { "openrouter": { "settings": { "apiKey": "k" } } },
          "model": "openrouter/anthropic/claude-sonnet-4#high"
        })",
                                       "opencode.json", "{}"),
                catalog());
        REQUIRE(bundle.default_model.has_value());
        CHECK(bundle.default_model->model == "anthropic/claude-sonnet-4");

        CHECK_FALSE(imza::parse_opencode(write_opencode(dir, R"({
          "providers": { "anthropic": { "settings": { "apiKey": "k" } } },
          "model": "openai/gpt-5"
        })",
                                             "opencode.json", "{}"),
            catalog())
                .default_model.has_value());
    }

    SUBCASE(
        "V2 mcp.servers and the V1 flat layout map local and remote servers")
    {
        TempDir dir;
        const std::string config     = R"({
          "mcp": {
            "servers": {
              "context7": { "type": "local", "command": ["npx", "-y", "@upstash/context7-mcp"],
                            "environment": { "CTX_TOKEN": "abc" }, "disabled": true },
              "cloud": { "type": "remote", "url": "https://mcp.example/api",
                         "headers": { "Authorization": "Bearer tok-123", "X-Tenant": "eng" } },
              "broken": { "command": ["x"] }
            },
            "timeout": { "startup": 5000 }
          }
        })";
        imza::MigrationBundle bundle = imza::parse_opencode(
            write_opencode(dir, config, "opencode.json", "{}"), catalog());
        REQUIRE(bundle.mcp_servers.size() == 2);
        CHECK(mcp(bundle, "context7").command == "npx");
        CHECK(mcp(bundle, "context7").args
            == std::vector<std::string> { "-y", "@upstash/context7-mcp" });
        CHECK(mcp(bundle, "context7").env.at("CTX_TOKEN") == "abc");
        CHECK(mcp(bundle, "context7").enabled == false);
        CHECK(mcp(bundle, "cloud").url == "https://mcp.example/api");
        CHECK(mcp(bundle, "cloud").bearer_token == "tok-123");
        CHECK(mcp(bundle, "cloud").headers.size() == 1);

        const std::string v1
            = R"({ "mcp": { "ctx": { "type": "local", "command": ["docker", "run"],
            "environment": { "A": "b" }, "enabled": false, "cwd": "/srv" }, "timeout": 5 } })";
        bundle = imza::parse_opencode(
            write_opencode(dir, v1, "opencode.json", "{}"), catalog());
        REQUIRE(bundle.mcp_servers.size() == 1);
        CHECK(mcp(bundle, "ctx").working_directory == "/srv");
        // V1's `enabled: false` is the same server state as V2's `disabled`.
        CHECK(mcp(bundle, "ctx").enabled == false);
    }

    SUBCASE("only local instruction paths are imported, without duplicates")
    {
        TempDir dir;
        const imza::MigrationBundle bundle
            = imza::parse_opencode(write_opencode(dir, R"({
          "instructions": ["AGENTS.md", "docs/guidelines.md", "https://example.com/AGENTS.md", "docs/*.md", "AGENTS.md", "  "]
        })",
                                       "opencode.json", "{}"),
                catalog());
        CHECK(bundle.instructions
            == std::vector<std::string> { "AGENTS.md", "docs/guidelines.md" });
    }
}

TEST_CASE("codex")
{
    SUBCASE("an api key and a ChatGPT login both import, the login as the "
            "subscription")
    {
        TempDir dir;
        // The payload decodes to {"exp":1900000000}.
        const std::string token = "e30.eyJleHAiOjE5MDAwMDAwMDB9.c2ln";
        const std::string auth
            = R"({"OPENAI_API_KEY":"sk-oai","auth_mode":"chatgpt","tokens":{)"
              R"("access_token":")"
            + token
            + R"(","refresh_token":"rf-codex","account_id":"acc-1"},)"
              R"("last_refresh":"2025-01-01T00:00:00Z"})";
        const imza::MigrationBundle bundle
            = imza::parse_codex(write_codex(dir, "", auth), catalog());
        REQUIRE(bundle.connections.size() == 2);
        REQUIRE(has(bundle, "openai"));
        CHECK(find(bundle, "openai")->api_key == "sk-oai");
        const imza::Connection& login
            = *find(bundle, std::string(imza::OPENAI_SUBSCRIPTION_ID));
        CHECK(login.refresh_token == "rf-codex");
        CHECK(login.account_id == "acc-1");
        CHECK(login.expires_at == 1900000000);
        CHECK(bundle.error.empty());
    }

    SUBCASE("config.toml: custom providers resolve env keys; reserved ids and "
            "openai_base_url")
    {
        TempDir dir;
        imza::test::ScopedEnv key("IMZA_CODEX_TEST_KEY", "sk-codex");
        const std::string config = R"toml(# a comment
model = "openai/gpt-5"
openai_base_url = "https://proxy.example/v1"
approval_policy = "on-request"

[features]
web_search = true

[model_providers.openai]
base_url = "https://stale.example/v1"
env_key = "IMZA_CODEX_TEST_KEY"

[model_providers.company]
base_url = "https://gateway.example/v1"
env_key = "IMZA_CODEX_TEST_KEY"
wire_api = "responses"

[model_providers.missing]
env_key = "IMZA_CODEX_TEST_UNSET"
)toml";
        const imza::MigrationFiles files
            = write_codex(dir, config, R"({"OPENAI_API_KEY":"sk-oai"})");
        const imza::MigrationBundle bundle
            = imza::parse_codex(files, catalog());
        REQUIRE(bundle.connections.size() == 2);
        REQUIRE(has(bundle, "openai"));
        REQUIRE(has(bundle, "custom", "company"));
        CHECK(find(bundle, "openai")->endpoint == "https://proxy.example/v1");
        CHECK(find(bundle, "custom", "company")->api_key == "sk-codex");
        CHECK_FALSE(has(bundle, "custom", "missing"));
        REQUIRE(bundle.default_model.has_value());
        CHECK(bundle.default_model->provider == "openai");
        CHECK(bundle.default_model->model == "gpt-5");
    }

    SUBCASE("a ChatGPT login binds the openai default model; wire_api chat "
            "maps to chat completions")
    {
        TempDir dir;
        imza::test::ScopedEnv company("IMZA_CODEX_TEST_COMPANY", "gw-key");
        const std::string config = R"toml(
model = "gpt-5-codex"
model_provider = "company"

[model_providers.company]
base_url = "https://gateway.example/v1"
env_key = "IMZA_CODEX_TEST_COMPANY"
wire_api = "chat"
)toml";
        const std::string token  = "e30.eyJleHAiOjE5MDAwMDAwMDB9.c2ln";
        const imza::MigrationBundle bundle = imza::parse_codex(
            write_codex(dir, config,
                R"({"tokens":{"access_token":")" + token
                    + R"(","refresh_token":"rf","account_id":"a"}})"),
            catalog());
        REQUIRE(bundle.connections.size() == 2);
        REQUIRE(has(bundle, "custom", "company"));
        REQUIRE(bundle.default_model.has_value());
        CHECK(bundle.default_model->provider == "company");
        CHECK(find(bundle, "custom", "company")->dialects.at("gpt-5-codex")
            == imza::ApiStandard::OPENAI);

        // Without model_provider the subscription satisfies the openai default.
        const imza::MigrationBundle defaulted = imza::parse_codex(
            write_codex(dir, "model = \"gpt-5\"\n",
                R"({"tokens":{"access_token":")" + token
                    + R"(","refresh_token":"rf","account_id":"a"}})"),
            catalog());
        REQUIRE(defaulted.default_model.has_value());
        CHECK(defaulted.default_model->model == "gpt-5");
    }

    SUBCASE("config.toml: quoted keys, multiline strings, arrays, env tables "
            "and mcp_servers")
    {
        TempDir dir;
        imza::test::ScopedEnv bearer("IMZA_CODEX_TEST_BEARER", "tok-123");
        const std::string config = R"toml(
[projects."/home/me/my.proj"]
trust_level = "trusted"

[mcp_servers.context7]
command = "npx"
args = ["-y", "@upstash/context7-mcp"]
startup_timeout_sec = 10.5

[mcp_servers.context7.env]
CTX_TOKEN = "abc"

[mcp_servers.cloud]
url = "https://mcp.example/api"
bearer_token_env_var = "IMZA_CODEX_TEST_BEARER"

[mcp_servers.cloud.http_headers]
X-Tenant = "eng"

[mcp_servers.broken]
url = ""

[notice]
message = '''
line one
line two'''
)toml";
        const imza::MigrationBundle bundle
            = imza::parse_codex(write_codex(dir, config, "{}"), catalog());
        REQUIRE(bundle.mcp_servers.size() == 2);
        CHECK(mcp(bundle, "context7").type == "stdio");
        CHECK(mcp(bundle, "context7").args
            == std::vector<std::string> { "-y", "@upstash/context7-mcp" });
        CHECK(mcp(bundle, "context7").env.at("CTX_TOKEN") == "abc");
        CHECK(mcp(bundle, "cloud").bearer_token == "tok-123");
        CHECK(mcp(bundle, "cloud").headers.at("X-Tenant") == "eng");
        CHECK(bundle.error.empty());
    }

    SUBCASE("a malformed config is an error but auth.json still imports")
    {
        TempDir dir;
        const imza::MigrationBundle bundle = imza::parse_codex(
            write_codex(dir, "[model_providers\nbroken = ==",
                R"({"OPENAI_API_KEY":"sk-oai"})"),
            catalog());
        REQUIRE(bundle.connections.size() == 1);
        CHECK(bundle.error == "Could not read config.toml.");
    }
}

TEST_CASE("apply_migration")
{
    SUBCASE("appends connections, servers, instructions and model; never "
            "overwrites")
    {
        imza::Config config;
        config.instructions = { "existing.md" };
        imza::Connection existing;
        existing.id      = "anthropic";
        existing.api_key = "old";
        config.providers.push_back(existing);
        config.mcp_servers["ctx"] = imza::McpServerConfig { };
        config.last_used          = imza::LastUsed { "openai", "gpt" };

        imza::MigrationBundle bundle;
        imza::Connection dup;
        dup.id      = "anthropic";
        dup.api_key = "new";
        bundle.connections.push_back(dup);
        imza::Connection fresh;
        fresh.id      = "openrouter";
        fresh.api_key = "k";
        bundle.connections.push_back(fresh);
        bundle.mcp_servers["ctx"]   = imza::McpServerConfig { };
        bundle.mcp_servers["other"] = imza::McpServerConfig { };
        bundle.instructions         = { "AGENTS.md", "existing.md" };
        bundle.default_model        = imza::LastUsed { "openrouter", "other" };

        const imza::MigrationApplied applied
            = imza::apply_migration(config, bundle);
        CHECK(applied.connections == 1);
        CHECK(applied.mcp_servers == 1);
        CHECK(applied.instructions == 1);
        CHECK_FALSE(applied.default_model);
        REQUIRE(config.providers.size() == 2);
        CHECK(config.providers.front().api_key == "old");
        CHECK(config.last_used->model == "gpt");
        CHECK(config.instructions
            == std::vector<std::string> { "existing.md", "AGENTS.md" });
        // Accepted entries are moved out so a re-apply cannot duplicate them.
        CHECK(bundle.connections.empty());
        CHECK(bundle.mcp_servers.empty());
    }

    SUBCASE("an imported subscription never overwrites an existing login; "
            "empty is a no-op")
    {
        imza::Config config;
        imza::Connection login;
        login.id            = std::string(imza::OPENAI_SUBSCRIPTION_ID);
        login.api_key       = "live";
        login.refresh_token = "live-rf";
        config.providers.push_back(login);
        imza::MigrationBundle bundle;
        imza::Connection imported;
        imported.id            = std::string(imza::OPENAI_SUBSCRIPTION_ID);
        imported.api_key       = "stale";
        imported.refresh_token = "stale-rf";
        bundle.connections.push_back(imported);
        CHECK(imza::apply_migration(config, bundle).connections == 0);
        REQUIRE(config.providers.size() == 1);
        CHECK(config.providers.front().api_key == "live");

        imza::MigrationBundle empty;
        CHECK_FALSE(imza::apply_migration(config, empty).any());
    }
}

TEST_CASE("a migration commits through the single config owner")
{
    imza::test::IsolatedDataHome home;
    imza::ConfigStore store(imza::Config { }, imza::config_path());
    imza::MigrationBundle bundle;
    imza::Connection connection;
    connection.id      = "anthropic";
    connection.api_key = "sk-plain";
    bundle.connections.push_back(connection);

    imza::MigrationApplied applied;
    const imza::ConfigUpdateResult result
        = store.update([&](imza::Config& latest) {
              applied = imza::apply_migration(latest, bundle);
              return applied.any();
          });
    CHECK(result == imza::ConfigUpdateResult::UPDATED);
    CHECK(applied.connections == 1);

    imza::Config reloaded;
    REQUIRE(
        imza::load_config(imza::config_path(), reloaded) == imza::Status::OK);
    REQUIRE(reloaded.providers.size() == 1);
    CHECK(reloaded.providers.front().api_key == "sk-plain");

    imza::MigrationBundle empty;
    const imza::ConfigUpdateResult unchanged
        = store.update([&](imza::Config& latest) {
              return imza::apply_migration(latest, empty).any();
          });
    CHECK(unchanged == imza::ConfigUpdateResult::UNCHANGED);
}
