#pragma once

#include <string_view>

#include "common/permission_request.h"
#include "permissions/filesystem.h"
#include "permissions/permission_store.h"

namespace imza {

struct WebEvaluation {
    PermissionDecision decision;
    WebRequest request;
    PermissionStore::Grants session_grants;
};

bool header_name_is_sensitive(std::string_view name);
bool http_method_is_mutating(std::string_view method);

WebEvaluation evaluate_web_request(
    WebRequest request, const PermissionContext& context);

} // namespace imza
