#pragma once

#include <filesystem>
#include <optional>
#include <string>

#include "app/flows.h"

namespace imza {

struct OneShotResult {
    enum class Kind {
        SUCCESS,
        BLOCKED_PERMISSION,
        INTERRUPTED,
        PROVIDER_FAILURE,
        TOOL_FAILURE
    };
    Kind kind = Kind::SUCCESS;
    std::string output;
    std::string error;
    std::optional<std::filesystem::path> session_file;
};

OneShotResult run_one_shot(
    ApplicationState& state, const OneShotRequest& request);
int one_shot_exit_code(OneShotResult::Kind kind);
void finish_one_shot(ApplicationState& state, const OneShotRequest& request,
    OneShotResult& result);

} // namespace imza
