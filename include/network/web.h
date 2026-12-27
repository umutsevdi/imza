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

const std::string& web_default_user_agent();
bool is_executable_or_script_extension(std::string_view filename);
std::string derive_artifact_filename(const ParsedUrl& url);

} // namespace imza
