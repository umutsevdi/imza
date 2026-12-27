#pragma once

#include <filesystem>
#include <optional>
#include <string_view>

#include "common/permission_request.h"
#include "permissions/policy.h"

namespace imza {

using FilesystemEvaluation = GateEvaluation<FilesystemRequest>;

// True when `path` touches secret-bearing material: a `.git` component
// anywhere, or a filename matching the credential pattern set (.env files,
// key material, credential stores). Matched case-insensitively on the
// filename only; directory names other than `.git` do not trigger.
bool path_is_sensitive(const std::filesystem::path& path);

// Conservative text scan for shell commands: true when any token in
// `command` could name a sensitive path. Tokens split on whitespace and
// separators with quotes as boundaries; assignment and `--opt=value`
// tokens are checked past their `=`. Over-matching is acceptable — a
// false positive only costs an approval, never a silent allow.
bool command_touches_sensitive(std::string_view command);

FilesystemEvaluation evaluate_filesystem_request(
    FilesystemRequest request, const PermissionContext& context);
std::optional<ExternalGrant> filesystem_session_grant(
    const FilesystemRequest& request);
const std::filesystem::path& filesystem_target(
    const FilesystemRequest& request);
std::string_view filesystem_request_name(const FilesystemRequest& request);

} // namespace imza
