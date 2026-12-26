#pragma once

#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "common/tool_call.h"
#include "network/chat.h"
#include "network/network.h"

namespace imza {

struct ToolAccum {
    std::string id;
    std::string name;
    std::string args;
    bool started = false;
};

ToolCallRequest finish_accum(const ToolAccum& acc);

struct ThinkingAccum {
    std::string text;
    std::string signature;
};

struct ParseState {
    std::map<int, ToolAccum> tool_accums;
    std::map<int, ThinkingAccum> thinking_accums;
    Usage usage;
    bool usage_emitted = false;
    bool terminal      = false;
    // Anthropic carries its stop reason on message_delta before
    // message_stop; empty for other dialects.
    std::string stop_reason;
};

std::vector<std::string> stream_headers();
void flush_tool_accums(ParseState& state, std::vector<StreamEvent>& outs);
void finish_stream(ParseState& state, std::vector<StreamEvent>& outs);
void finish_truncated(ParseState& state, std::vector<StreamEvent>& outs,
    std::string_view detail = "response cut off at the output token limit");
std::string tool_media_followup_prompt(std::string_view tool_call_id);
void emit_ready_tool_start(ToolAccum& acc, std::vector<StreamEvent>& outs);
void emit_usage_once(
    ParseState& state, const Usage& usage, std::vector<StreamEvent>& outs);

struct Provider {
    // Serializes the full request body once; dialects build a reflected
    // struct and write it with the shared Glaze options.
    std::string (*build)(const ChatRequest& req);
    void (*parse)(ParseState& state, std::string_view event,
        std::string_view data, std::vector<StreamEvent>& outs);
};

Provider get_provider(const Route& route);

} // namespace imza
