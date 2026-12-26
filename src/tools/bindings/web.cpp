#include "tools/bindings.h"

#include "common/util.h"
#include "network/web.h"
#include "tools/web.h"

#include <cctype>
#include <string>
#include <utility>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

namespace imza {
namespace {

    int binding_web_fetch(lua_State* L)
    {
        const std::string url = luaL_checkstring(L, 1);
        FetchedPage page;
        std::string detail;
        Status st = Status::OK;
        {
            ScopedDeadlineCredit credit(*run_of(L));
            st = fetch_url(url, page, detail);
        }
        if (st != Status::OK) {
            record_call(L, "web.fetch", url, false);
            const std::string reason
                = st == Status::NETWORK_ERROR ? "request failed" : detail;
            return binding_error(L, "web.fetch: " + reason + ": " + url, true);
        }
        record_call(L, "web.fetch", url, true);

        std::string body  = page.body;
        std::size_t begin = 0;
        while (begin < body.size()
            && std::isspace(static_cast<unsigned char>(body[begin]))) {
            ++begin;
        }
        const std::string head = to_lower(body.substr(
            begin, std::min(body.size() - begin, std::size_t(200))));
        const bool is_html     = !body.empty() && body[begin] == '<'
            && (head.starts_with("<!doctype html") || head.starts_with("<html")
                || head.starts_with("<head") || head.starts_with("<body")
                || head.starts_with("<div") || head.starts_with("<p")
                || head.starts_with("<h1") || head.starts_with("<h2"));
        std::string text = is_html ? html_to_text(page.body) : page.body;
        if (trim(text).empty()) {
            return binding_error(
                L, "web.fetch: no readable content at " + page.url);
        }
        const std::string out
            = truncate_with_count(std::move(text), MAX_TOOL_TEXT);
        lua_pushlstring(L, out.data(), out.size());
        return 1;
    }

    int binding_web_search(lua_State* L)
    {
        const std::string query = luaL_checkstring(L, 1);
        const int num_results   = std::clamp<int>(
            static_cast<int>(opt_integer(L, 2).value_or(5)), 1, 10);
        std::string text;
        Status st = Status::OK;
        {
            ScopedDeadlineCredit credit(*run_of(L));
            st = web_search(query, num_results, text);
        }
        if (st != Status::OK) {
            record_call(L, "web.search", query, false);
            const std::string reason = st == Status::NETWORK_ERROR
                ? "request failed"
                : "search request rejected";
            return binding_error(
                L, "web.search: " + reason + " for '" + query + "'", true);
        }
        record_call(L, "web.search", query, true);
        if (trim(text).empty()) {
            lua_pushliteral(
                L, "No search results found. Try a different query.");
            return 1;
        }
        const std::string out
            = truncate_with_count(std::move(text), MAX_TOOL_TEXT);
        lua_pushlstring(L, out.data(), out.size());
        return 1;
    }

    constexpr LuaMethod BINDINGS[] = {
        {
            "fetch",
            binding_web_fetch,
            R"desc((url: string) returns string, throws
Fetches an HTTP(S) URL as readable text. HTML is converted to plain text; JSON, 
Markdown, and other raw bodies are returned as-is.
Throws on non-http(s) URLs, network errors, non-2xx responses, bodies over
5 MB and pages with no readable content. Capped at 40000 characters.)desc",
            LuaCapability::WEB,
            "web.fetch: web access is disabled for this run",
        },
        {
            "search",
            binding_web_search,
            R"desc((query: string, num_results?: integer=5) returns string, throws
Search results as a formatted text block.
num_results is clamped to 1..10.)desc",
            LuaCapability::WEB,
            "web.search: web access is disabled for this run",
        },
    };

} // namespace

const LuaModule& web_module()
{
    static constexpr LuaModule MODULE { true, "web",
        "HTTP fetching and search.", { }, BINDINGS };
    return MODULE;
}

} // namespace imza
