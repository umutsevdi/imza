#include <doctest/doctest.h>
#include <ftxui/component/event.hpp>
#include <ftxui/screen/screen.hpp>

#include "app/flows.h"
#include "common/modal.h"
#include "providers/migration.h"
#include "providers/catalog.h"
#include "test_fs.h"
#include "test_helpers.h"
#include "test_platform.h"
#include "test_state.h"
#include "frontends/tui/ui.h"

#include <ctime>
#include <filesystem>
#include <string>

namespace {

using imza::test::TempDir;

// Without a seeded catalog every imported id is unknown and needs an
// endpoint to import at all.
void seed_test_catalog()
{
    imza::Catalog catalog;
    catalog.fetched_at = static_cast<std::int64_t>(std::time(nullptr));
    for (const char* id : { "anthropic", "openai", "openrouter" }) {
        imza::CachedProvider provider;
        provider.npm          = "@ai-sdk/openai-compatible";
        catalog.providers[id] = provider;
    }
    std::ignore = imza::save_catalog(imza::presets_path(), catalog);
}

// Redirects OpenCode's roots at a scratch directory: the config dir
// through OPENCODE_CONFIG_DIR, the data dir through XDG_DATA_HOME. PATH is
// emptied as well: an import spawns `opencode auth export`, and a developer
// with the binary installed must not have their real credentials imported.
class OpenCodeRoots {
public:
    explicit OpenCodeRoots(const TempDir& dir)
        : _config("OPENCODE_CONFIG_DIR", dir.file("oc-config").string())
        , _data("XDG_DATA_HOME", dir.file("oc-data-home").string())
        , _no_opencode("PATH", dir.file("empty-bin").string())
    {
        std::filesystem::create_directories(config_dir());
        std::filesystem::create_directories(data_dir());
        std::filesystem::create_directories(dir.file("empty-bin"));
        seed_test_catalog();
    }

    std::filesystem::path config_dir() const
    {
        return imza::opencode_config_dir();
    }

    std::filesystem::path data_dir() const { return imza::opencode_data_dir(); }

private:
    imza::test::IsolatedDataHome _data_home;
    imza::test::ScopedEnv _config;
    imza::test::ScopedEnv _data;
    imza::test::ScopedEnv _no_opencode;
};

// Redirects Codex CLI's home at a scratch directory through CODEX_HOME.
class CodexRoots {
public:
    explicit CodexRoots(const TempDir& dir)
        : _home("CODEX_HOME", dir.file("codex-home").string())
    {
        std::filesystem::create_directories(home());
        seed_test_catalog();
    }

    std::filesystem::path home() const { return imza::codex_config_dir(); }

private:
    imza::test::IsolatedDataHome _data_home;
    imza::test::ScopedEnv _home;
};

std::string flat(ftxui::Component& component)
{
    return imza::test::collapse_whitespace(imza::test::without_ansi(
        imza::test::to_text(component->Render(), 80, 24)));
}

imza::MigrateModal opencode_modal()
{
    imza::MigrateModal modal;
    modal.sources.push_back({ "opencode", "OpenCode" });
    return modal;
}

imza::MigrateModal codex_modal()
{
    imza::MigrateModal modal;
    modal.sources.push_back({ "codex", "Codex" });
    return modal;
}

} // namespace

TEST_CASE("the wizard presents the detected source before any write")
{
    TempDir dir;
    OpenCodeRoots roots(dir);
    imza::test::write_file(roots.data_dir() / "auth.json",
        R"({"anthropic":{"type":"api","key":"sk-modal"}})");
    auto state = imza::test::make_test_state();
    imza::enqueue_user_modal(*state, opencode_modal());
    REQUIRE(
        std::holds_alternative<imza::MigrateModal>(state->session->modal()));

    ftxui::Component modal   = imza::make_modal(state);
    const std::string choose = flat(modal);
    CHECK(choose.find("Welcome to Imza") != std::string::npos);
    CHECK(choose.find("OpenCode") != std::string::npos);
    CHECK(choose.find("Enter import") != std::string::npos);
    CHECK(state->config->snapshot()->providers.empty());
}

TEST_CASE("importing shows what landed and nothing else")
{
    SUBCASE("a full import reports counts and the adopted model")
    {
        TempDir dir;
        OpenCodeRoots roots(dir);
        imza::test::write_file(roots.config_dir() / "opencode.jsonc", R"({
          "providers": { "openai": { "settings": { "apiKey": "sk-oai" } } },
          "model": "openai/gpt-5#high",
          "mcp": { "servers": { "ctx": { "type": "local", "command": ["npx", "ctx"] } } },
          "instructions": ["AGENTS.md"],
        })");
        imza::test::write_file(roots.data_dir() / "auth.json",
            R"({"anthropic":{"type":"api","key":"sk-ant"}})");
        auto state = imza::test::make_test_state();
        imza::enqueue_user_modal(*state, opencode_modal());
        ftxui::Component modal = imza::make_modal(state);
        REQUIRE(modal->OnEvent(ftxui::Event::Return));
        const std::string result = flat(modal);
        CHECK(result.find("Migration successful!") != std::string::npos);
        CHECK(result.find("Imza imported:") != std::string::npos);
        CHECK(result.find("2 providers") != std::string::npos);
        CHECK(result.find("1 MCP server") != std::string::npos);
        CHECK(result.find("1 instruction file") != std::string::npos);
        CHECK(result.find("Starting with openai/gpt-5") != std::string::npos);

        const std::shared_ptr<const imza::Config> config
            = state->config->snapshot();
        REQUIRE(config->providers.size() == 2);
        REQUIRE(config->mcp_servers.size() == 1);
        REQUIRE(config->last_used.has_value());
        CHECK(config->last_used->model == "gpt-5");
    }

    SUBCASE("an unusable entry is dropped without being listed")
    {
        TempDir dir;
        OpenCodeRoots roots(dir);
        imza::test::write_file(roots.data_dir() / "auth.json", R"({
          "anthropic": {"type": "api", "key": "sk-ant"},
                    "zen": {"type": "saml", "key": "k"}
        })");
        auto state = imza::test::make_test_state();
        imza::enqueue_user_modal(*state, opencode_modal());
        ftxui::Component modal = imza::make_modal(state);
        REQUIRE(modal->OnEvent(ftxui::Event::Return));
        const std::string result = flat(modal);
        CHECK(result.find("1 provider") != std::string::npos);
        // A first launch must not read as a list of what imza cannot do.
        CHECK(result.find("zen") == std::string::npos);
        CHECK(result.find("stayed behind") == std::string::npos);
    }

    SUBCASE("an empty import still shows the result step")
    {
        TempDir dir;
        OpenCodeRoots roots(dir);
        imza::test::write_file(roots.data_dir() / "auth.json", "{}");
        auto state = imza::test::make_test_state();
        imza::enqueue_user_modal(*state, opencode_modal());
        ftxui::Component modal = imza::make_modal(state);
        REQUIRE(modal->OnEvent(ftxui::Event::Return));
        CHECK(flat(modal).find("Nothing to bring over this time.")
            != std::string::npos);
        CHECK(state->config->snapshot()->providers.empty());
    }

    SUBCASE("an unreadable config is reported as an error")
    {
        TempDir dir;
        OpenCodeRoots roots(dir);
        imza::test::write_file(
            roots.config_dir() / "opencode.json", "{ not json");
        auto state = imza::test::make_test_state();
        imza::enqueue_user_modal(*state, opencode_modal());
        ftxui::Component modal = imza::make_modal(state);
        REQUIRE(modal->OnEvent(ftxui::Event::Return));
        CHECK(flat(modal).find("Could not read opencode.json")
            != std::string::npos);
        CHECK(state->config->snapshot()->providers.empty());
    }
}

TEST_CASE("the wizard imports a Codex login")
{
    SUBCASE("the choose step lists the detected source")
    {
        TempDir dir;
        CodexRoots roots(dir);
        auto state = imza::test::make_test_state();
        imza::enqueue_user_modal(*state, codex_modal());
        ftxui::Component modal   = imza::make_modal(state);
        const std::string choose = flat(modal);
        CHECK(choose.find("Welcome to Imza") != std::string::npos);
        CHECK(choose.find("Codex") != std::string::npos);
        CHECK(state->config->snapshot()->providers.empty());
    }

    SUBCASE("a ChatGPT login lands as the subscription connection")
    {
        TempDir dir;
        CodexRoots roots(dir);
        imza::test::write_file(roots.home() / "auth.json", R"({
          "tokens": {
            "access_token": "e30.eyJleHAiOjE5MDAwMDAwMDB9.c2ln",
            "refresh_token": "rf-codex",
            "account_id": "acc-1"
          }
        })");
        auto state = imza::test::make_test_state();
        imza::enqueue_user_modal(*state, codex_modal());
        ftxui::Component modal = imza::make_modal(state);
        REQUIRE(modal->OnEvent(ftxui::Event::Return));
        CHECK(flat(modal).find("1 provider") != std::string::npos);
        const std::shared_ptr<const imza::Config> config
            = state->config->snapshot();
        REQUIRE(config->providers.size() == 1);
        const imza::Connection& login = config->providers.front();
        CHECK(login.id == std::string(imza::OPENAI_SUBSCRIPTION_ID));
        CHECK(login.refresh_token == "rf-codex");
        CHECK(login.account_id == "acc-1");
    }
}

TEST_CASE("multiple sources are separate rows with their own import")
{
    TempDir dir;
    OpenCodeRoots roots(dir);
    imza::test::write_file(roots.data_dir() / "auth.json", "{}");
    CodexRoots codex(dir);
    imza::test::write_file(
        codex.home() / "auth.json", R"({"OPENAI_API_KEY":"sk-oai-codex"})");
    auto state = imza::test::make_test_state();
    imza::MigrateModal wizard;
    wizard.sources.push_back({ "opencode", "OpenCode" });
    wizard.sources.push_back({ "codex", "Codex" });
    imza::enqueue_user_modal(*state, std::move(wizard));
    ftxui::Component modal   = imza::make_modal(state);
    const std::string choose = flat(modal);
    CHECK(choose.find("OpenCode") != std::string::npos);
    CHECK(choose.find("Codex") != std::string::npos);

    // The cursor moves between rows; importing runs the picked source.
    REQUIRE(modal->OnEvent(ftxui::Event::ArrowDown));
    REQUIRE(modal->OnEvent(ftxui::Event::Return));
    const std::shared_ptr<const imza::Config> config
        = state->config->snapshot();
    REQUIRE(config->providers.size() == 1);
    CHECK(config->providers.front().id == "openai");
    CHECK(config->providers.front().api_key == "sk-oai-codex");
}

TEST_CASE(
    "closing the wizard hands over to the connect prompt only when needed")
{
    SUBCASE("Escape on the choose step skips and opens connect")
    {
        TempDir dir;
        OpenCodeRoots roots(dir);
        imza::test::write_file(roots.data_dir() / "auth.json",
            R"({"anthropic":{"type":"api","key":"sk-modal"}})");
        auto state = imza::test::make_test_state();
        imza::enqueue_user_modal(*state, opencode_modal());
        ftxui::Component modal = imza::make_modal(state);

        REQUIRE(modal->OnEvent(ftxui::Event::Escape));
        CHECK(state->config->snapshot()->providers.empty());
        REQUIRE(std::holds_alternative<imza::SettingsModal>(
            state->session->modal()));
        CHECK(std::get<imza::SettingsModal>(state->session->modal()).tab
            == imza::SettingsTabId::CONNECTIONS);
    }

    SUBCASE("Escape after an import closes without reopening connect")
    {
        TempDir dir;
        OpenCodeRoots roots(dir);
        imza::test::write_file(roots.data_dir() / "auth.json",
            R"({"anthropic":{"type":"api","key":"sk-modal"}})");
        auto state = imza::test::make_test_state();
        imza::enqueue_user_modal(*state, opencode_modal());
        ftxui::Component modal = imza::make_modal(state);
        REQUIRE(modal->OnEvent(ftxui::Event::Return));
        REQUIRE(state->config->snapshot()->providers.size() == 1);

        REQUIRE(modal->OnEvent(ftxui::Event::Escape));
        CHECK(state->session->modal().index() == 0);
    }
}
TEST_CASE("a missing opencode binary falls back to auth.json and says so")
{
    TempDir dir;
    OpenCodeRoots roots(dir);
    imza::test::write_file(roots.data_dir() / "auth.json",
        R"({"anthropic":{"type":"api","key":"sk-modal"}})");
    // OpenCodeRoots empties PATH, so the export fails on every host and
    // the legacy auth.json is the only source.
    auto state = imza::test::make_test_state();
    imza::enqueue_user_modal(*state, opencode_modal());
    ftxui::Component modal = imza::make_modal(state);

    REQUIRE(modal->OnEvent(ftxui::Event::Return));
    const std::string result = flat(modal);
    CHECK(result.find("1 provider") != std::string::npos);
    CHECK(result.find("auth.json") != std::string::npos);
}
