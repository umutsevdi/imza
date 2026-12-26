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

} // namespace imza
