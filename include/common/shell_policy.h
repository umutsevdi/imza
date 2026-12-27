#pragma once

#include <string_view>

namespace imza {

// True when `program` is a shell file-deletion command rejected in favor of
// imza.fs.remove (refused both at runtime and in persistent allow grants).
bool shell_deletion_denied(std::string_view program);

// True when `program` is a shell HTTP client rejected in favor of
// imza.web.fetch (refused both at runtime and in persistent allow grants).
bool shell_http_denied(std::string_view program);

// True when `program` is a command launcher/interpreter unwrapped by
// analyze_shell; a persistent grant naming one would authorize arbitrary code.
bool shell_launcher_denied(std::string_view program);

} // namespace imza
