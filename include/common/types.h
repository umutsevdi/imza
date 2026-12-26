#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "common/util.h"

namespace imza {

struct ApplicationState;

// Base of every long-lived, thread-safe subsystem. Carries the shutdown
// latch so teardown has one spelling across components: mark_dead() runs
// first (workers observe it and bail), then the owner calls stop() and
// joins them. Derived classes stay final and keep guarding their own
// state. stop() is the one sanctioned virtual: lifecycle, not behavior.
class Subsystem {
public:
    Subsystem()          = default;
    virtual ~Subsystem() = default;

    Subsystem(const Subsystem&)            = delete;
    Subsystem& operator=(const Subsystem&) = delete;

    // Idempotent: marks the component dead, then stops its workers.
    // Components without workers inherit the no-op.
    virtual void stop() { mark_dead(); }

    bool alive() const { return _alive.load(); }
    void mark_dead() { _alive.store(false); }

private:
    std::atomic<bool> _alive { true };
};

// Worker fan-out shared by the subsystems that spawn short-lived threads:
// spawn() appends under the mutex, and join_workers() drains in waves
// because a worker may append follow-up work (retries, listeners) while it
// is being joined. A plain vector of std::thread is used rather than
// jthreads: these workers observe the subsystem's own shutdown latch and
// cancellation flags, not a stop_token.
class WorkerPool {
public:
    WorkerPool()                             = default;
    WorkerPool(const WorkerPool&)            = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;

    void spawn(std::function<void()> work)
    {
        std::lock_guard lock(_mutex);
        _workers.emplace_back(std::move(work));
    }

    // Joins every worker, including ones appended during the join.
    void join_all()
    {
        for (;;) {
            std::vector<std::thread> workers;
            {
                std::lock_guard lock(_mutex);
                workers.swap(_workers);
            }
            if (workers.empty()) {
                return;
            }
            for (std::thread& worker : workers) {
                if (worker.joinable()) {
                    worker.join();
                }
            }
        }
    }

private:
    std::mutex _mutex;
    std::vector<std::thread> _workers;
};

struct Attachment {
    enum class Type { TEXT, IMAGE, PDF };

    std::string path;
    std::string content;
    Type type = Type::TEXT;
    std::string media_type;
    std::string encoded;
    std::string encoded_or_compute() const
    {
        if (type == Type::TEXT) {
            return { };
        }
        return encoded.empty() ? base64_encode(content) : encoded;
    }

    const char* type_name() const
    {
        switch (type) {
        case Type::TEXT: return "text";
        case Type::IMAGE: return "image";
        case Type::PDF: return "pdf";
        }
        return "text";
    }

    static std::optional<Type> parse_type(std::string_view name)
    {
        if (name == "text") {
            return Type::TEXT;
        }
        if (name == "image") {
            return Type::IMAGE;
        }
        if (name == "pdf") {
            return Type::PDF;
        }
        return std::nullopt;
    }
};

struct BackgroundProcessStatus {
    int exit_code  = -1;
    bool timed_out = false;
    bool running   = true;
    // Wall-clock seconds since the process was spawned; for a finished
    // process, its total run time.
    double duration = 0;
};

// Usage totals for one provider/model pair within a session.
struct UsageModelRow {
    std::string provider;
    std::string model;
    std::uint64_t prompt     = 0;
    std::uint64_t completion = 0;
    std::uint64_t total      = 0;
    double cost              = 0.0;

    bool operator==(const UsageModelRow&) const = default;
};

// Usage attributed to one day ("YYYY-MM-DD"); by_model breaks the day's
// tokens and cost down per (provider, model) so charts can stack them.
struct UsageDayRow {
    std::string day;
    std::uint64_t total = 0;
    double cost         = 0.0;
    std::vector<UsageModelRow> by_model;

    bool operator==(const UsageDayRow&) const = default;
};

// Per-session usage summary stored in the index entry, so global
// analytics read only the index file.
struct UsageSummary {
    std::uint64_t prompt     = 0;
    std::uint64_t completion = 0;
    std::uint64_t total      = 0;
    double cost              = 0.0;
    std::vector<UsageModelRow> by_model;
    // Cost by spend day, ordered ascending. Entries whose request has no
    // timestamp (legacy logs) fall back to the save day.
    std::vector<UsageDayRow> by_day;

    bool operator==(const UsageSummary&) const = default;
};

// Stored as the client of an ACP session whose client sent no
// clientInfo.name, so it can never be confused with a terminal session.
inline constexpr std::string_view ACP_UNNAMED_CLIENT = "acp";

struct SavedSession {
    std::filesystem::path path;
    std::string title;
    std::string saved_at;
    UsageSummary usage;
    // The interface that created the session, and the only tag separating
    // them: empty for the terminal, otherwise the ACP client's
    // clientInfo.name (or ACP_UNNAMED_CLIENT when it sent none). Scopes ACP
    // listings, lookups, and deletes.
    std::string client;
    // The session's working directory, so ACP listings report and filter cwd
    // without opening the session file.
    std::optional<std::filesystem::path> workspace;

    bool operator==(const SavedSession&) const = default;
};

enum RuntimeFlag : std::uint8_t {
    NONE             = 0,
    WEB              = 1U << 0,
    SHELL            = 1U << 1,
    ATTENDED         = 1U << 2,
    SKIP_PERMISSIONS = 1U << 3,
    MCP              = 1U << 4,
};

constexpr RuntimeFlag interactive_runtime_flags()
{
    return static_cast<RuntimeFlag>(WEB | SHELL | MCP | ATTENDED);
}

inline constexpr const char* NO_MODEL_SELECTED
    = "No model selected - run /model.";

// Reasoning-effort alias: config displays/stores "default" where the wire
// API spells it "medium".
inline constexpr std::array<std::string_view, 5> REASONING_EFFORTS { "off",
    "low", "default", "medium", "high" };

// User-facing effort choices: the REASONING_EFFORTS keys minus the wire-only
// "medium".
inline constexpr std::array<std::string_view, 4> REASONING_EFFORT_CHOICES {
    "off", "low", "default", "high"
};

inline std::string to_config_effort(std::string_view effort)
{
    return effort == "medium" ? "default" : std::string(effort);
}

inline std::string to_wire_effort(std::string_view effort)
{
    return effort == "default" ? "medium" : std::string(effort);
}

enum class Status {
    OK,
    NETWORK_ERROR,
    INVALID_URL,
    JSON_ERROR,
    API_ERROR,
    RATE_LIMITED,
    BUDGET_EXCEEDED,
    SERVER_ERROR,
    CANCELLED,
    TIMEOUT,
    CONFIG_ERROR,
    TRUNCATED,
    NOT_FOUND
};

inline std::string error_text(Status st)
{
    switch (st) {
    case Status::OK: return "";
    case Status::NETWORK_ERROR: return "Network error.";
    case Status::INVALID_URL: return "Invalid API URL.";
    case Status::JSON_ERROR: return "Malformed response from provider.";
    case Status::API_ERROR: return "API error.";
    case Status::RATE_LIMITED: return "Rate limited by provider.";
    case Status::BUDGET_EXCEEDED:
        return "Out of budget / insufficient credits.";
    case Status::SERVER_ERROR: return "Provider server error.";
    case Status::CANCELLED: return "Cancelled.";
    case Status::TIMEOUT: return "Timed out.";
    case Status::CONFIG_ERROR: return "Configuration error.";
    case Status::TRUNCATED: return "Response truncated before completion.";
    case Status::NOT_FOUND: return "Not found.";
    }
    return "Unknown error.";
}

enum class ApiStandard { OPENAI, OPENAI_RESPONSES, ANTHROPIC };

// The built-in subscription connection. It is the one connection whose
// credential is a pair of tokens rather than a single API key.
inline constexpr std::string_view OPENAI_SUBSCRIPTION_ID
    = "openai-subscription";

// One tool call the model requested: the wire name, raw JSON args, and the
// id that pairs it with its result. Neutral value type shared by transport,
// tools, and the transcript.
struct ToolCallRequest {
    std::string name;
    std::string args;
    std::string description;
    std::string id;
};

// A tool call as carried in a provider message.
struct ToolCallEntry {
    std::string id;
    std::string name;
    std::string args;
};

struct ToolSpec {
    std::string name;
    std::string description;
    // JSON schema as written by the tool author; forwarded verbatim to the
    // provider. Never parsed on the imza side.
    std::string parameters;
};

// Session interaction mode: PLAN reads and analyzes, BUILD may mutate.
enum class SessionMode { PLAN, BUILD };

enum class SkillPolicy { ALLOW, ASK, DENY };

} // namespace imza
