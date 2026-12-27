#include "app/application_state.h"
#include "app/flows.h"
#include "common/modal.h"
#include "providers/provider_store.h"
#include "frontends/tui/ui.h"

#include <ftxui/component/component.hpp>
#include <ftxui/component/component_base.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace imza {

namespace {

    using namespace ftxui;

    // The quick model chooser behind /model: every model of every
    // connection in one filterable list, the current model first.
    class ModelPickerView : public ComponentBase {
    public:
        ModelPickerView(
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
            if (event == Event::CtrlR) {
                for (const auto& view : _views()) {
                    _provider_store.refetch_models(view.id);
                }
                return true;
            }
            return handle_model_pick_event(
                _pick, _container, event, [this] { _submit(); });
        }

    private:
        struct Snap {
            ConnectionView view;
            ModelList list;
        };

        std::vector<ConnectionView> _views() const
        {
            return _provider_store.connections();
        }

        // Rows depend on each provider's id, fetch state and model count,
        // on the last-used model, and on the modal serial.
        void _maybe_rebuild()
        {
            const Session& st           = *_session;
            const Config cfg            = _provider_store.config();
            const std::string last_used = cfg.last_used
                ? cfg.last_used->provider + " " + cfg.last_used->model
                : std::string { };
            const auto views            = _views();
            if (_built && _serial == st.modal_serial()
                && _last_used == last_used
                && views.size() == _snapshot.size()) {
                bool same = true;
                for (std::size_t i = 0; same && i < views.size(); ++i) {
                    const ModelList list
                        = _provider_store.models_for(views[i].id);
                    same = _snapshot[i].view.id == views[i].id
                        && _snapshot[i].list.state == list.state
                        && _snapshot[i].list.models.size()
                            == list.models.size();
                }
                if (same) {
                    return;
                }
            }
            std::vector<Snap> snapshot;
            for (const auto& view : views) {
                Snap snap;
                snap.view = view;
                snap.list = _provider_store.models_for(view.id);
                snapshot.push_back(std::move(snap));
            }
            _built     = true;
            _serial    = st.modal_serial();
            _last_used = last_used;
            _snapshot  = std::move(snapshot);
            _rebuild();
        }

        void _rebuild()
        {
            _pick.rows.clear();
            for (const auto& snap : _snapshot) {
                for (const ModelInfo& info : snap.list.models) {
                    ModelRow row
                        = make_model_row(snap.view.id, snap.view.name, info);
                    if (info.context_length && *info.context_length > 0) {
                        row.tag += " · " + compact_number(*info.context_length);
                    }
                    _pick.rows.push_back(std::move(row));
                }
            }
            const Config cfg = _provider_store.config();
            if (cfg.last_used && !cfg.last_used->model.empty()) {
                for (std::size_t i = 0; i < _pick.rows.size(); ++i) {
                    ModelRow& row = _pick.rows[i];
                    if (row.connection_id == cfg.last_used->provider
                        && row.model_id == cfg.last_used->model) {
                        row.tag += " · current";
                        std::rotate(_pick.rows.begin(),
                            _pick.rows.begin() + static_cast<std::ptrdiff_t>(i),
                            _pick.rows.end());
                        break;
                    }
                }
            }
            _pick.selected = 0;
            _pick.refill_visible();

            _filter = make_model_pick_filter(_pick);
            _container->DetachAllChildren();
            _container->Add(_filter);
        }

        void _submit()
        {
            const ModelRow* row = _pick.chosen();
            if (!row) {
                return;
            }
            imza::resolve_modal(*_state,
                ModalResult {
                    ModelChoice { row->connection_id, row->model_id } });
        }

        Element _render()
        {
            bool any_fetching = false;
            bool any_failed   = false;
            for (const auto& snap : _snapshot) {
                if (snap.list.state == ModelList::State::FETCHING) {
                    any_fetching = true;
                }
                if (snap.list.state == ModelList::State::FAILED) {
                    any_failed = true;
                }
            }
            Element empty_state;
            if (!any_fetching) {
                empty_state = any_failed
                    ? status_text("✗ Some providers failed - press "
                                  "Ctrl+R to retry.",
                          false)
                    : text("no models") | dim;
            }
            Element status_row = any_fetching
                ? text("⟳ fetching providers…") | dim
                : Element { };
            return render_model_pick("Models", _filter, _pick,
                std::move(status_row), std::move(empty_state),
                "Enter pick · Ctrl+R refresh · Esc close");
        }

        std::shared_ptr<ApplicationState> _state;
        std::shared_ptr<Session> _session;
        ProviderStore& _provider_store;

        Component _container;
        std::vector<Snap> _snapshot;
        ModelPickList _pick;
        Component _filter;
        std::uint64_t _serial = 0;
        std::string _last_used;
        bool _built = false;
    };

} // namespace

ftxui::Component make_model_picker(std::shared_ptr<ApplicationState> state)
{
    return ftxui::Make<ModelPickerView>(std::move(state), *state->providers);
}

} // namespace imza
