#pragma once

#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>

#include <app/slash_commands.h>
#include "workspace/skills.h"
#include "frontends/tui/ui.h"
#include <workspace/attachments.h>

#include <optional>
#include <string>
#include <vector>

namespace imza {

struct ApplicationState;

// Suggestion popup for the chat input: slash commands, $skill mentions and
// @file attachments.
class Autocomplete {
public:
    bool active() const;

    bool handle_event(const ftxui::Event& event);
    void refresh(
        const ApplicationState& state, const std::string& text, int cursor);

    // Applies the highlighted suggestion. Returns true only when the
    // input is ready to submit; command completions return false so the
    // user can type arguments before submitting.
    bool accept(const ApplicationState& state, std::string& text, int& cursor,
        std::vector<Attachment>& attachments);

    void clear();
    ftxui::Element render(const LayoutCtx& ctx) const;

private:
    // Which suggestion set the priority rule selected: paths, then
    // argument choices, then files, then skills, then commands.
    enum class Set { PATHS, ARGUMENTS, FILES, SKILLS, COMMANDS };
    Set _active_set() const;
    int _count() const;

    // Argument choices and their captions for "<command> <partial
    // argument>" input.
    std::vector<std::string_view> _arguments;
    std::vector<std::string> _argument_captions;
    std::vector<CommandMatch> _commands;
    std::vector<Skill> _skills;
    std::vector<AttachmentCandidate> _files;
    std::vector<std::string> _paths;
    std::optional<AttachmentToken> _token;
    std::optional<std::size_t> _skill_begin;
    int _selected = 0;
};

} // namespace imza
