#include "runtime/subagent_subsystem.h"

#include <algorithm>
#include <memory>
#include <unordered_set>
#include <utility>

namespace imza {

SubagentSubsystem::~SubagentSubsystem() { stop(); }

SubagentHandle SubagentSubsystem::start(std::string prompt, std::string model,
    std::string variant, bool visible, SubagentRunFn run,
    SubagentCompleteFn complete, std::shared_ptr<Session> session,
    std::string label)
{
    auto promise = std::make_shared<std::promise<SubagentResult>>();
    SubagentHandle handle { 0, promise->get_future().share() };
    SubagentTask started;
    {
        std::lock_guard lock(_mutex);
        handle.id = _next_id++;
        started = SubagentTask { handle.id, std::move(label), std::move(prompt),
            std::move(model), std::move(variant), visible,
            SubagentTask::State::RUNNING, Status::OK, { }, std::move(session),
            handle.completion };
        _tasks.push_back(started);
    }
    _changed.publish(SubagentEvent { SubagentEvent::Kind::STARTED, started });
    {
        std::lock_guard lock(_mutex);
        _workers.emplace_back(handle.id,
            std::jthread(
                [this, id = handle.id, promise, run = std::move(run),
                    complete = std::move(complete)](std::stop_token stop) {
                    SubagentResult result;
                    try {
                        result = run(std::move(stop));
                    } catch (...) {
                        result = { Status::API_ERROR,
                            "subagent terminated unexpectedly" };
                    }
                    SubagentTask finished;
                    {
                        std::lock_guard lock(_mutex);
                        const auto task = std::find_if(_tasks.begin(),
                            _tasks.end(), [id](const SubagentTask& candidate) {
                                return candidate.id == id;
                            });
                        if (task != _tasks.end()) {
                            task->status = result.status;
                            task->output = result.output;
                            task->state  = result.status == Status::OK
                                ? SubagentTask::State::COMPLETED
                                : SubagentTask::State::FAILED;
                            finished     = *task;
                        }
                    }
                    _changed.publish(SubagentEvent { result.status == Status::OK
                            ? SubagentEvent::Kind::COMPLETED
                            : SubagentEvent::Kind::FAILED,
                        std::move(finished) });
                    if (complete) {
                        complete(result);
                    }
                    promise->set_value(result);
                }));
    }
    return handle;
}

bool SubagentSubsystem::cancel(std::size_t id)
{
    std::lock_guard lock(_mutex);
    const auto worker = std::ranges::find(
        _workers, id, &std::pair<std::size_t, std::jthread>::first);
    if (worker == _workers.end()) {
        return false;
    }
    worker->second.request_stop();
    return true;
}

void SubagentSubsystem::supersede()
{
    std::vector<std::pair<std::size_t, std::jthread>> completed_workers;
    bool retired = false;
    {
        std::lock_guard lock(_mutex);
        std::unordered_set<std::size_t> retired_ids;
        std::erase_if(_tasks, [&retired_ids](SubagentTask& task) {
            if (task.state != SubagentTask::State::RUNNING) {
                if (task.visible) {
                    retired_ids.insert(task.id);
                }
                return true;
            }
            if (!task.visible) {
                return false;
            }
            // The agent is still working; keep its record but stop
            // listing it now that a newer wave has started.
            task.visible = false;
            return false;
        });
        retired                      = !retired_ids.empty();
        const std::thread::id caller = std::this_thread::get_id();
        for (auto it = _workers.begin(); it != _workers.end();) {
            if (!retired_ids.contains(it->first)
                || it->second.get_id() == caller) {
                ++it;
                continue;
            }
            completed_workers.push_back(std::move(*it));
            it = _workers.erase(it);
        }
    }
    if (retired) {
        _changed.publish(SubagentEvent { SubagentEvent::Kind::CHANGED, { } });
    }
}

void SubagentSubsystem::prune_completed()
{
    std::vector<std::pair<std::size_t, std::jthread>> completed_workers;
    {
        std::lock_guard lock(_mutex);
        std::unordered_set<std::size_t> completed_ids;
        std::erase_if(_tasks, [&completed_ids](const SubagentTask& task) {
            if (task.state == SubagentTask::State::RUNNING) {
                return false;
            }
            completed_ids.insert(task.id);
            return true;
        });
        // A completion callback may prune from the finishing subagent's own
        // worker; reaping that jthread would join the calling thread. Leave
        // it for a later prune (or stop()) from another thread.
        const std::thread::id caller = std::this_thread::get_id();
        for (auto it = _workers.begin(); it != _workers.end();) {
            if (!completed_ids.contains(it->first)
                || it->second.get_id() == caller) {
                ++it;
                continue;
            }
            completed_workers.push_back(std::move(*it));
            it = _workers.erase(it);
        }
    }
}

void SubagentSubsystem::stop()
{
    mark_dead();
    std::vector<std::pair<std::size_t, std::jthread>> workers;
    {
        std::lock_guard lock(_mutex);
        workers.swap(_workers);
    }
    for (auto& worker : workers) {
        worker.second.request_stop();
    }
}

std::shared_ptr<const SubagentTask> SubagentSubsystem::task(
    std::size_t id) const
{
    std::lock_guard lock(_mutex);
    for (const SubagentTask& task : _tasks) {
        if (task.id == id) {
            return std::make_shared<SubagentTask>(task);
        }
    }
    return nullptr;
}

std::vector<SubagentTask> SubagentSubsystem::tasks() const
{
    std::lock_guard lock(_mutex);
    return _tasks;
}

std::size_t SubagentSubsystem::running_count(bool visible_only) const
{
    std::lock_guard lock(_mutex);
    return static_cast<std::size_t>(std::count_if(
        _tasks.begin(), _tasks.end(), [visible_only](const SubagentTask& task) {
            return task.state == SubagentTask::State::RUNNING
                && (!visible_only || task.visible);
        }));
}

Signal<const SubagentEvent&>::Subscription
SubagentSubsystem::subscribe_to_change(
    Signal<const SubagentEvent&>::Callback callback)
{
    return _changed.subscribe(std::move(callback));
}

} // namespace imza
