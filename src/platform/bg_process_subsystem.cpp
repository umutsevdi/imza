#include "platform/bg_process_subsystem.h"

#include "platform/command_runner.h"

#include <atomic>
#include <future>

namespace imza {

namespace {

    constexpr std::size_t MAX_FINISHED_RECORDS = 64;

} // namespace

BgProcessSubsystem::~BgProcessSubsystem() { stop(); }

void BgProcessSubsystem::stop()
{
    mark_dead();
    std::map<std::uint64_t, std::shared_ptr<Worker>> workers;
    {
        std::lock_guard lock(_mutex);
        workers.swap(_workers);
    }
    for (auto& [pid, worker] : workers) {
        worker->thread.request_stop();
    }
    // The jthread destructors join as `workers` goes out of scope, so stop()
    // returns only after every background process has been killed and reaped.
}

std::optional<BgProcessHandle> BgProcessSubsystem::start(
    const std::string& command, std::chrono::seconds timeout,
    const std::filesystem::path& workspace, std::string log,
    const std::map<std::string, std::string>& env, std::string owner)
{
    auto worker      = std::make_shared<Worker>();
    worker->owner    = std::move(owner);
    worker->finished = std::make_shared<std::atomic<bool>>(false);
    worker->state    = std::make_shared<BgProcessStatus>();
    auto spawned
        = std::make_shared<std::promise<std::optional<std::uint64_t>>>();
    auto spawned_future = spawned->get_future();

    // Captures the shared state, not the Worker that owns the thread: a
    // Worker->thread->Worker cycle would keep the reaper alive past stop().
    const std::string log_path = log;
    std::jthread thread([command, timeout, workspace, log = std::move(log), env,
                            state = worker->state, finished = worker->finished,
                            spawned](std::stop_token stop) mutable {
        const bool ok = spawn_background_command(
            command, timeout, workspace, stop,
            [spawned](std::uint64_t pid) { spawned->set_value(pid); }, env, log,
            [state](const BackgroundExit& exit) {
                state->publish(exit.exit_code, exit.timed_out);
            });
        if (!ok) {
            spawned->set_value(std::nullopt);
        }
        finished->store(true);
    });
    const std::optional<std::uint64_t> child = spawned_future.get();
    if (!child) {
        thread.join();
        return std::nullopt;
    }
    worker->thread = std::move(thread);
    {
        std::lock_guard lock(_mutex);
        _trim_finished();
        _workers.emplace(*child, std::move(worker));
    }
    return BgProcessHandle { *child, log_path };
}

void BgProcessSubsystem::_trim_finished()
{
    // Runs under _mutex; running records are never evicted.
    std::size_t finished = 0;
    for (const auto& [pid, worker] : _workers) {
        if (worker->finished->load()) {
            ++finished;
        }
    }
    for (auto it = _workers.begin();
        it != _workers.end() && finished > MAX_FINISHED_RECORDS;) {
        if (it->second->finished->load()) {
            it = _workers.erase(it);
            --finished;
        } else {
            ++it;
        }
    }
}

std::optional<BackgroundProcessStatus> BgProcessSubsystem::wait(
    std::uint64_t pid, std::chrono::milliseconds timeout, std::stop_token stop,
    std::string_view owner)
{
    const std::shared_ptr<Worker> worker = _find(pid);
    if (!worker || (!worker->owner.empty() && worker->owner != owner)) {
        return std::nullopt;
    }
    return worker->state->wait(timeout, std::move(stop));
}

std::optional<BackgroundProcessStatus> BgProcessSubsystem::stop_process(
    std::uint64_t pid, std::string_view owner)
{
    const std::shared_ptr<Worker> worker = _find(pid);
    if (!worker || (!worker->owner.empty() && worker->owner != owner)) {
        return std::nullopt;
    }
    if (worker->state->snapshot().running) {
        worker->thread.request_stop();
    }
    // The reaper publishes after killpg + waitpid, so this returns once
    // the group is gone.
    return worker->state->wait(std::chrono::milliseconds { 0 });
}

std::optional<BackgroundProcessStatus> BgProcessSubsystem::status(
    std::uint64_t pid) const
{
    const std::shared_ptr<Worker> worker = _find(pid);
    if (!worker) {
        return std::nullopt;
    }
    return worker->state->snapshot();
}

std::shared_ptr<BgProcessSubsystem::Worker> BgProcessSubsystem::_find(
    std::uint64_t pid) const
{
    std::lock_guard lock(_mutex);
    const auto found = _workers.find(pid);
    return found == _workers.end() ? nullptr : found->second;
}

} // namespace imza
