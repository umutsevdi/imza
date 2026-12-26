#pragma once

#include "common/subsystem.h"

#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "common/imza_signal.h"
#include "common/types.h"

namespace imza {

class Session;

struct SubagentResult {
    Status status = Status::OK;
    std::string output;
};

struct SubagentTask {
    enum class State { RUNNING, COMPLETED, FAILED };

    std::size_t id = 0;
    // Human label for the UI ("Agent 1 (research)"); never model-facing.
    std::string label;
    std::string prompt;
    std::string model;
    std::string variant;
    bool visible  = true;
    State state   = State::RUNNING;
    Status status = Status::OK;
    std::string output;
    std::shared_ptr<Session> session;
    // The same future the spawning handle carries, so a later collect can
    // await an agent it did not start in this call.
    std::shared_future<SubagentResult> completion;
};

struct SubagentEvent {
    enum class Kind { STARTED, COMPLETED, FAILED, CHANGED };
    Kind kind = Kind::STARTED;
    SubagentTask task;
};

struct SubagentHandle {
    std::size_t id = 0;
    std::shared_future<SubagentResult> completion;
};

using SubagentRunFn      = std::function<SubagentResult(std::stop_token)>;
using SubagentCompleteFn = std::function<void(const SubagentResult&)>;

class SubagentSubsystem final : public Subsystem {
public:
    SubagentSubsystem() = default;
    ~SubagentSubsystem();

    SubagentSubsystem(const SubagentSubsystem&)            = delete;
    SubagentSubsystem& operator=(const SubagentSubsystem&) = delete;

    SubagentHandle start(std::string prompt, std::string model,
        std::string variant, bool visible, SubagentRunFn run,
        SubagentCompleteFn complete      = { },
        std::shared_ptr<Session> session = { }, std::string label = { });
    bool cancel(std::size_t id);
    // Retires the previous listing: finished tasks are dropped and
    // still-running ones hidden, so the panel shows only the newest wave.
    void supersede();
    void prune_completed();
    void stop() override;
    // Single-task lookup so one-subagent callers avoid tasks()'s copy of
    // every prompt and transcript.
    std::shared_ptr<const SubagentTask> task(std::size_t id) const;
    std::vector<SubagentTask> tasks() const;
    std::size_t running_count(bool visible_only = true) const;
    [[nodiscard]] Signal<const SubagentEvent&>::Subscription
    subscribe_to_change(Signal<const SubagentEvent&>::Callback callback);

private:
    mutable std::mutex _mutex;
    std::vector<SubagentTask> _tasks;
    std::vector<std::pair<std::size_t, std::jthread>> _workers;
    std::size_t _next_id = 1;
    Signal<const SubagentEvent&> _changed;
};

} // namespace imza
