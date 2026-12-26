#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <doctest/doctest.h>

#include "app/application_state.h"
#include "platform/config_store.h"
#include "platform/credential_subsystem.h"

namespace imza::test {

// A fake main-thread queue: fn() produces the PostFn wiring, pump() runs
// everything posted so far, and wait_for() pumps until the predicate holds
// or a generous deadline expires.
class PostPump {
public:
    imza::PostFn fn()
    {
        return [this](std::function<void()> task) { push(std::move(task)); };
    }

    void pump()
    {
        for (;;) {
            std::function<void()> task;
            {
                std::lock_guard<std::mutex> lock(_mutex);
                if (_queue.empty()) {
                    return;
                }
                task = std::move(_queue.front());
                _queue.pop_front();
            }
            task();
        }
    }

    template <typename Pred> bool wait_for(Pred pred)
    {
        const auto deadline
            = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        for (;;) {
            pump();
            if (pred()) {
                return true;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return false;
            }
            std::unique_lock<std::mutex> lock(_mutex);
            _cv.wait_until(lock,
                std::min(deadline, now + std::chrono::milliseconds(5)),
                [&] { return !_queue.empty(); });
        }
    }

private:
    void push(std::function<void()> task)
    {
        {
            std::lock_guard<std::mutex> lock(_mutex);
            _queue.push_back(std::move(task));
        }
        _cv.notify_one();
    }

    std::mutex _mutex;
    std::condition_variable _cv;
    std::deque<std::function<void()>> _queue;
};

// Poll a predicate with 1ms sleeps for up to 20 seconds; on timeout the
// test fails loudly instead of the suite hanging on a busy-wait loop.
template <typename Pred> bool wait_until(Pred pred)
{
    for (int i = 0; i < 20000; ++i) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    FAIL("timed out waiting for a condition");
    return false;
}

// A ConfigStore over an isolated data home; the ProviderStore tests build
// their store from one so the persisted document has a single owner.
inline std::shared_ptr<imza::ConfigStore> make_config_store(
    imza::Config config = { }, imza::CredentialSubsystem* credentials = nullptr)
{
    return std::make_shared<imza::ConfigStore>(
        std::move(config), imza::config_path(), credentials);
}

// One provider/selection so submit() reaches the test's stream stub.
inline imza::Config test_config()
{
    imza::Config cfg;
    imza::Connection conn;
    conn.id = "test";
    cfg.providers.push_back(conn);
    cfg.last_used = imza::LastUsed { "test", "m" };
    return cfg;
}

// The same selection with an endpoint: review passes build a Route before
// they ever reach the stream stub, and an endpoint-less connection makes
// every pass worker fail with a configuration error instead.
inline imza::Config review_pass_config()
{
    imza::Config cfg;
    imza::Connection conn;
    conn.id       = "test";
    conn.endpoint = "https://example.test/v1/chat/completions";
    cfg.providers.push_back(conn);
    cfg.last_used = imza::LastUsed { "test", "m" };
    return cfg;
}

// The calling thread is the main thread: posted closures run inline.
inline void run_immediately(std::function<void()> task) { task(); }

// Root application state built through the production factory, so the tool
// roster and the gated lua host come from application_state.cpp instead of
// a test copy of its wiring.
inline std::shared_ptr<imza::ApplicationState> make_test_state(
    imza::PostFn post, imza::Config config = { }, imza::StreamFn stream = { },
    imza::RuntimeFlag flags = imza::interactive_runtime_flags())
{
    // No test may touch the developer's real keychain.
    config.preferences.credentials = imza::Preferences::Credentials::PLAINTEXT;
    return imza::make_application_state(
        std::move(post), std::move(config), std::move(stream), flags);
}

// Empty-config interactive state with an immediate main thread: the shape
// most flow and UI tests want.
inline std::shared_ptr<imza::ApplicationState> make_test_state()
{
    return make_test_state(run_immediately);
}

inline void wait_for_environment(const imza::ApplicationState& state)
{
    const auto deadline
        = std::chrono::steady_clock::now() + std::chrono::seconds { 5 };
    while (!state.environment->ready()
        && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds { 1 });
    }
    REQUIRE(state.environment->ready());
}

// The message before a turn request's trailing date-and-mode block.
inline const imza::Message& last_turn_message(const imza::ChatRequest& request)
{
    return request.messages[request.messages.size() - 2];
}

// Turn finished and nothing awaits a modal.
inline bool idle(const imza::Session& session)
{
    return session.phase() == imza::Session::Phase::IDLE
        && session.modal().index() == 0;
}

// Turn-runner harness: a pumped main-thread queue, a recorded-request
// stream stub whose behavior is assigned after construction, and
// application state whose environment detection has completed.
struct AgentEnv {
    PostPump pump;
    std::vector<imza::ChatRequest> requests;
    imza::StreamFn stream;
    std::shared_ptr<imza::ApplicationState> state;
    std::shared_ptr<imza::Session> session;

    explicit AgentEnv(
        imza::RuntimeFlag flags = imza::interactive_runtime_flags())
        : state(make_test_state(
              pump.fn(), test_config(),
              [this](const imza::ChatRequest& req,
                  const imza::StreamCallback& cb) { return stream(req, cb); },
              flags))
        , session(state->session)
    {
        REQUIRE(pump.wait_for([&] { return state->environment->ready(); }));
    }

    const imza::ChatRequest& last_request() const { return requests.back(); }

    std::size_t user_turn_count() const
    {
        const auto items  = session->items();
        std::size_t count = 0;
        for (const auto& item : *items) {
            if (std::holds_alternative<imza::UserTurn>(item)) {
                ++count;
            }
        }
        return count;
    }

    const imza::ToolCall* pending_tool() const
    {
        _items_view = session->items();
        for (auto it = _items_view->rbegin(); it != _items_view->rend(); ++it) {
            if (const auto* call = std::get_if<imza::ToolCall>(&*it)) {
                return call;
            }
        }
        return nullptr;
    }

private:
    mutable std::shared_ptr<const std::vector<imza::ConversationItem>>
        _items_view;
};

} // namespace imza::test
