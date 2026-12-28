#include "common/util.h"
#include "common/json.h"
#include "network/json_io.h"
#include "network/network.h"
#include "network/sse_parse.h"

#include <curl/curl.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cstring>
#include <mutex>
#include <optional>
#include <string_view>

namespace imza {

std::vector<std::string> auth_headers(
    AuthType auth, const std::string& key, const std::string& account_id)
{
    if (auth == AuthType::NONE || key.empty()) {
        return { };
    }
    if (auth == AuthType::ANTHROPIC) {
        return { "x-api-key: " + key, "anthropic-version: 2023-06-01" };
    }
    if (auth == AuthType::OPENAI_SUBSCRIPTION) {
        std::vector<std::string> headers = {
            "Authorization: Bearer " + key,
            "originator: codex_cli_rs",
        };
        if (!account_id.empty()) {
            headers.push_back("ChatGPT-Account-Id: " + account_id);
        }
        return headers;
    }
    return { "Authorization: Bearer " + key };
}

std::vector<std::string> request_headers(const Route& route,
    std::vector<std::string> base, const RequestContext& context,
    std::string* error_out)
{
    if (!route.user_agent.empty()) {
        base.push_back(route.user_agent);
    }
    if (route.auth == AuthType::AWS_SIGV4) {
        AwsCredentials credentials;
        std::string message;
        if (resolve_aws_credentials(credentials, &message) != Status::OK) {
            if (error_out != nullptr) {
                *error_out = std::move(message);
            }
            return { };
        }
        for (auto& h : sigv4_headers(credentials,
                 context.method.empty() ? "POST" : context.method, context.url,
                 context.payload)) {
            base.push_back(std::move(h));
        }
        return base;
    }
    for (auto& h : auth_headers(route.auth, route.api_key, route.account_id)) {
        base.push_back(std::move(h));
    }
    return base;
}

std::optional<std::string> find_http_header(
    const std::vector<std::string>& headers, std::string_view name)
{
    for (const std::string& raw : headers) {
        const std::size_t colon = raw.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        if (iequal(std::string_view(raw).substr(0, colon), name)) {
            return std::string(trim(std::string_view(raw).substr(colon + 1)));
        }
    }
    return std::nullopt;
}

namespace {

    struct BodySink {
        std::string* body                 = nullptr;
        const HttpChunkCallback* on_chunk = nullptr;
        std::size_t cap                   = 0;
        std::size_t written               = 0;
        bool hit_cap                      = false;
        bool aborted                      = false;
    };

    size_t append_body(char* ptr, size_t, size_t n, void* userdata)
    {
        auto* sink = static_cast<BodySink*>(userdata);
        if (sink->cap != 0 && sink->written + n > sink->cap) {
            sink->hit_cap = true;
            return 0;
        }
        if (sink->on_chunk != nullptr) {
            if (!(*sink->on_chunk)(ptr, n)) {
                sink->aborted = true;
                return 0;
            }
        } else if (sink->body != nullptr) {
            sink->body->append(ptr, n);
        }
        sink->written += n;
        return n;
    }

    size_t capture_headers(char* ptr, size_t size, size_t nmemb, void* userdata)
    {
        auto* out          = static_cast<std::vector<std::string>*>(userdata);
        const size_t total = size * nmemb;
        std::string line(ptr, total);
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
            line.pop_back();
        }
        // Status lines (one per redirect hop) are not headers.
        if (!line.empty() && !line.starts_with("HTTP/")) {
            out->push_back(std::move(line));
        }
        return total;
    }

    struct CurlHandle {
        CURL* value = curl_easy_init();

        ~CurlHandle()
        {
            if (value != nullptr) {
                curl_easy_cleanup(value);
            }
        }
    };

    constexpr long CONNECT_TIMEOUT_SECS    = 10;
    constexpr long STALL_LIMIT_BYTES_PER_S = 1;
    // 5 minutes of silence aborts idle notification streams.
    constexpr long STALL_WINDOW_SECS = 300;

    struct SlistGuard {
        curl_slist* value = nullptr;

        ~SlistGuard()
        {
            if (value != nullptr) {
                curl_slist_free_all(value);
            }
        }
    };

    // Easy handles are pooled per process instead of per thread with
    // cleanup at thread exit: curl_easy_cleanup tears down the handle's
    // threaded-DNS worker pool by joining threads, and on Windows a TLS
    // destructor runs that join while holding the loader lock - the pool
    // workers wait for the same lock to exit, so the join never returns.
    // Returning a handle to the pool only moves a pointer, so thread
    // teardown can never block; idle handles live until process exit.
    struct HandlePool {
        std::mutex mutex;
        std::vector<CURL*> idle;

        CURL* take()
        {
            {
                std::lock_guard lock(mutex);
                if (!idle.empty()) {
                    CURL* handle = idle.back();
                    idle.pop_back();
                    return handle;
                }
            }
            return curl_easy_init();
        }

        void give_back(CURL* handle)
        {
            std::lock_guard lock(mutex);
            idle.push_back(handle);
        }
    };

    HandlePool& handle_pool()
    {
        // Never destroyed: the main thread's borrowed handle outlives
        // function-local statics' own destruction at process teardown.
        static HandlePool* pool = new HandlePool { };
        return *pool;
    }

    struct BorrowedHandle {
        CURL* value;

        BorrowedHandle()
            : value(handle_pool().take())
        {
        }

        ~BorrowedHandle()
        {
            if (value != nullptr) {
                handle_pool().give_back(value);
            }
        }

        BorrowedHandle(const BorrowedHandle&)            = delete;
        BorrowedHandle& operator=(const BorrowedHandle&) = delete;
    };

    CURL* reuse_handle()
    {
        static thread_local BorrowedHandle handle;
        return handle.value;
    }

    // Cooperative cancellation: tearing the application down must not wait
    // out a full transfer timeout for every in-flight request. Each perform
    // snapshots the generation; bumping it makes every progress callback
    // abort its transfer, which returns CURLE_ABORTED_BY_CALLBACK to the
    // owning worker and lets joins complete.
    std::atomic<std::uint64_t> transfer_generation { 0 };
    thread_local std::uint64_t transfer_generation_snapshot = 0;

    int transfer_progress(void* ud, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
    {
        if (transfer_generation != transfer_generation_snapshot) {
            return 1;
        }
        const auto* interrupted
            = static_cast<const std::function<bool()>*>(ud);
        return (interrupted != nullptr && *interrupted && (*interrupted)())
            ? 1
            : 0;
    }

    curl_slist* build_header_list(const std::vector<std::string>& headers)
    {
        curl_slist* list = nullptr;
        for (const auto& h : headers) {
            list = curl_slist_append(list, h.c_str());
        }
        return list;
    }

    Status perform_core(const std::string& url, std::string_view method_sv,
        const std::vector<std::string>& headers, std::string_view payload,
        long timeout_secs, long max_redirs, BodySink& sink,
        bool auto_decompress, bool enforce_max_filesize,
        const std::function<bool()>* interrupted,
        std::vector<std::string>* response_headers, long* http_code,
        bool* truncated, std::string* error_out)
    {
        CURL* handle = reuse_handle();
        if (!handle) {
            return Status::NETWORK_ERROR;
        }
        const SlistGuard list { build_header_list(headers) };
        char errbuf[CURL_ERROR_SIZE] = { };

        curl_easy_reset(handle);
        curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
#if LIBCURL_VERSION_NUM >= 0x075500
        curl_easy_setopt(handle, CURLOPT_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(handle, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
        curl_easy_setopt(handle, CURLOPT_PROTOCOLS,
            static_cast<long>(CURLPROTO_HTTP | CURLPROTO_HTTPS));
        curl_easy_setopt(handle, CURLOPT_REDIR_PROTOCOLS,
            static_cast<long>(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
        curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT,
            std::min(timeout_secs, CONNECT_TIMEOUT_SECS));
        curl_easy_setopt(handle, CURLOPT_TIMEOUT, timeout_secs);
        curl_easy_setopt(
            handle, CURLOPT_FOLLOWLOCATION, max_redirs > 0 ? 1L : 0L);
        if (max_redirs > 0) {
            curl_easy_setopt(handle, CURLOPT_MAXREDIRS, max_redirs);
        }
        if (auto_decompress) {
            curl_easy_setopt(handle, CURLOPT_ACCEPT_ENCODING, "");
        }
        if (enforce_max_filesize && sink.cap > 0) {
            curl_easy_setopt(handle, CURLOPT_MAXFILESIZE_LARGE,
                static_cast<curl_off_t>(sink.cap));
        }
        curl_easy_setopt(handle, CURLOPT_URL, url.c_str());
        curl_easy_setopt(handle, CURLOPT_HTTPHEADER, list.value);
        const std::string method(method_sv.empty() ? "GET" : method_sv);
        if (method == "GET") {
            curl_easy_setopt(handle, CURLOPT_HTTPGET, 1L);
        } else if (method == "HEAD") {
            curl_easy_setopt(handle, CURLOPT_NOBODY, 1L);
        } else {
            curl_easy_setopt(handle, CURLOPT_CUSTOMREQUEST, method.c_str());
            if (!payload.empty() || method == "POST" || method == "PUT"
                || method == "PATCH") {
                curl_easy_setopt(handle, CURLOPT_POSTFIELDS, payload.data());
                curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE,
                    static_cast<long>(payload.size()));
            }
        }
        curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, append_body);
        curl_easy_setopt(handle, CURLOPT_WRITEDATA, &sink);
        curl_easy_setopt(handle, CURLOPT_ERRORBUFFER, errbuf);
        transfer_generation_snapshot = transfer_generation.load();
        curl_easy_setopt(handle, CURLOPT_XFERINFOFUNCTION, transfer_progress);
        curl_easy_setopt(handle, CURLOPT_XFERINFODATA,
            const_cast<std::function<bool()>*>(interrupted));
        curl_easy_setopt(handle, CURLOPT_NOPROGRESS, 0L);
        if (response_headers != nullptr) {
            curl_easy_setopt(handle, CURLOPT_HEADERFUNCTION, capture_headers);
            curl_easy_setopt(handle, CURLOPT_HEADERDATA, response_headers);
        }

        const CURLcode res = curl_easy_perform(handle);
        long code          = 0;
        curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &code);
        if (http_code != nullptr) {
            *http_code = code;
        }
        if (res == CURLE_OK) {
            return Status::OK;
        }
        if (res == CURLE_FILESIZE_EXCEEDED
            || (res == CURLE_WRITE_ERROR && sink.hit_cap)) {
            if (truncated != nullptr) {
                *truncated = true;
            }
            return enforce_max_filesize ? Status::TRUNCATED : Status::OK;
        }
        if (res == CURLE_ABORTED_BY_CALLBACK || sink.aborted) {
            return Status::CANCELLED;
        }
        if (error_out != nullptr) {
            *error_out = errbuf[0] != '\0' ? errbuf : curl_easy_strerror(res);
        }
        return res == CURLE_OPERATION_TIMEDOUT ? Status::TIMEOUT
                                               : Status::NETWORK_ERROR;
    }

} // namespace

void abort_all_transfers()
{
    // Every in-flight perform aborts on its next progress tick; new
    // transfers started after this call snapshot the bumped generation and
    // run normally until the next abort request.
    transfer_generation.fetch_add(1);
}

Status http_get(const std::string& url, const std::vector<std::string>& headers,
    long timeout_secs, std::string& body, long* http_code,
    const HttpGetOptions& opts)
{
    BodySink sink { .body = &body, .cap = opts.max_bytes };
    return perform_core(url, "GET", headers, { }, timeout_secs, opts.max_redirs,
        sink, false, false, nullptr, nullptr, http_code, opts.truncated,
        nullptr);
}

Status http_post(const std::string& url,
    const std::vector<std::string>& headers, const std::string& payload,
    long timeout_secs, std::string& body, long* http_code,
    const HttpPostOptions& opts)
{
    BodySink sink { .body = &body };
    return perform_core(url, "POST", headers, payload, timeout_secs,
        opts.max_redirs, sink, false, false, nullptr, opts.response_headers,
        http_code, nullptr, nullptr);
}

Status http_delete(const std::string& url,
    const std::vector<std::string>& headers, long timeout_secs, long* http_code)
{
    BodySink sink;
    return perform_core(url, "DELETE", headers, { }, timeout_secs, 0, sink,
        false, false, nullptr, nullptr, http_code, nullptr, nullptr);
}

Status http_fetch(const std::string& url, const HttpFetchOptions& opts,
    HttpFetchResponse& out, const HttpChunkCallback& on_chunk,
    std::string* error_out)
{
    out = { };
    BodySink sink {
        .body     = on_chunk ? nullptr : &out.body,
        .on_chunk = on_chunk ? &on_chunk : nullptr,
        .cap      = opts.max_bytes,
    };
    const Status st = perform_core(url, opts.method, opts.headers, opts.body,
        opts.timeout_secs, 0, sink, !opts.download, opts.download,
        opts.interrupted ? &opts.interrupted : nullptr, &out.headers,
        &out.status_code, &out.truncated, error_out);
    out.bytes_written = sink.written;
    return st;
}

bool resolve_redirect_url(
    const std::string& base_url, const std::string& location, std::string& out)
{
    CURLU* u = curl_url();
    if (u == nullptr) {
        return false;
    }
    bool ok = curl_url_set(u, CURLUPART_URL, base_url.c_str(), 0) == CURLUE_OK
        && curl_url_set(u, CURLUPART_URL, location.c_str(), 0) == CURLUE_OK;
    if (ok) {
        char* resolved = nullptr;
        if (curl_url_get(u, CURLUPART_URL, &resolved, 0) == CURLUE_OK
            && resolved != nullptr) {
            out = resolved;
            curl_free(resolved);
        } else {
            ok = false;
        }
    }
    curl_url_cleanup(u);
    return ok;
}

namespace {

    template <typename T>
    void parse_status_line(std::string_view line, T& status)
    {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
            line.remove_suffix(1);
        }
        if (line.starts_with("HTTP/")) {
            const auto sp = line.find(' ');
            if (sp != std::string_view::npos) {
                std::string_view v = line.substr(sp + 1);
                std::from_chars(v.data(), v.data() + v.size(), status);
            }
        }
    }

    // Extracts complete lines (LF or CRLF) from `buf` from `start` on and
    // passes each to `consume`; returns the absolute position after the
    // last consumed line. Stops early when `consume` returns false.
    template <typename Consume>
    std::size_t consume_sse_lines(
        const std::string& buf, std::size_t start, Consume&& consume)
    {
        std::size_t pos = start;
        while (true) {
            const std::size_t nl = buf.find('\n', pos);
            if (nl == std::string::npos) {
                break;
            }
            std::string_view line(buf.data() + pos, nl - pos);
            if (!line.empty() && line.back() == '\r') {
                line.remove_suffix(1);
            }
            if (!consume(line)) {
                return nl + 1;
            }
            pos = nl + 1;
        }
        return pos;
    }

    // For "field: value" SSE lines: the value with one optional leading
    // space stripped; nullopt when the line is a different field.
    std::optional<std::string_view> sse_field_value(
        std::string_view line, std::string_view prefix)
    {
        if (!line.starts_with(prefix)) {
            return std::nullopt;
        }
        std::string_view v = line.substr(prefix.size());
        if (!v.empty() && v.front() == ' ') {
            v = v.substr(1);
        }
        return v;
    }

    // Shared SSE field accumulation: data/event/id/retry fields gather until
    // a blank line completes the block. Both the notification stream and the
    // provider stream feed lines through this.
    struct SseLineState {
        std::string event;
        std::string data;
        std::string id;
        long retry_ms  = 0;
        bool has_retry = false;

        bool empty() const { return event.empty() && data.empty(); }

        // Returns true when the line completes a block (a blank line).
        bool feed(std::string_view line)
        {
            if (line.empty()) {
                return true;
            }
            if (const auto d = sse_field_value(line, "data:")) {
                if (!data.empty()) {
                    data += "\n";
                }
                data.append(*d);
            } else if (const auto e = sse_field_value(line, "event:")) {
                event.assign(*e);
            } else if (const auto i = sse_field_value(line, "id:")) {
                id.assign(*i);
            } else if (const auto r = sse_field_value(line, "retry:")) {
                long value = 0;
                if (std::from_chars(r->data(), r->data() + r->size(), value).ec
                    == std::errc { }) {
                    retry_ms  = value;
                    has_retry = true;
                }
            }
            // Comment (":...") and unknown fields are ignored per the spec.
            return false;
        }

        void reset()
        {
            event.clear();
            data.clear();
            id.clear();
            retry_ms  = 0;
            has_retry = false;
        }
    };

    // Incremental SSE parser for the notification stream.
    struct SseLineBuffer {
        std::string buf;
        std::size_t consumed = 0;
        SseLineState line;

        template <typename OnBlock>
        void feed(const char* ptr, std::size_t n, OnBlock&& on_block)
        {
            buf.append(ptr, n);
            consumed = consume_sse_lines(
                buf, consumed, [&](std::string_view raw_line) {
                    if (line.feed(raw_line)) {
                        const bool keep_going = on_block(line);
                        line.reset();
                        return keep_going;
                    }
                    return true;
                });
            if (consumed > buf.size() / 2) {
                buf.erase(0, consumed);
                consumed = 0;
            }
        }
    };

    void configure_stream_curl(
        CURL* curl, const std::string& url, curl_slist* headers)
    {
        curl_easy_reset(curl);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, CONNECT_TIMEOUT_SECS);
        curl_easy_setopt(
            curl, CURLOPT_LOW_SPEED_LIMIT, STALL_LIMIT_BYTES_PER_S);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, STALL_WINDOW_SECS);
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    }

    struct SseStreamCtx {
        const std::atomic_bool* stop     = nullptr;
        const SseEventCallback* on_event = nullptr;
        std::uint64_t generation         = 0;
        SseLineBuffer buffer;
    };

    size_t sse_write_callback(char* ptr, size_t, size_t n, void* userdata)
    {
        auto* ctx = static_cast<SseStreamCtx*>(userdata);
        ctx->buffer.feed(ptr, n, [ctx](const SseLineState& line) {
            if (!line.empty() && ctx->on_event != nullptr) {
                const SseEvent event { line.event.empty()
                        ? std::string_view("message")
                        : std::string_view(line.event),
                    line.data, line.id, line.retry_ms, line.has_retry };
                (*ctx->on_event)(event);
            }
            return true;
        });
        return n;
    }

    int sse_progress_callback(
        void* userdata, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
    {
        const auto* ctx = static_cast<const SseStreamCtx*>(userdata);
        return (ctx->stop != nullptr && ctx->stop->load())
                || transfer_generation.load() != ctx->generation
            ? 1
            : 0;
    }

} // namespace

Status http_sse_get(const std::string& url,
    const std::vector<std::string>& headers, const std::atomic_bool& stop,
    const SseEventCallback& on_event, const std::string& last_event_id,
    long* http_code)
{
    // Dedicated handle: event callbacks may run nested HTTP calls (e.g.
    // answering a server ping) and must not re-enter reuse_handle().
    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        return Status::NETWORK_ERROR;
    }
    CurlHandle guard { curl };

    std::vector<std::string> header_strs = headers;
    if (!last_event_id.empty()) {
        header_strs.push_back("Last-Event-ID: " + last_event_id);
    }
    const SlistGuard list { build_header_list(header_strs) };
    SseStreamCtx ctx;
    ctx.stop       = &stop;
    ctx.on_event   = &on_event;
    ctx.generation = transfer_generation.load();

    configure_stream_curl(curl, url, list.value);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, sse_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, sse_progress_callback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);

    const CURLcode res = curl_easy_perform(curl);
    long code          = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    if (http_code != nullptr) {
        *http_code = code;
    }
    if (res == CURLE_ABORTED_BY_CALLBACK) {
        return Status::CANCELLED;
    }
    if (res != CURLE_OK) {
        // Stall aborts surface as CURLE_OPERATION_TIMEDOUT; the caller
        // treats both like a closed stream and reconnects.
        return res == CURLE_OPERATION_TIMEDOUT ? Status::TIMEOUT
                                               : Status::NETWORK_ERROR;
    }
    return Status::OK;
}

extern const Provider openai_provider;
extern const Provider openai_responses_provider;
extern const Provider anthropic_provider;

namespace {

    constexpr std::size_t RAW_CAP = 16 * 1024;

    struct StreamCtx {
        const Provider* provider = nullptr;
        StreamCallback cb;
        ParseState parse_state;
        SseLineBuffer buffer;
        std::string raw;
        std::vector<StreamEvent> outs;
        const ChatRequest* req   = nullptr;
        std::uint64_t generation = 0;
        int retry_after          = 0;
        int http_status          = 0;
        bool connected           = false;
    };

    void mark_connected(StreamCtx& ctx)
    {
        if (ctx.connected || !http_ok(ctx.http_status)) {
            return;
        }
        ctx.connected = true;
        ctx.cb(make_connected_event());
    }

    size_t header_callback(char* ptr, size_t size, size_t nmemb, void* userdata)
    {
        auto* ctx          = static_cast<StreamCtx*>(userdata);
        const size_t total = size * nmemb;
        std::string_view line(ptr, total);
        parse_status_line(line, ctx->http_status);
        constexpr std::string_view key = "retry-after:";
        if (istarts_with(line, key)) {
            std::string_view v = trim(line.substr(key.size()));
            ctx->retry_after   = 0;
            std::from_chars(v.data(), v.data() + v.size(), ctx->retry_after);
        }
        mark_connected(*ctx);
        return total;
    }

    size_t write_callback(char* ptr, size_t, size_t n, void* userdata)
    {
        auto* ctx = static_cast<StreamCtx*>(userdata);
        if (ctx->parse_state.terminal) {
            return n;
        }
        if (ctx->raw.size() < RAW_CAP) {
            ctx->raw.append(ptr, std::min(n, RAW_CAP - ctx->raw.size()));
        }
        mark_connected(*ctx);
        ctx->buffer.feed(ptr, n, [ctx](const SseLineState& line) {
            if (!line.empty()) {
                ctx->outs.clear();
                ctx->provider->parse(
                    ctx->parse_state, line.event, line.data, ctx->outs);
                for (auto& ev : ctx->outs) {
                    ctx->cb(ev);
                }
            }
            return !ctx->parse_state.terminal;
        });
        return n;
    }

    int progress_callback(
        void* userdata, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
    {
        const auto* ctx = static_cast<const StreamCtx*>(userdata);
        return (ctx->req && ctx->req->interrupted && ctx->req->interrupted())
                || ctx->parse_state.terminal
                || transfer_generation.load() != ctx->generation
            ? 1
            : 0;
    }

} // namespace

Status classify_failure(long code, const std::string& raw, std::string& message)
{
    Status st = parse_api_error(raw, message);
    if (code == 429) {
        st = Status::RATE_LIMITED;
    } else if (code == 402) {
        st = Status::BUDGET_EXCEEDED;
    } else if (code == 408 || code == 409 || code >= 500) {
        // Transient server-side failures; the turn runner may retry them
        // before any stream data arrives.
        st = Status::SERVER_ERROR;
    } else if (st == Status::OK) {
        st = Status::API_ERROR;
    }
    if (message.empty()) {
        message = "HTTP " + std::to_string(code);
    }
    return st;
}

Status stream(const Route& route, const ChatRequest& req, StreamCallback cb,
    int* retry_after)
{
    if (route.error != Status::OK) {
        cb(make_error_event(route.error, route.error_message));
        return route.error;
    }
    const Provider& provider = get_provider(route);
    const std::string body   = provider.build(req);
    const std::string& url   = route.endpoint;

    std::string auth_error;
    std::vector<std::string> header_strs = request_headers(
        route, stream_headers(), { "POST", route.endpoint, body }, &auth_error);
    if (!auth_error.empty()) {
        cb(make_error_event(Status::CONFIG_ERROR, auth_error));
        return Status::CONFIG_ERROR;
    }
    if (!route.opencode_session.empty()) {
        header_strs.push_back("x-opencode-session: " + route.opencode_session);
    }
    const SlistGuard list { build_header_list(header_strs) };

    StreamCtx ctx;
    ctx.provider   = &provider;
    ctx.cb         = std::move(cb);
    ctx.req        = &req;
    ctx.generation = transfer_generation.load();
    CURL* curl     = reuse_handle();
    if (!curl) {
        return Status::NETWORK_ERROR;
    }

    char errbuf[CURL_ERROR_SIZE] = { };
    configure_stream_curl(curl, url, list.value);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(
        curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_callback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);

    const CURLcode res = curl_easy_perform(curl);

    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);

    if (res == CURLE_ABORTED_BY_CALLBACK && req.interrupted
        && req.interrupted()) {
        return Status::OK;
    }
    if (ctx.parse_state.terminal) {
        return Status::OK;
    }
    if (res != CURLE_OK) {
        std::string detail(
            errbuf[0] != '\0' ? errbuf : curl_easy_strerror(res));
        // LOW_SPEED aborts surface as CURLE_OPERATION_TIMEDOUT; retryable.
        const Status st = res == CURLE_OPERATION_TIMEDOUT
            ? Status::TIMEOUT
            : Status::NETWORK_ERROR;
        ctx.cb(make_error_event(st, std::move(detail)));
        return st;
    }
    if (code >= 400) {
        std::string message;
        const Status st = classify_failure(code, ctx.raw, message);
        ctx.cb(make_error_event(st, std::move(message)));
        if (retry_after) {
            *retry_after = ctx.retry_after;
        }
        return st;
    }
    if (retry_after) {
        *retry_after = ctx.retry_after;
    }
    return Status::OK;
}

Provider get_provider(const Route& route)
{
    struct Entry {
        ApiStandard dialect;
        const Provider* provider;
    };
    static constexpr Entry TABLE[] = {
        { ApiStandard::ANTHROPIC, &anthropic_provider },
        { ApiStandard::OPENAI_RESPONSES, &openai_responses_provider },
        { ApiStandard::OPENAI, &openai_provider },
    };
    for (const Entry& entry : TABLE) {
        if (entry.dialect == route.dialect) {
            return *entry.provider;
        }
    }
    return openai_provider;
}

void apply_reasoning_dialect(
    ChatRequest& request, ApiStandard dialect, std::string_view effort)
{
    if (dialect == ApiStandard::ANTHROPIC) {
        request.reasoning_effort.reset();
        request.thinking_budget = effort == "low" ? 2000
            : effort == "high"                    ? 16000
                                                  : 8000;
    } else {
        request.thinking_budget.reset();
        request.reasoning_effort = to_wire_effort(effort);
    }
}

namespace {

    bool icontains_joined(
        std::string_view kind, std::string_view msg, std::string_view needle)
    {
        return icontains(kind, needle) || icontains(msg, needle)
            || icontains(std::string(kind) + " " + std::string(msg), needle);
    }

} // namespace

Status parse_api_error(std::string_view body, std::string& message)
{
    message.clear();
    // The "error" member is polymorphic on the wire (object, string, or
    // absent), which reflection can't express in one struct; keep the
    // dynamic read for this genuinely variant payload.
    const JsonValue root = parse_json(body);
    if (!root.is_object()) {
        return Status::OK;
    }
    std::string msg;
    std::string kind;
    const JsonValue* err = find_member(root, "error");
    if (err != nullptr && err->is_object()) {
        msg  = json_string_member(*err, "message");
        kind = json_string_member(*err, "type");
        if (kind.empty()) {
            kind = json_string_member(*err, "code");
        }
    } else if (err != nullptr && err->is_string()) {
        msg = err->as<std::string>();
    } else {
        msg = json_string_member(root, "message");
    }
    if (msg.empty() && kind.empty()) {
        return Status::OK;
    }
    const auto matches = [&](std::string_view needle) {
        return icontains_joined(kind, msg, needle);
    };
    Status st = Status::API_ERROR;
    if (matches("rate") || matches("too many")) {
        st = Status::RATE_LIMITED;
    } else if (matches("quota") || matches("balance") || matches("credit")
        || matches("insufficient") || matches("billing")) {
        st = Status::BUDGET_EXCEEDED;
    }
    message = std::move(msg);
    return st;
}

} // namespace imza
