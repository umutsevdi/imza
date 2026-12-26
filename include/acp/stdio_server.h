#pragma once

#include <memory>

namespace imza {

struct ApplicationState;

// Runs the ACP JSON-RPC stdio server until EOF or shutdown.
int run_acp(std::shared_ptr<ApplicationState> state);

} // namespace imza
