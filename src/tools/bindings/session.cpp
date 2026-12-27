#include "tools/bindings.h"

#include "providers/provider_store.h"
#include "workspace/environment.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

namespace imza {
namespace {

    constexpr std::size_t MAX_HITS      = 200;
    constexpr std::size_t PREVIEW_CHARS = 160;

    struct TranscriptText {
        std::size_t index;
        const char* kind;
        std::string text;
    };

    std::vector<TranscriptText> transcript_texts(
        const std::vector<ConversationItem>& items)
    {
        std::vector<TranscriptText> out;
        for (std::size_t index = 0; index < items.size(); ++index) {
            const ConversationItem& item = items[index];
            if (const auto* user = std::get_if<UserTurn>(&item)) {
                out.push_back({ index, "user", user->text });
                continue;
            }
            if (const auto* assistant = std::get_if<AssistantTurn>(&item)) {
                out.push_back({ index, "assistant", assistant->markdown });
                continue;
            }
            if (const auto* tool = std::get_if<ToolCall>(&item)) {
                out.push_back({ index, "tool args", tool->args });
                if (tool->result) {
                    out.push_back({ index, "tool result", tool->result->text });
                }
            }
        }
        return out;
    }

    std::string preview_around(const std::string& text, std::size_t at)
    {
        const std::size_t begin = at > 40 ? at - 40 : 0;
        std::string preview     = text.substr(begin, PREVIEW_CHARS);
        if (begin > 0) {
            preview.insert(0, "…");
        }
        if (begin + PREVIEW_CHARS < text.size()) {
            preview += "…";
        }
        return preview;
    }

    int binding_session_info(lua_State* L)
    {
        LuaRunContext* run = run_of(L);
        if (!run->host->session_info && run->host->session == nullptr) {
            return binding_error(L, "session.info: unavailable in this run");
        }
        LuaHost::SessionInfo info;
        if (run->host->session_info) {
            info = run->host->session_info();
        } else {
            if (run->host->environment != nullptr) {
                if (const auto ws = run->host->environment->workspace()) {
                    info.workspace = ws->working_directory.string();
                }
            }
            const Session::StatusView view = run->host->session->status_view();
            info.mode = view.mode == Session::Mode::BUILD ? "build" : "plan";
            info.title             = run->host->session->title();
            info.prompt_tokens     = view.totals.prompt;
            info.completion_tokens = view.totals.completion;
            info.total_tokens      = view.totals.total;
            info.cost              = view.total_cost;
            info.context_used      = view.last.prompt;
            if (run->host->providers != nullptr) {
                if (const auto sel = run->host->providers->active_selection()) {
                    info.context_limit = run->host->providers->context_limit_for(
                        sel->model, sel->connection_id);
                }
            }
        }
        lua_createtable(L, 0, 6);
        lua_pushliteral(L, "workspace");
        lua_pushlstring(L, info.workspace.data(), info.workspace.size());
        lua_settable(L, -3);
        lua_pushliteral(L, "mode");
        lua_pushlstring(L, info.mode.data(), info.mode.size());
        lua_settable(L, -3);
        lua_pushliteral(L, "title");
        lua_pushlstring(L, info.title.data(), info.title.size());
        lua_settable(L, -3);
        lua_pushliteral(L, "usage");
        lua_createtable(L, 0, 4);
        lua_pushliteral(L, "prompt");
        lua_pushinteger(L, static_cast<lua_Integer>(info.prompt_tokens));
        lua_settable(L, -3);
        lua_pushliteral(L, "completion");
        lua_pushinteger(L, static_cast<lua_Integer>(info.completion_tokens));
        lua_settable(L, -3);
        lua_pushliteral(L, "total");
        lua_pushinteger(L, static_cast<lua_Integer>(info.total_tokens));
        lua_settable(L, -3);
        lua_pushliteral(L, "cost");
        lua_pushnumber(L, info.cost);
        lua_settable(L, -3);
        lua_settable(L, -3);
        lua_pushliteral(L, "context");
        lua_createtable(L, 0, 2);
        lua_pushliteral(L, "used");
        lua_pushinteger(L, static_cast<lua_Integer>(info.context_used));
        lua_settable(L, -3);
        lua_pushliteral(L, "limit");
        lua_pushinteger(L, static_cast<lua_Integer>(info.context_limit));
        lua_settable(L, -3);
        lua_settable(L, -3);
        return 1;
    }

    int binding_session_search(lua_State* L)
    {
        LuaRunContext* run = run_of(L);
        if (!run->host->search_transcript && run->host->session == nullptr) {
            return binding_error(L, "session.search: unavailable in this run");
        }
        const char* pattern           = luaL_checkstring(L, 1);
        const std::size_t pattern_len = std::strlen(pattern);
        std::size_t limit             = MAX_HITS;
        bool reverse                  = false;
        if (lua_istable(L, 2)) {
            lua_getfield(L, 2, "limit");
            if (lua_isnumber(L, -1)) {
                const lua_Integer value = lua_tointeger(L, -1);
                if (value < 0) {
                    return binding_error(L, "search: limit must be >= 0");
                }
                limit = static_cast<std::size_t>(value);
            }
            lua_pop(L, 1);
            lua_getfield(L, 2, "reverse");
            reverse = lua_toboolean(L, -1) != 0;
            lua_pop(L, 1);
        }

        const std::vector<ConversationItem> items = run->host->search_transcript
            ? run->host->search_transcript()
            : *run->host->session->items();
        if (items.empty()) {
            lua_newtable(L);
            return 1;
        }
        std::vector<TranscriptText> texts = transcript_texts(items);
        if (reverse) {
            std::reverse(texts.begin(), texts.end());
        }

        lua_newtable(L);
        const std::size_t step = pattern_len > 0 ? pattern_len : 1;
        int hits               = 0;
        for (const TranscriptText& entry : texts) {
            std::size_t at = entry.text.find(pattern);
            while (at != std::string::npos) {
                if (static_cast<std::size_t>(hits) >= limit) {
                    lua_pushinteger(L, hits);
                    lua_setfield(L, -2, "truncated");
                    return 1;
                }
                lua_createtable(L, 0, 4);
                lua_pushliteral(L, "index");
                lua_pushinteger(L, static_cast<lua_Integer>(entry.index));
                lua_settable(L, -3);
                lua_pushliteral(L, "kind");
                lua_pushstring(L, entry.kind);
                lua_settable(L, -3);
                lua_pushliteral(L, "text");
                lua_pushstring(L, pattern);
                lua_settable(L, -3);
                lua_pushliteral(L, "preview");
                lua_pushstring(L, preview_around(entry.text, at).c_str());
                lua_settable(L, -3);
                lua_rawseti(L, -2, ++hits);
                at = entry.text.find(pattern, at + step);
            }
        }
        return 1;
    }

    constexpr LuaMethod BINDINGS[] = {
        { "info", binding_session_info,
            R"desc(() returns table, throws
Snapshot of the current conversation: `workspace` (root path), `mode`
('plan' | 'build'), `title`, `usage` {prompt, completion, total, cost},
and `context` {used, limit} in tokens. Lets long loops self-throttle
before the context runs out.)desc" },
        { "search", binding_session_search,
            R"desc((pattern: string, opts?: { limit?: integer=200,
reverse?: bool=false }) returns { index, kind, text, preview }[], throws
Searches the current conversation transcript for `pattern` (literal,
case-sensitive) across user messages, assistant replies, tool arguments
and tool results. `index` is the transcript position, `kind` names the
matched text's origin, `preview` shows the match in context. Set
`reverse` to search newest-first; `truncated` appears when hits were cut
at `limit`.)desc" },
    };

} // namespace

const LuaModule& session_module()
{
    static constexpr std::string_view types[] = {
        "SessionInfo = { workspace: string, mode: 'plan' | 'build', "
        "title: string, usage: { prompt: integer, completion: integer, "
        "total: integer, cost: number }, context: { used: integer, "
        "limit: integer } }",
    };
    static constexpr LuaModule MODULE { true, "session",
        R"desc(The session's own state: usage/context snapshot and transcript
search. Autoloaded.)desc",
        types, BINDINGS };
    return MODULE;
}

} // namespace imza
