#pragma once

#include "common/permission_request.h"
#include "permissions/policy.h"

namespace imza {

using ShellEvaluation = GateEvaluation<ShellRequest>;

// The shell gate: turns a command into a verdict through the read-only
// catalogs and session grants from permissions/shell_analysis.h.
ShellEvaluation evaluate_shell_request(
    ShellRequest request, const PermissionContext& context);

} // namespace imza
