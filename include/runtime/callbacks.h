#pragma once

#include <functional>
#include <future>

#include "common/modal.h"
#include "common/subsystem.h"
#include "network/network.h"

namespace imza {

using StreamFn
    = std::function<Status(const ChatRequest&, const StreamCallback&)>;
using ModalRequestFn = std::function<std::future<ModalResult>(ModalPayload)>;

} // namespace imza
