#include "app/flows.h"
#include "common/types.h"
#include "providers/migration.h"
#include "ui/ui.h"

#include <ftxui/component/animation.hpp>
#include <ftxui/component/component.hpp>
#include <ftxui/component/component_base.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>

#include <string>
#include <vector>

namespace imza {

using namespace ftxui;

namespace {

    std::string counted(std::size_t count, const char* noun)
    {
        return std::to_string(count) + " " + noun + (count == 1 ? "" : "s");
    }

    class MigrateView : public ComponentBase {
    public:
        MigrateView(std::shared_ptr<ApplicationState> state, MigrateModal modal)
            : _state(std::move(state))
            , _sources(std::move(modal.sources))
        {
            _import  = action_button("Import", [this] { _run_import(); });
            _skip    = action_button("Not now", [this] { _finish(); });
            _close   = action_button("Close", [this] { _finish(); });
            _buttons = Container::Horizontal({ _import, _skip });
            _import->TakeFocus();
        }

        Element OnRender() override
        {
            return _done ? _render_result() : _render_choose();
        }

        bool OnEvent(Event event) override
        {
            if (_done) {
                if (event == Event::Escape || event == Event::Return) {
                    _finish();
                    return true;
                }
                return _close->OnEvent(event);
            }
            if (event == Event::Escape) {
                _finish();
                return true;
            }
            if (event == Event::ArrowDown || event == Event::ArrowUp) {
                move_list_cursor(
                    event, _selected, static_cast<int>(_sources.size()));
                return true;
            }
            if (event == Event::Return) {
                _run_import();
                return true;
            }
            return _buttons->OnEvent(event);
        }

    private:
        // The wizard runs before the connect prompt on a fresh install; when
        // the import left imza without a provider, hand over to it now.
        void _finish()
        {
            imza::close_modal(*_state);
            if (_state->config->snapshot()->providers.empty()) {
                imza::enqueue_user_modal(
                    *_state, SettingsModal::on(SettingsTabId::CONNECTIONS));
            }
        }

        void _run_import()
        {
            if (_sources.empty()) {
                _finish();
                return;
            }
            const MigrateModal::Source& source
                = _sources[static_cast<std::size_t>(_selected)];
            MigrationBundle bundle = _parse(source.id);
            MigrationApplied applied;
            const ConfigUpdateResult result
                = _state->config->update([&](Config& latest) {
                      applied = apply_migration(latest, bundle);
                      return applied.any();
                  });
            if (result == ConfigUpdateResult::FAILURE) {
                _error = "Could not write the configuration.";
            } else if (!bundle.error.empty()) {
                _error = bundle.error;
            } else if (!bundle.export_error.empty()) {
                _error = bundle.export_error;
            }
            _imported_connections  = applied.connections;
            _imported_mcp          = applied.mcp_servers;
            _imported_instructions = applied.instructions;
            _adopted_model         = applied.default_model;
            _done                  = true;
            _close->TakeFocus();
            _state->providers->start_model_fetches();
        }

        MigrationBundle _parse(const std::string& source_id)
        {
            std::vector<std::string> known;
            for (const auto& [id, label] :
                _state->providers->provider_options()) {
                std::ignore = label;
                known.push_back(id);
            }
            return parse_migration_source(source_id, known);
        }

        Element _render_choose()
        {
            Elements rows = modal_header(
                "Welcome to Imza", "let's bring your setup along");
            rows.push_back(
                paragraph(
                    "We spotted another coding agent on this machine. Pick "
                    "one below to carry over its providers, MCP servers and "
                    "instruction files in one step.")
                | color(PANEL_FG_DIM));
            rows.push_back(separatorEmpty());
            for (std::size_t i = 0; i < _sources.size(); ++i) {
                const bool selected = static_cast<int>(i) == _selected;
                Element row         = hbox({
                    text(selected ? "› " : "  "),
                    text(_sources[i].label) | (selected ? bold : nothing),
                    filler(),
                    text(selected ? "Enter to import" : "") | dim,
                });
                if (selected) {
                    row = std::move(row) | bgcolor(PANEL_COLOR_FOCUS);
                }
                rows.push_back(std::move(row));
            }
            rows.push_back(separatorEmpty());
            rows.push_back(
                hbox({ _import->Render(), text("  "), _skip->Render() }));
            rows.push_back(separatorEmpty());
            rows.push_back(hint_bar("↑↓ choose · Enter import · Esc not now"));
            if (!_error.empty()) {
                rows.push_back(status_text(_error, false));
            }
            return vbox(std::move(rows)) | xflex;
        }

        Element _render_result()
        {
            const std::shared_ptr<const Config> config
                = _state->config->snapshot();
            const bool anything = _imported_connections > 0 || _imported_mcp > 0
                || _imported_instructions > 0;
            Elements rows = modal_header(
                anything ? "Migration successful!" : "Nothing to import",
                "from " + _source_label());
            if (anything) {
                rows.push_back(text("Imza imported:") | color(PANEL_FG));
                for (const std::string& line : _summary_lines()) {
                    rows.push_back(hbox({ text("  \u2022 "), text(line) }));
                }
            } else {
                rows.push_back(text("Nothing to bring over this time.")
                    | color(PANEL_FG_DIM));
            }
            if (_adopted_model && config->last_used) {
                rows.push_back(separatorEmpty());
                rows.push_back(
                    text("Starting with " + config->last_used->provider + "/"
                        + config->last_used->model)
                    | color(PANEL_FG_DIM));
            }
            if (!_error.empty()) {
                rows.push_back(separatorEmpty());
                rows.push_back(status_text(_error, false));
            }
            rows.push_back(separatorEmpty());
            rows.push_back(hbox({ _close->Render() }));
            rows.push_back(separatorEmpty());
            rows.push_back(hint_bar("Enter or Esc to continue"));
            return vbox(std::move(rows)) | xflex;
        }

        // One bullet per kind that actually landed, so the list never shows
        // "0 providers" or a category the import does not touch.
        std::vector<std::string> _summary_lines() const
        {
            std::vector<std::string> lines;
            if (_imported_connections > 0) {
                lines.push_back(counted(_imported_connections, "provider"));
            }
            if (_imported_mcp > 0) {
                lines.push_back(counted(_imported_mcp, "MCP server"));
            }
            if (_imported_instructions > 0) {
                lines.push_back(
                    counted(_imported_instructions, "instruction file"));
            }
            return lines;
        }

        std::string _source_label() const
        {
            if (_sources.empty()) {
                return "";
            }
            return _sources[static_cast<std::size_t>(_selected)].label;
        }

        std::shared_ptr<ApplicationState> _state;
        std::vector<MigrateModal::Source> _sources;
        int _selected = 0;
        bool _done    = false;
        std::string _error;
        std::size_t _imported_connections  = 0;
        std::size_t _imported_mcp          = 0;
        std::size_t _imported_instructions = 0;
        bool _adopted_model                = false;
        Component _import;
        Component _skip;
        Component _close;
        Component _buttons;
    };

} // namespace

ftxui::Component make_migrate(
    std::shared_ptr<ApplicationState> state, const MigrateModal& modal)
{
    return ftxui::Make<MigrateView>(std::move(state), modal);
}

} // namespace imza
