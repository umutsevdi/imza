#pragma once

#include "common/types.h"
#include "common/url.h"

#include <string>

namespace imza {

struct FetchedPage {
    std::string url;
    std::string body;
    long http_code = 0;
};

Status fetch_url(
    const std::string& url, FetchedPage& page, std::string& detail);

std::string html_to_text(const std::string& html);

} // namespace imza
