#include "common/url.h"

#include "common/util.h"

#include <charconv>

namespace imza {

namespace {

    bool valid_port(std::string_view port)
    {
        if (port.empty() || port.size() > 5) {
            return false;
        }
        unsigned value = 0;
        const auto [ptr, ec]
            = std::from_chars(port.data(), port.data() + port.size(), value);
        return ec == std::errc { } && ptr == port.data() + port.size()
            && value >= 1 && value <= 65535;
    }

    bool is_ipv4_loopback(std::string_view host)
    {
        int octets      = 0;
        std::size_t pos = 0;
        while (pos <= host.size()) {
            const std::size_t dot       = host.find('.', pos);
            const std::string_view part = dot == std::string_view::npos
                ? host.substr(pos)
                : host.substr(pos, dot - pos);
            if (part.empty() || part.size() > 3) {
                return false;
            }
            unsigned value = 0;
            const auto [ptr, ec] = std::from_chars(
                part.data(), part.data() + part.size(), value);
            if (ec != std::errc { } || ptr != part.data() + part.size()
                || value > 255) {
                return false;
            }
            if (octets == 0 && value != 127) {
                return false;
            }
            ++octets;
            if (dot == std::string_view::npos) {
                break;
            }
            pos = dot + 1;
        }
        return octets == 4;
    }

} // namespace

std::string_view url_scheme(std::string_view url)
{
    const auto separator = url.find("://");
    return separator == std::string_view::npos ? std::string_view { }
                                               : url.substr(0, separator);
}

std::string url_origin(std::string_view url)
{
    const auto separator = url.find("://");
    if (separator == std::string_view::npos) {
        return { };
    }
    const auto path_start = url.find('/', separator + 3);
    return path_start == std::string_view::npos
        ? std::string(url)
        : std::string(url.substr(0, path_start));
}

bool is_loopback_url(std::string_view url)
{
    const std::string_view scheme = url_scheme(url);
    if (!iequal(scheme, "http") && !iequal(scheme, "https")) {
        return false;
    }
    const std::string origin = url_origin(url);
    if (origin.empty()) {
        return false;
    }
    const auto separator = origin.find("://");
    std::string_view authority
        = std::string_view(origin).substr(separator + 3);
    if (const auto cut = authority.find_first_of("?#");
        cut != std::string_view::npos) {
        authority = authority.substr(0, cut);
    }
    if (authority.empty() || authority.find('@') != std::string_view::npos) {
        return false;
    }
    if (authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string_view::npos) {
            return false;
        }
        const std::string_view host = authority.substr(0, close + 1);
        const std::string_view rest = authority.substr(close + 1);
        if (!rest.empty()
            && (rest.front() != ':' || !valid_port(rest.substr(1)))) {
            return false;
        }
        return host == "[::1]";
    }
    std::string_view host = authority;
    if (const auto colon = authority.find(':');
        colon != std::string_view::npos) {
        if (!valid_port(authority.substr(colon + 1))) {
            return false;
        }
        host = authority.substr(0, colon);
    }
    return iequal(host, "localhost") || is_ipv4_loopback(host);
}

bool is_https_or_loopback_url(std::string_view url)
{
    return url_scheme(url) == "https" || is_loopback_url(url);
}

Status normalize_web_url(const std::string& raw, std::string& out)
{
    const std::string url(trim(raw));
    const std::string scheme
        = to_lower(url.size() >= 8 ? url.substr(0, 8) : url);
    if (scheme.starts_with("https://")) {
        out = url;
    } else if (scheme.starts_with("http://")) {
        out = "https://" + url.substr(7);
    } else {
        return Status::INVALID_URL;
    }
    return Status::OK;
}

} // namespace imza
