#include "common/url.h"

#include "common/util.h"

#include <algorithm>
#include <cctype>
#include <charconv>

namespace imza {
namespace {

    bool parse_port(std::string_view text, int& out)
    {
        unsigned v = 0;
        const auto [ptr, ec]
            = std::from_chars(text.data(), text.data() + text.size(), v);
        if (text.empty() || text.size() > 5 || ec != std::errc { }
            || ptr != text.data() + text.size() || v < 1 || v > 65535) {
            return false;
        }
        out = static_cast<int>(v);
        return true;
    }

    bool has_ctl_or_space(std::string_view s)
    {
        return std::ranges::any_of(s, [](char c) {
            const auto u = static_cast<unsigned char>(c);
            return u <= 0x20 || u == 0x7F;
        });
    }

    bool valid_host_chars(std::string_view host, bool ipv6)
    {
        if (host.empty()) {
            return false;
        }
        if (ipv6) {
            return std::ranges::all_of(host, [](char c) {
                return std::isxdigit(static_cast<unsigned char>(c)) || c == ':'
                    || c == '.';
            });
        }
        return host.front() != '.' && !host.contains("..")
            && std::ranges::all_of(host, [](char c) {
                   return std::isalnum(static_cast<unsigned char>(c))
                       || c == '-' || c == '.' || c == '_';
               });
    }

    bool split_authority(std::string_view authority, std::string& host,
        int& port, bool& is_ipv6, bool allow_bare_ipv6 = false)
    {
        port    = 0;
        is_ipv6 = false;
        if (authority.empty()
            || authority.find_first_of("@\\") != std::string_view::npos) {
            return false;
        }
        if (authority.front() == '[') {
            const auto close = authority.find(']');
            if (close == std::string_view::npos) {
                return false;
            }
            const auto rest = authority.substr(close + 1);
            if (!rest.empty()
                && (rest.front() != ':' || !parse_port(rest.substr(1), port))) {
                return false;
            }
            host    = to_lower(authority.substr(1, close - 1));
            is_ipv6 = true;
            return valid_host_chars(host, true);
        }
        std::string_view hp = authority;
        if (const auto colon = authority.find(':');
            colon != std::string_view::npos) {
            if (authority.find(':', colon + 1) != std::string_view::npos) {
                if (!allow_bare_ipv6) {
                    return false;
                }
                host    = to_lower(authority);
                is_ipv6 = true;
                return valid_host_chars(host, true);
            }
            if (!parse_port(authority.substr(colon + 1), port)) {
                return false;
            }
            hp = authority.substr(0, colon);
        }
        while (!hp.empty() && hp.back() == '.') {
            hp.remove_suffix(1);
        }
        host = to_lower(hp);
        return valid_host_chars(host, false);
    }

    bool is_ipv4_prefix(std::string_view host, unsigned first, int second = -1)
    {
        int octets = 0;
        for (std::size_t pos = 0; pos <= host.size(); ++octets) {
            const auto dot  = host.find('.', pos);
            const auto part = dot == std::string_view::npos
                ? host.substr(pos)
                : host.substr(pos, dot - pos);
            unsigned v = 0;
            const auto [ptr, ec]
                = std::from_chars(part.data(), part.data() + part.size(), v);
            if (part.empty() || part.size() > 3 || ec != std::errc { }
                || ptr != part.data() + part.size() || v > 255
                || (octets == 0 && v != first)
                || (octets == 1 && second >= 0
                    && v != static_cast<unsigned>(second))) {
                return false;
            }
            if (dot == std::string_view::npos) {
                return octets == 3;
            }
            pos = dot + 1;
        }
        return false;
    }

    bool is_loopback_host(std::string_view host)
    {
        return iequal(host, "localhost") || host == "::1"
            || is_ipv4_prefix(host, 127);
    }

    struct ParsedPattern {
        bool wildcard_all = false;
        bool wildcard_sub = false;
        std::string host;
        int port     = 0;
        bool is_ipv6 = false;
    };

    bool parse_pattern(std::string_view raw, ParsedPattern& out)
    {
        out                   = { };
        std::string_view text = trim(raw);
        if (text.empty() || has_ctl_or_space(text)) {
            return false;
        }
        if (const auto sep = text.find("://"); sep != std::string_view::npos) {
            const auto s = text.substr(0, sep);
            if (!iequal(s, "http") && !iequal(s, "https")) {
                return false;
            }
            text = text.substr(sep + 3);
            if (!text.empty() && text.back() == '/') {
                text.remove_suffix(1);
            }
        }
        if (text.empty()
            || text.find_first_of("/?#@\\") != std::string_view::npos) {
            return false;
        }
        if (text == "*") {
            out.wildcard_all = true;
            return true;
        }
        if (text.starts_with("*.")) {
            out.wildcard_sub = true;
            text.remove_prefix(2);
        }
        if (text.contains('*')) {
            return false;
        }
        return split_authority(text, out.host, out.port, out.is_ipv6, true)
            && !(out.wildcard_sub && out.is_ipv6);
    }

} // namespace

std::string_view url_scheme(std::string_view url)
{
    const auto sep = url.find("://");
    return sep == std::string_view::npos ? std::string_view { }
                                         : url.substr(0, sep);
}

std::string url_origin(std::string_view url)
{
    const auto sep = url.find("://");
    if (sep == std::string_view::npos) {
        return { };
    }
    const auto slash = url.find('/', sep + 3);
    return std::string(slash == std::string_view::npos ? url
                                                       : url.substr(0, slash));
}

bool is_loopback_url(std::string_view url)
{
    ParsedUrl parsed;
    return parse_http_url(url, parsed) && is_loopback_host(parsed.host);
}

bool is_https_or_loopback_url(std::string_view url)
{
    return url_scheme(url) == "https" || is_loopback_url(url);
}

bool is_local_web_host(std::string_view host)
{
    return is_loopback_host(host) || is_ipv4_prefix(host, 192, 168);
}

Status normalize_web_url(const std::string& raw, std::string& out)
{
    const std::string url(trim(raw));
    const std::string low
        = to_lower(url.size() >= 8 ? url.substr(0, 8) : url);
    if (low.starts_with("https://")) {
        out = url;
    } else if (low.starts_with("http://")) {
        out = "https://" + url.substr(7);
    } else {
        return Status::INVALID_URL;
    }
    return Status::OK;
}

bool parse_http_url(std::string_view raw, ParsedUrl& out)
{
    out                        = { };
    const std::string_view url = trim(raw);
    const auto sep             = url.find("://");
    if (url.empty() || has_ctl_or_space(url) || sep == std::string_view::npos) {
        return false;
    }
    out.scheme = to_lower(url.substr(0, sep));
    if (out.scheme != "http" && out.scheme != "https") {
        return false;
    }
    std::string_view rest = url.substr(sep + 3);
    if (const auto hash = rest.find('#'); hash != std::string_view::npos) {
        rest = rest.substr(0, hash);
    }
    const auto end       = rest.find_first_of("/?");
    const auto authority = rest.substr(0, end);
    const auto tail
        = end == std::string_view::npos ? std::string_view { } : rest.substr(end);
    if (!split_authority(authority, out.host, out.port, out.is_ipv6)) {
        return false;
    }
    const auto q = tail.find('?');
    out.path     = std::string(tail.substr(0, q));
    if (out.path.empty()) {
        out.path = "/";
    }
    if (q != std::string_view::npos) {
        out.query = std::string(tail.substr(q + 1));
    }
    return true;
}

bool domain_pattern_valid(std::string_view raw, std::string& normalized)
{
    ParsedPattern p;
    if (!parse_pattern(raw, p)) {
        return false;
    }
    if (p.wildcard_all) {
        normalized = "*";
        return true;
    }
    normalized = (p.wildcard_sub ? "*." : "")
        + (p.is_ipv6 ? ("[" + p.host + "]") : p.host)
        + (p.port > 0 ? (":" + std::to_string(p.port)) : "");
    return true;
}

bool domain_pattern_matches(std::string_view pattern, const ParsedUrl& url)
{
    ParsedPattern p;
    if (!parse_pattern(pattern, p)) {
        return false;
    }
    if (p.wildcard_all) {
        return true;
    }
    if (p.port > 0 && url.effective_port() != p.port) {
        return false;
    }
    const std::string host = to_lower(url.host);
    return p.wildcard_sub
        ? (host.size() > p.host.size() + 1 && host.ends_with("." + p.host))
        : (host == p.host);
}

bool domain_pattern_covers(
    std::string_view stored_raw, std::string_view requested_raw)
{
    ParsedPattern s, r;
    if (!parse_pattern(stored_raw, s) || !parse_pattern(requested_raw, r)) {
        return false;
    }
    if (s.wildcard_all) {
        return true;
    }
    if (r.wildcard_all || (s.port > 0 && s.port != r.port)) {
        return false;
    }
    if (s.wildcard_sub) {
        return (r.wildcard_sub && r.host == s.host)
            || (r.host.size() > s.host.size() + 1
                && r.host.ends_with("." + s.host));
    }
    return !r.wildcard_sub && s.host == r.host;
}

} // namespace imza
