#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <thread>

#include "common/imza_signal.h"

TEST_CASE("signal publishes to active subscriptions")
{
    imza::Signal<int> signal;
    int total   = 0;
    auto first  = signal.subscribe([&](int value) { total += value; });
    auto second = signal.subscribe([&](int value) { total += value * 2; });

    signal.publish(3);

    CHECK(total == 9);
}

TEST_CASE("signal subscription disconnects on destruction")
{
    imza::Signal<> signal;
    int calls = 0;
    {
        auto subscription = signal.subscribe([&] { ++calls; });
        signal.publish();
    }

    signal.publish();

    CHECK(calls == 1);
}

TEST_CASE("signal subscriptions are move-only ownership tokens")
{
    imza::Signal<> signal;
    int calls   = 0;
    auto first  = signal.subscribe([&] { ++calls; });
    auto second = std::move(first);

    signal.publish();
    second.disconnect();
    signal.publish();

    CHECK(calls == 1);
}

TEST_CASE("signal permits subscription changes while publishing")
{
    imza::Signal<> signal;
    int calls = 0;
    imza::Signal<>::Subscription subscription;
    subscription = signal.subscribe([&] {
        ++calls;
        subscription.disconnect();
    });

    signal.publish();
    signal.publish();

    CHECK(calls == 1);
}

TEST_CASE("signal disconnect waits for in-flight publish on another thread")
{
    imza::Signal<> signal;
    std::atomic<bool> entered { false };
    std::atomic<bool> release { false };
    std::atomic<bool> completed { false };
    std::atomic<bool> disconnected { false };

    auto subscription = signal.subscribe([&] {
        entered.store(true);
        while (!release.load()) {
            std::this_thread::yield();
        }
        completed.store(true);
    });

    std::jthread publisher([&] { signal.publish(); });
    while (!entered.load()) {
        std::this_thread::yield();
    }

    std::jthread disconnector([&] {
        subscription.disconnect();
        disconnected.store(true);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    CHECK_FALSE(disconnected.load());
    release.store(true);
    disconnector.join();
    publisher.join();

    CHECK(completed.load());
    CHECK(disconnected.load());
}
