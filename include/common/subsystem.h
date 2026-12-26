#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace imza {

using PostFn = std::function<void(std::function<void()>)>;

class Subsystem {
public:
    Subsystem()          = default;
    virtual ~Subsystem() = default;

    Subsystem(const Subsystem&)            = delete;
    Subsystem& operator=(const Subsystem&) = delete;

    virtual void stop() { mark_dead(); }

    bool alive() const { return _alive.load(); }
    void mark_dead() { _alive.store(false); }

private:
    std::atomic<bool> _alive { true };
};

// Self-reaping, shutdown-gated thread pool for short-lived subsystem tasks.
// Finished threads are joined lazily on subsequent spawn() calls so long-lived
// sessions do not accumulate OS thread handles; join_all() marks the pool
// closed under the mutex and drains waves until no workers remain.
class WorkerPool {
public:
    WorkerPool()                             = default;
    WorkerPool(const WorkerPool&)            = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;

    ~WorkerPool() { join_all(); }

    bool spawn(std::function<void()> work)
    {
        std::vector<std::thread> finished;
        {
            std::lock_guard lock(_mutex);
            if (_closed) {
                return false;
            }
            for (auto it = _workers.begin(); it != _workers.end();) {
                if (it->done->load(std::memory_order_acquire)) {
                    finished.push_back(std::move(it->thread));
                    it = _workers.erase(it);
                } else {
                    ++it;
                }
            }
            auto done = std::make_shared<std::atomic<bool>>(false);
            _workers.push_back(Entry {
                done,
                std::thread([work = std::move(work), done]() mutable {
                    struct Flag {
                        std::shared_ptr<std::atomic<bool>> done;
                        ~Flag() { done->store(true, std::memory_order_release); }
                    } flag { done };
                    work();
                }),
            });
        }
        for (std::thread& thread : finished) {
            if (thread.joinable()) {
                thread.join();
            }
        }
        return true;
    }

    void join_all()
    {
        for (;;) {
            std::vector<Entry> workers;
            {
                std::lock_guard lock(_mutex);
                _closed = true;
                workers.swap(_workers);
            }
            if (workers.empty()) {
                return;
            }
            for (Entry& entry : workers) {
                if (entry.thread.joinable()) {
                    entry.thread.join();
                }
            }
        }
    }

private:
    struct Entry {
        std::shared_ptr<std::atomic<bool>> done;
        std::thread thread;
    };

    std::mutex _mutex;
    bool _closed = false;
    std::vector<Entry> _workers;
};

} // namespace imza
