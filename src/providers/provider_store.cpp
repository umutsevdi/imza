#include "providers/provider_store.h"

#include "common/util.h"
#include "network/json.h"
#include "providers/pricing.h"
#include "providers/subscriptions.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <string>
#include <utility>

namespace imza {

namespace {

    ApiStandard default_dialect(
        const Connection& connection, const Catalog& catalog)
    {
        if (connection.id == OPENAI_SUBSCRIPTION_ID) {
            return ApiStandard::OPENAI_RESPONSES;
        }
        if (!connection.endpoint.empty()) {
            return ApiStandard::OPENAI;
        }
        const auto provider = catalog.providers.find(connection.id);
        return provider == catalog.providers.end()
            ? ApiStandard::OPENAI
            : dialect_from_npm(provider->second.npm);
    }

    bool subscription_connection(std::string_view id)
    {
        return id == OPENAI_SUBSCRIPTION_ID;
    }

    std::vector<ModelInfo> catalog_models(
        const Catalog& catalog, std::string_view id)
    {
        std::vector<ModelInfo> models;
        const auto provider = catalog.providers.find(std::string(id));
        if (provider == catalog.providers.end()) {
            return models;
        }
        models.reserve(provider->second.models.size());
        for (const auto& [model_id, cached] : provider->second.models) {
            ModelInfo model;
            model.id             = model_id;
            model.name           = cached.name;
            model.context_length = cached.context;
            model.capabilities   = cached.capabilities;
            models.push_back(std::move(model));
        }
        return models;
    }

    std::vector<std::string> lowered_model_ids(
        const std::vector<ModelInfo>& models)
    {
        std::vector<std::string> ids;
        ids.reserve(models.size());
        for (const ModelInfo& model : models) {
            ids.push_back(to_lower(model.id));
        }
        return ids;
    }

    // EVREN gates its API behind a one-time terms acceptance: read the
    // current version, then post it. Repeated acceptance is harmless, so
    // this always runs before the connect probe. The terms endpoints
    // authenticate with X-API-Key, unlike the route's Bearer auth.
    constexpr std::string_view TERMS_STATUS_SUFFIX = "/terms/status";
    constexpr std::string_view TERMS_ACCEPT_SUFFIX = "/terms/accept";
    constexpr long TERMS_TIMEOUT_SECS              = 15;

    bool provider_requires_terms(std::string_view provider_id)
    {
        return provider_id == EVREN_PROVIDER_ID;
    }

    std::vector<std::string> terms_headers(
        const Route& route, std::string_view content_type)
    {
        std::vector<std::string> headers { std::string(content_type) };
        if (!route.api_key.empty()) {
            headers.push_back("X-API-Key: " + route.api_key);
        }
        return headers;
    }

    // current_version arrives either as a number or a numeric string.
    bool parse_current_version(std::string_view body, std::string& out)
    {
        JsonValue root;
        if (!json_parse(body, root) || !root.is_object()) {
            return false;
        }
        const JsonValue* version = find_member(root, "current_version");
        if (version == nullptr) {
            return false;
        }
        if (version->is_number()) {
            out = std::to_string(version->as<std::int64_t>());
            return true;
        }
        if (version->is_string()) {
            out = version->as<std::string>();
            return !out.empty();
        }
        return false;
    }

    Status accept_terms(const Route& route)
    {
        if (route.api.empty()) {
            return Status::INVALID_URL;
        }
        const std::vector<std::string> auth
            = terms_headers(route, "Accept: application/json");

        std::string status_body;
        long status_code = 0;
        const Status fetched
            = http_get(route.api + std::string(TERMS_STATUS_SUFFIX), auth,
                TERMS_TIMEOUT_SECS, status_body, &status_code);
        if (fetched != Status::OK) {
            return fetched;
        }
        if (!http_ok(status_code)) {
            return Status::API_ERROR;
        }
        std::string version;
        if (!parse_current_version(status_body, version)) {
            return Status::JSON_ERROR;
        }

        std::string accept_body;
        long accept_code = 0;
        const Status accepted
            = http_post(route.api + std::string(TERMS_ACCEPT_SUFFIX),
                terms_headers(route, "Content-Type: application/json"),
                "{\"version\":" + version + "}", TERMS_TIMEOUT_SECS,
                accept_body, &accept_code);
        if (accepted != Status::OK) {
            return accepted;
        }
        return http_ok(accept_code) ? Status::OK : Status::API_ERROR;
    }

    // Exact id match first, else the longest prefix match: a decorated id
    // (a fine-tune, a dated snapshot) resolves to its base row, while a
    // short id cannot match an unrelated model. Returns nullptr when
    // nothing matches. `keys` holds the pre-lowered ids in items order so
    // the scan never re-lowercases the list per call.
    template <typename Item>
    const Item* resolve_model(const std::vector<Item>& items,
        const std::vector<std::string>& keys, std::string_view key)
    {
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (keys[i] == key) {
                return &items[i];
            }
        }
        const Item* best     = nullptr;
        std::size_t best_len = 0;
        for (std::size_t i = 0; i < items.size(); ++i) {
            const std::string& id = keys[i];
            if (id.size() > best_len && key.starts_with(id)) {
                best     = &items[i];
                best_len = id.size();
            }
        }
        return best;
    }

    template <typename Item>
    const Item* resolve_model(
        const std::map<std::string, Item>& items, std::string_view key)
    {
        const auto exact = items.find(std::string(key));
        if (exact != items.end()) {
            return &exact->second;
        }
        const Item* best     = nullptr;
        std::size_t best_len = 0;
        for (const auto& [id, item] : items) {
            const std::string lowered = to_lower(id);
            if (lowered.size() > best_len && key.starts_with(lowered)) {
                best     = &item;
                best_len = lowered.size();
            }
        }
        return best;
    }

    // Pricing rows are stored with pre-lowered keys, so the scan compares
    // bytes directly instead of lowering every key per call.
    const ModelPricing* resolve_pricing_row(
        const std::map<std::string, ModelPricing>& items, std::string_view key)
    {
        const auto exact = items.find(std::string(key));
        if (exact != items.end()) {
            return &exact->second;
        }
        const ModelPricing* best = nullptr;
        std::size_t best_len     = 0;
        for (const auto& [id, pricing] : items) {
            if (id.size() > best_len && key.starts_with(id)) {
                best     = &pricing;
                best_len = id.size();
            }
        }
        return best;
    }

} // namespace

std::string subagent_variant_or_default(
    const SubagentModelConfig* configured, SubagentRole role)
{
    return configured != nullptr && !configured->variant.empty()
        ? configured->variant
        : std::string(subagent_default_variant(role));
}

ProviderStore::ProviderStore(std::shared_ptr<ConfigStore> config_store,
    ModelsFn models_fn, TermsFn terms_fn, RefreshFn refresh_fn,
    CredentialSubsystem* credentials, VerifyFn verify_fn)
    : _config_store(std::move(config_store))
    , _models_fn(std::move(models_fn))
    , _terms_fn(std::move(terms_fn))
    , _refresh_fn(std::move(refresh_fn))
    , _credentials(credentials)
    , _verify_fn(std::move(verify_fn))
{
    if (!_models_fn) {
        _models_fn = [](const Route& route, std::vector<ModelInfo>& models) {
            return fetch_models(route, models);
        };
    }
    if (!_verify_fn) {
        _verify_fn = [](const Route& route, std::string_view model,
                         std::string* message) {
            return verify_route(route, model, message);
        };
    }
    if (!_terms_fn) {
        _terms_fn = [](const Route& route) { return accept_terms(route); };
    }
    if (!_refresh_fn) {
        _refresh_fn
            = [](std::string_view connection_id, std::string_view refresh_token,
                  std::string_view account_id) {
                  return refresh_subscription(
                      connection_id, refresh_token, account_id);
              };
    }
    _catalog_loader.emplace([this] { _load_catalog(); });
}

// Joins every worker while the object is still valid; called by the
// composition root before shared state the completion callbacks touch
// (ApplicationState, Session) is torn down. The destructor only runs it
// when no one stopped the store earlier.
void ProviderStore::stop()
{
    mark_dead();
    // Fetch workers park in curl for up to their transfer timeout; the
    // abort makes every in-flight request return now, so the joins below
    // complete promptly even when the network is unreachable.
    abort_all_transfers();
    _catalog_loader.reset();
    _catalog_worker.reset();
    _workers.clear();
}

ProviderStore::~ProviderStore() { stop(); }

void ProviderStore::_load_catalog()
{
    Catalog catalog;
    load_catalog(presets_path(), catalog);
    inject_local_providers(catalog);
    bool refresh_pending = false;
    {
        std::lock_guard lock(_mutex);
        _catalog        = std::move(catalog);
        _pricing        = pricing_table_from(_catalog);
        _catalog_loaded = true;
        refresh_pending = std::exchange(_catalog_refresh_pending, false);
        _catalog_cv.notify_all();
    }
    _notify_changed();
    if (refresh_pending) {
        _maybe_start_catalog_refresh();
    }
}

void ProviderStore::_maybe_start_catalog_refresh()
{
    {
        std::lock_guard lock(_mutex);
        if (!_catalog_loaded || _catalog_syncing || !catalog_stale(_catalog)) {
            return;
        }
        _catalog_syncing = true;
    }
    _catalog_worker.emplace([this] {
        struct SyncingSlot {
            ProviderStore& store;
            ~SyncingSlot()
            {
                std::lock_guard lock(store._mutex);
                store._catalog_syncing = false;
            }
        } syncing_slot { *this };
        Catalog catalog;
        const Status status = fetch_catalog(catalog);
        if (!alive()) {
            return;
        }
        {
            std::lock_guard lock(_mutex);
            if (status != Status::OK) {
                return;
            }
            _catalog = catalog;
            save_catalog(presets_path(), _catalog);
            _pricing = pricing_table_from(_catalog);
        }
        _notify_changed();
    });
}

void ProviderStore::_wait_catalog_locked(
    std::unique_lock<std::mutex>& lock) const
{
    // A loader thread that died without setting the flag must not wedge
    // every caller: past the deadline we serve the un-catalogued config.
    _catalog_cv.wait_for(
        lock, std::chrono::seconds(30), [this] { return _catalog_loaded; });
}

Signal<>::Subscription ProviderStore::subscribe_to_change(
    ProviderChangedFn callback)
{
    return _changed.subscribe(std::move(callback));
}

Config ProviderStore::config() const { return *_config_store->snapshot(); }

StatusConfigView ProviderStore::status() const
{
    const std::shared_ptr<const Config> config = _config_store->snapshot();
    return { config->last_used ? config->last_used->model : "",
        config->reasoning_effort.value_or("off") };
}

std::vector<ConnectionView> ProviderStore::connections() const
{
    std::unique_lock lock(_mutex);
    _wait_catalog_locked(lock);
    const std::shared_ptr<const Config> config = _config_store->snapshot();
    std::vector<ConnectionView> views;
    views.reserve(config->providers.size());
    for (const Connection& connection : config->providers) {
        ConnectionView view;
        view.id               = connection_key(connection);
        view.provider         = connection.id;
        view.api_key          = connection.api_key;
        const auto catalogued = _catalog.providers.find(connection.id);
        if (catalogued != _catalog.providers.end()) {
            view.name = catalogued->second.name;
        } else if (!connection.endpoint.empty()) {
            view.name = "Custom";
        }
        if (view.name.empty()) {
            view.name = connection.id;
        }
        if (!connection.label.empty()) {
            view.name += " · " + connection.label;
        }
        const auto it = _model_catalog.find(connection_key(connection));
        if (it != _model_catalog.end()) {
            if (const auto* ready
                = std::get_if<CatalogEntry::Ready>(&it->second.state)) {
                view.state       = ConnectionView::State::READY;
                view.model_count = ready->models.size();
            } else if (const auto* failed
                = std::get_if<CatalogEntry::Failed>(&it->second.state)) {
                view.state = ConnectionView::State::FAILED;
                view.error = failed->status;
            }
        }
        views.push_back(std::move(view));
    }
    return views;
}

ModelList ProviderStore::models_for(std::string_view connection_id) const
{
    std::unique_lock lock(_mutex);
    _wait_catalog_locked(lock);
    ModelList list;
    const std::shared_ptr<const Config> config = _config_store->snapshot();
    const Connection* connection
        = find_connection(config->providers, connection_id);
    if (connection == nullptr) {
        list.state = ModelList::State::FAILED;
        list.error = Status::CONFIG_ERROR;
        return list;
    }
    const auto it = _model_catalog.find(std::string(connection_id));
    if (it == _model_catalog.end()) {
        return list;
    }
    const auto* ready = std::get_if<CatalogEntry::Ready>(&it->second.state);
    if (ready == nullptr) {
        if (const auto* failed
            = std::get_if<CatalogEntry::Failed>(&it->second.state)) {
            list.state = ModelList::State::FAILED;
            list.error = failed->status;
        }
        return list;
    }
    list.state          = ModelList::State::READY;
    list.models         = ready->models;
    const auto provider = _catalog.providers.find(connection->id);
    if (provider == _catalog.providers.end()) {
        return list;
    }
    for (ModelInfo& info : list.models) {
        const auto model = provider->second.models.find(info.id);
        if (model == provider->second.models.end()) {
            continue;
        }
        if (!info.context_length && model->second.context) {
            info.context_length = model->second.context;
        }
        if (!info.capabilities && model->second.capabilities) {
            info.capabilities = model->second.capabilities;
        }
    }
    return list;
}

std::vector<std::pair<std::string, std::string>>
ProviderStore::provider_options() const
{
    std::unique_lock lock(_mutex);
    _wait_catalog_locked(lock);
    std::vector<std::pair<std::string, std::string>> options;
    options.reserve(_catalog.providers.size() + 1);
    options.emplace_back(std::string(OPENAI_SUBSCRIPTION_ID),
        std::string(OPENAI_SUBSCRIPTION_NAME));
    for (const auto& [id, provider] : _catalog.providers) {
        if (id == OPENAI_SUBSCRIPTION_ID) {
            continue;
        }
        options.emplace_back(id, provider.name.empty() ? id : provider.name);
    }
    std::sort(options.begin() + 1, options.end());
    options.emplace_back(std::string(CUSTOM_PROVIDER_ID), "Custom");
    return options;
}

std::string ProviderStore::missing_endpoint_variable(
    std::string_view provider_id) const
{
    std::unique_lock lock(_mutex);
    _wait_catalog_locked(lock);
    const auto it = _catalog.providers.find(std::string(provider_id));
    std::string missing;
    std::ignore = catalog_base(
        it == _catalog.providers.end() ? CachedProvider { } : it->second,
        provider_id, &missing);
    return missing;
}

ProviderSelection ProviderStore::_selection_locked(const Connection& connection,
    const std::string& model, std::string variant) const
{
    ApiStandard dialect = default_dialect(connection, _catalog);
    if (const auto it = connection.dialects.find(model);
        it != connection.dialects.end()) {
        dialect = it->second;
    }
    return ProviderSelection { model, std::move(variant),
        connection_key(connection), _route_locked(connection, dialect) };
}

std::optional<ProviderSelection> ProviderStore::active_selection() const
{
    std::unique_lock lock(_mutex);
    _wait_catalog_locked(lock);
    const std::shared_ptr<const Config> config = _config_store->snapshot();
    if (!config->last_used || config->last_used->model.empty()) {
        return std::nullopt;
    }
    const Connection* connection
        = find_connection(config->providers, config->last_used->provider);
    if (connection == nullptr) {
        return std::nullopt;
    }
    return _selection_locked(*connection, config->last_used->model,
        config->reasoning_effort.value_or("off"));
}

std::optional<ProviderSelection> ProviderStore::subagent_selection(
    SubagentRole role) const
{
    std::unique_lock lock(_mutex);
    _wait_catalog_locked(lock);
    const std::shared_ptr<const Config> config = _config_store->snapshot();
    const auto configured                      = config->subagents.find(role);
    const bool use_default = configured == config->subagents.end()
        || configured->second.provider.empty();
    if (use_default
        && (!config->last_used || config->last_used->model.empty())) {
        return std::nullopt;
    }
    const std::string& provider = use_default ? config->last_used->provider
                                              : configured->second.provider;
    const std::string& model
        = use_default ? config->last_used->model : configured->second.model;
    const Connection* connection = find_connection(config->providers, provider);
    if (connection == nullptr) {
        return std::nullopt;
    }
    return _selection_locked(*connection, model,
        subagent_variant_or_default(configured != config->subagents.end()
                ? &configured->second
                : nullptr,
            role));
}

Route ProviderStore::route_for(
    std::string_view connection_id, ApiStandard dialect) const
{
    std::unique_lock lock(_mutex);
    _wait_catalog_locked(lock);
    const std::shared_ptr<const Config> config = _config_store->snapshot();
    const Connection* connection
        = find_connection(config->providers, connection_id);
    return connection == nullptr ? Route { }
                                 : _route_locked(*connection, dialect);
}

Route ProviderStore::authenticated_route_for(std::string_view connection_id,
    ApiStandard dialect, std::string_view opencode_session)
{
    const std::string id(connection_id);
    Connection snapshot;
    {
        std::unique_lock lock(_mutex);
        // A refresher wedged by a slow or failed round trip must not block
        // this caller forever: past the deadline we use the stale token.
        _refresh_changed.wait_for(lock, std::chrono::seconds(30),
            [&] { return !_refreshing.contains(id); });
        _wait_catalog_locked(lock);
        const std::shared_ptr<const Config> config = _config_store->snapshot();
        const Connection* connection = find_connection(config->providers, id);
        if (connection == nullptr) {
            return { };
        }
        const std::int64_t now = static_cast<std::int64_t>(std::time(nullptr));
        if (!subscription_connection(connection->id)
            || connection->expires_at == 0
            || now <= connection->expires_at - 300) {
            return _route_locked(*connection, dialect, opencode_session);
        }
        if (connection->refresh_token.empty()) {
            Route route = _route_locked(*connection, dialect, opencode_session);
            route.error = Status::API_ERROR;
            route.error_message = "Subscription expired. Sign in again.";
            return route;
        }
        snapshot = *connection;
        _refreshing.insert(id);
    }
    // The refresh round trip below can fail mid-flight; the slot guard
    // keeps the marker from wedging every later call for this connection.
    struct RefreshSlot {
        ProviderStore& store;
        std::string id;
        ~RefreshSlot()
        {
            {
                std::lock_guard lock(store._mutex);
                store._refreshing.erase(id);
            }
            store._refresh_changed.notify_all();
        }
    } refresh_slot { *this, id };

    const SubscriptionResult refreshed
        = _refresh_fn(snapshot.id, snapshot.refresh_token, snapshot.account_id);
    bool persisted = false;
    if (refreshed.status == Status::OK) {
        persisted = _update_config([&](Config& candidate) {
            Connection* connection = const_cast<Connection*>(
                find_connection(candidate.providers, id));
            if (connection == nullptr) {
                return false;
            }
            connection->api_key       = refreshed.credentials.access_token;
            connection->refresh_token = refreshed.credentials.refresh_token;
            connection->expires_at    = refreshed.credentials.expires_at;
            if (!refreshed.credentials.account_id.empty()) {
                connection->account_id = refreshed.credentials.account_id;
            }
            connection->label.clear();
            return true;
        });
    }

    Route route;
    {
        std::lock_guard lock(_mutex);
        const std::shared_ptr<const Config> config = _config_store->snapshot();
        const Connection* connection = find_connection(config->providers, id);
        if (connection != nullptr) {
            route = _route_locked(*connection, dialect, opencode_session);
        }
    }
    if (refreshed.status != Status::OK || !persisted) {
        route.error = refreshed.status == Status::OK ? Status::CONFIG_ERROR
                                                     : refreshed.status;
        route.error_message = refreshed.status == Status::OK
            ? error_text(Status::CONFIG_ERROR)
            : refreshed.error;
    }
    return route;
}

ModelMetadata ProviderStore::model_metadata_for(
    std::string_view model, std::string_view connection_id) const
{
    ModelMetadata metadata;
    const std::string key = to_lower(model);
    if (key.empty()) {
        return metadata;
    }
    std::unique_lock lock(_mutex);
    _wait_catalog_locked(lock);
    const auto live = _model_catalog.find(std::string(connection_id));
    if (live != _model_catalog.end()) {
        if (const auto* ready
            = std::get_if<CatalogEntry::Ready>(&live->second.state)) {
            if (const ModelInfo* match
                = resolve_model(ready->models, ready->lowered_ids, key)) {
                metadata.context_limit = match->context_length.value_or(0);
                metadata.capabilities  = match->capabilities;
            }
        }
    }
    // The catalog fills only the gaps, from this connection's own row.
    const std::shared_ptr<const Config> config = _config_store->snapshot();
    const Connection* connection
        = find_connection(config->providers, connection_id);
    const auto provider = _catalog.providers.find(
        connection != nullptr ? connection->id : std::string(connection_id));
    if (provider != _catalog.providers.end()) {
        if (const CachedModel* match
            = resolve_model(provider->second.models, key)) {
            if (metadata.context_limit == 0 && match->context) {
                metadata.context_limit = *match->context;
            }
            if (!metadata.capabilities && match->capabilities) {
                metadata.capabilities = match->capabilities;
            }
            metadata.reasoning = match->reasoning.value_or(false);
        }
    }
    return metadata;
}

std::uint64_t ProviderStore::context_limit_for(
    std::string_view model, std::string_view connection_id) const
{
    return model_metadata_for(model, connection_id).context_limit;
}

bool ProviderStore::model_reasons(
    std::string_view model, std::string_view connection_id) const
{
    return model_metadata_for(model, connection_id).reasoning;
}

ModelPricing ProviderStore::pricing_for(
    std::string_view model, std::string_view connection_id) const
{
    const std::string key = to_lower(model);
    if (key.empty()) {
        return { };
    }
    std::unique_lock lock(_mutex);
    _wait_catalog_locked(lock);
    const std::shared_ptr<const Config> config = _config_store->snapshot();
    const Connection* connection
        = find_connection(config->providers, connection_id);
    const std::string provider_id = to_lower(
        connection != nullptr ? connection->id : std::string(connection_id));
    // Keys are qualified (`provider/model`), so the lookup can only match
    // this provider's rows; a bare id can never borrow a sibling's.
    const std::string qualified = provider_id + "/" + key;
    const ModelPricing* match   = resolve_pricing_row(_pricing, qualified);
    return match != nullptr ? *match : ModelPricing { };
}

void ProviderStore::start_model_fetches()
{
    {
        std::unique_lock lock(_mutex);
        _wait_catalog_locked(lock);
        const std::shared_ptr<const Config> config = _config_store->snapshot();
        for (const Connection& connection : config->providers) {
            _start_fetch_locked(connection_key(connection));
        }
    }
    _notify_changed();
}

void ProviderStore::refetch_models(std::string_view connection_id)
{
    {
        std::unique_lock lock(_mutex);
        _wait_catalog_locked(lock);
        _start_fetch_locked(std::string(connection_id));
    }
    _notify_changed();
}

void ProviderStore::connect(ConnectResult result, ConnectCompleteFn complete)
{
    Route route;
    std::vector<ModelInfo> catalog_listed;
    bool catalog_backed = false;
    std::string verify_model;
    {
        std::unique_lock lock(_mutex);
        _wait_catalog_locked(lock);
        const bool known = result.id == CUSTOM_PROVIDER_ID
            || _catalog.providers.contains(result.id);
        if (known) {
            Connection probe;
            probe.id       = result.id;
            probe.endpoint = result.endpoint;
            probe.api_key  = result.api_key;
            route = _route_locked(probe, default_dialect(probe, _catalog));
            catalog_backed = subscription_connection(result.id)
                || catalog_models_only(result.id);
            if (catalog_backed) {
                catalog_listed = catalog_models(_catalog, result.id);
            }
            if (catalog_models_only(result.id) && !catalog_listed.empty()) {
                verify_model = catalog_listed.front().id;
            }
        }
    }
    if (route.endpoint.empty()) {
        ConnectOutcome outcome { route.error == Status::OK ? Status::INVALID_URL
                                                           : route.error };
        outcome.message = route.error_message;
        complete(outcome);
        return;
    }

    std::lock_guard lock(_mutex);
    _workers.emplace_back([this, result = std::move(result), route,
                              catalog_listed = std::move(catalog_listed),
                              catalog_backed = catalog_backed,
                              verify_model   = std::move(verify_model),
                              complete       = std::move(complete)] {
        std::vector<ModelInfo> models = catalog_listed;
        Status fetched                = Status::OK;
        if (provider_requires_terms(result.id)) {
            fetched = _terms_fn(route);
        }
        std::string detail;
        if (fetched == Status::OK && catalog_backed) {
            if (!verify_model.empty()) {
                fetched = _verify_fn(route, verify_model, &detail);
            }
        } else if (fetched == Status::OK) {
            fetched = _models_fn(route, models);
        }
        if (!alive()) {
            return;
        }
        ConnectOutcome outcome;
        outcome.status      = fetched;
        outcome.model_count = models.size();
        outcome.message     = std::move(detail);
        if (fetched == Status::OK && result.persist) {
            std::lock_guard lock(_mutex);
            outcome.status = _commit_connection_locked(
                result, models, outcome.first_connection);
            outcome.persisted = outcome.status == Status::OK;
        }
        if (outcome.persisted) {
            _notify_changed();
        }
        complete(outcome);
    });
}

bool ProviderStore::remove_connection(
    std::size_t index, std::string_view expected_id)
{
    return _update_config(
        [&](Config& candidate) {
            if (candidate.providers.size() <= 1
                || index >= candidate.providers.size()
                || connection_key(candidate.providers[index]) != expected_id) {
                return false;
            }
            auto& providers              = candidate.providers;
            const std::string removed_id = connection_key(providers[index]);
            providers.erase(
                providers.begin() + static_cast<std::ptrdiff_t>(index));
            if (candidate.last_used
                && candidate.last_used->provider == removed_id) {
                candidate.last_used
                    = LastUsed { connection_key(providers.front()), "" };
            }
            std::erase_if(candidate.subagents, [&](const auto& entry) {
                return entry.second.provider == removed_id;
            });
            return true;
        },
        [&] {
            if (find_connection(
                    _config_store->snapshot()->providers, expected_id)
                == nullptr) {
                ++_generations[std::string(expected_id)];
                _model_catalog.erase(std::string(expected_id));
            }
        });
}

bool ProviderStore::select_model(const ModelChoice& choice)
{
    return _update_config([&](Config& candidate) {
        if (find_connection(candidate.providers, choice.connection_id)
            == nullptr) {
            return false;
        }
        candidate.last_used
            = LastUsed { choice.connection_id, choice.model_id };
        return true;
    });
}

bool ProviderStore::set_reasoning_effort(std::string effort)
{
    return _update_config([&](Config& candidate) {
        candidate.reasoning_effort = std::move(effort);
        return true;
    });
}

bool ProviderStore::set_subagent_model(
    SubagentRole role, SubagentModelConfig selection)
{
    return _update_config([&](Config& candidate) {
        if (selection.provider.empty() != selection.model.empty()
            || (!selection.provider.empty()
                && find_connection(candidate.providers, selection.provider)
                    == nullptr)) {
            return false;
        }
        if (selection.variant.empty()) {
            selection.variant = subagent_default_variant(role);
        }
        candidate.subagents[role] = std::move(selection);
        return true;
    });
}

bool ProviderStore::set_skill_policies(const SkillPolicyChanges& changes)
{
    return _update_config([&](Config& candidate) {
        apply_skill_policies(candidate, changes);
        return true;
    });
}

void ProviderStore::remember_dialect(
    std::string_view connection_id, std::string_view model, ApiStandard dialect)
{
    std::ignore = _update_config([&](Config& candidate) {
        auto* connection = const_cast<Connection*>(
            find_connection(candidate.providers, connection_id));
        if (connection == nullptr) {
            return false;
        }
        connection->dialects[std::string(model)] = dialect;
        return true;
    });
}

void ProviderStore::ensure_catalog_fresh()
{
    {
        std::lock_guard lock(_mutex);
        if (!_catalog_loaded) {
            // The loader runs the staleness check once the file parse
            // commits, so this stays safe to call before the first frame.
            _catalog_refresh_pending = true;
            return;
        }
    }
    _maybe_start_catalog_refresh();
}

bool ProviderStore::_update_config(
    const ConfigMutator& mutate, std::function<void()> on_commit)
{
    bool committed = false;
    {
        std::lock_guard lock(_mutex);
        const ConfigUpdateResult result = _config_store->update(mutate);
        if (result == ConfigUpdateResult::UPDATED) {
            committed = true;
            if (on_commit) {
                on_commit();
            }
        }
    }
    if (committed) {
        _notify_changed();
    }
    return committed;
}

Route ProviderStore::_route_locked(const Connection& connection,
    ApiStandard dialect, std::string_view opencode_session) const
{
    return resolve_route(connection, _catalog, dialect, opencode_session);
}

void ProviderStore::_start_fetch_locked(const std::string& connection_id)
{
    const Connection* connection
        = find_connection(_config_store->snapshot()->providers, connection_id);
    if (connection == nullptr) {
        return;
    }
    const int generation = ++_generations[connection_id];
    if (subscription_connection(connection->id)) {
        std::vector<ModelInfo> models
            = catalog_models(_catalog, connection->id);
        std::vector<std::string> lowered_ids = lowered_model_ids(models);
        _model_catalog[connection_id] = CatalogEntry { CatalogEntry::Ready {
            std::move(models), std::move(lowered_ids) } };
        return;
    }
    const Route probe
        = _route_locked(*connection, default_dialect(*connection, _catalog));
    if (probe.api.empty()) {
        _model_catalog[connection_id] = CatalogEntry { CatalogEntry::Failed {
            probe.error == Status::OK ? Status::INVALID_URL : probe.error } };
        return;
    }
    if (catalog_models_only(connection->id)) {
        std::vector<ModelInfo> models
            = catalog_models(_catalog, connection->id);
        std::vector<std::string> lowered_ids = lowered_model_ids(models);
        _model_catalog[connection_id] = CatalogEntry { CatalogEntry::Ready {
            std::move(models), std::move(lowered_ids) } };
        return;
    }
    _model_catalog[connection_id] = CatalogEntry { CatalogEntry::Fetching { } };
    _workers.emplace_back([this, connection_id, generation] {
        // A startup fetch would otherwise race the credential worker and
        // send the pre-resolve snapshot's empty keys: park here, off the
        // main thread, until the keychain resolves. Bounded so a wedged
        // keychain degrades to the un-resolved snapshot past the deadline.
        if (_credentials != nullptr) {
            _credentials->wait_ready(std::chrono::seconds { 10 });
        }
        if (!alive()) {
            return;
        }
        // Snapshot after the wait: only then does the config view carry
        // the overlaid keychain secret. The route resolves from _catalog
        // under the same lock: the refresh worker rewrites it concurrently.
        Connection snapshot;
        Route route;
        {
            std::lock_guard lock(_mutex);
            const Connection* current = find_connection(
                _config_store->snapshot()->providers, connection_id);
            if (current == nullptr) {
                return;
            }
            snapshot = *current;
            route
                = _route_locked(snapshot, default_dialect(snapshot, _catalog));
        }
        if (route.api.empty()) {
            std::lock_guard lock(_mutex);
            if (_generations[connection_id] == generation) {
                _model_catalog[connection_id]
                    = CatalogEntry { CatalogEntry::Failed {
                        route.error == Status::OK ? Status::INVALID_URL
                                                  : route.error } };
            }
            return;
        }
        std::vector<ModelInfo> models;
        const Status status = _models_fn(route, models);
        if (!alive()) {
            return;
        }
        {
            std::lock_guard lock(_mutex);
            if (_generations[connection_id] != generation) {
                return;
            }
            if (status == Status::OK) {
                const std::vector<std::string> lowered_ids
                    = lowered_model_ids(models);
                _model_catalog[connection_id] = CatalogEntry {
                    CatalogEntry::Ready { std::move(models), lowered_ids }
                };
            } else {
                _model_catalog[connection_id]
                    = CatalogEntry { CatalogEntry::Failed { status } };
            }
        }
        _notify_changed();
    });
}

Status ProviderStore::_commit_connection_locked(const ConnectResult& result,
    const std::vector<ModelInfo>& models, bool& first)
{
    Connection stored;
    stored.api_key       = result.api_key;
    stored.refresh_token = result.refresh_token;
    stored.expires_at    = result.expires_at;
    stored.account_id    = result.account_id;
    stored.label         = result.label;
    if (!result.endpoint.empty()) {
        stored.endpoint = result.endpoint;
    }

    std::string id;
    const ConfigUpdateResult updated
        = _config_store->update([&](Config& latest) {
              first     = !latest.last_used.has_value();
              stored.id = result.id;
              id        = connection_key(stored);
              for (const Connection& connection : latest.providers) {
                  if (connection_key(connection) == id) {
                      return false;
                  }
              }
              latest.providers.push_back(std::move(stored));
              return true;
          });
    if (updated != ConfigUpdateResult::UPDATED) {
        return Status::CONFIG_ERROR;
    }
    ++_generations[id];
    std::vector<std::string> lowered_ids = lowered_model_ids(models);
    _model_catalog[id]                   = CatalogEntry { CatalogEntry::Ready {
        models, std::move(lowered_ids) } };
    return Status::OK;
}

void ProviderStore::_notify_changed() { _changed.publish(); }

} // namespace imza
