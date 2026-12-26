#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>

#include "common/subsystem.h"
#include "common/types.h"

namespace imza {

struct BgProcessHandle {
    std::uint64_t pid = 0;
    std::string log;
};

// The reaper's findings about one process. Shared by pointer with the
// reaper thread so it never references the registry entry that owns it.
class BgProcessStatus {
public:
    BgProcessStatus()
        : _started(std::chrono::steady_clock::now())
    {
    }

    void publish(int exit_code, bool timed_out)
    {
        std::lock_guard lock(_mutex);
        _status.exit_code = exit_code;
        _status.timed_out = timed_out;
        _status.running   = false;
        _status.duration  = elapsed();
        _changed.notify_all();
    }
    BackgroundProcessStatus snapshot() const
    {
        std::lock_guard lock(_mutex);
        BackgroundProcessStatus status = _status;
        if (status.running) {
            status.duration = elapsed();
        }
        return status;
    }
    // `timeout` <= 0 waits forever; `running` stays true on a timeout or
    // stop request.
    BackgroundProcessStatus wait(
        std::chrono::milliseconds timeout, std::stop_token stop = { })
    {
        std::unique_lock lock(_mutex);
        const auto done = [&] { return !_status.running; };
        if (timeout <= std::chrono::milliseconds::zero()) {
            _changed.wait(lock, stop, done);
        } else {
            _changed.wait_for(lock, stop, timeout, done);
        }
        BackgroundProcessStatus status = _status;
        if (status.running) {
            status.duration = elapsed();
        }
        return status;
    }

private:
    double elapsed() const
    {
        return std::chrono::duration<double>(
            std::chrono::steady_clock::now() - _started)
            .count();
    }

    mutable std::mutex _mutex;
    std::condition_variable_any _changed;
    const std::chrono::steady_clock::time_point _started;
    BackgroundProcessStatus _status;
};

// Owns the reaper threads of detached background commands started through
// imza.bg.shell, keyed by pid. An entry outlives its process so a late
// wait still reports the exit code; wait/stop_process never signal a pid
// without a record, so a reused pid is safe. Destruction stops and joins
// every worker.
class BgProcessSubsystem final : public Subsystem {
public:
    BgProcessSubsystem() = default;
    ~BgProcessSubsystem();

    BgProcessSubsystem(const BgProcessSubsystem&)            = delete;
    BgProcessSubsystem& operator=(const BgProcessSubsystem&) = delete;

    // Returns the child's pid once the fork succeeds; nullopt otherwise.
    std::optional<BgProcessHandle> start(const std::string& command,
        std::chrono::seconds timeout, const std::filesystem::path& workspace,
        std::string log                               = { },
        const std::map<std::string, std::string>& env = { },
        std::string owner                             = { });
    // nullopt for a pid with no record, or one another run owns.
    std::optional<BackgroundProcessStatus> wait(std::uint64_t pid,
        std::chrono::milliseconds timeout, std::stop_token stop = { },
        std::string_view owner = { });
    std::optional<BackgroundProcessStatus> stop_process(
        std::uint64_t pid, std::string_view owner = { });
    std::optional<BackgroundProcessStatus> status(std::uint64_t pid) const;
    void stop() override;

private:
    struct Worker {
        std::shared_ptr<std::atomic<bool>> finished;
        std::shared_ptr<BgProcessStatus> state;
        std::string owner;
        std::jthread thread;
    };

    std::shared_ptr<Worker> _find(std::uint64_t pid) const;
    // Runs under _mutex: evicts the oldest finished records past the cap.
    void _trim_finished();

    mutable std::mutex _mutex;
    std::map<std::uint64_t, std::shared_ptr<Worker>> _workers;
};

} // namespace imza
