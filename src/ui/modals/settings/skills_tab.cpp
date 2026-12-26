#include "ui/modals/settings/row_list.h"
#include "ui/modals/settings/settings.h"

#include "app/flows.h"
#include "common/types.h"
#include "common/util.h"
#include "runtime/skill_subsystem.h"
#include "ui/ui.h"

#include <ftxui/component/animation.hpp>
#include <ftxui/component/component.hpp>
#include <ftxui/component/component_base.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>

#include <algorithm>
#include <chrono>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace imza {

namespace {

    using namespace ftxui;

    constexpr int COL_NAME  = 22;
    constexpr int COL_SCOPE = 8;
    constexpr int COL_DESC  = 34;
    // Wait this long after the last keystroke before querying skills.sh.
    constexpr auto SEARCH_DEBOUNCE = std::chrono::milliseconds(350);

    const std::vector<std::string>& policy_names()
    {
        static const std::vector<std::string> names { "Allow", "Ask", "Deny" };
        return names;
    }

    SkillPolicy policy_at(int index)
    {
        switch (index) {
        case 0: return SkillPolicy::ALLOW;
        case 2: return SkillPolicy::DENY;
        default: return SkillPolicy::ASK;
        }
    }

    int policy_index(SkillPolicy policy)
    {
        switch (policy) {
        case SkillPolicy::ALLOW: return 0;
        case SkillPolicy::DENY: return 2;
        default: return 1;
        }
    }

    // Installed skills with their policy and remove controls; typing in
    // the search box runs a live skills.sh search whose results take over
    // the list until the query is cleared.
    class SkillsTab : public ComponentBase {
    public:
        SkillsTab(std::shared_ptr<ApplicationState> state,
            std::vector<SkillsEntry> entries)
            : _state(std::move(state))
            , _entries(std::move(entries))
        {
            _installed = _installed_names();
            if (_state->skill_subsystem) {
                _subscription = _state->skill_subsystem->subscribe_to_change(
                    [] { animation::RequestAnimationFrame(); });
            }
            _search_input = make_input(field_option(
                &_query, &_query_cursor, "search skills.sh", [this] {
                    _results.clear();
                    _marked.clear();
                    _search_selected = 0;
                    _search_due
                        = std::chrono::steady_clock::now() + SEARCH_DEBOUNCE;
                }));
            _rows.set_changed([this] { _rebuild_manage(); });
            _rebuild_manage();
        }

        Element OnRender() override
        {
            _installed = _installed_names();
            _refresh_entries();
            return _query_active() ? _render_search() : _render_manage();
        }

        // The active child is the rows while browsing and the search box
        // while a query is active, so the focus chain reaches the row
        // controls instead of stopping at the search input.
        Component ActiveChild() override
        {
            return _query_active() ? _search_input : _rows_container;
        }

        bool OnEvent(Event event) override
        {
            if (_query_active()) {
                return _handle_search(event);
            }
            return _handle_manage(event);
        }

        // The rows and the search box are rendered directly, so their
        // animation frames must be forwarded by hand or they never
        // advance.
        void OnAnimation(animation::Params& params) override
        {
            if (_rows_container) {
                _rows_container->OnAnimation(params);
            }
        }

        std::string hint() const
        {
            if (_policy_open_row >= 0) {
                return "↑↓ policy · Enter set · Esc close list";
            }
            if (_rows.confirming()) {
                return "y confirm · n cancel";
            }
            if (_query_active()) {
                return "type to search · ↑↓ rows · Enter install · DEL remove";
            }
            return "↑↓ rows · ←→ control · Space/Enter activate · DEL remove";
        }

        // Escape backs out of the open policy list, then a pending
        // confirm; DECLINED lets the host close the modal.
        EscapeResult on_escape()
        {
            if (_policy_open_row >= 0) {
                _policy_open_row = -1;
                return EscapeResult::HANDLED;
            }
            if (_rows.clear_confirms()) {
                _rebuild_manage();
                return EscapeResult::HANDLED;
            }
            return EscapeResult::DECLINED;
        }

    private:
        bool _query_active() const { return _query.size() >= 2; }

        bool _handle_manage(const Event& event)
        {
            if (_policy_open_row >= 0) {
                return _handle_policy(event);
            }
            if (_rows.confirming()) {
                return _rows.handle_confirm_key(event)
                    || (_rows_container && _rows_container->OnEvent(event));
            }
            // Typing goes to the search box even while a row holds focus,
            // so the query can start from anywhere on the list.
            if (event.is_character() || event == Event::Backspace) {
                return _search_input->OnEvent(event);
            }
            if (_rows.handle_navigation(event)) {
                return true;
            }
            if (event == Event::Delete && !_entries.empty()) {
                const int selected = _rows.selected();
                if (selected >= 0
                    && !_entries[static_cast<std::size_t>(selected)].bundled) {
                    _rows.arm(selected);
                    return true;
                }
            }
            // Enter and Space both activate the focused control (the policy
            // chip or the Remove button); the row's Left/Right keys choose
            // which one is focused.
            return _rows_container ? _rows_container->OnEvent(event) : false;
        }

        // The open policy list: arrows move the highlight, Enter commits.
        bool _handle_policy(const Event& event)
        {
            if (event == Event::ArrowDown) {
                _policy_cursor = std::min(_policy_cursor + 1, 2);
                return true;
            }
            if (event == Event::ArrowUp) {
                _policy_cursor = std::max(_policy_cursor - 1, 0);
                return true;
            }
            if (event == Event::Return || event == Event::Character(' ')) {
                _commit_policy();
                return true;
            }
            return true; // swallow everything while the list is open
        }

        void _open_policy(int row)
        {
            if (row < 0 || row >= static_cast<int>(_entries.size())) {
                return;
            }
            _policy_open_row = row;
            _policy_cursor
                = policy_index(_entries[static_cast<std::size_t>(row)].policy);
        }

        void _commit_policy()
        {
            if (_policy_open_row >= 0
                && _policy_open_row < static_cast<int>(_entries.size())) {
                _entries[static_cast<std::size_t>(_policy_open_row)].policy
                    = policy_at(_policy_cursor);
                _persist_policies();
            }
            _policy_open_row = -1;
            _rebuild_manage();
        }

        // Persists the current policy set; each change applies immediately
        // so Esc never discards an edit. Bundled skills are fixed
        // application content and never get user policies.
        void _persist_policies()
        {
            SkillPolicyChanges changes;
            for (const auto& entry : _entries) {
                if (entry.bundled) {
                    continue;
                }
                changes.entries.push_back(
                    { entry.name, entry.project_root, entry.policy });
            }
            const ConfigUpdateResult updated
                = _state->config->update([&changes](Config& config) {
                      apply_skill_policies(config, changes);
                      return true;
                  });
            if (updated == ConfigUpdateResult::FAILURE) {
                _state->session->set_error("Failed to save skill policies.");
            }
        }

        void _remove(int index)
        {
            if (index < 0 || index >= static_cast<int>(_entries.size())) {
                return;
            }
            _remove_by_name(_entries[static_cast<std::size_t>(index)].name);
            _rows.reset_selection();
        }

        void _remove_by_name(const std::string& name)
        {
            if (!_state->skill_subsystem) {
                return;
            }
            for (const Skill& skill : _state->environment->skills()) {
                if (skill.name == name) {
                    _state->skill_subsystem->remove_path(skill.path);
                    return;
                }
            }
        }

        // Rebuilds the row list from the discovered catalogue, picking up
        // skills installed or removed since the modal opened.
        void _refresh_entries()
        {
            const std::vector<Skill> catalog = _state->environment->skills();
            const Config config              = _state->providers->config();
            std::vector<SkillsEntry> fresh;
            fresh.reserve(catalog.size());
            for (const Skill& skill : catalog) {
                const std::string root
                    = skill.scope == Skill::Scope::PROJECT && skill.project_root
                    ? skill.project_root->string()
                    : std::string { };
                fresh.push_back({ skill.name, skill.description, root,
                    skill_policy(config, skill), skill.bundled });
            }
            if (fresh == _entries) {
                return;
            }
            _entries = std::move(fresh);
            _rows.clamp_selection(static_cast<int>(_entries.size()));
            _policy_open_row = -1;
            _rows.clear_confirms();
            _rebuild_manage();
        }

        void _rebuild_manage()
        {
            _rows_container = _rows.rebuild(
                static_cast<int>(_entries.size()),
                [this](int i) { return _row_label(i); },
                [this](int i) { return _row_controls(i); },
                [this](int i) { _remove(i); },
                [this](int i) -> Element {
                    // The open policy list renders below the row, never
                    // inside it, so the row stays one line.
                    return i == _policy_open_row ? _policy_list() : Element { };
                });
            DetachAllChildren();
            Add(_search_input);
            Add(_rows_container);
            _rows.refocus();
        }

        Element _row_label(int index)
        {
            if (index < 0 || index >= static_cast<int>(_entries.size())) {
                return text("");
            }
            const auto& entry = _entries[static_cast<std::size_t>(index)];
            const std::string scope
                = entry.project_root.empty() ? "Global" : "Project";
            return hbox({ text(fit(entry.name, COL_NAME)) | bold,
                text(fit(scope, COL_SCOPE)) | color(PANEL_FG_DIM),
                text(fit(entry.description, COL_DESC)) | color(PANEL_FG_DIM) });
        }

        // Only the controls are focusable children, so Left/Right moves
        // between the policy chip and Remove; the label is drawn by the
        // row renderer and never takes focus.
        Components _row_controls(int index)
        {
            const bool bundled
                = _entries[static_cast<std::size_t>(index)].bundled;
            if (bundled) {
                return { Renderer([] {
                    return text("System Skill") | color(PANEL_FG_DIM);
                }) };
            }
            return {
                inline_link_button(
                    [this, index] {
                        const auto& entry
                            = _entries[static_cast<std::size_t>(index)];
                        // Equal chip widths keep the controls column aligned
                        // across rows with different policies.
                        std::string name
                            = policy_names()[static_cast<std::size_t>(
                                policy_index(entry.policy))];
                        name.resize(5, ' ');
                        return text(name + " ▾");
                    },
                    [this, index] { _open_policy(index); }),
                action_button("Remove", [this, index] { _rows.arm(index); }),
            };
        }

        Element _policy_list()
        {
            const std::string pad(COL_NAME + COL_SCOPE, ' ');
            Elements items;
            for (int p = 0; p < static_cast<int>(policy_names().size()); ++p) {
                const bool highlighted = p == _policy_cursor;
                Element e              = text(pad + (highlighted ? "› " : "  ")
                    + policy_names()[static_cast<std::size_t>(p)]);
                if (highlighted) {
                    e |= bold | color(PANEL_FG);
                } else {
                    e |= color(PANEL_FG_DIM);
                }
                items.push_back(std::move(e));
            }
            return vbox(std::move(items));
        }

        Element _render_manage()
        {
            Elements rows;
            rows.push_back(_search_input->Render() | xflex);
            rows.push_back(hbox({
                section_title("Installed"),
                text("  " + std::to_string(_entries.size()) + " found") | dim,
            }));
            if (_entries.empty()) {
                rows.push_back(text("No skills discovered") | dim);
            } else {
                rows.push_back(_rows_container->Render());
            }
            return vbox(std::move(rows)) | vscroll_indicator | frame;
        }

        Element _render_search()
        {
            _maybe_fire_search();
            const SkillSubsystem::Snapshot snap = _snapshot();
            _sync_results(snap);

            Elements rows;
            rows.push_back(_search_input->Render() | xflex);
            rows.push_back(section_title("skills.sh results"));

            // Report only the current query's state: a previous query's
            // count must not linger next to the new (empty) list.
            std::string status;
            bool ok = true;
            if (snap.phase == SkillSubsystem::Phase::SEARCHING
                && snap.query == _query) {
                status = "searching…";
            } else if (snap.query == _query) {
                status = snap.status;
                ok     = snap.status_ok;
            }
            if (!status.empty()) {
                rows.push_back(status_text(status, ok));
            }
            if (_results.empty()) {
                if (snap.phase == SkillSubsystem::Phase::IDLE && snap.status_ok
                    && snap.query == _query) {
                    rows.push_back(text("no matches") | dim);
                }
            }
            for (int i = 0; i < static_cast<int>(_results.size()); ++i) {
                rows.push_back(_search_row(i));
            }
            return vbox(std::move(rows)) | vscroll_indicator | frame;
        }

        Element _search_row(int index)
        {
            const RemoteSkill& skill
                = _results[static_cast<std::size_t>(index)];
            const bool installed = _installed.contains(skill.slug);
            // Same row shape as the model and connection pickers.
            ModelRow row;
            row.model_id = skill.slug;
            row.name     = skill.name;
            row.tag      = skill.source
                + (installed ? " · ✓ installed"
                             : " · " + compact_number(skill.installs));
            Element line = model_picker_row(row, index == _search_selected);
            if (index == _search_selected) {
                line |= bgcolor(PANEL_COLOR_FOCUS);
            }
            return line;
        }

        bool _handle_search(const Event& event)
        {
            if (event == Event::ArrowDown || event == Event::ArrowUp) {
                if (!_results.empty()) {
                    _search_selected = std::clamp(
                        _search_selected + (event == Event::ArrowDown ? 1 : -1),
                        0, static_cast<int>(_results.size()) - 1);
                }
                return true;
            }
            if (event == Event::Return && !_results.empty()) {
                _install(_results[static_cast<std::size_t>(_search_selected)]);
                return true;
            }
            if (event == Event::Delete && !_results.empty()) {
                _remove_by_name(
                    _results[static_cast<std::size_t>(_search_selected)].slug);
                return true;
            }
            return _search_input->OnEvent(event);
        }

        // Fires the debounced query once the user pauses typing; the
        // animation frame keeps the render loop alive until then.
        void _maybe_fire_search()
        {
            if (_search_due == std::chrono::steady_clock::time_point { }) {
                return;
            }
            if (std::chrono::steady_clock::now() < _search_due) {
                animation::RequestAnimationFrame();
                return;
            }
            _search_due = { };
            _run_search();
        }

        void _run_search()
        {
            if (!_query_active() || _query == _searched) {
                return;
            }
            _searched        = _query;
            _search_selected = 0;
            if (_state->skill_subsystem) {
                _state->skill_subsystem->search(_query);
            }
        }

        void _install(const RemoteSkill& skill)
        {
            if (!_installed.contains(skill.slug) && _state->skill_subsystem) {
                _state->skill_subsystem->install(skill);
            }
        }

        SkillSubsystem::Snapshot _snapshot() const
        {
            return _state->skill_subsystem ? _state->skill_subsystem->snapshot()
                                           : SkillSubsystem::Snapshot { };
        }

        void _sync_results(const SkillSubsystem::Snapshot& snap)
        {
            // Only adopt results for the query currently in the box: an
            // in-flight or superseded search must not repopulate the list.
            if (snap.query != _query) {
                return;
            }
            if (snap.results == _results && _installed == _marked) {
                return;
            }
            _results         = snap.results;
            _marked          = _installed;
            _search_selected = std::clamp(_search_selected, 0,
                std::max(0, static_cast<int>(_results.size()) - 1));
        }

        std::set<std::string> _installed_names() const
        {
            std::set<std::string> names;
            for (const Skill& skill : _state->environment->skills()) {
                names.insert(skill.name);
            }
            return names;
        }

        std::shared_ptr<ApplicationState> _state;
        Signal<>::Subscription _subscription;

        std::vector<SkillsEntry> _entries;
        RowList _rows;
        Component _rows_container;
        int _policy_open_row = -1;
        int _policy_cursor   = 1;

        Component _search_input;
        std::string _query;
        int _query_cursor = 0;
        std::vector<RemoteSkill> _results;
        std::set<std::string> _installed;
        std::set<std::string> _marked;
        std::string _searched;
        int _search_selected = 0;
        std::chrono::steady_clock::time_point _search_due { };
    };

} // namespace

SettingsTabBody make_skills_tab(std::shared_ptr<ApplicationState> state)
{
    auto modal
        = std::get_if<SettingsModal>(state->session->modal_handle().get());
    std::vector<SkillsEntry> entries
        = modal ? modal->skills : std::vector<SkillsEntry> { };
    auto view = ftxui::Make<SkillsTab>(std::move(state), std::move(entries));
    SkillsTab* raw = view.get();
    return { view, [raw] { return raw->hint(); },
        [raw] { return raw->on_escape(); } };
}

} // namespace imza
