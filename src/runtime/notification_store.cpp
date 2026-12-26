#include "runtime/notification_store.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace imza {

std::size_t NotificationStore::publish(bool error, std::string description,
    std::optional<std::chrono::milliseconds> ttl)
{
    if (description.empty()) {
        return 0;
    }
    const auto window = ttl ? *ttl : (error ? ERROR_TTL : INFO_TTL);
    std::size_t id    = 0;
    {
        std::lock_guard lock(_mutex);
        id           = _next_id++;
        auto& list   = _entries.mutate();
        Notification entry;
        entry.id          = id;
        entry.error       = error;
        entry.description = std::move(description);
        entry.expires_at  = std::chrono::steady_clock::now() + window;
        entry.ttl         = window;
        list.push_back(std::move(entry));
        while (list.size() > MAX_NOTIFICATIONS) {
            list.erase(list.begin());
        }
    }
    _changed.publish();
    return id;
}

void NotificationStore::dismiss(std::size_t id)
{
    bool removed = false;
    {
        std::lock_guard lock(_mutex);
        const auto& current = _entries.read();
        const bool present  = std::any_of(current.begin(), current.end(),
            [id](const Notification& entry) { return entry.id == id; });
        if (present) {
            std::erase_if(_entries.mutate(),
                [id](const Notification& entry) { return entry.id == id; });
            removed = true;
        }
    }
    if (removed) {
        _changed.publish();
    }
}

bool NotificationStore::dismiss_expired()
{
    bool removed = false;
    {
        std::lock_guard lock(_mutex);
        const auto now      = std::chrono::steady_clock::now();
        const auto& current = _entries.read();
        const bool any      = std::any_of(current.begin(), current.end(),
            [now](
                const Notification& entry) { return entry.expires_at <= now; });
        if (any) {
            std::erase_if(_entries.mutate(), [now](const Notification& entry) {
                return entry.expires_at <= now;
            });
            removed = true;
        }
    }
    if (removed) {
        _changed.publish();
    }
    return removed;
}

std::shared_ptr<const std::vector<Notification>>
NotificationStore::notifications() const
{
    std::lock_guard lock(_mutex);
    return _entries.snapshot();
}

Signal<>::Subscription NotificationStore::subscribe_to_change(
    Signal<>::Callback callback)
{
    return _changed.subscribe(std::move(callback));
}

void NotificationStore::alert(std::string message)
{
    if (!message.empty()) {
        _alert.publish(message);
    }
}

Signal<const std::string&>::Subscription NotificationStore::subscribe_to_alert(
    Signal<const std::string&>::Callback callback)
{
    return _alert.subscribe(std::move(callback));
}

} // namespace imza
