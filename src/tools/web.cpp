#include "tools/web.h"

#include "common/json.h"
#include "common/util.h"
#include "protocols/mcp.h"

#include <algorithm>
#include <utility>

namespace imza {
namespace {

    constexpr long SEARCH_TIMEOUT_SECS = 25;

    JsonValue to_json_array(const std::vector<std::string>& items)
    {
        JsonValue::array_t arr;
        arr.reserve(items.size());
        for (const std::string& item : items) {
            arr.emplace_back(item);
        }
        return JsonValue(std::move(arr));
    }

} // namespace

Status web_search(const std::string& query, const WebSearchOptions& opts,
    std::string& text)
{
    std::string url = "https://mcp.exa.ai/mcp";
    if (const std::string key = env_or_empty("EXA_API_KEY"); !key.empty()) {
        url += "?exaApiKey=" + percent_encode(key);
    }

    McpSession session;
    session.endpoint.url          = std::move(url);
    session.endpoint.timeout_secs = SEARCH_TIMEOUT_SECS;

    std::string detail;
    if (const Status st = mcp_initialize(session, detail); st != Status::OK) {
        return st;
    }

    JsonValue arguments;
    arguments["query"]      = query;
    arguments["numResults"] = static_cast<double>(std::clamp(opts.num_results, 1, 10));
    arguments["type"]       = "auto";
    arguments["livecrawl"]  = "fallback";
    if (!opts.include_domains.empty()) {
        arguments["includeDomains"] = to_json_array(opts.include_domains);
    }
    if (!opts.exclude_domains.empty()) {
        arguments["excludeDomains"] = to_json_array(opts.exclude_domains);
    }
    if (!opts.category.empty()) {
        arguments["category"] = opts.category;
    }

    McpToolCallResult result;
    const Status st
        = mcp_call_tool(session, "web_search_exa", arguments, result, detail);
    mcp_end_session(session);
    if (st != Status::OK) {
        return st;
    }
    text = mcp_first_text(result);
    return Status::OK;
}

Status web_search(const std::string& query, int num_results, std::string& text)
{
    WebSearchOptions opts;
    opts.num_results = num_results;
    return web_search(query, opts, text);
}

} // namespace imza
