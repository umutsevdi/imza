#include "tools/bindings.h"

#include "common/url.h"
#include "common/util.h"
#include "network/network.h"
#include "network/web.h"
#include "permissions/web.h"
#include "tools/web.h"
#include "workspace/environment.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

namespace imza {
namespace {

    constexpr long DEFAULT_TIMEOUT            = 30;
    constexpr long MAX_TIMEOUT                = 120;
    constexpr long MAX_REDIRECTS              = 5;
    constexpr std::size_t MAX_BODY_BYTES      = 5 * 1024 * 1024;
    constexpr std::size_t SOFT_DOWNLOAD_BYTES = 50 * 1024 * 1024;
    constexpr std::size_t BODY_PREVIEW_CAP    = 512;

    std::atomic<std::uint64_t> temp_counter { 1 };

    bool read_string_array(lua_State* L, int idx, std::vector<std::string>& out,
        std::string& error)
    {
        for (std::size_t i = 1, n = lua_rawlen(L, idx); i <= n; ++i) {
            lua_rawgeti(L, idx, static_cast<lua_Integer>(i));
            if (lua_type(L, -1) != LUA_TSTRING) {
                lua_pop(L, 1);
                error = "array entries must be strings";
                return false;
            }
            out.emplace_back(lua_tostring(L, -1));
            lua_pop(L, 1);
        }
        return true;
    }

    std::optional<std::string> field_str(lua_State* L, int t, const char* k)
    {
        lua_getfield(L, t, k);
        std::optional<std::string> out;
        if (!lua_isnil(L, -1)) {
            std::size_t n = 0;
            const char* s = luaL_checklstring(L, -1, &n);
            out.emplace(s, n);
        }
        lua_pop(L, 1);
        return out;
    }

    std::optional<bool> field_bool(lua_State* L, int t, const char* k)
    {
        lua_getfield(L, t, k);
        std::optional<bool> out;
        if (!lua_isnil(L, -1)) {
            out = lua_toboolean(L, -1) != 0;
        }
        lua_pop(L, 1);
        return out;
    }

    std::optional<double> field_num(lua_State* L, int t, const char* k)
    {
        lua_getfield(L, t, k);
        std::optional<double> out;
        if (!lua_isnil(L, -1)) {
            out = luaL_checknumber(L, -1);
        }
        lua_pop(L, 1);
        return out;
    }

    bool field_strings(lua_State* L, int t, const char* k,
        std::vector<std::string>& out, std::string& err)
    {
        lua_getfield(L, t, k);
        bool ok = true;
        if (!lua_isnil(L, -1)) {
            luaL_checktype(L, -1, LUA_TTABLE);
            ok = read_string_array(L, lua_gettop(L), out, err);
        }
        lua_pop(L, 1);
        return ok;
    }

    std::string_view header_name(std::string_view line)
    {
        const auto c = line.find(':');
        return c == std::string_view::npos ? std::string_view { }
                                           : trim(line.substr(0, c));
    }

    std::filesystem::path next_artifact_path(
        const std::filesystem::path& dir, const std::string& name)
    {
        std::error_code ec;
        if (!std::filesystem::exists(dir / name, ec)) {
            return dir / name;
        }
        const std::filesystem::path p(name);
        for (int n = 2; n < 10000; ++n) {
            auto c = dir / (p.stem().string() + "-" + std::to_string(n)
                               + p.extension().string());
            if (!std::filesystem::exists(c, ec)) {
                return c;
            }
        }
        return dir
            / (p.stem().string() + "-"
                + std::to_string(temp_counter.fetch_add(1))
                + p.extension().string());
    }

    std::string format_size_hint(const std::vector<std::string>& headers)
    {
        const auto cl = find_http_header(headers, "content-length");
        std::uint64_t bytes = 0;
        if (!cl
            || std::from_chars(cl->data(), cl->data() + cl->size(), bytes).ec
                != std::errc { }) {
            return "unknown size";
        }
        return bytes >= (1ULL << 30)
            ? std::to_string(bytes >> 30) + " GB"
            : std::to_string(std::max<std::uint64_t>(1, bytes >> 20)) + " MB";
    }

    int binding_web_fetch(lua_State* L)
    {
        const std::string raw_url = luaL_checkstring(L, 1);
        std::string method        = "GET";
        std::vector<std::string> headers;
        std::string body;
        long timeout          = DEFAULT_TIMEOUT;
        bool follow_redirects = true;
        bool download         = false;
        bool to_text          = false;

        if (!lua_isnoneornil(L, 2)) {
            luaL_checktype(L, 2, LUA_TTABLE);
            if (auto m = field_str(L, 2, "method")) {
                method = std::move(*m);
            }
            std::string err;
            if (!field_strings(L, 2, "headers", headers, err)) {
                return binding_error(L, "web.fetch: headers: " + err);
            }
            if (auto b = field_str(L, 2, "body")) {
                body = std::move(*b);
            }
            if (auto t = field_num(L, 2, "timeout")) {
                timeout = std::clamp<long>(static_cast<long>(*t), 1, MAX_TIMEOUT);
            }
            follow_redirects = field_bool(L, 2, "follow_redirects").value_or(true);
            download         = field_bool(L, 2, "download").value_or(false);
            to_text          = field_bool(L, 2, "to_text").value_or(false);
        }

        if (download && to_text) {
            return binding_error(
                L, "web.fetch: 'download' and 'to_text' are mutually exclusive");
        }
        for (const std::string& h : headers) {
            if (header_name(h).empty()
                || h.find_first_of("\r\n") != std::string::npos) {
                return binding_error(L, "web.fetch: invalid HTTP header '" + h + "'");
            }
        }

        ParsedUrl parsed;
        if (!parse_http_url(raw_url, parsed)) {
            record_call(L, "web.fetch", raw_url, false);
            return binding_error(L,
                "web.fetch: only valid http(s) URLs without userinfo are "
                "allowed: " + raw_url,
                true);
        }

        LuaRunContext* run = run_of(L);
        std::filesystem::path artifacts_dir;
        if (download) {
            if (run->host->artifacts_directory) {
                artifacts_dir = run->host->artifacts_directory();
            } else if (run->host->environment != nullptr) {
                if (const auto sys = run->host->environment->system()) {
                    artifacts_dir = sys->artifacts_directory;
                }
            }
            std::error_code ec;
            if (artifacts_dir.empty()) {
                artifacts_dir
                    = std::filesystem::temp_directory_path(ec) / "imza" / "artifacts";
            }
            std::filesystem::create_directories(artifacts_dir, ec);
        }

        std::filesystem::path tmp_path;
        const auto cleanup_tmp = [&] {
            if (!tmp_path.empty()) {
                std::error_code ec;
                std::filesystem::remove(tmp_path, ec);
                tmp_path.clear();
            }
        };

        std::string current_url = parsed.normalized();
        HttpFetchResponse resp;

        const auto is_interrupted = [host = run->host]() -> bool {
            if (host->interrupted) {
                return host->interrupted();
            }
            return host->session != nullptr
                && host->session->interrupt_requested();
        };

        const auto run_transfer
            = [&](std::size_t cap, long tsecs, std::string& err) -> Status {
            HttpFetchOptions opts { method, headers, body, tsecs, cap, download,
                is_interrupted };
            if (std::ranges::none_of(headers, [](const std::string& h) {
                    return iequal(header_name(h), "user-agent");
                })) {
                opts.headers.push_back(web_default_user_agent());
            }
            if (!download) {
                ScopedDeadlineCredit credit(*run);
                return http_fetch(current_url, opts, resp, { }, &err);
            }
            cleanup_tmp();
            tmp_path = artifacts_dir
                / (".tmp-" + std::to_string(temp_counter.fetch_add(1)));
            std::ofstream file(tmp_path, std::ios::binary | std::ios::trunc);
            if (!file.is_open()) {
                err = "failed to create temporary artifact file";
                return Status::API_ERROR;
            }
            ScopedDeadlineCredit credit(*run);
            const Status st = http_fetch(
                current_url, opts, resp,
                [&](const char* data, std::size_t n) {
                    file.write(data, static_cast<std::streamsize>(n));
                    return file.good();
                },
                &err);
            file.close();
            if (st != Status::OK) {
                cleanup_tmp();
            }
            return st;
        };

        const long max_hops = follow_redirects ? MAX_REDIRECTS : 0;
        for (long hop = 0; hop <= max_hops; ++hop) {
            WebRequest req;
            req.method   = method;
            req.url      = current_url;
            req.download = download;
            for (const std::string& h : headers) {
                const auto name = header_name(h);
                req.has_sensitive_headers |= header_name_is_sensitive(name);
                req.header_names.emplace_back(name);
            }
            if (!body.empty()) {
                req.body_preview = truncate_utf8(body, BODY_PREVIEW_CAP);
            }
            if (download) {
                req.filename = derive_artifact_filename(parsed);
            }

            const GateOutcome gate = authorize_web(L, req);
            if (!gate) {
                cleanup_tmp();
                return binding_error(L, gate.denial, true);
            }
            current_url = gate.web->url;
            method      = gate.web->method;

            std::string err;
            Status st = run_transfer(
                download ? SOFT_DOWNLOAD_BYTES : MAX_BODY_BYTES, timeout, err);

            if (download && st == Status::TRUNCATED) {
                const bool unrestricted = !run->host->permission_context
                    || run->host->permission_context().web_access
                        == WebAccessMode::NO_PROTECTION;
                if (!unrestricted) {
                    PermissionPrompt prompt { "web.fetch",
                        "Download large file to artifacts",
                        "downloading '" + gate.web->filename + "' ("
                            + format_size_hint(resp.headers)
                            + ") exceeds the 50 MB automatic limit",
                        current_url, false, "", *gate.web };
                    std::string denial;
                    if (!resolve_ask(*run, "web.fetch", current_url, { },
                            std::move(prompt), [] { return true; }, denial)) {
                        return binding_error(L, denial, true);
                    }
                }
                err.clear();
                st = run_transfer(
                    0, std::max<long>(timeout, MAX_TASK_SECONDS), err);
            }

            if (st != Status::OK) {
                cleanup_tmp();
                record_call(L, "web.fetch", current_url, false);
                return binding_error(L,
                    "web.fetch: "
                        + (st == Status::CANCELLED
                                ? std::string("interrupted")
                                : (err.empty() ? "request failed" : err))
                        + ": " + current_url,
                    true);
            }

            const bool redir = resp.status_code == 301
                || resp.status_code == 302 || resp.status_code == 303
                || resp.status_code == 307 || resp.status_code == 308;
            if (redir && hop < max_hops) {
                if (const auto loc = find_http_header(resp.headers, "location");
                    loc && !loc->empty()) {
                    cleanup_tmp();
                    std::string next_raw;
                    ParsedUrl next_parsed;
                    if (!resolve_redirect_url(current_url, *loc, next_raw)
                        || !parse_http_url(next_raw, next_parsed)) {
                        record_call(L, "web.fetch", current_url, false);
                        return binding_error(L,
                            "web.fetch: blocked redirect to unsupported URL: "
                                + *loc,
                            true);
                    }
                    if (next_parsed.origin() != parsed.origin()) {
                        std::erase_if(headers, [](const std::string& h) {
                            return header_name_is_sensitive(header_name(h));
                        });
                    }
                    if ((resp.status_code == 301 || resp.status_code == 302
                            || resp.status_code == 303)
                        && method != "GET" && method != "HEAD") {
                        method = "GET";
                        body.clear();
                    }
                    parsed      = std::move(next_parsed);
                    current_url = parsed.normalized();
                    continue;
                }
            }
            break;
        }

        const bool ok = http_ok(resp.status_code);
        std::string download_path;
        if (download) {
            if (ok) {
                const auto dest = next_artifact_path(
                    artifacts_dir, derive_artifact_filename(parsed));
                std::error_code ec;
#if !defined(_WIN32)
                std::filesystem::permissions(tmp_path,
                    std::filesystem::perms::owner_read
                        | std::filesystem::perms::owner_write,
                    std::filesystem::perm_options::replace, ec);
#endif
                std::filesystem::rename(tmp_path, dest, ec);
                if (ec) {
                    cleanup_tmp();
                    record_call(L, "web.fetch", current_url, false);
                    return binding_error(L,
                        "web.fetch: failed to save artifact: " + ec.message(),
                        true);
                }
                tmp_path.clear();
                download_path = dest.string();
            } else {
                cleanup_tmp();
            }
        }

        record_call(L, "web.fetch", method + " " + current_url, true);

        lua_createtable(L, 0, 6);
        lua_pushinteger(L, resp.status_code);
        lua_setfield(L, -2, "status");
        lua_pushboolean(L, ok ? 1 : 0);
        lua_setfield(L, -2, "ok");
        lua_pushlstring(L, current_url.data(), current_url.size());
        lua_setfield(L, -2, "url");
        lua_createtable(L, static_cast<int>(resp.headers.size()), 0);
        for (std::size_t i = 0; i < resp.headers.size(); ++i) {
            lua_pushlstring(L, resp.headers[i].data(), resp.headers[i].size());
            lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
        }
        lua_setfield(L, -2, "headers");

        if (download) {
            if (!download_path.empty()) {
                lua_pushlstring(L, download_path.data(), download_path.size());
                lua_setfield(L, -2, "download_path");
            }
        } else {
            std::string out_body
                = to_text ? html_to_text(resp.body) : std::move(resp.body);
            bool truncated = resp.truncated;
            if (to_text && out_body.size() > MAX_TOOL_TEXT) {
                out_body = truncate_with_count(std::move(out_body), MAX_TOOL_TEXT);
                truncated = true;
            }
            lua_pushlstring(L, out_body.data(), out_body.size());
            lua_setfield(L, -2, "body");
            lua_pushboolean(L, truncated ? 1 : 0);
            lua_setfield(L, -2, "truncated");
        }
        return 1;
    }

    int binding_web_search(lua_State* L)
    {
        const std::string query = luaL_checkstring(L, 1);
        WebSearchOptions opts;
        if (!lua_isnoneornil(L, 2)) {
            if (lua_istable(L, 2)) {
                if (auto n = field_num(L, 2, "num_results")) {
                    opts.num_results = std::clamp<int>(static_cast<int>(*n), 1, 10);
                }
                if (auto c = field_str(L, 2, "category")) {
                    opts.category = std::move(*c);
                }
                std::string err;
                if (!field_strings(L, 2, "include_domains", opts.include_domains, err)
                    || !field_strings(
                        L, 2, "exclude_domains", opts.exclude_domains, err)) {
                    return binding_error(L, "web.search: " + err);
                }
            } else {
                opts.num_results = std::clamp<int>(
                    static_cast<int>(luaL_checkinteger(L, 2)), 1, 10);
            }
        }

        std::string text;
        Status st = Status::OK;
        {
            ScopedDeadlineCredit credit(*run_of(L));
            st = web_search(query, opts, text);
        }
        if (st != Status::OK) {
            record_call(L, "web.search", query, false);
            return binding_error(L,
                std::string("web.search: ")
                    + (st == Status::NETWORK_ERROR ? "request failed"
                                                   : "search request rejected")
                    + " for '" + query + "'",
                true);
        }
        record_call(L, "web.search", query, true);
        if (trim(text).empty()) {
            lua_pushliteral(L, "No search results found. Try a different query.");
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
            R"desc((url: string, opts?: WebFetchOpts) returns WebFetchResult, throws
Performs an HTTP(S) request through Imza's web permission gate.
Defaults to GET; supports method, headers (`"Name: value"` list), body,
timeout (1..120s), follow_redirects (default true), to_text (converts HTML to
plain text), and download (saves into `TEMPDIR/imza/artifacts/<filename>` from
the URL, replacing `body` with `download_path`; >50 MB or executable downloads
require approval). `download` and `to_text` are mutually exclusive.)desc",
            LuaCapability::WEB,
            "web.fetch: web access is disabled for this run",
        },
        {
            "search",
            binding_web_search,
            R"desc((query: string, opts?: integer | WebSearchOpts) returns string, throws
Search results as a formatted text block. `opts` may be a result count (1..10,
default 5) or a table with `num_results`, `include_domains`, `exclude_domains`,
and `category`.)desc",
            LuaCapability::WEB,
            "web.search: web access is disabled for this run",
        },
    };

} // namespace

const LuaModule& web_module()
{
    static constexpr std::string_view types[] = {
        "WebFetchOpts = { method?: string, headers?: string[], body?: string, "
        "timeout?: number, follow_redirects?: bool, download?: bool, "
        "to_text?: bool }",
        "WebFetchResult = { status: integer, ok: bool, url: string, "
        "headers: string[], body?: string, truncated?: bool, "
        "download_path?: string }",
        "WebSearchOpts = { num_results?: integer, include_domains?: string[], "
        "exclude_domains?: string[], category?: string }",
    };
    static constexpr LuaModule MODULE { true, "web",
        "HTTP fetching, artifact downloads, and web search.", types, BINDINGS };
    return MODULE;
}

} // namespace imza
