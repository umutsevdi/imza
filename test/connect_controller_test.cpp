#include <doctest/doctest.h>

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <thread>

#include "app/flows.h"
#include "platform/config.h"
#include "providers/catalog.h"
#include "test_fs.h"
#include "test_state.h"
#include "workspace/skills.h"
#include "workspace/review_subsystem.h"

namespace {

struct CatalogHome : imza::test::IsolatedDataHome {
    CatalogHome()
    {
        imza::Catalog catalog;
        catalog.fetched_at = static_cast<std::int64_t>(std::time(nullptr));
        imza::CachedProvider provider;
        provider.name                 = "Test Provider";
        provider.api                  = "http://127.0.0.1:9/v1";
        provider.npm                  = "@ai-sdk/openai-compatible";
        provider.models["m1"].context = 123;
        provider.models["m1"].capabilities
            = imza::Capabilities::IMAGE | imza::Capabilities::PDF;
        provider.models["m2"].capabilities = imza::Capabilities::PDF;
        catalog.providers["testprov"]      = provider;
        std::ignore = imza::save_catalog(imza_dir() / "presets.json", catalog);
    }
};

std::shared_ptr<imza::ApplicationState> make_state(
    std::shared_ptr<imza::Session> session,
    std::shared_ptr<imza::ProviderStore> providers, imza::PostFn post)
{
    auto state     = imza::test::make_test_state(std::move(post));
    state->session = session;
    // Dropping the factory store here would leave its stoppable entry
    // dangling, so release it from the registry before the swap.
    std::erase_if(state->stoppable,
        [raw = state->providers.get()](
            imza::Subsystem* component) { return component == raw; });
    state->providers = providers;
    // The swapped-in store must join its workers while the state and
    // session are still alive.
    state->stoppable.push_back(providers.get());
    return state;
}

imza::ModelsFn fake_models_ok()
{
    return [](const imza::Route&, std::vector<imza::ModelInfo>& out) {
        imza::ModelInfo first;
        first.id = "m1";
        imza::ModelInfo second;
        second.id           = "m2";
        second.capabilities = imza::Capabilities::IMAGE;
        out                 = { first, second };
        return imza::Status::OK;
    };
}

imza::ModelsFn fake_models_fail()
{
    return [](const imza::Route&, std::vector<imza::ModelInfo>&) {
        return imza::Status::API_ERROR;
    };
}

// Records whether (and how often) the terms step ran before the probe.
struct TermsRecorder {
    int calls           = 0;
    imza::Status result = imza::Status::OK;
    std::string last_api_key;

    imza::TermsFn fn()
    {
        return [this](const imza::Route& route) {
            ++calls;
            last_api_key = route.api_key;
            return result;
        };
    }
};

} // namespace

TEST_CASE("connect commits a connection and lands models in the catalog")
{
    CatalogHome home;
    imza::test::PostPump pump;
    auto providers = std::make_shared<imza::ProviderStore>(
        imza::test::make_config_store(), fake_models_ok());
    auto session = std::make_shared<imza::Session>();
    auto state   = make_state(session, providers, pump.fn());
    pump.pump();

    resolve_modal(*state,
        imza::ModalResult {
            imza::ConnectResult { "testprov", "", "key1", "", true } });
    REQUIRE(pump.wait_for([&] {
        const auto views = providers->connections();
        return views.size() == 1
            && views[0].state == imza::ConnectionView::State::READY
            && !session->connect_status().empty();
    }));

    const auto views = providers->connections();
    CHECK(views[0].id == "testprov");
    CHECK(views[0].model_count == 2);
    CHECK(session->connect_status().find("2") != std::string::npos);

    imza::Config saved;
    REQUIRE(imza::load_config(imza::config_path(), saved) == imza::Status::OK);
    REQUIRE(saved.providers.size() == 1);
    CHECK(saved.providers[0].id == "testprov");
    CHECK(saved.providers[0].api_key == "key1");
}

TEST_CASE("provider store overlays catalog capabilities on discovered models")
{
    CatalogHome home;
    imza::Config config;
    imza::Connection connection;
    connection.id = "testprov";
    config.providers.push_back(connection);
    imza::ProviderStore providers(
        imza::test::make_config_store(config), fake_models_ok());

    providers.start_model_fetches();
    for (int i = 0; i < 1000; ++i) {
        const auto models = providers.models_for("testprov");
        if (models.state == imza::ModelList::State::READY) {
            REQUIRE(models.models.size() == 2);
            REQUIRE(models.models[0].context_length.has_value());
            CHECK(*models.models[0].context_length == 123);
            REQUIRE(models.models[0].capabilities.has_value());
            CHECK(imza::has_capability(
                *models.models[0].capabilities, imza::Capabilities::IMAGE));
            CHECK(imza::has_capability(
                *models.models[0].capabilities, imza::Capabilities::PDF));
            REQUIRE(models.models[1].capabilities.has_value());
            CHECK(imza::has_capability(
                *models.models[1].capabilities, imza::Capabilities::IMAGE));
            CHECK_FALSE(imza::has_capability(
                *models.models[1].capabilities, imza::Capabilities::PDF));
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    FAIL("model fetch did not complete");
}

TEST_CASE("model metadata resolves live-first, scoped to the connection")
{
    CatalogHome home;
    imza::Config config;
    imza::Connection connection;
    connection.id = "testprov";
    config.providers.push_back(connection);
    imza::ProviderStore providers(imza::test::make_config_store(config),
        [](const imza::Route&, std::vector<imza::ModelInfo>& out) {
            imza::ModelInfo live;
            live.id             = "m1";
            live.context_length = 262144;
            imza::ModelInfo other;
            other.id             = "uncatalogued";
            other.context_length = 131072;
            out                  = { live, other };
            return imza::Status::OK;
        });

    // Before the fetch lands, only the catalog row is known, and it is
    // never borrowed across connections.
    CHECK(providers.context_limit_for("m1", "testprov") == 123);
    CHECK(providers.context_limit_for("m1", "other-provider") == 0);
    CHECK(providers.context_limit_for("uncatalogued", "testprov") == 0);

    providers.start_model_fetches();
    for (int i = 0; i < 1000; ++i) {
        if (providers.context_limit_for("uncatalogued", "testprov") != 0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    // The provider's own value wins over the catalog.
    CHECK(providers.context_limit_for("m1", "testprov") == 262144);
    CHECK(providers.context_limit_for("uncatalogued", "testprov") == 131072);
    CHECK(providers.context_limit_for("unknown-model", "testprov") == 0);
}

TEST_CASE("subscription connect stores credentials without model discovery")
{
    CatalogHome home;
    imza::test::PostPump pump;
    bool fetched = false;
    auto providers
        = std::make_shared<imza::ProviderStore>(imza::test::make_config_store(),
            [&](const imza::Route&, std::vector<imza::ModelInfo>&) {
                fetched = true;
                return imza::Status::API_ERROR;
            });
    auto session = std::make_shared<imza::Session>();
    auto state   = make_state(session, providers, pump.fn());
    pump.pump();
    const auto options = providers->provider_options();
    REQUIRE_FALSE(options.empty());
    CHECK(options[0].first == "openai-subscription");
    CHECK(options[0].second == "Open AI Subscription");
    CHECK(std::none_of(options.begin(), options.end(), [](const auto& option) {
        return option.first == "anthropic-subscription";
    }));

    imza::ConnectResult result;
    result.id            = "openai-subscription";
    result.api_key       = "access";
    result.refresh_token = "refresh";
    result.expires_at    = 1756390000;
    result.account_id    = "account";
    result.label         = "user@example.com";
    resolve_modal(*state, imza::ModalResult { result });
    REQUIRE(pump.wait_for([&] {
        const auto views = providers->connections();
        return views.size() == 1
            && views[0].state == imza::ConnectionView::State::READY;
    }));

    CHECK_FALSE(fetched);
    auto views = providers->connections();
    CHECK(views[0].id == "openai-subscription/user@example.com");
    CHECK(views[0].name.find("user@example.com") != std::string::npos);
    imza::Config saved;
    REQUIRE(imza::load_config(imza::config_path(), saved) == imza::Status::OK);
    REQUIRE(saved.providers.size() == 1);
    CHECK(saved.providers[0].id == "openai-subscription");
    CHECK(saved.providers[0].api_key == "access");
    CHECK(saved.providers[0].refresh_token == "refresh");
    CHECK(saved.providers[0].expires_at == 1756390000);
    CHECK(saved.providers[0].account_id == "account");
}

TEST_CASE("connect accepts EVREN terms before probing models")
{
    CatalogHome home;
    imza::test::PostPump pump;
    TermsRecorder terms;
    int probes     = 0;
    auto providers = std::make_shared<imza::ProviderStore>(
        imza::test::make_config_store(),
        [&](const imza::Route&, std::vector<imza::ModelInfo>&) {
            ++probes;
            return imza::Status::OK;
        },
        terms.fn());
    auto state
        = make_state(std::make_shared<imza::Session>(), providers, pump.fn());
    pump.pump();

    resolve_modal(*state,
        imza::ModalResult {
            imza::ConnectResult { "evren", "", "evren_llm_k", "", true } });
    REQUIRE(pump.wait_for([&] { return terms.calls == 1; }));
    CHECK(terms.last_api_key == "evren_llm_k");
    CHECK(probes == 1);
    CHECK(providers->connections().size() == 1);

    // A rejected terms call blocks the connection before the probe runs.
    terms.result = imza::Status::API_ERROR;
    resolve_modal(*state,
        imza::ModalResult { imza::ConnectResult {
            "evren", "", "evren_llm_k", "second", true } });
    REQUIRE(pump.wait_for([&] { return terms.calls == 2; }));
    CHECK(probes == 1);
    CHECK(providers->connections().size() == 1);
}

TEST_CASE("connecting a labeled custom endpoint stores the label")
{
    CatalogHome home;
    imza::test::PostPump pump;
    auto providers = std::make_shared<imza::ProviderStore>(
        imza::test::make_config_store(), fake_models_ok());
    auto session = std::make_shared<imza::Session>();
    auto state   = make_state(session, providers, pump.fn());
    pump.pump();

    resolve_modal(*state,
        imza::ModalResult { imza::ConnectResult { "custom",
            "http://localhost:11434/v1/chat/completions", "", "my Ollama",
            true } });
    REQUIRE(pump.wait_for([&] {
        const auto views = providers->connections();
        return views.size() == 1
            && views[0].state == imza::ConnectionView::State::READY;
    }));

    const auto views = providers->connections();
    CHECK(views[0].id == "custom/my Ollama");
    CHECK(views[0].name.find("my Ollama") != std::string::npos);

    imza::Config saved;
    REQUIRE(imza::load_config(imza::config_path(), saved) == imza::Status::OK);
    REQUIRE(saved.providers.size() == 1);
    CHECK(saved.providers[0].id == "custom");
    CHECK(saved.providers[0].endpoint
        == "http://localhost:11434/v1/chat/completions");
    CHECK(saved.providers[0].label == "my Ollama");
}

TEST_CASE("connecting the same provider requires a distinct label")
{
    CatalogHome home;
    imza::test::PostPump pump;
    auto providers = std::make_shared<imza::ProviderStore>(
        imza::test::make_config_store(), fake_models_ok());
    auto session = std::make_shared<imza::Session>();
    auto state   = make_state(session, providers, pump.fn());
    pump.pump();

    resolve_modal(*state,
        imza::ModalResult {
            imza::ConnectResult { "testprov", "", "key1", "", true } });
    REQUIRE(
        pump.wait_for([&] { return providers->connections().size() == 1; }));

    resolve_modal(*state,
        imza::ModalResult {
            imza::ConnectResult { "testprov", "", "key2", "", true } });
    pump.wait_for([&] { return !session->connect_status().empty(); });
    pump.pump();
    REQUIRE(providers->connections().size() == 1);
    CHECK(providers->connections()[0].api_key == "key1");

    resolve_modal(*state,
        imza::ModalResult {
            imza::ConnectResult { "testprov", "", "key2", "second", true } });
    REQUIRE(pump.wait_for([&] {
        const auto views = providers->connections();
        return views.size() == 2 && views[1].api_key == "key2";
    }));
    pump.pump();

    const auto views = providers->connections();
    REQUIRE(views.size() == 2);
    CHECK(views[0].id == "testprov");
    CHECK(views[0].api_key == "key1");
    CHECK(views[1].id == "testprov/second");
    CHECK(views[1].api_key == "key2");
    CHECK(providers->route_for("testprov", imza::ApiStandard::OPENAI).api_key
        == "key1");
    CHECK(providers->route_for("testprov/second", imza::ApiStandard::OPENAI)
              .api_key
        == "key2");

    imza::Config saved;
    REQUIRE(imza::load_config(imza::config_path(), saved) == imza::Status::OK);
    REQUIRE(saved.providers.size() == 2);
    CHECK(saved.providers[0].label.empty());
    CHECK(saved.providers[1].label == "second");
}

TEST_CASE("test-only connect does not persist")
{
    CatalogHome home;
    imza::test::PostPump pump;
    auto providers = std::make_shared<imza::ProviderStore>(
        imza::test::make_config_store(), fake_models_ok());
    auto session = std::make_shared<imza::Session>();
    auto state   = make_state(session, providers, pump.fn());
    pump.pump();

    resolve_modal(*state,
        imza::ModalResult {
            imza::ConnectResult { "testprov", "", "key", "", false } });
    REQUIRE(pump.wait_for(
        [&] { return session->connect_status() == "✓ 2 models"; }));
    CHECK(providers->connections().empty());

    imza::Config saved;
    REQUIRE(imza::load_config(imza::config_path(), saved) == imza::Status::OK);
    CHECK(saved.providers.empty());
}

TEST_CASE("failing test keeps the connection absent")
{
    CatalogHome home;
    imza::test::PostPump pump;
    auto providers = std::make_shared<imza::ProviderStore>(
        imza::test::make_config_store(), fake_models_fail());
    auto session = std::make_shared<imza::Session>();
    auto state   = make_state(session, providers, pump.fn());
    pump.pump();

    resolve_modal(*state,
        imza::ModalResult {
            imza::ConnectResult { "testprov", "", "key", "", true } });
    REQUIRE(pump.wait_for([&] { return !session->connect_status().empty(); }));
    CHECK(providers->connections().empty());
    CHECK(session->connect_status() == "API error.");
}

TEST_CASE("a rejected derived-endpoint key shows the provider's reason")
{
    imza::test::CatalogDataHome home("databricks");

    const imza::test::ScopedEnv host(
        "DATABRICKS_HOST", "dbc-123.cloud.databricks.com");
    imza::test::PostPump pump;
    auto providers
        = std::make_shared<imza::ProviderStore>(imza::test::make_config_store(),
            fake_models_ok(), imza::TermsFn { }, imza::RefreshFn { }, nullptr,
            [](const imza::Route&, std::string_view, std::string* message) {
                if (message != nullptr) {
                    *message = "invalid api key";
                }
                return imza::Status::API_ERROR;
            });
    auto session = std::make_shared<imza::Session>();
    auto state   = make_state(session, providers, pump.fn());
    pump.pump();

    resolve_modal(*state,
        imza::ModalResult {
            imza::ConnectResult { "databricks", "", "nope", "", true } });
    REQUIRE(pump.wait_for([&] { return !session->connect_status().empty(); }));

    // The user sees the provider's explanation, not "API error."
    CHECK(session->connect_status() == "invalid api key");
    CHECK(providers->connections().empty());
}

TEST_CASE("model pick sets last_used and persists")
{
    CatalogHome home;
    imza::test::PostPump pump;
    imza::Config cfg;
    imza::Connection conn;
    conn.id      = "testprov";
    conn.api_key = "k";
    cfg.providers.push_back(conn);

    auto providers = std::make_shared<imza::ProviderStore>(
        imza::test::make_config_store(cfg), fake_models_ok());
    auto state
        = make_state(std::make_shared<imza::Session>(), providers, pump.fn());
    pump.pump();

    resolve_modal(
        *state, imza::ModalResult { imza::ModelChoice { "testprov", "m1" } });
    pump.pump();

    const auto snapshot = providers->config();
    REQUIRE(snapshot.last_used.has_value());
    CHECK(snapshot.last_used->provider == "testprov");
    CHECK(snapshot.last_used->model == "m1");

    imza::Config saved;
    REQUIRE(imza::load_config(imza::config_path(), saved) == imza::Status::OK);
    REQUIRE(saved.last_used.has_value());
    CHECK(saved.last_used->model == "m1");
}

TEST_CASE("provider store resolves configured subagent model")
{
    imza::Config cfg;
    imza::Connection connection;
    connection.id       = "configured";
    connection.endpoint = "https://example.test/v1/chat/completions";
    connection.dialects["research-model"] = imza::ApiStandard::ANTHROPIC;
    cfg.providers.push_back(connection);
    cfg.subagents[imza::SubagentRole::RESEARCH]
        = { "configured", "research-model", "high" };
    imza::ProviderStore providers(
        imza::test::make_config_store(cfg), fake_models_ok());

    const auto selection
        = providers.subagent_selection(imza::SubagentRole::RESEARCH);
    REQUIRE(selection.has_value());
    CHECK(selection->connection_id == "configured");
    CHECK(selection->model == "research-model");
    CHECK(selection->reasoning_effort == "high");
}

TEST_CASE("provider selections retain labeled connection identity")
{
    imza::Config cfg;
    imza::Connection connection;
    connection.id      = "openai-subscription";
    connection.label   = "plus";
    connection.api_key = "access";
    cfg.providers.push_back(connection);
    cfg.last_used = imza::LastUsed { "openai-subscription/plus", "gpt-main" };
    cfg.subagents[imza::SubagentRole::RESEARCH]
        = { "openai-subscription/plus", "gpt-research", "low" };
    imza::ProviderStore providers(
        imza::test::make_config_store(cfg), fake_models_ok());

    const auto main = providers.active_selection();
    REQUIRE(main.has_value());
    CHECK(main->connection_id == "openai-subscription/plus");
    CHECK(main->route.dialect == imza::ApiStandard::OPENAI_RESPONSES);
    CHECK(main->route.endpoint
        == "https://chatgpt.com/backend-api/codex/responses");

    const auto research
        = providers.subagent_selection(imza::SubagentRole::RESEARCH);
    REQUIRE(research.has_value());
    CHECK(research->connection_id == "openai-subscription/plus");

    const imza::Route authenticated = providers.authenticated_route_for(
        main->connection_id, main->route.dialect);
    CHECK(authenticated.endpoint
        == "https://chatgpt.com/backend-api/codex/responses");
}

TEST_CASE("subagent defaults follow the active chat model")
{
    imza::Config cfg;
    imza::Connection connection;
    connection.id       = "configured";
    connection.endpoint = "https://example.test/v1/chat/completions";
    cfg.providers.push_back(connection);
    cfg.last_used = imza::LastUsed { "configured", "chat-model" };
    imza::ProviderStore providers(
        imza::test::make_config_store(cfg), fake_models_ok());

    const auto builder
        = providers.subagent_selection(imza::SubagentRole::BUILDER);
    const auto research
        = providers.subagent_selection(imza::SubagentRole::RESEARCH);
    const auto basic = providers.subagent_selection(imza::SubagentRole::BASIC);
    REQUIRE(builder.has_value());
    REQUIRE(research.has_value());
    REQUIRE(basic.has_value());
    CHECK(builder->model == "chat-model");
    CHECK(builder->reasoning_effort == "medium");
    CHECK(research->reasoning_effort == "low");
    CHECK(basic->model == "chat-model");
    CHECK(basic->reasoning_effort == "off");
}

TEST_CASE("subagent configuration does not change main model reasoning")
{
    imza::Config cfg;
    imza::Connection connection;
    connection.id       = "configured";
    connection.endpoint = "https://example.test/v1/chat/completions";
    cfg.providers.push_back(connection);
    cfg.last_used        = imza::LastUsed { "configured", "chat-model" };
    cfg.reasoning_effort = "high";
    cfg.subagents[imza::SubagentRole::BASIC] = { "", "", "off" };
    imza::ProviderStore providers(
        imza::test::make_config_store(cfg), fake_models_ok());

    const auto main = providers.active_selection();
    REQUIRE(main.has_value());
    CHECK(main->model == "chat-model");
    CHECK(main->reasoning_effort == "high");
}

TEST_CASE("removing the connected connection re-points last_used")
{
    CatalogHome home;
    imza::test::PostPump pump;
    imza::Config cfg;
    imza::Connection a;
    a.id = "a";
    imza::Connection b;
    b.id          = "b";
    cfg.providers = { a, b };
    cfg.last_used = imza::LastUsed { "a", "m1" };

    auto providers = std::make_shared<imza::ProviderStore>(
        imza::test::make_config_store(cfg), fake_models_ok());
    auto state
        = make_state(std::make_shared<imza::Session>(), providers, pump.fn());
    pump.pump();

    CHECK(providers->remove_connection(0, "a"));
    pump.pump();

    const auto snapshot = providers->config();
    REQUIRE(snapshot.last_used.has_value());
    CHECK(snapshot.last_used->provider == "b");
    CHECK(snapshot.last_used->model.empty());
}

TEST_CASE("removing the last connection is refused")
{
    CatalogHome home;
    imza::test::PostPump pump;
    imza::Config cfg;
    imza::Connection a;
    a.id          = "a";
    cfg.providers = { a };

    auto providers = std::make_shared<imza::ProviderStore>(
        imza::test::make_config_store(cfg), fake_models_ok());
    auto state
        = make_state(std::make_shared<imza::Session>(), providers, pump.fn());

    CHECK_FALSE(providers->remove_connection(0, "a"));
    CHECK(providers->connections().size() == 1);
}

TEST_CASE("send guard blocks messages without an active model")
{
    CatalogHome home;
    imza::test::PostPump pump;
    auto providers = std::make_shared<imza::ProviderStore>(
        imza::test::make_config_store(), fake_models_ok());
    auto session = std::make_shared<imza::Session>();
    auto state   = make_state(session, providers, pump.fn());
    pump.pump();

    submit(*state, "hello");
    CHECK(session->items()->empty());
    CHECK(session->error() == "No model selected - run /model.");
}
