#pragma once

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace imza {

template <typename... Args> class Signal {
public:
    using Callback = std::function<void(Args...)>;

    Signal()                         = default;
    Signal(const Signal&)            = delete;
    Signal& operator=(const Signal&) = delete;
    Signal(Signal&&)                 = delete;
    Signal& operator=(Signal&&)      = delete;

private:
    struct Subscriber {
        std::uint64_t id = 0;
        Callback callback;
        bool active = true;
        std::vector<std::thread::id> running_threads;
    };

    struct State {
        std::mutex mutex;
        std::condition_variable cv;
        std::vector<std::shared_ptr<Subscriber>> subscribers;
        std::uint64_t next_id = 1;
    };

public:
    class [[nodiscard]] Subscription {
    public:
        Subscription() = default;

        ~Subscription() { disconnect(); }

        Subscription(Subscription&& other) noexcept
            : _state(std::move(other._state))
            , _id(std::exchange(other._id, 0))
        {
        }

        Subscription& operator=(Subscription&& other) noexcept
        {
            if (this == &other) {
                return *this;
            }
            disconnect();
            _state = std::move(other._state);
            _id    = std::exchange(other._id, 0);
            return *this;
        }

        Subscription(const Subscription&)            = delete;
        Subscription& operator=(const Subscription&) = delete;

        void disconnect()
        {
            const std::shared_ptr<State> state = _state.lock();
            const std::uint64_t id             = std::exchange(_id, 0);
            _state.reset();
            if (!state || id == 0) {
                return;
            }
            std::shared_ptr<Subscriber> removed;
            {
                std::unique_lock lock(state->mutex);
                const auto it = std::find_if(state->subscribers.begin(),
                    state->subscribers.end(),
                    [id](const std::shared_ptr<Subscriber>& subscriber) {
                        return subscriber->id == id;
                    });
                if (it == state->subscribers.end()) {
                    return;
                }
                removed         = std::move(*it);
                removed->active = false;
                state->subscribers.erase(it);
                const std::thread::id self = std::this_thread::get_id();
                // Wait for any other thread currently running this callback
                // to finish before returning, so the subscriber may destroy
                // its state safely. Skip waiting on the current thread so
                // re-entrant self-disconnect inside a callback never deadlocks.
                state->cv.wait(lock, [&] {
                    return std::none_of(removed->running_threads.begin(),
                        removed->running_threads.end(),
                        [self](std::thread::id tid) { return tid != self; });
                });
                if (removed->running_threads.empty()) {
                    removed->callback = { };
                }
            }
        }

    private:
        friend class Signal;

        Subscription(const std::shared_ptr<State>& state, std::uint64_t id)
            : _state(state)
            , _id(id)
        {
        }

        std::weak_ptr<State> _state;
        std::uint64_t _id = 0;
    };

    [[nodiscard]] Subscription subscribe(Callback callback)
    {
        std::lock_guard lock(_state->mutex);
        const std::uint64_t id = _state->next_id++;
        auto subscriber        = std::make_shared<Subscriber>();
        subscriber->id         = id;
        subscriber->callback   = std::move(callback);
        _state->subscribers.push_back(std::move(subscriber));
        return Subscription(_state, id);
    }

    void publish(Args... args) const
    {
        std::vector<std::shared_ptr<Subscriber>> snapshot;
        {
            std::lock_guard lock(_state->mutex);
            snapshot = _state->subscribers;
        }
        const std::thread::id self = std::this_thread::get_id();
        for (const std::shared_ptr<Subscriber>& subscriber : snapshot) {
            {
                std::lock_guard lock(_state->mutex);
                if (!subscriber->active) {
                    continue;
                }
                subscriber->running_threads.push_back(self);
            }
            struct Guard {
                std::shared_ptr<State> state;
                std::shared_ptr<Subscriber> subscriber;
                std::thread::id self;
                ~Guard()
                {
                    bool notify = false;
                    {
                        std::lock_guard lock(state->mutex);
                        const auto it = std::find(
                            subscriber->running_threads.begin(),
                            subscriber->running_threads.end(), self);
                        if (it != subscriber->running_threads.end()) {
                            subscriber->running_threads.erase(it);
                        }
                        if (!subscriber->active
                            && subscriber->running_threads.empty()) {
                            subscriber->callback = { };
                            notify               = true;
                        }
                    }
                    if (notify) {
                        state->cv.notify_all();
                    }
                }
            } guard { _state, subscriber, self };
            subscriber->callback(args...);
        }
    }

private:
    std::shared_ptr<State> _state = std::make_shared<State>();
};

} // namespace imza
