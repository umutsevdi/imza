#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/tool_call.h"
#include "common/types.h"
#include "network/chat.h"

namespace imza {

struct StreamEvent {
    enum class Kind {
        CONTENT_DELTA,
        TOOL_CALL_START,
        TOOL_CALL,
        DONE,
        ERROR,
        USAGE,
        CONNECTED,
        REASONING
    };
    Kind kind = Kind::CONTENT_DELTA;
    std::string text;
    Status error = Status::OK;
    ToolCallRequest tool_call;
    Usage usage { };
    std::string thinking_signature;
};

StreamEvent make_delta_event(std::string text);
StreamEvent make_tool_call_start_event(ToolCallRequest request);
StreamEvent make_tool_call_event(ToolCallRequest request);
StreamEvent make_done_event();
StreamEvent make_error_event(Status error, std::string message = "");
StreamEvent make_usage_event(Usage usage);
StreamEvent make_connected_event();
StreamEvent make_reasoning_event(std::string text, std::string signature = "");

enum class AuthType {
    BEARER,
    ANTHROPIC,
    OPENAI_SUBSCRIPTION,
    // SigV4-signed request over ambient AWS credentials (env keys, IRSA
    // web-identity exchange, or the container credentials endpoint).
    AWS_SIGV4,
    NONE
};

struct Route {
    std::string endpoint;
    std::string api;
    ApiStandard dialect = ApiStandard::OPENAI;
    AuthType auth       = AuthType::BEARER;
    std::string api_key;
    std::string account_id;
    std::string user_agent;
    std::string opencode_session;
    Status error = Status::OK;
    std::string error_message;
};

std::vector<std::string> auth_headers(
    AuthType auth, const std::string& key, const std::string& account_id = { });

// Everything the auth layer may need: SigV4 signs method, path, query,
// selected headers, and the payload hash, so signing happens here rather
// than in auth_headers().
struct RequestContext {
    std::string method;
    std::string url;
    std::string payload;
};

std::vector<std::string> request_headers(const Route& route,
    std::vector<std::string> base, const RequestContext& context = { },
    std::string* error_out = nullptr);

std::optional<std::string> find_http_header(
    const std::vector<std::string>& headers, std::string_view name);

// Resolves ambient AWS credentials (static env keys, then the IRSA
// web-identity exchange, then the container credentials endpoint) with a
// process-wide expiry cache. Empty access key means resolution failed;
// `message` says why.
struct AwsCredentials {
    std::string access_key;
    std::string secret_key;
    std::string session_token;
};
Status resolve_aws_credentials(AwsCredentials& out, std::string* message);
// Drops the cached credentials; the next resolution starts over. Test seam.
void invalidate_aws_credentials();
// Builds the SigV4 Authorization, x-amz-date, and x-amz-security-token
// headers for one request over `credentials`. Region and service come from
// the host (bedrock-runtime.<region>.amazonaws.com, service bedrock).
std::vector<std::string> sigv4_headers(const AwsCredentials& credentials,
    const std::string& method, const std::string& url,
    const std::string& payload);

struct HttpGetOptions {
    std::size_t max_bytes = 0;
    bool* truncated       = nullptr;
    long max_redirs       = 5;
};

struct HttpPostOptions {
    long max_redirs = 5;
    // Raw response header lines ("Name: value") when non-null; HTTP/1.x
    // status lines are excluded.
    std::vector<std::string>* response_headers = nullptr;
};

using HttpChunkCallback = std::function<bool(const char* data, std::size_t n)>;

struct HttpFetchOptions {
    std::string method = "GET";
    std::vector<std::string> headers;
    std::string body;
    long timeout_secs = 30;
    // 0 = uncapped. For downloads, sets CURLOPT_MAXFILESIZE_LARGE too so
    // oversized responses abort at headers with Status::TRUNCATED.
    std::size_t max_bytes = 5 * 1024 * 1024;
    bool download         = false;
    std::function<bool()> interrupted;
};

struct HttpFetchResponse {
    long status_code = 0;
    std::vector<std::string> headers;
    std::string body;
    std::size_t bytes_written = 0;
    bool truncated            = false;
};

// General HTTP(S) request without auto-redirects (caller follows hops through
// policy); pins protocols strictly to http,https.
Status http_fetch(const std::string& url, const HttpFetchOptions& opts,
    HttpFetchResponse& out, const HttpChunkCallback& on_chunk = { },
    std::string* error_out = nullptr);

// Resolves a redirect `location` against `base_url` via libcurl's CURLU.
bool resolve_redirect_url(
    const std::string& base_url, const std::string& location, std::string& out);

// Aborts every in-flight http_* transfer: each perform's progress callback
// sees the bumped generation and returns failure immediately. Used at
// teardown so subsystem stops() can join workers that are mid-request
// instead of waiting out their full timeouts.
void abort_all_transfers();

Status http_get(const std::string& url, const std::vector<std::string>& headers,
    long timeout_secs, std::string& body, long* http_code,
    const HttpGetOptions& opts = { });

Status http_post(const std::string& url,
    const std::vector<std::string>& headers, const std::string& payload,
    long timeout_secs, std::string& body, long* http_code,
    const HttpPostOptions& opts = { });

// Best-effort DELETE; the response body is discarded.
Status http_delete(const std::string& url,
    const std::vector<std::string>& headers, long timeout_secs,
    long* http_code);

// One parsed Server-Sent Event from a streaming GET. Views into transport
// buffers valid only during the callback.
struct SseEvent {
    std::string_view event; // "message" when the server omits it
    std::string_view data;  // accumulated data lines, \n-joined
    std::string_view id;    // empty when the event carried none
    long retry_ms  = 0;     // set when the event carried a retry field
    bool has_retry = false;
};

// Long-lived streaming GET (Server-Sent Events) for MCP notification
// streams. Returns when the server closes the stream, `stop` becomes true
// (Status::CANCELLED), or the transfer fails. Uses a dedicated curl
// handle, so callbacks may run nested HTTP calls. Stall detection aborts
// streams that stay silent for 5 minutes; `http_code` reports the
// response status (405 = no server-initiated stream).
using SseEventCallback = std::function<void(const SseEvent&)>;
Status http_sse_get(const std::string& url,
    const std::vector<std::string>& headers, const std::atomic_bool& stop,
    const SseEventCallback& on_event, const std::string& last_event_id,
    long* http_code);

inline bool http_ok(long code) { return code >= 200 && code < 300; }

using StreamCallback = std::function<void(const StreamEvent&)>;

Status stream(const Route& route, const ChatRequest& req, StreamCallback cb,
    int* retry_after = nullptr);

Status parse_api_error(std::string_view body, std::string& message);

Status classify_failure(
    long code, const std::string& raw, std::string& message);

enum class Capabilities : std::uint8_t {
    NONE  = 0,
    IMAGE = 2 << 0,
    PDF   = 2 << 1,
};

constexpr Capabilities operator|(Capabilities lhs, Capabilities rhs)
{
    return static_cast<Capabilities>(
        static_cast<std::uint8_t>(lhs) | static_cast<std::uint8_t>(rhs));
}

constexpr bool has_capability(
    Capabilities capabilities, Capabilities capability)
{
    return (static_cast<std::uint8_t>(capabilities)
               & static_cast<std::uint8_t>(capability))
        != 0;
}

struct ModelInfo {
    std::string id;
    std::string name;
    std::optional<std::uint64_t> context_length;
    std::optional<Capabilities> capabilities;
};

Status parse_models_response(
    std::string_view body, std::vector<ModelInfo>& out);
Status fetch_models(const Route& route, std::vector<ModelInfo>& out);
// Cheapest request that proves the credential and route work: a one-token
// completion. For providers that serve no model listing. `message` receives
// the provider's own error text when it rejects the request.
Status verify_route(
    const Route& route, std::string_view model, std::string* message = nullptr);

} // namespace imza
