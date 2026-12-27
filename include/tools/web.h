#pragma once

#include "common/types.h"

#include <string>
#include <vector>

namespace imza {

struct WebSearchOptions {
    int num_results = 5;
    std::vector<std::string> include_domains;
    std::vector<std::string> exclude_domains;
    std::string category;
};

// One web search through the Exa MCP endpoint (https://mcp.exa.ai/mcp).
// EXA_API_KEY is picked up from the environment when present; `text`
// receives the first text block of the web_search_exa tool result.
Status web_search(const std::string& query, const WebSearchOptions& opts,
    std::string& text);

Status web_search(const std::string& query, int num_results, std::string& text);

} // namespace imza
