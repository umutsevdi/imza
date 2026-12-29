#include "frontends/tui/modals/settings/row_list.h"
#include "frontends/tui/modals/settings/settings.h"

#include "app/flows.h"
#include "common/types.h"
#include "common/util.h"
#include "providers/catalog.h"
#include "frontends/tui/ui.h"

#include <ftxui/component/component.hpp>
#include <ftxui/component/component_base.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/terminal.hpp>

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace imza {

namespace {

    using namespace ftxui;

    constexpr int COL_KEY      = 14;
    constexpr int COL_STATE    = 8;
    constexpr int COL_MODELS   = 12;
    constexpr int COL_ACTION   = 12;
    constexpr int FORM_LABEL   = 9;
    constexpr int COL_NAME_MIN = 22;
    constexpr int COL_NAME_GAP = 2;

    Element name_cell(
        const std::vector<ConnectionView>& views, const std::string& name)
    {
        int width = COL_NAME_MIN;
        for (const auto& view : views) {
            width = std::max(width, string_width(view.name) + COL_NAME_GAP);
        }
        return text(fit(name, width));
    }

    std::string mask_key(const std::string& key)
    {
        if (key.empty()) {
            return "(no key)";
        }
        if (key.size() <= 4) {
            return "••••";
        }
        return "••••••" + key.substr(key.size() - 4);
    }

    bool subscription_provider(std::string_view id)
    {
        return id == OPENAI_SUBSCRIPTION_ID;
    }

    Element form_gutter(const std::string& label)
    {
        return hbox({ text("  "), text(fit(label, FORM_LABEL)) | bold });
    }

    // The provider list and add form. Test reports in place; Save
    // resolves the modal with a ConnectResult, which the migration wizard
    // awaits when it hands over here.
    class ConnectionsTab : public SettingsTabComponent {
    public:
        ConnectionsTab(
            std::shared_ptr<ApplicationState> state, ProviderStore& providers)
            : _state(std::move(state))
            , _session(_state->session)
            , _provider_store(providers)
        {
            Add(_container = Container::Vertical({ }));
        }

        Element OnRender() override
        {
            _maybe_rebuild();
            return _render();
        }

        bool OnEvent(Event event) override
        {
            _maybe_rebuild();
            if (_picker.open) {
                return handle_picker_event(
                    _picker, _container, event, [this] { _commit_picker(); });
            }
            if (_rows.confirming()) {
                if (_rows.handle_confirm_key(event)) {
                    return true;
                }
                if (event == Event::Escape) {
                    on_escape();
                    return true;
                }
                return _container ? _container->OnEvent(event) : false;
            }
            const bool focus_in_add
                = _add_container && _add_container->Focused();
            if (!_rows.in_add() && !focus_in_add) {
                if (_rows.handle_navigation(event)) {
                    return true;
                }
                if (event == Event::Delete) {
                    if (_rows.selected() >= 0) {
                        _rows.arm(_rows.selected());
                    }
                    return true;
                }
            } else if (event == Event::ArrowUp && _picker_input
                && _picker_input->Focused()) {
                _rows.leave_add();
                return true;
            }
            return _container ? _container->OnEvent(event) : false;
        }

        std::string hint() override { return _chrome().hint(); }
        EscapeResult on_escape() override { return _chrome().on_escape(); }

    private:
        RowTabChrome _chrome()
        {
            return RowTabChrome { &_rows, &_picker,
                "↑↓ navigate · DEL remove · Enter/Space activate",
                [this] { _maybe_rebuild(); } };
        }

        std::vector<ConnectionView> _views() const
        {
            return _provider_store.connections();
        }

        bool _provider_connected(std::string_view provider_id)
        {
            for (const auto& view : _views()) {
                if (view.provider == provider_id) {
                    return true;
                }
            }
            return false;
        }

        void _refill_picker() { _picker.refill(_providers); }

        void _commit_picker()
        {
            std::string id;
            if (!_picker.chosen(id)) {
                _picker.close();
                return;
            }
            _selected_provider = std::move(id);
            _picker.close();
            _rebuild();
            if (_subscription_signin) {
                _subscription_signin->TakeFocus();
            } else if (_key_input) {
                _key_input->TakeFocus();
            }
        }

        std::string _current_endpoint()
        {
            if (_selected_provider != CUSTOM_PROVIDER_ID) {
                return "";
            }
            return endpoint_for_base(strip_slash(trim(_base_buf)));
        }

        std::string _current_signature()
        {
            return _selected_provider + "|" + _current_endpoint() + "|"
                + std::string(trim(_key_buf));
        }

        // Inputs _rebuild depends on; a change in any triggers a rebuild.
        struct Snap {
            std::string status;
            std::uint64_t serial                     = 0;
            bool confirming                          = false;
            bool base_visible                        = false;
            bool has_provider                        = false;
            bool operator==(const Snap& other) const = default;
        };

        Snap _snap_now() const
        {
            const Session& st = *_session;
            return { st.connect_status(), st.modal_serial(), _rows.confirming(),
                _selected_provider == CUSTOM_PROVIDER_ID,
                !_selected_provider.empty() };
        }

        void _maybe_rebuild()
        {
            if (_built && _snap_now() == _snap) {
                return;
            }
            _rebuild();
        }

        void _rebuild()
        {
            Component* const focused = focused_slot({ &_picker_input,
                &_label_input, &_base_input, &_key_input, &_subscription_signin,
                &_test_button, &_save_button });

            _snap      = _snap_now();
            _built     = true;
            _providers = _provider_store.provider_options();
            _refill_picker();
            _picker_input = make_picker_input(
                _picker, "type to search providers",
                [this] {
                    _row_error.clear();
                    _refill_picker();
                },
                [this] { _commit_picker(); });
            _rows.set_add_input(_picker_input);

            const bool base_visible = _selected_provider == CUSTOM_PROVIDER_ID;
            const bool subscription = subscription_provider(_selected_provider);
            _label_input = make_input(field_option(&_label_buf, &_label_cursor,
                _provider_connected(_selected_provider)
                    ? "label (required - already connected)"
                    : "label (optional), e.g. my Ollama",
                [this] { _row_error.clear(); }));
            _base_input  = make_input(field_option(&_base_buf, &_base_cursor,
                "base URL, e.g. http://localhost:1234/v1",
                [this] { _row_error.clear(); }));
            _key_input   = make_input(password_option(&_key_buf, &_key_cursor,
                base_visible ? "API key (optional)" : "API key",
                [this] { _row_error.clear(); }));
            _test_button
                = action_button("Test", [this] { _run_action(false); });
            _save_button = action_button("Save", [this] { _run_action(true); });

            _rows.set_changed([this] { _rebuild(); });
            const auto all  = _views();
            _rows_container = _rows.rebuild(
                static_cast<int>(all.size()),
                [this](int i) { return _row_label(i); },
                [this](int i) {
                    return Components { action_button(
                        "Remove", [this, i] { _rows.arm(i); }) };
                },
                [this](int i) { _confirm_remove(i); });

            Components add_parts;
            add_parts.push_back(_picker_input);
            add_parts.push_back(_label_input);
            if (base_visible) {
                add_parts.push_back(_base_input);
            }
            if (subscription) {
                if (_subscription_id != _selected_provider) {
                    _subscription_signin
                        = make_subscription_signin(_state, _selected_provider,
                            [this] { return std::string(trim(_label_buf)); });
                    _subscription_id = _selected_provider;
                }
                add_parts.push_back(_subscription_signin);
            } else {
                _subscription_signin.reset();
                _subscription_id.clear();
                add_parts.push_back(_key_input);
                // One focusable row: Up/Down step past the pair instead of
                // between two buttons that share a line.
                add_parts.push_back(Container::Horizontal({ _test_button,
                    Renderer([] { return text("  "); }), _save_button }));
            }
            _add_container = Container::Vertical(std::move(add_parts));

            _container->DetachAllChildren();
            _container->Add(_rows_container);
            _container->Add(_add_container);
            if (focused != nullptr && *focused != nullptr) {
                (*focused)->TakeFocus();
            } else {
                _rows.refocus();
                if (_rows.in_add() && _picker_input) {
                    _picker_input->TakeFocus();
                }
            }
        }

        Element _row_label(int index)
        {
            const auto all = _views();
            if (index < 0 || index >= static_cast<int>(all.size())) {
                return text("");
            }
            const ConnectionView& view = all[static_cast<std::size_t>(index)];
            const bool highlighted
                = index == _rows.selected() && !_rows.in_add();
            Element state_el = text("");
            if (view.state == ConnectionView::State::READY) {
                state_el = text("✓") | color(HL_GREEN);
            } else if (view.state == ConnectionView::State::FAILED) {
                state_el = text("✗") | color(HL_RED);
            } else {
                state_el = text("⟳") | color(PANEL_FG_DIM);
            }
            std::string models;
            if (view.state == ConnectionView::State::READY) {
                models = std::to_string(view.model_count) + " models";
            } else if (view.state == ConnectionView::State::FAILED) {
                models = error_text(view.error);
            } else {
                models = "fetching…";
            }
            Element models_el = text(fit(models, COL_MODELS));
            if (view.state == ConnectionView::State::FAILED) {
                models_el = status_text(fit(models, COL_MODELS), false);
            } else {
                models_el = std::move(models_el) | dim;
            }
            Element name_el = name_cell(all, view.name);
            if (highlighted) {
                name_el = std::move(name_el) | bold;
            }
            return hbox({
                std::move(name_el),
                text(fit(subscription_provider(view.provider)
                        ? "signed in"
                        : mask_key(view.api_key),
                    COL_KEY))
                    | dim,
                state_el | size(WIDTH, EQUAL, COL_STATE),
                std::move(models_el),
            });
        }

        void _confirm_remove(int index)
        {
            const auto all = _views();
            if (index < 0 || index >= static_cast<int>(all.size())
                || !_provider_store.remove_connection(
                    static_cast<std::size_t>(index),
                    all[static_cast<std::size_t>(index)].id)) {
                _row_error = "Cannot remove the last connection.";
                return;
            }
            _row_error.clear();
            _rows.reset_selection();
        }

        void _run_action(bool persist)
        {
            const ConnectResult res = _build_result(persist);
            if (res.id.empty()) {
                return;
            }
            // Only Test records the signature; Save already requires one.
            if (!persist) {
                _tested_signature = _current_signature();
            }
            imza::resolve_modal(*_state, ModalResult { res });
        }

        ConnectResult _build_result(bool persist)
        {
            ConnectResult res;
            res.id      = _selected_provider;
            res.persist = persist;
            if (res.id.empty()) {
                _row_error = "Select a provider.";
                return res;
            }
            res.endpoint = _current_endpoint();
            if ((res.id == CUSTOM_PROVIDER_ID) && res.endpoint.empty()) {
                _row_error = "Enter a base URL.";
                res.id     = "";
                return res;
            }
            const std::string missing
                = _provider_store.missing_endpoint_variable(res.id);
            if (!missing.empty()) {
                _row_error = "Set " + missing + " first.";
                res.id     = "";
                return res;
            }
            res.api_key = trim(_key_buf);
            res.label   = trim(_label_buf);
            if (res.label.find('/') != std::string::npos) {
                _row_error = "Label cannot contain '/'.";
                res.id     = "";
                return res;
            }
            const std::string key = connection_key_for(res.id, res.label);
            for (const auto& view : _views()) {
                if (view.id == key) {
                    _row_error = "Already connected - use a different label.";
                    res.id     = "";
                    return res;
                }
            }
            _row_error.clear();
            return res;
        }

        Element _picker_area()
        {
            Elements rows;
            rows.push_back(_picker_input->Render() | xflex);
            rows.push_back(picker_area(_picker, FORM_LABEL, "provider"));
            return vbox(std::move(rows));
        }

        Element _endpoint_hint_element()
        {
            if (!catalog_models_only(_selected_provider)) {
                return nullptr;
            }
            const std::string missing
                = _provider_store.missing_endpoint_variable(_selected_provider);
            if (!missing.empty()) {
                return status_text("Missing " + missing, false);
            }
            return text("endpoint derived from the environment") | dim;
        }

        Element _status_line_element()
        {
            if (!_row_error.empty()) {
                return status_text(_row_error, false);
            }
            const Session& st = *_session;
            const bool fresh  = _tested_signature == _current_signature();
            if (fresh && !st.connect_status().empty()) {
                const bool ok = st.connect_status().rfind("✓", 0) == 0;
                return status_text(st.connect_status(), ok);
            }
            return text("");
        }

        Element _render()
        {
            Elements rows;
            const auto all = _views();
            if (all.empty()) {
                rows.push_back(text("  (none - add one below)") | dim);
            } else {
                rows.push_back(hbox({
                    name_cell(all, "Providers") | bold,
                    text(fit("Key", COL_KEY)) | dim,
                    text(fit("Status", COL_STATE)) | dim,
                    text(fit("Models", COL_MODELS)) | dim,
                    text(fit("Action", COL_ACTION)) | dim,
                }));
            }
            if (_rows_container != nullptr) {
                rows.push_back(_rows_container->Render() | yflex);
            }
            rows.push_back(separator() | color(PANEL_BORDER));
            rows.push_back(hbox({
                section_title("Add Provider"),
                text(subscription_provider(_selected_provider)
                        ? "  sign in using your existing subscription"
                        : "  pick a provider, paste your key, test, then save")
                    | dim,
            }));
            if (_add_container != nullptr) {
                rows.push_back(hbox({
                    form_gutter("Provider"),
                    _picker_area() | xflex,
                }));
                rows.push_back(hbox({
                    form_gutter("Label"),
                    _label_input->Render() | xflex,
                }));
                if (_selected_provider == CUSTOM_PROVIDER_ID) {
                    rows.push_back(hbox({
                        form_gutter("Base URL"),
                        _base_input->Render() | xflex,
                    }));
                }
                if (subscription_provider(_selected_provider)) {
                    rows.push_back(hbox({
                        text(std::string(FORM_LABEL + 2, ' ')),
                        _subscription_signin->Render() | xflex,
                    }));
                } else {
                    rows.push_back(hbox({
                        form_gutter("API Key"),
                        _key_input->Render() | xflex,
                    }));
                    if (const Element endpoint_hint = _endpoint_hint_element();
                        endpoint_hint != nullptr) {
                        rows.push_back(hbox({
                            text(std::string(FORM_LABEL + 2, ' ')),
                            std::move(endpoint_hint) | xflex,
                        }));
                    }
                    rows.push_back(hbox({
                        text(std::string(FORM_LABEL + 2, ' ')),
                        _test_button->Render(),
                        text("  "),
                        _save_button->Render(),
                        text("  "),
                        _status_line_element(),
                    }));
                }
            }
            return vbox(std::move(rows)) | xflex;
        }

        std::shared_ptr<ApplicationState> _state;
        std::shared_ptr<Session> _session;
        ProviderStore& _provider_store;

        Component _container;
        Component _rows_container;
        Component _add_container;
        RowList _rows;
        Snap _snap;
        bool _built = false;

        std::vector<std::pair<std::string, std::string>> _providers;
        std::string _selected_provider;
        PickerList _picker;
        Component _picker_input;

        Component _base_input;
        Component _label_input;
        Component _key_input;
        Component _test_button;
        Component _save_button;
        Component _subscription_signin;
        std::string _subscription_id;
        std::string _base_buf;
        int _base_cursor = 0;
        std::string _label_buf;
        int _label_cursor = 0;
        std::string _key_buf;
        int _key_cursor = 0;
        std::string _tested_signature;
        std::string _row_error;
    };

} // namespace

SettingsTabPtr make_connections_tab(std::shared_ptr<ApplicationState> state)
{
    return ftxui::Make<ConnectionsTab>(std::move(state), *state->providers);
}

} // namespace imza
