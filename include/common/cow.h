#pragma once

#include <memory>
#include <utility>

namespace imza {

// Copy-on-write value holder for thread-safe snapshot publishing under a mutex.
template <typename T> class CowPtr {
public:
    CowPtr()
        : _ptr(std::make_shared<T>())
    {
    }

    explicit CowPtr(T value)
        : _ptr(std::make_shared<T>(std::move(value)))
    {
    }

    std::shared_ptr<const T> snapshot() const { return _ptr; }
    const T& read() const { return *_ptr; }

    T& mutate()
    {
        if (_ptr.use_count() > 1) {
            _ptr = std::make_shared<T>(*_ptr);
        }
        return *_ptr;
    }

    void reset(T value = { }) { _ptr = std::make_shared<T>(std::move(value)); }

    void assign(std::shared_ptr<const T> shared)
    {
        _ptr = shared ? std::make_shared<T>(*shared) : std::make_shared<T>();
    }

private:
    std::shared_ptr<T> _ptr;
};

} // namespace imza
