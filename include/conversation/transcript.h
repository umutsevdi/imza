#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "conversation/session.h"
#include "network/chat.h"

namespace imza {

// Bounded plain-text transcript for sidechat seeding.
std::string conversation_transcript(
    const std::string& compacted_summary, const SessionSnapshot& snapshot);

// Plain-text slice of model message history[begin..end) for compaction.
std::string transcript_range(
    const std::vector<Message>& history, std::size_t begin, std::size_t end);

// Markdown transcript of a delegated subagent session for viewer display.
std::string session_markdown_transcript(const Session& session);

} // namespace imza
