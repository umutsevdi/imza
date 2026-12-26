#include "conversation/transcript.h"

#include "common/util.h"
#include "conversation/format.h"
#include "workspace/attachments.h"

namespace imza {

namespace {

    constexpr std::size_t TURN_LINE_CAP    = 40;
    constexpr std::size_t TOOL_LINE_CAP    = 8;
    constexpr std::string_view TOOL_PREFIX = "TOOL: ";

    std::string capped(std::string_view text, std::size_t max_lines)
    {
        const std::string body = take_lines(text, max_lines);
        return count_lines(text) > max_lines ? body + "\n…" : body;
    }

    std::string item_transcript(const ConversationItem& item)
    {
        std::string out;
        if (const auto* user = std::get_if<UserTurn>(&item)) {
            out += "\nUSER:\n";
            out += capped(
                message_with_attachments(user->text, user->attachments),
                TURN_LINE_CAP);
        } else if (const auto* assistant = std::get_if<AssistantTurn>(&item)) {
            out += "\nASSISTANT:\n";
            out += capped(assistant->markdown, TURN_LINE_CAP);
        } else if (const auto* notice = std::get_if<Notice>(&item)) {
            out += "\nNOTICE:\n";
            out += capped(notice->text, TURN_LINE_CAP);
        } else if (const auto* call = std::get_if<ToolCall>(&item)) {
            out += "\n";
            out += TOOL_PREFIX;
            out += call->name;
            out += "\n";
            out += capped(call->args, TOOL_LINE_CAP);
            if (call->result) {
                out += "\nRESULT:\n";
                out += capped(tool_result_text(*call), TOOL_LINE_CAP);
            }
        }
        return out;
    }

} // namespace

std::string conversation_transcript(
    const std::string& compacted_summary, const SessionSnapshot& snapshot)
{
    std::size_t total
        = compacted_summary.empty() ? 0 : compacted_summary.size() + 32;
    for (const ConversationItem& item : *snapshot.items) {
        if (const auto* user = std::get_if<UserTurn>(&item)) {
            total += user->text.size();
        } else if (const auto* assistant = std::get_if<AssistantTurn>(&item)) {
            total += assistant->markdown.size();
        } else if (const auto* notice = std::get_if<Notice>(&item)) {
            total += notice->text.size();
        } else if (const auto* call = std::get_if<ToolCall>(&item)) {
            total += call->args.size();
            if (call->result) {
                total += call->result->text.size();
            }
        }
    }
    std::string out;
    out.reserve(total);
    if (!compacted_summary.empty()) {
        out += "\nUSER:\n<session-summary>\n";
        out += compacted_summary;
        out += "\n";
    }
    for (const ConversationItem& item : *snapshot.items) {
        out += item_transcript(item);
    }
    return out;
}

std::string transcript_range(
    const std::vector<Message>& history, std::size_t begin, std::size_t end)
{
    std::string out;
    for (std::size_t index = begin; index < end; ++index) {
        const Message& message = history[index];
        out += message.type == Message::Type::USER     ? "\nUSER:\n"
            : message.type == Message::Type::ASSISTANT ? "\nASSISTANT:\n"
                                                       : "\nTOOL:\n";
        out += message.content;
        for (const auto& call : message.tool_calls) {
            out += "\nTOOL CALL " + call.name + ": " + call.args;
        }
    }
    return out;
}

std::string session_markdown_transcript(const Session& session)
{
    const auto items  = session.items();
    std::size_t total = 0;
    for (const ConversationItem& item : *items) {
        if (const auto* user = std::get_if<UserTurn>(&item)) {
            total += user->text.size();
        } else if (const auto* assistant = std::get_if<AssistantTurn>(&item)) {
            total += assistant->reasoning.size() + assistant->markdown.size();
        } else if (const auto* tool = std::get_if<ToolCall>(&item)) {
            total += tool->args.size();
            if (tool->result) {
                total += tool->result->text.size();
            }
        }
    }
    std::string transcript;
    transcript.reserve(total + 64 * items->size());
    for (const ConversationItem& item : *items) {
        if (const auto* user = std::get_if<UserTurn>(&item)) {
            transcript += "## User\n\n" + user->text + "\n\n";
        } else if (const auto* assistant = std::get_if<AssistantTurn>(&item)) {
            if (!assistant->reasoning.empty()) {
                transcript
                    += "## Reasoning\n\n" + assistant->reasoning + "\n\n";
            }
            if (!assistant->markdown.empty()) {
                transcript += "## Assistant\n\n" + assistant->markdown + "\n\n";
            }
        } else if (const auto* tool = std::get_if<ToolCall>(&item)) {
            transcript += "## Tool: " + tool->name + "\n\n";
            transcript += "```json\n" + tool->args + "\n```\n\n";
            if (tool->result) {
                transcript += "```text\n" + tool->result->text + "\n```\n\n";
            }
        }
    }
    return transcript;
}

} // namespace imza
