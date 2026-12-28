#include "permissions/web_gate.h"

#include "common/url.h"
#include "common/util.h"
#include "network/web.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <string>
#include <utility>

namespace imza {
namespace {

    std::string to_upper_ascii(std::string_view s)
    {
        std::string out(s);
        for (char& c : out) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        return out;
    }

    bool grants_cover_url(const PermissionStore::Snapshot& grants,
        const ParsedUrl& url, WebGrant::Access needed)
    {
        return grants
            && std::ranges::any_of(*grants, [&](const PermissionGrant& g) {
                   const auto* web = std::get_if<WebGrant>(&g);
                   return web != nullptr
                       && (needed == WebGrant::Access::READ
                           || web->access == WebGrant::Access::READ_WRITE)
                       && domain_pattern_matches(web->pattern, url);
               });
    }

    WebEvaluation reject(WebRequest req, std::string reason)
    {
        return { { PermissionDecision::Kind::REJECT, std::move(reason) },
            std::move(req), { } };
    }

    WebEvaluation ask(WebRequest req, std::string reason,
        PermissionStore::Grants grants = { })
    {
        return { { PermissionDecision::Kind::ASK, std::move(reason) },
            std::move(req), std::move(grants) };
    }

} // namespace

bool header_name_is_sensitive(std::string_view name)
{
    static constexpr std::array<std::string_view, 9> sensitive {
        "authorization", "proxy-authorization", "cookie", "x-api-key",
        "api-key", "x-auth-token", "x-csrf-token", "x-xsrf-token",
        "x-amz-security-token",
    };
    return std::ranges::any_of(
        sensitive, [&](std::string_view s) { return iequal(name, s); });
}

bool http_method_is_mutating(std::string_view method)
{
    const std::string m = to_upper_ascii(method);
    return m != "GET" && m != "HEAD" && m != "OPTIONS";
}

WebEvaluation evaluate_web_request(
    WebRequest request, const PermissionContext& context)
{
    if (context.web_access == WebAccessMode::OFF) {
        return reject(std::move(request), "web access is disabled for this run");
    }

    request.method = to_upper_ascii(
        request.method.empty() ? std::string_view("GET")
                               : std::string_view(request.method));
    static constexpr std::array<std::string_view, 7> methods { "GET", "HEAD",
        "OPTIONS", "POST", "PUT", "PATCH", "DELETE" };
    if (!std::ranges::contains(methods, request.method)) {
        const std::string m = request.method;
        return reject(std::move(request), "unsupported HTTP method '" + m + "'");
    }

    ParsedUrl parsed;
    if (!parse_http_url(request.url, parsed)) {
        return reject(std::move(request),
            "only valid http(s) URLs without userinfo are allowed");
    }
    request.url  = parsed.normalized();
    request.host = parsed.host_formatted();
    request.port = parsed.effective_port();

    if (std::ranges::any_of(context.denied_domains, [&](const std::string& p) {
            return domain_pattern_matches(p, parsed);
        })) {
        const std::string host = request.host;
        return reject(std::move(request),
            "access to '" + host + "' is denied by configuration");
    }

    const bool mutating = http_method_is_mutating(request.method);
    if (context.mode == SessionMode::PLAN && mutating) {
        const std::string m = request.method;
        return reject(std::move(request),
            "mutating HTTP requests (" + m + ") are unavailable in Plan mode");
    }

    if (context.web_access == WebAccessMode::NO_PROTECTION) {
        return { { PermissionDecision::Kind::ACCEPT, "" }, std::move(request),
            { } };
    }
    if (!context.grants) {
        return reject(std::move(request), "permission grants are unavailable");
    }
    if (request.has_sensitive_headers) {
        return ask(std::move(request),
            "request carries sensitive headers; approval is required for each "
            "execution");
    }

    const bool local        = is_local_web_host(parsed.host);
    const std::string scope = local
        ? (request.host + ":" + std::to_string(request.port))
        : request.host;

    if (mutating) {
        if (!grants_cover_url(
                context.grants, parsed, WebGrant::Access::READ_WRITE)) {
            const std::string m = request.method;
            return ask(std::move(request),
                m + " request to " + scope + " requires approval",
                { PermissionGrant {
                    WebGrant { scope, WebGrant::Access::READ_WRITE } } });
        }
    } else if (!local || context.web_access == WebAccessMode::STRICT_MODE) {
        if (!grants_cover_url(context.grants, parsed, WebGrant::Access::READ)) {
            return ask(std::move(request),
                "web access to " + scope + " requires approval",
                { PermissionGrant {
                    WebGrant { scope, WebGrant::Access::READ } } });
        }
    }

    if (request.download && !request.filename.empty()
        && is_executable_or_script_extension(request.filename)) {
        const std::string fn = request.filename;
        return ask(std::move(request),
            "downloading executable or script file '" + fn
                + "' requires approval");
    }
    return { { PermissionDecision::Kind::ACCEPT, "" }, std::move(request),
        { } };
}

} // namespace imza
