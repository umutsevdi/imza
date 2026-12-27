#pragma once

#include <functional>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>

namespace imza {

// Single-flight background worker that coalesces bursts of requests into the
// newest pending value and joins cleanly on stop().
template <typename Request> class CoalescingWorker {
public:
    using WorkFn = std::function<void(Request, const std::stop_token&)>;

    explicit CoalescingWorker(WorkFn work)
        : _work(std::move(work))
    {
    }

    ~CoalescingWorker() { stop(); }

    CoalescingWorker(const CoalescingWorker&)            = delete;
    CoalescingWorker& operator=(const CoalescingWorker&) = delete;

    void submit(Request request)
    {
        std::lock_guard worker_lock(_worker_mutex);
        {
            std::lock_guard lock(_mutex);
            if (_stopped) {
                return;
            }
            _pending = std::move(request);
            if (_running) {
                return;
            }
            _running = true;
        }
        if (_worker.joinable()) {
            _worker.join();
        }
        _worker = std::jthread([this](const std::stop_token& stop) {
            for (;;) {
                Request next;
                {
                    std::lock_guard lock(_mutex);
                    if (!_pending || stop.stop_requested()) {
                        _running = false;
                        return;
                    }
                    next = std::move(*_pending);
                    _pending.reset();
                }
                _work(std::move(next), stop);
                if (stop.stop_requested()) {
                    std::lock_guard lock(_mutex);
                    _running = false;
                    return;
                }
            }
        });
    }

    void stop()
    {
        {
            std::lock_guard lock(_mutex);
            _stopped = true;
            _pending.reset();
        }
        std::lock_guard worker_lock(_worker_mutex);
        if (_worker.joinable()) {
            _worker.request_stop();
            _worker.join();
        }
    }

private:
    WorkFn _work;
    std::mutex _mutex;
    std::mutex _worker_mutex;
    std::optional<Request> _pending;
    bool _running = false;
    bool _stopped = false;
    std::jthread _worker;
};

} // namespace imza
