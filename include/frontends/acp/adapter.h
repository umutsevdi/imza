#pragma once

#include "common/subsystem.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "frontends/acp/protocol.h"
#include "frontends/acp/updates.h"
#include "app/application_state.h"
#include "common/imza_signal.h"
#include "platform/file_lock.h"

namespace imza::acp {

class AcpInterface final : public Subsystem {
public:
    AcpInterface(ApplicationState& root, Config config);
    ~AcpInterface() override { stop(); }
    void stop() override;
    PermissionStore::Snapshot session_grants(const std::string& session_id);

    using WriteFn = std::function<void(std::string_view)>;
    void set_writer(WriteFn write);

    void handle_request(
        const JsonValue& id, std::string_view method, const JsonValue& params);
    void handle_notification(std::string_view method, const JsonValue& params);
    void handle_response(const Message& message);

    JsonValue call_client(
        std::string_view method, const JsonValue& params, bool& cancelled);

private:
    struct AcpSession {
        std::string id;
        std::shared_ptr<ApplicationState> state;
        UpdateBuilder updates;
        std::int64_t message_id = 1;
        std::optional<std::int64_t> pending_client_call;
        std::promise<JsonValue> client_reply;
        bool awaiting_reply = false;
        std::optional<FileLock> lock;
        std::string sent_config_options;
        std::vector<std::pair<int, std::string>> pushed_documents;
        std::vector<std::string> advertised_skills;
        bool skills_advertised = false;
        // Separate lock: touched both under _mutex and from environment workers.
        std::mutex advertised_mutex;
        // Declared last so subscriptions disconnect before state destroys.
        Signal<>::Subscription mode_subscription;
        Signal<>::Subscription title_subscription;
        Signal<>::Subscription todo_subscription;
        Signal<>::Subscription documents_subscription;
        Signal<>::Subscription skills_subscription;
        Signal<>::Subscription compaction_subscription;
        Signal<>::Subscription usage_subscription;
        Signal<const std::string&>::Subscription notice_subscription;
        Signal<const std::string&>::Subscription error_subscription;
        Signal<>::Subscription provider_subscription;
    };

    std::shared_ptr<AcpSession> find_session(const std::string& id);
    void push(const std::string& session_id,
        const std::function<std::string(AcpSession&)>& build);
    void push_frames(const std::string& session_id,
        const std::function<std::vector<std::string>(AcpSession&)>& build);
    void reply(const JsonValue& id, const JsonValue& result);
    void reply_error(const JsonValue& id, int code, std::string_view message,
        const std::string& session_id = { });

    void handle_initialize(const JsonValue& id, const JsonValue& params);
    bool require_initialized(const JsonValue& id, std::string_view method);
    void handle_session_new(const JsonValue& id, const JsonValue& params);
    void handle_session_load(
        const JsonValue& id, std::string_view method, const JsonValue& params);
    void handle_session_prompt(const JsonValue& id, const JsonValue& params);
    void run_prompt_turn(const JsonValue& id,
        std::shared_ptr<AcpSession> session, std::string text,
        std::vector<Attachment> attachments);
    void handle_session_list(const JsonValue& id, const JsonValue& params);
    bool accept_cwd(const JsonValue& id, const JsonValue& params);
    void handle_session_delete(const JsonValue& id, const JsonValue& params);
    void handle_session_close(const JsonValue& id, const JsonValue& params);
    void handle_set_config_option(
        const JsonValue& id, const JsonValue& params, std::string_view method);

    std::future<ModalResult> request_modal(
        AcpSession& session, ModalPayload payload);

    void install_observer(AcpSession& session);
    std::optional<std::string> stream_frame(
        AcpSession& session, const StreamEvent& event);
    void send_usage_update_for(const std::string& session_id);
    void send_notice_for(const std::string& session_id, const char* severity,
        const std::string& message);
    // send_* require _mutex held; reply()/reply_error() acquire _mutex
    // themselves (non-recursive) and must be called outside the lock.
    void send_available_commands(AcpSession& session);
    JsonValue available_commands_payload(AcpSession& session);
    void send_config_options(AcpSession& session);
    void send_available_commands_for(const std::string& session_id);
    void send_config_options_for(const std::string& session_id);
    std::vector<ConfigOption> config_options_for(AcpSession& session);
    void fill_session_state(const std::string& session_id, JsonValue& result);

    ApplicationState& _root;
    Config _config;
    WriteFn _write;
    std::mutex _mutex;
    std::map<std::string, std::shared_ptr<AcpSession>> _sessions;
    WorkerPool _prompt_workers;
    std::int64_t _next_client_call = 1;
    bool _elicitation_form         = false;
    bool _compaction_capable       = false;
    bool _notices_capable          = false;
    bool _boolean_options          = false;
    bool _initialized              = false;
    std::string _client_label      = std::string(ACP_UNNAMED_CLIENT);
};

} // namespace imza::acp
