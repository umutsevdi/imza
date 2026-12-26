#include "ui/modals/settings/settings.h"

#include "app/flows.h"
#include "providers/provider_store.h"
#include "ui/ui.h"

#include <ftxui/component/component.hpp>
#include <ftxui/component/component_base.hpp>
#include <ftxui/component/component_options.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/string.hpp>

#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace imza {

namespace {

    using namespace ftxui;

    constexpr int SUBAGENT_ROLES = 3;

    SubagentRole role_at(int index)
    {
        if (index == 0) {
            return SubagentRole::BUILDER;
        }
        if (index == 1) {
            return SubagentRole::RESEARCH;
        }
        return SubagentRole::BASIC;
    }

    std::string role_name(SubagentRole role)
    {
        if (role == SubagentRole::BUILDER) {
            return "Builder";
        }
        if (role == SubagentRole::RESEARCH) {
            return "Research";
        }
        return "Basic";
    }

    std::string role_description(SubagentRole role)
    {
        if (role == SubagentRole::BUILDER) {
            return "edits code and runs build tasks";
        }
        if (role == SubagentRole::RESEARCH) {
            return "read-only discovery and code review";
        }
        return "one-shot passes: titles, AI Review, Handoff";
    }

    // Basic runs its passes with reasoning off.
    bool role_has_variant(SubagentRole role)
    {
        return role != SubagentRole::BASIC;
    }

    // One column of focusable rows: the limit stepper, then the roles.
    // Left/Right step the limit or the focused role's variant; Enter on a
    // role opens the model picker.
    class SubagentsTab : public ComponentBase {
    public:
        explicit SubagentsTab(std::shared_ptr<ApplicationState> state)
            : _state(std::move(state))
            , _provider_store(*_state->providers)
        {
            _pick_filter = make_model_pick_filter(_pick);
            for (int index = 0; index < SUBAGENT_ROLES; ++index) {
                ButtonOption option;
                option.on_click  = [this] { _begin_pick(); };
                option.transform = [this, index](const EntryState& s) {
                    Element row = _role_row(index);
                    if (s.focused) {
                        row |= bgcolor(PANEL_COLOR_FOCUS) | bold;
                    }
                    return row;
                };
                _role_buttons.push_back(Button(std::move(option)));
            }
            _limit = _make_limit();
            Components children { _limit };
            children.insert(
                children.end(), _role_buttons.begin(), _role_buttons.end());
            Add(_body = Container::Vertical(std::move(children)));
            _limit->TakeFocus();
        }

        Element OnRender() override
        {
            if (_picking) {
                return _render_pick();
            }
            _measure();
            Elements rows { section_title("Delegation limit"), _limit->Render(),
                separatorEmpty(), section_title("Models") };
            for (const Component& role : _role_buttons) {
                rows.push_back(role->Render());
            }
            rows.push_back(hbox({ text("  "), _status(_error) }));
            return vbox(std::move(rows)) | xflex;
        }

        // The picker filter is rendered outside the component tree, so its
        // animation frames must be forwarded by hand.
        void OnAnimation(animation::Params& params) override
        {
            if (_picking && _pick_filter) {
                _pick_filter->OnAnimation(params);
                return;
            }
            ComponentBase::OnAnimation(params);
        }

        std::string hint() const
        {
            if (_picking) {
                return "↑↓ pick · Enter select · Esc close";
            }
            return "↑↓ rows · ←→ limit or variant · Enter model";
        }

        EscapeResult on_escape()
        {
            if (_picking) {
                _picking = false;
                return EscapeResult::HANDLED;
            }
            return EscapeResult::DECLINED;
        }

        bool OnEvent(Event event) override
        {
            if (_picking) {
                if (event == Event::Escape) {
                    on_escape();
                    return true;
                }
                return handle_model_pick_event(
                    _pick, _pick_filter, event, [this] { _save_model(); });
            }
            if (_limit->Focused()) {
                return _body->OnEvent(event);
            }
            if (event == Event::ArrowLeft || event == Event::ArrowRight) {
                _change_variant(event == Event::ArrowRight ? 1 : -1);
                return true;
            }
            return _body->OnEvent(event);
        }

    private:
        Element _status(const std::string& text_value)
        {
            if (text_value.empty()) {
                return text("");
            }
            return status_text(text_value, false);
        }

        std::string _subagent_variant(SubagentRole role) const
        {
            const Config config = _provider_store.config();
            const auto found    = config.subagents.find(role);
            return to_wire_effort(subagent_variant_or_default(
                found != config.subagents.end() ? &found->second : nullptr,
                role));
        }

        std::string _role_model(SubagentRole role) const
        {
            const Config config = _provider_store.config();
            const auto found    = config.subagents.find(role);
            if (found != config.subagents.end()
                && !found->second.model.empty()) {
                return found->second.model;
            }
            return "<Default>";
        }

        SubagentRole _focused_role() const
        {
            for (int index = 0; index < SUBAGENT_ROLES; ++index) {
                if (_role_buttons[static_cast<std::size_t>(index)]->Focused()) {
                    return role_at(index);
                }
            }
            return role_at(0);
        }

        Component _step_button(std::string label, int delta)
        {
            // No snapshot inside the mutator (it runs under the store's
            // lock): the value is read from the document it is handed.
            ButtonOption option;
            option.on_click = [this, delta] {
                _error = save_preferences(*_state,
                             [delta](Config& c) {
                                 const int next = std::clamp(
                                     c.capabilities.subagents + delta, 0,
                                     MAX_SUBAGENT_TASKS);
                                 const bool changed
                                     = next != c.capabilities.subagents;
                                 c.capabilities.subagents = next;
                                 return changed;
                             })
                    ? ""
                    : "Could not save the configuration.";
            };
            option.transform = [label = std::move(label)](const EntryState& s) {
                Element e = text(label);
                if (s.focused) {
                    return std::move(e) | bold | inverted;
                }
                return std::move(e) | color(PANEL_FG_DIM);
            };
            const std::function<void()> on_space = option.on_click;
            return space_activates(
                Button(std::move(option)), std::move(on_space));
        }

        Component _make_limit()
        {
            Component minus = _step_button("-", -1);
            Component plus  = _step_button("+", +1);
            Component count = Renderer([this] {
                return text(" "
                           + std::to_string(_state->config->snapshot()
                                   ->capabilities.subagents)
                           + " ")
                    | bold;
            });
            Component group = Container::Horizontal({ minus, count, plus });
            return Renderer(group, [group] {
                Element line = hbox(
                    { text("  Subagents") | bold, filler(), group->Render() });
                return vbox({ std::move(line),
                    hbox({ text("  "),
                        text("max tasks per delegation; applies at next start")
                            | dim }) });
            });
        }

        void _measure()
        {
            _model_w   = 0;
            _variant_w = 0;
            for (int index = 0; index < SUBAGENT_ROLES; ++index) {
                const SubagentRole role = role_at(index);
                _model_w = std::max(_model_w, string_width(_role_model(role)));
                if (role_has_variant(role)) {
                    _variant_w = std::max(_variant_w,
                        string_width("< " + _subagent_variant(role) + " >"));
                }
            }
        }

        // Model and variant are fixed-width columns so they line up across
        // rows; the filler anchors them to the right edge.
        Element _role_row(int index)
        {
            const SubagentRole role = role_at(index);
            std::string variant     = "  < " + _subagent_variant(role) + " >";
            if (!role_has_variant(role)) {
                variant.clear();
            }
            return hbox({ text("  " + role_name(role) + " Subagent") | bold,
                text("  " + role_description(role)) | color(PANEL_FG_DIM),
                filler(),
                text(_role_model(role)) | size(WIDTH, EQUAL, _model_w)
                    | align_right,
                text(fit(variant, _variant_w)) | dim });
        }

        void _begin_pick()
        {
            _pick_role = _focused_role();
            _pick.rows.clear();
            _pick.rows.push_back(
                ModelRow { "", "", "<Default>", "use main chat model" });
            for (const auto& view : _provider_store.connections()) {
                const ModelList list = _provider_store.models_for(view.id);
                for (const ModelInfo& info : list.models) {
                    _pick.rows.push_back(
                        make_model_row(view.id, view.name, info));
                }
            }
            _pick.filter.clear();
            _pick.filter_cursor = 0;
            _pick.refill_visible();
            _pick.selected      = 0;
            const Config config = _provider_store.config();
            const auto found    = config.subagents.find(_pick_role);
            if (found != config.subagents.end()) {
                for (int i = 0; i < static_cast<int>(_pick.visible.size());
                    ++i) {
                    const ModelRow& row
                        = _pick
                              .rows[_pick.visible[static_cast<std::size_t>(i)]];
                    if (row.connection_id == found->second.provider
                        && row.model_id == found->second.model) {
                        _pick.selected = i;
                        break;
                    }
                }
            }
            _picking = true;
            _pick_filter->TakeFocus();
        }

        void _save_model()
        {
            const ModelRow* row = _pick.chosen();
            if (!row) {
                return;
            }
            _provider_store.set_subagent_model(_pick_role,
                SubagentModelConfig { row->connection_id, row->model_id,
                    _subagent_variant(_pick_role) });
            _picking = false;
        }

        void _change_variant(int delta)
        {
            const SubagentRole role = _focused_role();
            if (!role_has_variant(role)) {
                return;
            }
            static const std::vector<std::string> variants { "off", "low",
                "medium", "high" };
            const Config config = _provider_store.config();
            const auto found    = config.subagents.find(role);
            auto current        = std::find(
                variants.begin(), variants.end(), _subagent_variant(role));
            int index = current == variants.end()
                ? 2
                : static_cast<int>(current - variants.begin());
            index     = std::clamp(
                index + delta, 0, static_cast<int>(variants.size()) - 1);
            SubagentModelConfig next;
            if (found != config.subagents.end()) {
                next = found->second;
            }
            next.variant = variants[static_cast<std::size_t>(index)];
            _provider_store.set_subagent_model(role, std::move(next));
        }

        // In place of the rows; the host modal supplies header and hints.
        Element _render_pick()
        {
            Elements rows;
            rows.push_back(
                section_title(role_name(_pick_role) + " Subagent Model"));
            rows.push_back(_pick_filter->Render() | xflex);
            if (_pick.visible.empty()) {
                rows.push_back(text("no matching models") | dim);
            }
            Elements list;
            append_model_pick_rows(_pick, list);
            keep_selection_visible(_pick.view, _pick.selected,
                static_cast<int>(_pick.visible.size()));
            rows.push_back(scroll_viewport(vbox(std::move(list)), _pick.view)
                | xflex | size(HEIGHT, LESS_THAN, MODEL_PICK_MAX_ROWS));
            return vbox(std::move(rows)) | xflex;
        }

        std::shared_ptr<ApplicationState> _state;
        ProviderStore& _provider_store;
        Component _body;
        Component _limit;
        Components _role_buttons;
        int _model_w   = 0;
        int _variant_w = 0;

        ModelPickList _pick;
        Component _pick_filter;
        SubagentRole _pick_role = SubagentRole::BUILDER;
        bool _picking           = false;
        std::string _error;
    };

} // namespace

SettingsTabBody make_subagents_tab(std::shared_ptr<ApplicationState> state)
{
    auto view         = ftxui::Make<SubagentsTab>(std::move(state));
    SubagentsTab* raw = view.get();
    return { view, [raw] { return raw->hint(); },
        [raw] { return raw->on_escape(); } };
}

} // namespace imza
