#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>

#include "common/cow.h"
#include "common/imza_signal.h"

namespace imza {

// Thread-safe observable snapshot store that always publishes outside its lock.
template <typename T> class ObservableSnapshot {
public:
    struct View {
        std::shared_ptr<const T> value;
        std::uint64_t generation = 0;
        bool ready               = false;
    };

    View view() const
    {
        std::lock_guard lock(_mutex);
        return { _value.snapshot(), _generation, _ready };
    }

    std::shared_ptr<const T> snapshot() const
    {
        std::lock_guard lock(_mutex);
        return _value.snapshot();
    }

    bool ready() const
    {
        std::lock_guard lock(_mutex);
        return _ready;
    }

    std::uint64_t publish(T next,
        std::optional<std::uint64_t> expected_generation = std::nullopt)
    {
        std::uint64_t gen = 0;
        {
            std::lock_guard lock(_mutex);
            if (expected_generation && _generation != *expected_generation) {
                return _generation;
            }
            _value.reset(std::move(next));
            _ready = true;
            gen    = ++_generation;
        }
        _changed.publish();
        return gen;
    }

    template <typename Fn> void update(Fn&& fn)
    {
        {
            std::lock_guard lock(_mutex);
            fn(_value.mutate());
            _ready = true;
            ++_generation;
        }
        _changed.publish();
    }

    [[nodiscard]] Signal<>::Subscription subscribe(
        Signal<>::Callback callback, bool replay_if_ready = false)
    {
        auto sub = _changed.subscribe(callback);
        bool should_replay = false;
        if (replay_if_ready) {
            std::lock_guard lock(_mutex);
            should_replay = _ready;
        }
        if (should_replay && callback) {
            callback();
        }
        return sub;
    }

private:
    mutable std::mutex _mutex;
    CowPtr<T> _value;
    std::uint64_t _generation = 0;
    bool _ready               = false;
    Signal<> _changed;
};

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
