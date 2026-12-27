#pragma once

#include "common/url.h"

#include <string>
#include <string_view>

namespace imza {

std::string html_to_text(const std::string& html);

const std::string& web_default_user_agent();
bool is_executable_or_script_extension(std::string_view filename);
std::string derive_artifact_filename(const ParsedUrl& url);

} // namespace imza
