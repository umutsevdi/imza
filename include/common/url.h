#pragma once

#include <string>
#include <string_view>

#include "common/types.h"

namespace imza {

// Extracts the scheme before "://" (empty when absent).
std::string_view url_scheme(std::string_view url);

// Extracts scheme://authority (without path), or empty when no scheme exists.
std::string url_origin(std::string_view url);

// True when `url` is http(s) pointing strictly at a loopback host
// (`localhost`, `127.0.0.0/8`, or `[::1]`) with an optional valid port.
bool is_loopback_url(std::string_view url);

// True when `url` uses https or targets a loopback host over http(s).
bool is_https_or_loopback_url(std::string_view url);

// Validates a raw URL (http/https only) and upgrades http:// to https://.
Status normalize_web_url(const std::string& raw, std::string& out);

struct ParsedUrl {
    std::string scheme; // lowercase "http" or "https"
    std::string host;   // lowercase, brackets stripped for IPv6, no trailing '.'
    int port = 0;       // 0 if implicit, else 1..65535
    std::string path;   // starts with "/"
    std::string query;  // without leading '?'
    bool is_ipv6 = false;

    int effective_port() const
    {
        return port > 0 ? port : (scheme == "http" ? 80 : 443);
    }

    std::string host_formatted() const
    {
        return is_ipv6 ? ("[" + host + "]") : host;
    }

    std::string origin() const
    {
        std::string out = scheme + "://" + host_formatted();
        if (port > 0) {
            out += ":" + std::to_string(port);
        }
        return out;
    }

    std::string normalized() const
    {
        std::string out = origin() + (path.empty() ? "/" : path);
        if (!query.empty()) {
            out += "?" + query;
        }
        return out;
    }
};

// Strictly parses an http(s) URL, keeping http:// as written and rejecting
// userinfo (`@`), backslashes in authority, control chars, and invalid ports.
bool parse_http_url(std::string_view raw, ParsedUrl& out);

// True for `localhost`, `127.0.0.0/8`, `::1`, or `192.168.*`.
bool is_local_web_host(std::string_view host);

// Domain/origin pattern helpers (`*`, `example.com`, `*.docs.rs`,
// `localhost:3000`, `[::1]:8080`).
bool domain_pattern_valid(std::string_view raw, std::string& normalized);
bool domain_pattern_matches(std::string_view pattern, const ParsedUrl& url);
bool domain_pattern_covers(
    std::string_view stored, std::string_view requested);

} // namespace imza
