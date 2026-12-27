#pragma once

#include "common/imza_signal.h"
#include "common/subsystem.h"
#include "common/types.h"
#include "platform/config.h"
#include "mcp/mcp.h"

#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace imza {

enum class McpServerState { OFFLINE, CONNECTING, CONNECTED, FAILED, INACTIVE };

enum class McpSignInStatus { NONE, RUNNING, FAILED };

struct McpServerSnapshot {
    std::string id = { };
    std::string label = { };
    std::string description = { };
    std::string detail = { };
    McpServerState state    = McpServerState::OFFLINE;
    std::size_t tool_count  = 0;
    bool autoload           = false;
    bool oauth              = false;
    McpSignInStatus sign_in = McpSignInStatus::NONE;
    std::string sign_in_detail = { };
};

struct McpSubsystemHooks {
    std::function<void(const McpServerConfig& server)> persist_server;
    std::function<bool(const std::string& url)> open_browser;
    std::function<void(bool error, std::string)> notify
        = [](bool, std::string) { };
};

class McpSubsystem final : public Subsystem {
public:
    explicit McpSubsystem(std::map<std::string, McpServerConfig> servers,
        McpSubsystemHooks hooks = { });
    ~McpSubsystem() override;

    void stop() override;

    McpSubsystem(const McpSubsystem&)            = delete;
    McpSubsystem& operator=(const McpSubsystem&) = delete;

    void reload(std::map<std::string, McpServerConfig> servers);
    void connect(const std::string& id);
    void autoload();
    void disconnect(const std::string& id);
    void sign_in(const std::string& id);
    void cancel_sign_in(const std::string& id);
    Status call(const std::string& id, const std::string& tool,
        const JsonValue& arguments, McpToolCallResult& out,
        std::string& detail);

    std::vector<McpServerSnapshot> snapshot() const;
    std::optional<std::vector<McpToolDefinition>> tools(
        const std::string& id) const;

    // Fires on worker threads; marshal UI work through PostFn.
    [[nodiscard]] Signal<>::Subscription subscribe_to_change(
        std::function<void()> callback);

private:
    // Lock order: _map_mutex -> entry->io -> entry->state_mutex.
    struct ServerEntry {
        McpServerConfig config;
        std::mutex io;
        mutable std::mutex state_mutex;
        std::atomic_bool stream_cancel { false };
        std::atomic_bool sign_in_cancel { false };
        McpServerState state   = McpServerState::OFFLINE;
        int reconnect_attempts = 0;
        std::string detail;
        McpSignInStatus sign_in = McpSignInStatus::NONE;
        std::string sign_in_detail;
        McpSession session;
        std::vector<McpToolDefinition> tools;
    };

    std::shared_ptr<ServerEntry> find(const std::string& id) const;
    bool still_tracked(
        const std::string& id, const std::shared_ptr<ServerEntry>& entry) const;
    void spawn(std::function<void()> work);
    void run_handshake(
        std::shared_ptr<ServerEntry> entry, bool force_token_refresh = false);
    void run_listener(std::shared_ptr<ServerEntry> entry);
    void run_sign_in(std::shared_ptr<ServerEntry> entry);
    bool refresh_entry_tokens(const std::shared_ptr<ServerEntry>& entry,
        bool forced, std::string& detail);
    bool wait_interruptible(long ms) const;

    mutable std::mutex _map_mutex;
    mutable std::condition_variable _death_cv;
    std::map<std::string, std::shared_ptr<ServerEntry>> _servers;
    WorkerPool _workers;
    McpSubsystemHooks _hooks;
    Signal<> _changed;
};

} // namespace imza
