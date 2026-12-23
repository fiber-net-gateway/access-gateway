#include "ProxyExecutor.h"
#include "../observability/AccessLogChannel.h"
#include "../observability/AccessLogLine.h"
#include "../observability/AccessRequestTelemetry.h"
#include "PrefetchedRequestBody.h"

#include <fiber/async/TaskSelect.h>
#include <fiber/async/WhenAny.h>
#include <fiber/common/Assert.h>
#include <fiber/event/EventLoop.h>
#include <fiber/http/ClientHttp1Exchange.h>
#include <fiber/http/Http1ClientConnection.h>
#include <fiber/http/HttpBodyPipe.h>
#include <fiber/http/HttpBodySpec.h>
#include <fiber/http/HttpExchange.h>
#include <fiber/http/HttpHeaderHash.h>
#include <fiber/http/HttpHeaders.h>
#include <fiber/http/HttpProxyCore.h>
#include <fiber/http/HttpResponseWriter.h>
#include <fiber/http/HttpWebSocketProxy.h>
#include "ProxyRequestPlan.h"
#include "ProxyResponsePlan.h"

#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <limits>
#include <optional>
#include <string>
#include <utility>

namespace fiber::access_server {
namespace {

constexpr std::string_view kTraceCluster = "HI-TRACE-CLUSTER";
constexpr std::string_view kB3TraceIdHeader = "X-B3-TraceId";
constexpr std::string_view kRealIpHeader = "X-Real-IP";
constexpr std::string_view kAccelBufferingHeader = "X-Accel-Buffering";
constexpr std::string_view kAccelBufferingHeaderLowcase = "x-accel-buffering";
constexpr std::uint64_t kAccelBufferingHeaderHash = http::http_header_name_hash(kAccelBufferingHeaderLowcase);
constexpr std::size_t kMaxJavaAttempts = 4;

enum class ProxyFailurePhase : std::uint8_t {
    NoUpstreamHosts,
    UpstreamCircuitOpen,
    InvalidSelection,
    ResolveUpstream,
    PoolShutdown,
    Connect,
    Tls,
    BuildHeaders,
    SendHeader,
    ReadRequestBody,
    RequestBodyTooLarge,
    SendRequestBody,
    ReadResponseHeader,
    ReadResponseBody,
};

struct ProxyFailure {
    ProxyFailurePhase phase = ProxyFailurePhase::Connect;
    common::IoErr io_error = common::IoErr::None;
    const char *message = nullptr;
};

ProxyFailure failure(ProxyFailurePhase phase, const char *message,
                     common::IoErr io_error = common::IoErr::None) noexcept {
    return ProxyFailure{
            .phase = phase,
            .io_error = io_error,
            .message = message,
    };
}

ProxyFailure from_connect_error(const ProxyConnectError &connect_error) noexcept {
    ProxyFailurePhase phase = ProxyFailurePhase::Connect;
    switch (connect_error.code) {
        case ProxyConnectErrorCode::Resolve:
            phase = ProxyFailurePhase::ResolveUpstream;
            break;
        case ProxyConnectErrorCode::PoolShutdown:
            phase = ProxyFailurePhase::PoolShutdown;
            break;
        case ProxyConnectErrorCode::Connect:
            break;
        case ProxyConnectErrorCode::Tls:
            phase = ProxyFailurePhase::Tls;
            break;
    }
    return failure(phase, connect_error.message, connect_error.io_error);
}

ProxyFailure from_select_error(const ProxyAddressSelectError &select_error) noexcept {
    const ProxyFailurePhase phase = select_error.code == ProxyAddressSelectErrorCode::CircuitOpen
                                            ? ProxyFailurePhase::UpstreamCircuitOpen
                                            : ProxyFailurePhase::NoUpstreamHosts;
    return failure(phase, select_error.message, select_error.io_error);
}

// Coarse SRE-facing classification for the dynamic proxy-error series. Empty
// means the phase is not an upstream transport failure (downstream-origin,
// gateway policy, or pre-selection) and must not charge the app dimension.
std::string_view proxy_error_label(ProxyFailurePhase phase, common::IoErr io_error) noexcept {
    switch (phase) {
        case ProxyFailurePhase::ResolveUpstream:
        case ProxyFailurePhase::Connect:
        case ProxyFailurePhase::Tls:
            // Dialing the endpoint includes name resolution; a connect-stage
            // timeout stays in the connect bucket rather than request_timeout.
            return "connect";
        case ProxyFailurePhase::SendHeader:
        case ProxyFailurePhase::SendRequestBody:
        case ProxyFailurePhase::ReadResponseHeader:
        case ProxyFailurePhase::ReadResponseBody:
            return io_error == common::IoErr::TimedOut ? "request_timeout" : "io_err";
        default:
            return {};
    }
}

AccessProxyFailurePhase metric_failure_phase(ProxyFailurePhase phase) noexcept {
    switch (phase) {
        case ProxyFailurePhase::NoUpstreamHosts:
            return AccessProxyFailurePhase::NoUpstreamHosts;
        case ProxyFailurePhase::UpstreamCircuitOpen:
            return AccessProxyFailurePhase::UpstreamCircuitOpen;
        case ProxyFailurePhase::InvalidSelection:
            return AccessProxyFailurePhase::InvalidSelection;
        case ProxyFailurePhase::ResolveUpstream:
            return AccessProxyFailurePhase::ResolveUpstream;
        case ProxyFailurePhase::PoolShutdown:
            return AccessProxyFailurePhase::PoolShutdown;
        case ProxyFailurePhase::Connect:
            return AccessProxyFailurePhase::Connect;
        case ProxyFailurePhase::Tls:
            return AccessProxyFailurePhase::Tls;
        case ProxyFailurePhase::BuildHeaders:
            return AccessProxyFailurePhase::BuildHeaders;
        case ProxyFailurePhase::SendHeader:
            return AccessProxyFailurePhase::SendHeader;
        case ProxyFailurePhase::ReadRequestBody:
            return AccessProxyFailurePhase::ReadRequestBody;
        case ProxyFailurePhase::RequestBodyTooLarge:
            return AccessProxyFailurePhase::RequestBodyTooLarge;
        case ProxyFailurePhase::SendRequestBody:
            return AccessProxyFailurePhase::SendRequestBody;
        case ProxyFailurePhase::ReadResponseHeader:
            return AccessProxyFailurePhase::ReadResponseHeader;
        case ProxyFailurePhase::ReadResponseBody:
            return AccessProxyFailurePhase::ReadResponseBody;
    }
    return AccessProxyFailurePhase::Connect;
}

std::string_view proxy_failure_phase_name(ProxyFailurePhase phase) noexcept {
    switch (phase) {
        case ProxyFailurePhase::NoUpstreamHosts:
            return "no_upstream_hosts";
        case ProxyFailurePhase::UpstreamCircuitOpen:
            return "upstream_circuit_open";
        case ProxyFailurePhase::InvalidSelection:
            return "invalid_selection";
        case ProxyFailurePhase::ResolveUpstream:
            return "resolve_upstream";
        case ProxyFailurePhase::PoolShutdown:
            return "pool_shutdown";
        case ProxyFailurePhase::Connect:
            return "connect";
        case ProxyFailurePhase::Tls:
            return "tls";
        case ProxyFailurePhase::BuildHeaders:
            return "build_headers";
        case ProxyFailurePhase::SendHeader:
            return "send_header";
        case ProxyFailurePhase::ReadRequestBody:
            return "read_request_body";
        case ProxyFailurePhase::RequestBodyTooLarge:
            return "request_body_too_large";
        case ProxyFailurePhase::SendRequestBody:
            return "send_request_body";
        case ProxyFailurePhase::ReadResponseHeader:
            return "read_response_header";
        case ProxyFailurePhase::ReadResponseBody:
            return "read_response_body";
    }
    return "unknown";
}

Exception http_client_error(std::uint32_t status, std::string_view name, std::string_view message) noexcept {
    return Exception{
            .name = name,
            .message = message,
            .status = status,
    };
}

Exception map_proxy_failure(const ProxyFailure &proxy_failure) noexcept {
    switch (proxy_failure.phase) {
        case ProxyFailurePhase::NoUpstreamHosts:
            return http_client_error(503, "UPSTREAM_NO_HOSTS",
                                     proxy_failure.message ? proxy_failure.message : "no upstream hosts are available");
        case ProxyFailurePhase::UpstreamCircuitOpen:
            return http_client_error(503, "UPSTREAM_CIRCUIT_BREAK",
                                     proxy_failure.message ? proxy_failure.message
                                                           : "upstream circuit breaker is open");
        case ProxyFailurePhase::InvalidSelection:
            return Exception::unknown(proxy_failure.message ? proxy_failure.message : "invalid upstream selection");
        case ProxyFailurePhase::ResolveUpstream:
            return http_client_error(503, "HTTP_CLIENT_DNS_ERROR", "dns resolve error");
        case ProxyFailurePhase::PoolShutdown:
        case ProxyFailurePhase::Connect:
            return http_client_error(502, "HTTP_CLIENT_CONNECT_ERROR", "cannot connect to upstream");
        case ProxyFailurePhase::Tls:
            return http_client_error(502, "HTTP_CLIENT_TLS_ERROR", "upstream TLS verification or negotiation failed");
        case ProxyFailurePhase::SendHeader:
        case ProxyFailurePhase::SendRequestBody:
            return http_client_error(502, "SEND_REQUEST_ERROR", "send request error");
        case ProxyFailurePhase::ReadResponseHeader:
            if (proxy_failure.io_error == common::IoErr::TimedOut) {
                return http_client_error(504, "REQUEST_TIMEOUT", "request timeout");
            }
            return http_client_error(502, "HTTP_NO_RESPONSE", "no response");
        case ProxyFailurePhase::ReadResponseBody:
            return http_client_error(502, "HTTP_RESPONSE_ABORT", "upstream response body aborted");
        case ProxyFailurePhase::RequestBodyTooLarge:
            return Exception::request_body_too_large();
        case ProxyFailurePhase::ReadRequestBody:
            return http_client_error(500, "HTTP_CLIENT_ERROR_BODY_SIZE",
                                     "predicated content length is not matched actual content length");
        case ProxyFailurePhase::BuildHeaders:
            return Exception::unknown(proxy_failure.message ? proxy_failure.message : "proxy request failed");
    }
    return Exception::unknown();
}

bool is_upstream_call_failure(ProxyFailurePhase phase) noexcept {
    switch (phase) {
        case ProxyFailurePhase::ResolveUpstream:
        case ProxyFailurePhase::PoolShutdown:
        case ProxyFailurePhase::Connect:
        case ProxyFailurePhase::Tls:
        case ProxyFailurePhase::SendHeader:
        case ProxyFailurePhase::SendRequestBody:
        case ProxyFailurePhase::ReadResponseHeader:
        case ProxyFailurePhase::ReadResponseBody:
            return true;
        case ProxyFailurePhase::NoUpstreamHosts:
        case ProxyFailurePhase::UpstreamCircuitOpen:
        case ProxyFailurePhase::InvalidSelection:
        case ProxyFailurePhase::BuildHeaders:
        case ProxyFailurePhase::ReadRequestBody:
        case ProxyFailurePhase::RequestBodyTooLarge:
            return false;
    }
    return false;
}

Result<void> proxy_failure_result(const ProxyFailure &proxy_failure) noexcept {
    if (proxy_failure.phase == ProxyFailurePhase::BuildHeaders && proxy_failure.io_error == common::IoErr::NoMem) {
        return std::unexpected(Err::from_error(common::IoErr::NoMem));
    }
    if (proxy_failure.phase == ProxyFailurePhase::ReadRequestBody && proxy_failure.io_error != common::IoErr::Invalid) {
        return std::unexpected(Err::from_error(proxy_failure.io_error));
    }
    const Exception exception = map_proxy_failure(proxy_failure);
    return std::unexpected(is_upstream_call_failure(proxy_failure.phase) ? Err::from_upstream_exception(exception)
                                                                         : Err::from_exception(exception));
}

class ProxyAttemptMetricScope final {
public:
    explicit ProxyAttemptMetricScope(AccessRequestTelemetry &telemetry) noexcept : telemetry_(&telemetry) {
        telemetry_->record_proxy_attempt_started();
    }

    ProxyAttemptMetricScope(const ProxyAttemptMetricScope &) = delete;
    ProxyAttemptMetricScope &operator=(const ProxyAttemptMetricScope &) = delete;
    ProxyAttemptMetricScope(ProxyAttemptMetricScope &&) = delete;
    ProxyAttemptMetricScope &operator=(ProxyAttemptMetricScope &&) = delete;

    ~ProxyAttemptMetricScope() noexcept { finish(AccessProxyAttemptResult::Aborted); }

    void completed() noexcept { finish(AccessProxyAttemptResult::Completed); }
    void failed() noexcept { finish(AccessProxyAttemptResult::Failed); }
    void aborted() noexcept { finish(AccessProxyAttemptResult::Aborted); }

private:
    void finish(AccessProxyAttemptResult result) noexcept {
        if (!telemetry_) {
            return;
        }
        telemetry_->record_proxy_attempt_finished(result);
        telemetry_ = nullptr;
    }

    AccessRequestTelemetry *telemetry_ = nullptr;
};

class WebSocketMetricScope final {
public:
    WebSocketMetricScope(AccessRequestTelemetry &telemetry, bool active) noexcept :
        telemetry_(&telemetry), active_(active) {}

    WebSocketMetricScope(const WebSocketMetricScope &) = delete;
    WebSocketMetricScope &operator=(const WebSocketMetricScope &) = delete;
    WebSocketMetricScope(WebSocketMetricScope &&) = delete;
    WebSocketMetricScope &operator=(WebSocketMetricScope &&) = delete;

    ~WebSocketMetricScope() noexcept {
        if (!active_) {
            return;
        }
        if (!handshake_finished_) {
            telemetry_->record_websocket_handshake(AccessWebSocketHandshakeResult::Failed);
        } else if (session_active_) {
            telemetry_->record_websocket_session_finished(AccessWebSocketSessionResult::Aborted);
        }
    }

    void rejected() noexcept {
        if (!active_ || handshake_finished_) {
            return;
        }
        telemetry_->record_websocket_handshake(AccessWebSocketHandshakeResult::Rejected);
        handshake_finished_ = true;
    }

    void accepted() noexcept {
        if (!active_ || handshake_finished_) {
            return;
        }
        telemetry_->record_websocket_handshake(AccessWebSocketHandshakeResult::Accepted);
        telemetry_->record_websocket_session_started();
        handshake_finished_ = true;
        session_active_ = true;
    }

    void closed() noexcept {
        if (!session_active_) {
            return;
        }
        telemetry_->record_websocket_session_finished(AccessWebSocketSessionResult::Closed);
        session_active_ = false;
    }

private:
    AccessRequestTelemetry *telemetry_ = nullptr;
    bool active_ = false;
    bool handshake_finished_ = false;
    bool session_active_ = false;
};

[[nodiscard]] std::chrono::microseconds elapsed_since(const std::chrono::steady_clock::time_point started) noexcept {
    return std::chrono::duration_cast<std::chrono::microseconds>(event::EventLoop::current().now() - started);
}

void record_provider_failure(AccessProviderTransaction &provider, AccessRequestTelemetry &telemetry,
                             ProxyAttemptMetricScope &attempt, const ProxyFailure &proxy_failure,
                             const ProxyUpstreamEndpoint &endpoint) noexcept {
    telemetry.record_proxy_failure(metric_failure_phase(proxy_failure.phase));
    telemetry.record_upstream_failure(proxy_failure.io_error);
    const std::string_view error_label = proxy_error_label(proxy_failure.phase, proxy_failure.io_error);
    if (!error_label.empty()) {
        telemetry.record_proxy_transport_error(endpoint.provider_name, endpoint.host_header, error_label);
    }
    if (is_upstream_call_failure(proxy_failure.phase)) {
        attempt.failed();
    } else {
        attempt.aborted();
    }
    const std::string_view phase = proxy_failure_phase_name(proxy_failure.phase);
    // Stage-attributed CAT events, decoupled from the client-visible mapped
    // Exception: the header-transfer stages share the CALL_ERROR type with the
    // connect family but name the stage (send_req/read_resp); body transfers
    // get a direction+phase type with the io-error cause as the name. Only the
    // connect/DNS/TLS family keeps the Java-exception-named CALL_ERROR.
    switch (proxy_failure.phase) {
        case ProxyFailurePhase::SendHeader:
            provider.fail_with_event("CALL_ERROR", "send_req", phase, proxy_failure.io_error);
            return;
        case ProxyFailurePhase::ReadResponseHeader:
            provider.fail_with_event("CALL_ERROR", "read_resp", phase, proxy_failure.io_error);
            return;
        case ProxyFailurePhase::ReadRequestBody:
        case ProxyFailurePhase::RequestBodyTooLarge:
        case ProxyFailurePhase::SendRequestBody:
            provider.fail_with_event(proxy_failure.phase == ProxyFailurePhase::SendRequestBody ? "ReqBodyErr.Write"
                                                                                               : "ReqBodyErr.Read",
                                     common::io_err_name(proxy_failure.io_error), phase, proxy_failure.io_error);
            return;
        case ProxyFailurePhase::ReadResponseBody:
            provider.fail_with_event("RespBodyErr.Read", common::io_err_name(proxy_failure.io_error), phase,
                                     proxy_failure.io_error);
            return;
        default:
            break;
    }
    if (is_upstream_call_failure(proxy_failure.phase)) {
        provider.call_error(map_proxy_failure(proxy_failure), phase, proxy_failure.io_error);
    } else {
        provider.fail(phase, proxy_failure.io_error);
    }
}

Result<std::optional<std::string_view>> evaluate_proxy_context(std::span<const CompiledTemplateEntry> context,
                                                               TemplateEvaluator evaluator,
                                                               AccessRequestTelemetry &telemetry) {
    std::optional<std::string_view> cluster;
    const std::optional<std::string_view> propagated_cluster = telemetry.trace_context(kTraceCluster);
    if (propagated_cluster && !propagated_cluster->empty()) {
        cluster = *propagated_cluster;
    }
    for (const CompiledTemplateEntry &entry: context) {
        auto value = evaluate_template(entry.value, evaluator);
        if (!value) {
            return std::unexpected(value.error());
        }
        const std::string_view value_view = value->view();
        if (value_view.empty()) {
            telemetry.remove_trace_context(entry.name);
        } else {
            auto stored = telemetry.put_trace_context(entry.name, value_view);
            if (!stored) {
                return std::unexpected(Err::from_error(stored.error()));
            }
        }
        if (entry.name == kTraceCluster) {
            // The evaluated template dies with the loop iteration; the put above copied
            // its value into the request pool, so read that copy back instead.
            cluster = telemetry.trace_context(kTraceCluster);
        }
    }
    return cluster;
}

// Java decider fallback target: the route's configured cluster, usable only
// when a request-specified override exists, the selector is cluster-aware, and
// the two differ (gray-tag or trace-header clusters other than the configured
// one). Static-address selectors report no configured cluster, matching the
// Java deciders running only on the clustered load balancer.
std::optional<std::string_view> cluster_fallback_target(const ProxyAddressSelector &selector,
                                                        const std::optional<std::string_view> &cluster_override,
                                                        const ProxyClusterFallback &fallback) noexcept {
    if (!cluster_override || fallback.should_fallback == nullptr) {
        return std::nullopt;
    }
    const std::optional<std::string_view> configured = selector.configured_cluster();
    if (!configured || configured->empty() || *configured == *cluster_override) {
        return std::nullopt;
    }
    return configured;
}

std::chrono::milliseconds response_header_timeout(std::int32_t timeout_millis) noexcept {
    if (timeout_millis < 0) {
        return std::chrono::milliseconds::max();
    }
    return std::chrono::milliseconds(timeout_millis);
}

// Java access-log request state: fields fixed across the proxy attempts of one
// request (ServiceExchange.proxy0 re-reads them per attempt; they cannot change
// mid-request).
struct CompatAccessLogRequest {
    std::string_view trace_id;
    std::string_view hi_trace_id;
    std::string_view trace_parent;
    std::string_view client_ip;
    std::string_view gw_cluster;
    std::string_view ctx_cluster;
    std::string_view ultimate_cluster;
    // Storage for values generated when the inbound headers are absent; the
    // Java gateway generates and installs these the same way.
    std::array<char, 16> generated_trace_id{};
    std::string generated_client_ip;
};

void generate_b3_trace_id(std::array<char, 16> &output) noexcept {
    constexpr char kHex[] = "0123456789abcdef";
    std::array<unsigned char, 8> random{};
    if (RAND_bytes(random.data(), static_cast<int>(random.size())) != 1) {
        output.fill('0');
        return;
    }
    for (std::size_t index = 0; index < random.size(); ++index) {
        output[index * 2] = kHex[random[index] >> 4U];
        output[index * 2 + 1] = kHex[random[index] & 0x0FU];
    }
}

void init_compat_access_log_request(CompatAccessLogRequest &state, http::HttpExchange &exchange,
                                    AccessRequestTelemetry &telemetry, const CompiledProxyRoute &proxy,
                                    const std::optional<std::string_view> &cluster_override) {
    state.trace_id = exchange.header(kB3TraceIdHeader);
    if (state.trace_id.empty()) {
        generate_b3_trace_id(state.generated_trace_id);
        state.trace_id = std::string_view(state.generated_trace_id.data(), state.generated_trace_id.size());
    }
    state.hi_trace_id = exchange.header("HI-SPAN-ID");
    if (state.hi_trace_id.empty()) {
        // Java proxy0 logs tx.getTrace().getCurrentRpcId(): the trace's rpc id is
        // the inbound HI-SPAN-ID or, when absent, the message id minted for this
        // request — the value sent upstream as HI-SPAN-ID-PARENT. Java's Noop
        // placeholder ("1" without CAT or for an unsampled traceparent) is
        // deliberately not replicated: without a CAT transaction the column stays "-".
        state.hi_trace_id = telemetry.trace_message_id();
    }
    state.trace_parent = telemetry.trace_parent();
    state.client_ip = exchange.header(kRealIpHeader);
    if (state.client_ip.empty()) {
        state.generated_client_ip = telemetry.client_metadata().peer_address.to_string();
        state.client_ip = state.generated_client_ip;
    }

    const std::optional<std::string_view> configured = proxy.address_selector->configured_cluster();
    const std::string_view default_cluster =
            configured.has_value() && !configured->empty() ? *configured : std::string_view("default");
    // Java decider semantics: the access-log cluster fields read the same trace
    // userData the deciders see at selection time — after context templates and
    // the gray tag applied their puts/removes. gwCluster is the configured
    // cluster (ctx.cluster at decider entry), ctxCluster the trace-context
    // cluster, ultimateCluster the cluster finally used for selection.
    state.gw_cluster = default_cluster;
    const std::optional<std::string_view> trace_cluster = telemetry.trace_context(kTraceCluster);
    if (trace_cluster.has_value() && !trace_cluster->empty()) {
        state.ctx_cluster = *trace_cluster;
    }
    state.ultimate_cluster = cluster_override.has_value() ? *cluster_override : default_cluster;
}

// One Java access-log line per proxy attempt, mirroring the Java
// allocLog/commit lifecycle: the timestamp is the attempt start, the status is
// the upstream response head (or 1 — rendered "001" — on any earlier failure or
// abort), and emission happens when the attempt scope ends, including coroutine
// cancellation. Attempts that never reach a usable request plan produce no
// line, matching ServiceExchange.
class CompatAccessLogAttempt final : public common::NonCopyable, public common::NonMovable {
public:
    CompatAccessLogAttempt(const CompatAccessLogRequest &request, http::HttpExchange &exchange) noexcept :
        request_(request), exchange_(exchange),
        timestamp_ms_(std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count()) {}

    // Called once the attempt has a concrete upstream (equivalent of Java's
    // proxy0 populating forwardUri/backendIp right before sendForResp).
    void arm(std::string_view app_name, std::string_view backend_ip, std::string_view forward_uri) noexcept {
        if (access_log_channel() == nullptr) {
            return;
        }
        app_name_ = app_name;
        backend_ip_ = backend_ip;
        forward_uri_ = forward_uri;
        armed_ = true;
    }

    // Java ConnRecorder: negative served count for a reused connection,
    // otherwise connect latency (microsecond grid times 1000).
    void set_connect_nano(std::int64_t value) noexcept { connect_nano_ = value; }

    [[nodiscard]] std::int64_t elapsed_nano() const noexcept {
        return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started_)
                       .count() *
               1000;
    }

    // Equivalent of the Java sendForResp Single completing at response-head
    // arrival: fixes status and duration; later body or tunnel failures do not
    // change the committed line.
    void mark_response(int status) noexcept {
        response_status_ = status;
        response_millis_ = elapsed_millis();
    }

    ~CompatAccessLogAttempt() {
        if (!armed_) {
            return;
        }
        AccessLogChannel *channel = access_log_channel();
        if (channel == nullptr) {
            return;
        }
        try {
            AccessLogRecord record{};
            record.timestamp_ms = timestamp_ms_;
            record.gateway_name = channel->gateway_name();
            record.trace_id = request_.trace_id;
            record.hi_trace_id = request_.hi_trace_id;
            record.trace_parent = request_.trace_parent;
            record.http_method = exchange_.method_view();
            record.host = exchange_.header("Host");
            record.client_ip = request_.client_ip;
            record.received_path = exchange_.uri().path;
            record.server_ip = channel->server_ip();
            record.app_name = app_name_;
            record.gw_cluster = request_.gw_cluster;
            record.ctx_cluster = request_.ctx_cluster;
            record.ultimate_cluster = request_.ultimate_cluster;
            record.backend_ip = backend_ip_;
            record.forward_uri = forward_uri_;
            record.http_code = response_status_ > 0 ? response_status_ : 1;
            record.connect_nano = connect_nano_;
            record.response_millis = response_status_ > 0 ? response_millis_ : elapsed_millis();
            std::string line;
            line.reserve(384);
            encode_access_log_line(record, channel->utc_offset_minutes(), line);
            channel->submit(std::move(line));
        } catch (...) {
            // Logging must never fail a request.
        }
    }

private:
    [[nodiscard]] std::int64_t elapsed_millis() const noexcept {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started_)
                .count();
    }

    const CompatAccessLogRequest &request_;
    http::HttpExchange &exchange_;
    std::string_view app_name_;
    std::string_view backend_ip_;
    std::string_view forward_uri_;
    std::int64_t timestamp_ms_;
    std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
    std::int64_t connect_nano_ = 0;
    std::int64_t response_millis_ = 0;
    int response_status_ = 0;
    bool armed_ = false;
};

ExceptionResult response_body_too_large(mem::BufPool &pool, std::size_t size) noexcept {
    std::array<char, std::numeric_limits<std::size_t>::digits10 + 1> buffer{};
    const auto formatted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), size);
    if (formatted.ec != std::errc{}) {
        return std::unexpected(common::IoErr::NoMem);
    }
    return make_exception(pool, 500, "READ_RESP_BODY", "body size is too big：",
                          std::string_view(buffer.data(), static_cast<std::size_t>(formatted.ptr - buffer.data())));
}

bool parse_content_length(std::string_view value, std::size_t &output) noexcept {
    if (value.empty()) {
        return false;
    }
    std::size_t result = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()) {
        return false;
    }
    output = result;
    return true;
}

std::optional<bool> parse_accel_buffering_flush_override(const http::HttpHeaders &headers) noexcept {
    if (!headers.contains(kAccelBufferingHeaderLowcase, kAccelBufferingHeaderHash)) {
        return std::nullopt;
    }
    // Iterate in wire order (begin..end) rather than bucket order so repeated
    // headers deterministically apply last-valid-wins, matching Nginx.
    std::optional<bool> flush_override;
    for (const http::HttpHeaders::HeaderField &field: headers) {
        if (field.name_hash != kAccelBufferingHeaderHash || field.lowcase_view() != kAccelBufferingHeaderLowcase) {
            continue;
        }
        std::string_view value = field.value_view();
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
            value.remove_prefix(1);
        }
        while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
            value.remove_suffix(1);
        }
        if (http::http_header_name_equals_ci(value, "no")) {
            flush_override = true;
        } else if (http::http_header_name_equals_ci(value, "yes")) {
            flush_override = false;
        }
    }
    return flush_override;
}

bool resolve_response_flush(const CompiledProxyRoute &proxy, const http::Http1ResponseHead &upstream_head) noexcept {
    if (const std::optional<bool> flush_override = parse_accel_buffering_flush_override(upstream_head.headers)) {
        return *flush_override;
    }
    return proxy.flush.value_or(false);
}

bool build_downstream_headers(http::HttpExchange &downstream, const CompiledProxyRoute &proxy,
                              const ProxyUpstreamEndpoint &endpoint, const http::Http1ResponseHead &upstream_head,
                              std::span<const EvaluatedHeader> custom_headers,
                              const http::proxy_core::WebSocketHandshake &websocket_handshake, bool websocket_response,
                              bool response_flush, const ClientMetadata &client_metadata, http::HttpHeaders &output) {
    for (const http::HttpHeaders::HeaderField &field: upstream_head.headers) {
        if (field.name_len == 0 || is_java_filtered_response_header(field.name_view()) ||
            proxy.response_headers.contains(field.lowcase_view(), field.name_hash)) {
            continue;
        }
        if (!output.add_view(field.name_view(), field.value_view(), field.lowcase_name, field.name_hash)) {
            return false;
        }
    }
    for (const EvaluatedHeader &header: custom_headers) {
        if (!output.add_view(header.name, header.value.view(), header.lowcase_name.data(), header.name_hash)) {
            return false;
        }
    }

    if (!proxy.response_headers.contains("Location")) {
        const std::string_view location = upstream_head.headers.get("Location");
        if (!location.empty()) {
            auto rewritten = rewrite_java_proxy_location(location, endpoint.host_header,
                                                         client_metadata.external_scheme, downstream.header("Host"));
            if (rewritten && !output.set("Location", *rewritten)) {
                return false;
            }
        }
    }
    if (!proxy.response_headers.contains("Refresh")) {
        const std::string_view refresh = upstream_head.headers.get("Refresh");
        if (!refresh.empty()) {
            auto rewritten = rewrite_java_proxy_refresh(refresh, endpoint.host_header, client_metadata.external_scheme,
                                                        downstream.header("Host"));
            if (rewritten && !output.set("Refresh", *rewritten)) {
                return false;
            }
        }
    }

    if (websocket_response && websocket_handshake.extended_connect()) {
        // RFC 8441 / RFC 9220: the response to an extended CONNECT is a plain
        // 2xx; connection-specific handshake fields must not be forwarded.
        http::proxy_core::finalize_downstream_websocket_headers(output, websocket_handshake);
    } else if (websocket_response) {
        const std::string_view upgrade = upstream_head.headers.get("Upgrade");
        if (!output.set("Connection", "Upgrade") || !output.set("Upgrade", upgrade)) {
            return false;
        }
    } else {
        const std::string_view content_length = upstream_head.headers.get("Content-Length");
        if (!content_length.empty() && !output.set("Content-Length", content_length)) {
            return false;
        }
        if (response_flush && !output.contains(kAccelBufferingHeaderLowcase, kAccelBufferingHeaderHash) &&
            !output.set_view(kAccelBufferingHeader, "no", kAccelBufferingHeaderLowcase.data(),
                             kAccelBufferingHeaderHash)) {
            return false;
        }
    }
    return true;
}

bool response_limit_exceeded(const std::optional<std::uint64_t> &limit, std::size_t size) noexcept {
    return limit && *limit > 0 && size > *limit;
}

// Request-direction pipe source. Every classification that must stay at the
// read boundary lives here so the pipe's Write phase cannot reclassify it: a
// Content-Length mismatch or a route-limit breach keeps the Java-compat
// read-side mapping (500 HTTP_CLIENT_ERROR_BODY_SIZE / 413, no
// circuit-breaker charge) instead of surfacing as SEND_REQUEST_ERROR from the
// sink's own framing checks.
class ProxyRequestBodyReader {
public:
    // prefetched (nullable) carries the request-scoped prefix cache populated
    // lazily when an edge function evaluated $req.body. Its read_body() drains
    // cached prefix chunks first and then falls through to exchange.read_body(),
    // so every chunk passes through the exact same framing and size checks.
    // telemetry counts the bytes read straight from the exchange for the JSON
    // access log; reads through the prefetched cache are counted there.
    ProxyRequestBodyReader(http::HttpExchange &exchange, const http::HttpBodySpec &body_spec,
                           std::size_t max_request_body_size, AccessRequestTelemetry &telemetry,
                           PrefetchedRequestBody *prefetched = nullptr) noexcept :
        exchange_(exchange), forward_state_(body_spec), content_length_(body_spec.is_content_length()),
        max_request_body_size_(max_request_body_size), telemetry_(telemetry), prefetched_(prefetched) {}

    async::Task<common::IoResult<mem::IoBufChain>> read_body(std::size_t max_bytes,
                                                             std::chrono::milliseconds timeout) noexcept {
        auto body = prefetched_ != nullptr ? co_await prefetched_->read_body(max_bytes, timeout)
                                           : co_await exchange_.read_body(max_bytes, timeout);
        if (!body) {
            co_return std::unexpected(body.error());
        }

        const bool complete = body->complete();
        const std::size_t body_bytes = body->readable_bytes();
        if (!forward_state_.accepts(body_bytes)) {
            length_mismatch_ = true;
            co_return std::unexpected(common::IoErr::Invalid);
        }
        if (max_request_body_size_ != 0 &&
            body_bytes > max_request_body_size_ - std::min(received_body_, max_request_body_size_)) {
            limit_exceeded_ = true;
            co_return std::unexpected(common::IoErr::MessageTooLarge);
        }
        received_body_ += body_bytes;
        if (prefetched_ == nullptr) {
            telemetry_.record_request_body_read(body_bytes);
        }
        // Counts bytes accepted toward the upstream Content-Length budget at
        // read time; the sink re-checks the same budget per write, so buffered
        // aggregation (which regroups the writes) cannot desync it.
        forward_state_.record_write(body_bytes);
        if (complete && content_length_ && !forward_state_.complete()) {
            length_short_ = true;
            co_return std::unexpected(common::IoErr::Invalid);
        }
        co_return std::move(*body);
    }

    // Neutral by design. The pipe aborts both endpoints on failure, but this
    // source is the downstream exchange whose response channel must survive so
    // the executor can still deliver the mapped error response; the upstream
    // sink abort is the one that matters and stays live.
    common::IoResult<void> abort(common::IoErr /*reason*/) noexcept { return {}; }

    [[nodiscard]] bool limit_exceeded() const noexcept { return limit_exceeded_; }
    [[nodiscard]] bool length_mismatch() const noexcept { return length_mismatch_; }
    [[nodiscard]] bool length_short() const noexcept { return length_short_; }
    [[nodiscard]] std::size_t received_body() const noexcept { return received_body_; }

private:
    http::HttpExchange &exchange_;
    http::proxy_core::RequestBodyForwardState forward_state_;
    bool content_length_ = false;
    std::size_t max_request_body_size_ = 0;
    AccessRequestTelemetry &telemetry_;
    std::size_t received_body_ = 0;
    bool limit_exceeded_ = false;
    bool length_mismatch_ = false;
    bool length_short_ = false;
    PrefetchedRequestBody *prefetched_ = nullptr;
};

// ClientHttp1Exchange satisfies the pipe writer contract through write()
// (partial writes consume the chain in place; the terminal marker is taken by
// clearing the chain's complete flag) but has no flush: upstream writes go
// straight to transport writev with nothing buffered. The pipe only calls
// flush in unbuffered mode, where the no-op keeps the forward-promptly
// semantics of the retired manual loop. The co_await wrapper (rather than
// returning the inner task directly) exists so accepted writes can accumulate
// the upstream-leg byte count for the body-transfer metrics.
class ProxyRequestBodyWriter {
public:
    explicit ProxyRequestBodyWriter(http::ClientHttp1Exchange &upstream) noexcept : upstream_(upstream) {}

    async::Task<common::IoResult<std::size_t>> write(mem::IoBufChain &buffer,
                                                     std::chrono::milliseconds timeout) noexcept {
        auto written = co_await upstream_.write(buffer, timeout);
        if (written) {
            written_bytes_ += *written;
        }
        co_return written;
    }

    async::Task<common::IoResult<void>> flush(std::chrono::milliseconds /*timeout*/) noexcept {
        co_return common::IoResult<void>{};
    }

    common::IoResult<void> abort(common::IoErr reason) noexcept { return upstream_.abort(reason); }

    [[nodiscard]] std::uint64_t written_bytes() const noexcept { return written_bytes_; }

private:
    http::ClientHttp1Exchange &upstream_;
    std::uint64_t written_bytes_ = 0;
};

// The response-body pipe's abort guard tears down both endpoints on every
// failure exit, including gateway-policy ones (body limit, read idle timeout,
// upstream mid-body reset) where the downstream channel is still healthy. A
// raw channel-closed check cannot tell that self-inflicted teardown from a
// client abort, so the sink latches the distinction before delegating: an
// abort of a still-open channel is the gateway's own act.
class ProxyResponseBodyWriter {
public:
    ProxyResponseBodyWriter(http::HttpExchange &exchange, AccessRequestTelemetry &telemetry) noexcept :
        exchange_(exchange), telemetry_(telemetry) {}

    async::Task<common::IoResult<std::size_t>> write(mem::IoBufChain &buffer,
                                                     std::chrono::milliseconds timeout) noexcept {
        return telemetry_.response_writer().write(buffer, timeout);
    }

    async::Task<common::IoResult<void>> flush(std::chrono::milliseconds timeout) noexcept {
        return telemetry_.response_writer().flush(timeout);
    }

    common::IoResult<void> abort(common::IoErr reason) noexcept {
        if (!exchange_.response_channel_closed()) {
            telemetry_.mark_response_channel_self_abort();
        }
        return telemetry_.response_writer().abort(reason);
    }

private:
    http::HttpExchange &exchange_;
    AccessRequestTelemetry &telemetry_;
};

// Body-transfer stats flush into the provider transaction when the forwarding
// scope ends — including failure co_returns and coroutine cancellation — so a
// partial transfer still reports how far it got. Data added after the
// transaction completes is dropped by the CAT client, so request-side stats
// must flush before the attempt reaches any terminal provider call; the
// request-body scope always does because its block ends well before completion.
// The same flush feeds the body-transfer metrics: the request-scoped legs
// accumulate in the telemetry for finish(), while the upstream-leg bytes emit
// the per-attempt provider series here, where this attempt's endpoint labels
// still apply.
class RequestBodyStatsScope final {
public:
    RequestBodyStatsScope(AccessProviderTransaction &provider, const ProxyRequestBodyReader &reader,
                          AccessRequestTelemetry &telemetry, const ProxyRequestBodyWriter &writer,
                          const ProxyUpstreamEndpoint &endpoint) noexcept :
        provider_(provider), reader_(reader), telemetry_(telemetry), writer_(writer), endpoint_(endpoint),
        started_(std::chrono::steady_clock::now()) {}

    RequestBodyStatsScope(const RequestBodyStatsScope &) = delete;
    RequestBodyStatsScope &operator=(const RequestBodyStatsScope &) = delete;
    RequestBodyStatsScope(RequestBodyStatsScope &&) = delete;
    RequestBodyStatsScope &operator=(RequestBodyStatsScope &&) = delete;

    ~RequestBodyStatsScope() noexcept {
        provider_.add_request_body(reader_.received_body(), std::chrono::duration_cast<std::chrono::microseconds>(
                                                                    std::chrono::steady_clock::now() - started_));
        telemetry_.record_request_body_transfer(reader_.received_body(), writer_.written_bytes());
        telemetry_.record_provider_body_transfer(endpoint_, AccessBodyDirection::Request, writer_.written_bytes());
    }

private:
    AccessProviderTransaction &provider_;
    const ProxyRequestBodyReader &reader_;
    AccessRequestTelemetry &telemetry_;
    const ProxyRequestBodyWriter &writer_;
    const ProxyUpstreamEndpoint &endpoint_;
    std::chrono::steady_clock::time_point started_;
};

class ProxyResponseBodyReader {
public:
    ProxyResponseBodyReader(http::ClientHttp1Exchange &upstream,
                            std::optional<std::uint64_t> max_response_body_size) noexcept :
        upstream_(upstream), max_response_body_size_(max_response_body_size) {}

    async::Task<common::IoResult<mem::IoBufChain>> read_body(std::size_t max_bytes,
                                                             std::chrono::milliseconds timeout) noexcept {
        auto body = co_await upstream_.read_body(max_bytes, timeout);
        if (!body) {
            co_return std::unexpected(body.error());
        }

        const std::size_t body_size = body->readable_bytes();
        if (body_size > std::numeric_limits<std::size_t>::max() - received_body_) {
            response_limit_exceeded_ = true;
            co_return std::unexpected(common::IoErr::MessageTooLarge);
        }
        received_body_ += body_size;
        if (response_limit_exceeded(max_response_body_size_, received_body_)) {
            response_limit_exceeded_ = true;
            co_return std::unexpected(common::IoErr::MessageTooLarge);
        }
        co_return std::move(*body);
    }

    common::IoResult<void> abort(common::IoErr reason) noexcept { return upstream_.abort(reason); }

    [[nodiscard]] bool limit_exceeded() const noexcept { return response_limit_exceeded_; }
    [[nodiscard]] std::size_t received_body() const noexcept { return received_body_; }

private:
    http::ClientHttp1Exchange &upstream_;
    std::optional<std::uint64_t> max_response_body_size_;
    std::size_t received_body_ = 0;
    bool response_limit_exceeded_ = false;
};

// Same flush-on-scope-end contract as RequestBodyStatsScope, but the piped
// response body spans the rest of the attempt, so record() must be called
// before complete()/fail() and the destructor only covers cancellation while
// the pipe is still running. The upstream-leg bytes also emit the per-attempt
// provider body series here; the downstream leg is the exchange's own wire
// accounting, read back at request finish.
class ResponseBodyStatsScope final {
public:
    ResponseBodyStatsScope(AccessProviderTransaction &provider, ProxyResponseBodyReader &reader,
                           AccessRequestTelemetry &telemetry, const ProxyUpstreamEndpoint &endpoint) noexcept :
        provider_(provider), reader_(reader), telemetry_(telemetry), endpoint_(endpoint),
        started_(std::chrono::steady_clock::now()) {}

    ResponseBodyStatsScope(const ResponseBodyStatsScope &) = delete;
    ResponseBodyStatsScope &operator=(const ResponseBodyStatsScope &) = delete;
    ResponseBodyStatsScope(ResponseBodyStatsScope &&) = delete;
    ResponseBodyStatsScope &operator=(ResponseBodyStatsScope &&) = delete;

    ~ResponseBodyStatsScope() noexcept { record(); }

    void record() noexcept {
        if (recorded_) {
            return;
        }
        recorded_ = true;
        provider_.add_response_body(reader_.received_body(), std::chrono::duration_cast<std::chrono::microseconds>(
                                                                     std::chrono::steady_clock::now() - started_));
        telemetry_.record_response_body_upstream(reader_.received_body());
        telemetry_.record_provider_body_transfer(endpoint_, AccessBodyDirection::Response, reader_.received_body());
    }

private:
    AccessProviderTransaction &provider_;
    ProxyResponseBodyReader &reader_;
    AccessRequestTelemetry &telemetry_;
    const ProxyUpstreamEndpoint &endpoint_;
    std::chrono::steady_clock::time_point started_;
    bool recorded_ = false;
};

// Keep the connected attempt in this translation unit: Release builds can
// embed its directly-awaited Task frame in execute_impl instead of allocating
// another request-path coroutine.
class UpstreamAttempt final : public common::NonCopyable, public common::NonMovable {
public:
    UpstreamAttempt(http::HttpExchange &exchange, const CompiledProxyRoute &proxy, const ProxyExecutionInput &input,
                    AccessRequestTelemetry &telemetry, ProxyRequestPlan &request_plan, ProxyUpstreamEndpoint &endpoint,
                    ProxyUpstreamConnection &connection, ProxyAddressSelector &selector,
                    const ProxyExecutorOptions &options, AccessProviderTransaction &provider,
                    ProxyAttemptMetricScope &attempt_metrics, WebSocketMetricScope &websocket_metrics,
                    CompatAccessLogAttempt &access_log) noexcept :
        exchange_(exchange), proxy_(proxy), input_(input), telemetry_(telemetry), request_plan_(request_plan),
        endpoint_(endpoint), connection_(connection), selector_(selector), options_(options), provider_(provider),
        attempt_metrics_(attempt_metrics), websocket_metrics_(websocket_metrics), access_log_(access_log) {}

    [[nodiscard]] async::Task<Result<void>> run() noexcept;

private:
    void report_selection(bool success) noexcept {
        if (selection_reported_) {
            return;
        }
        selector_.report_address(endpoint_, success);
        selection_reported_ = true;
    }

    http::HttpExchange &exchange_;
    const CompiledProxyRoute &proxy_;
    const ProxyExecutionInput &input_;
    AccessRequestTelemetry &telemetry_;
    ProxyRequestPlan &request_plan_;
    ProxyUpstreamEndpoint &endpoint_;
    ProxyUpstreamConnection &connection_;
    ProxyAddressSelector &selector_;
    const ProxyExecutorOptions &options_;
    AccessProviderTransaction &provider_;
    ProxyAttemptMetricScope &attempt_metrics_;
    WebSocketMetricScope &websocket_metrics_;
    CompatAccessLogAttempt &access_log_;
    bool selection_reported_ = false;
};

async::Task<Result<void>> UpstreamAttempt::run() noexcept {
    FIBER_ASSERT(connection_.connection != nullptr);
    provider_.add_connection_reuse(connection_.connection->request_count());
    telemetry_.set_upstream(endpoint_);

    http::HttpHeaders &request_headers = request_plan_.headers();
    if (!telemetry_.inject_upstream_headers(request_headers, provider_)) {
        telemetry_.record_proxy_failure(AccessProxyFailurePhase::BuildHeaders);
        attempt_metrics_.aborted();
        provider_.fail("build_headers", common::IoErr::NoMem);
        co_return std::unexpected(Err::from_error(common::IoErr::NoMem));
    }

    http::ClientHttp1Exchange upstream(*connection_.connection, exchange_.pool());
    if (!upstream.valid()) {
        const ProxyFailure exchange_failure =
                failure(ProxyFailurePhase::Connect, "failed to create upstream HTTP exchange", common::IoErr::Busy);
        record_provider_failure(provider_, telemetry_, attempt_metrics_, exchange_failure, endpoint_);
        co_return proxy_failure_result(exchange_failure);
    }

    const http::Http1RequestHead request_head = request_plan_.request_head();
    auto sent_request_header = co_await upstream.send_header(request_head, request_plan_.request_end_stream());
    if (!sent_request_header) {
        const ProxyFailure send_failure = failure(
                ProxyFailurePhase::SendHeader, "failed to send upstream request header", sent_request_header.error());
        record_provider_failure(provider_, telemetry_, attempt_metrics_, send_failure, endpoint_);
        report_selection(false);
        co_return proxy_failure_result(send_failure);
    }

    const http::HttpBodySpec &request_body = request_plan_.body_spec();
    if (!request_plan_.request_end_stream()) {
        ProxyRequestBodyReader body_reader(exchange_, request_body, input_.max_request_body_size, telemetry_,
                                           input_.prefetched_body);
        ProxyRequestBodyWriter body_writer(upstream);
        RequestBodyStatsScope request_body_stats(provider_, body_reader, telemetry_, body_writer, endpoint_);
        // The route flush knob is bidirectional, mirroring the response-body
        // pipe: flush:true forwards each downstream body read as soon as it
        // returns (the delivery granularity of the retired manual loop, needed
        // by streaming uploads — the read itself may still coalesce wire
        // chunks that arrive buffered together), while the default aggregates
        // small reads up to the low-water mark so trickling uploads become
        // fewer, larger upstream writes. The write timeout stays unbounded —
        // a bounded upstream-write timeout would be a separate policy change.
        const http::HttpBodyPipeOptions pipe_options{
                .buffer_size = options_.request_body_chunk_size,
                .low_water = proxy_.flush.value_or(false)
                                     ? http::kUnbufferedBodyPipeLowWater
                                     : std::min(options_.request_body_chunk_size, http::kDefaultBodyPipeLowWater),
                .read_timeout = body_read_idle_timeout(proxy_.timeout_millis, options_.body_read_idle_floor),
                .write_timeout = std::chrono::milliseconds::max(),
        };
        // No channel-closed race is needed here, unlike the response-body pipe:
        // this pipe's source is the downstream client, so a close surfaces as
        // the read's own error. The pipe's abort guard tears down the upstream
        // on every failure path.
        auto piped = co_await http::pipe_http_body(http::make_http_body_pipe_reader(body_reader),
                                                   http::make_http_body_pipe_writer(body_writer), pipe_options);
        if (!piped) {
            const http::HttpBodyPipeError pipe_error = piped.error();
            ProxyFailurePhase phase = ProxyFailurePhase::ReadRequestBody;
            const char *message = "failed to read downstream request body";
            if (body_reader.limit_exceeded()) {
                phase = ProxyFailurePhase::RequestBodyTooLarge;
                message = "downstream request body exceeds route limit";
            } else if (body_reader.length_mismatch()) {
                message = "downstream request body does not match Content-Length";
            } else if (body_reader.length_short()) {
                message = "downstream request body ended before Content-Length";
            } else if (pipe_error.phase == http::HttpBodyPipePhase::Read) {
                // A body-read idle timeout is gateway policy cutting a silent
                // uploader; like the retired loop's read failures it must not
                // charge the upstream, so selection stays unreported.
                if (pipe_error.code == common::IoErr::TimedOut) {
                    telemetry_.record_proxy_body_idle_timeout(AccessBodyIdleDirection::RequestBody);
                }
            } else {
                phase = ProxyFailurePhase::SendRequestBody;
                message =
                        pipe_error.phase == http::HttpBodyPipePhase::Write && pipe_error.code == common::IoErr::Invalid
                                ? "upstream request body write was incomplete"
                                : "failed to send upstream request body";
                report_selection(false);
            }
            const ProxyFailure body_failure = failure(phase, message, pipe_error.code);
            record_provider_failure(provider_, telemetry_, attempt_metrics_, body_failure, endpoint_);
            co_return proxy_failure_result(body_failure);
        }
    } else {
        // No request body to forward; keep the 0/0 record so the provider data
        // schema stays uniform across methods.
        provider_.add_request_body(0, std::chrono::microseconds::zero());
    }

    const http::Http1ResponseHead *upstream_head = nullptr;
    for (;;) {
        // Waiting on the upstream response head is one of the two windows where
        // a downstream close is otherwise invisible: no downstream write is
        // pending, so nothing surfaces until headers arrive. Racing the
        // exchange's channel-closed waiter here attributes the abort to this
        // stage. The read stays arm 0 so a same-turn tie still prefers
        // delivering the response.
        auto received = co_await async::when_any(
                [&upstream, this]() {
                    return upstream.read_header(response_header_timeout(proxy_.timeout_millis)).select();
                },
                [this]() { return exchange_.wait_response_channel_closed(); });
        if (received.is<1>()) {
            auto closed = std::move(received).get<1>();
            if (!closed && !exchange_.response_channel_closed()) {
                // Waiter registration failed without a real close; treat it as
                // a stage failure the way the retired whole-execute race did.
                (void) upstream.abort(closed.error());
                attempt_metrics_.aborted();
                telemetry_.record_upstream_failure(closed.error());
                provider_.fail("canceled", closed.error());
                co_return std::unexpected(Err::from_error(closed.error()));
            }
            // Client abort: no failure-phase metric (a cancel is not a stage
            // defect), the access log commits its 001 line on scope exit, and
            // the in-flight upstream exchange is torn down rather than pooled.
            (void) upstream.abort(common::IoErr::Canceled);
            attempt_metrics_.aborted();
            telemetry_.record_upstream_failure(common::IoErr::Canceled);
            provider_.fail_with_event("CALL_ERROR", "client_abort", "read_response_header", common::IoErr::Canceled);
            co_return std::unexpected(Err::from_error(common::IoErr::Canceled));
        }
        auto head = std::move(received).get<0>();
        if (!head) {
            const ProxyFailure response_failure = failure(ProxyFailurePhase::ReadResponseHeader,
                                                          "failed to read upstream response header", head.error());
            record_provider_failure(provider_, telemetry_, attempt_metrics_, response_failure, endpoint_);
            report_selection(false);
            co_return proxy_failure_result(response_failure);
        }
        if ((*head)->status_code == 101 || !(*head)->is_informational()) {
            upstream_head = *head;
            break;
        }
    }

    // Java commits the access-log line when sendForResp's Single completes at
    // response-head arrival; later body or tunnel failures leave it unchanged.
    access_log_.mark_response(upstream_head->status_code);
    // The JSON access log stops its header time at the same moment and keeps
    // the upstream's Set-Cookie fields.
    telemetry_.record_upstream_response(upstream_head->status_code, upstream_head->headers);
    // Dynamic provider series commit at the same point: the upstream proved it
    // is serving. Body transfers that fail afterwards belong to the proxy-error
    // family, not to this one.
    telemetry_.record_provider_response(endpoint_, upstream_head->status_code);

    // A received response head proves the upstream is serving. Business-level
    // 5xx does not charge the circuit breaker (deliberate divergence from the
    // Java gateway, which counted response status >= 500 as attempt failures).
    const bool websocket_response = request_plan_.websocket_upgrade() && upstream_head->status_code == 101;
    if (request_plan_.websocket_upgrade() && !websocket_response) {
        websocket_metrics_.rejected();
    }
    // For an extended CONNECT the gateway generated the upstream key itself,
    // so a 101 whose accept does not match is not this handshake.
    if (websocket_response && request_plan_.websocket_extended_connect() &&
        !http::proxy_core::valid_websocket_upgrade_response(*upstream_head, request_plan_.websocket_handshake())) {
        websocket_metrics_.rejected();
        report_selection(false);
        (void) upstream.abort(common::IoErr::Invalid);
        const Exception exception =
                http_client_error(502, "WEBSOCKET_UPSTREAM_HANDSHAKE", "upstream websocket handshake is invalid");
        telemetry_.record_proxy_failure(AccessProxyFailurePhase::SwitchWebSocket);
        attempt_metrics_.failed();
        provider_.call_error(exception, "websocket_accept", common::IoErr::Invalid);
        co_return std::unexpected(Err::from_upstream_exception(exception));
    }

    auto custom_headers = prepare_proxy_response_headers(proxy_.response_headers, input_.template_evaluator);
    if (!custom_headers) {
        telemetry_.record_proxy_failure(AccessProxyFailurePhase::BuildResponseHeaders);
        if (websocket_response) {
            (void) upstream.abort(common::IoErr::Canceled);
            attempt_metrics_.aborted();
            provider_.fail("aborted", common::IoErr::Canceled);
        } else {
            auto discarded = co_await upstream.discard_response_body();
            if (!discarded) {
                report_selection(false);
                record_provider_failure(provider_, telemetry_, attempt_metrics_,
                                        failure(ProxyFailurePhase::ReadResponseBody,
                                                "failed to discard upstream response body", discarded.error()),
                                        endpoint_);
                (void) upstream.abort(discarded.error());
            } else {
                report_selection(true);
                attempt_metrics_.completed();
                provider_.complete(upstream_head->status_code);
            }
        }
        co_return std::unexpected(custom_headers.error());
    }

    const std::string_view content_length_text = upstream_head->headers.get("Content-Length");
    std::size_t content_length = 0;
    const bool has_content_length = parse_content_length(content_length_text, content_length);
    if (!websocket_response && has_content_length &&
        response_limit_exceeded(request_plan_.max_response_body_size(), content_length)) {
        (void) upstream.abort(common::IoErr::MessageTooLarge);
        telemetry_.record_proxy_failure(AccessProxyFailurePhase::ResponseBodyTooLarge);
        attempt_metrics_.aborted();
        provider_.fail_with_event("RespBodyErr.Read", common::io_err_name(common::IoErr::MessageTooLarge),
                                  "response_body_too_large", common::IoErr::MessageTooLarge);
        auto exception = response_body_too_large(exchange_.pool(), content_length);
        if (!exception) {
            co_return std::unexpected(Err::from_error(exception.error()));
        }
        co_return std::unexpected(Err::from_exception(*exception));
    }

    const bool no_body = http::proxy_core::response_has_no_body(exchange_.method(), upstream_head->status_code);
    if (websocket_response) {
        auto switched = upstream.switch_to_raw_stream();
        if (!switched) {
            report_selection(false);
            const Exception exception = Exception::unknown("failed to upgrade websocket");
            telemetry_.record_proxy_failure(AccessProxyFailurePhase::SwitchWebSocket);
            attempt_metrics_.failed();
            provider_.call_error(exception, "switch_to_raw_stream", switched.error());
            (void) upstream.abort(switched.error());
            co_return std::unexpected(Err::from_upstream_exception(exception));
        }
    }

    const bool response_flush = resolve_response_flush(proxy_, *upstream_head);
    http::HttpHeaders &response_headers = telemetry_.response_headers();
    if (!build_downstream_headers(exchange_, proxy_, endpoint_, *upstream_head, *custom_headers,
                                  request_plan_.websocket_handshake(), websocket_response, response_flush,
                                  telemetry_.client_metadata(), response_headers) ||
        !telemetry_.finalize_response_headers()) {
        (void) upstream.abort(common::IoErr::NoMem);
        telemetry_.record_proxy_failure(AccessProxyFailurePhase::BuildResponseHeaders);
        attempt_metrics_.aborted();
        provider_.fail("aborted", common::IoErr::NoMem);
        co_return std::unexpected(Err::from_error(common::IoErr::NoMem));
    }

    if (websocket_response) {
        report_selection(true);

        auto sent_header = co_await telemetry_.response_writer().send_header(
                {
                        .kind = http::OutgoingHeaderKind::Final,
                        // An extended CONNECT handshake completes with 2xx on
                        // the same stream; HTTP/1.1 keeps the 101 Upgrade.
                        .status_code = request_plan_.websocket_extended_connect() ? 200 : 101,
                        .reason =
                                request_plan_.websocket_extended_connect() ? std::string_view{} : upstream_head->reason,
                        .headers = &response_headers,
                        // Tunnel bytes follow the handshake head: Raw over the
                        // 101/2xx CONNECT tunnel, not HTTP content framing.
                        .body = http::HttpBodySpec::Raw(),
                        .connection_mode = http::ResponseConnectionMode::Auto,
                        .end_stream = false,
                },
                options_.downstream_write_timeout);
        if (!sent_header) {
            (void) upstream.abort(sent_header.error());
            telemetry_.record_proxy_failure(AccessProxyFailurePhase::SendResponseHeader);
            attempt_metrics_.aborted();
            provider_.fail_with_event("CALL_ERROR", "write_resp", "send_response_header", sent_header.error());
            telemetry_.record_response_error(sent_header.error());
            co_return std::unexpected(Err::from_error(sent_header.error()));
        }

        // Complete only after the handshake head reached the client, matching
        // the non-upgrade flow: the failure paths above (custom headers,
        // raw-stream switch, response headers, this send) fail the provider
        // with their stage events instead of dropping them on a completed
        // transaction. The tunnel session itself is an Access.WebSocket event,
        // so a later tunnel abort must not mark this provider transaction
        // failed.
        provider_.complete(upstream_head->status_code);
        websocket_metrics_.accepted();
        telemetry_.start_websocket_session(endpoint_.provider_name.empty() ? endpoint_.host_header
                                                                           : endpoint_.provider_name,
                                           request_plan_.websocket_extended_connect());
        const std::chrono::milliseconds websocket_timeout(request_plan_.websocket_timeout_millis());
        co_await http::proxy_core::relay_websocket_tunnel(exchange_, upstream, websocket_timeout, websocket_timeout);
        websocket_metrics_.closed();
        telemetry_.finish_websocket_session(true);
        attempt_metrics_.completed();
        co_return Result<void>{};
    }

    const http::HttpBodySpec response_body =
            no_body ? http::HttpBodySpec::None()
                    : (has_content_length ? http::HttpBodySpec::ContentLength(content_length)
                                          : http::HttpBodySpec::Auto());
    const bool response_end_stream = no_body || (has_content_length && content_length == 0);
    auto sent_response_header = co_await telemetry_.response_writer().send_header(
            {
                    .kind = http::OutgoingHeaderKind::Final,
                    .status_code = upstream_head->status_code,
                    .reason = upstream_head->reason,
                    .headers = &response_headers,
                    .body = response_body,
                    .connection_mode = http::ResponseConnectionMode::Auto,
                    .end_stream = response_end_stream,
            },
            options_.downstream_write_timeout);
    if (!sent_response_header) {
        (void) upstream.abort(sent_response_header.error());
        telemetry_.record_proxy_failure(AccessProxyFailurePhase::SendResponseHeader);
        attempt_metrics_.aborted();
        provider_.fail_with_event("CALL_ERROR", "write_resp", "send_response_header", sent_response_header.error());
        telemetry_.record_response_error(sent_response_header.error());
        co_return std::unexpected(Err::from_error(sent_response_header.error()));
    }
    if (response_end_stream) {
        // No response body to pipe; keep the 0/0 record so the provider data
        // schema stays uniform across responses.
        provider_.add_response_body(0, std::chrono::microseconds::zero());
        if (no_body) {
            auto discarded = co_await upstream.discard_response_body();
            if (!discarded) {
                report_selection(false);
                record_provider_failure(provider_, telemetry_, attempt_metrics_,
                                        failure(ProxyFailurePhase::ReadResponseBody,
                                                "failed to discard upstream response body", discarded.error()),
                                        endpoint_);
                (void) upstream.abort(discarded.error());
            } else {
                report_selection(true);
                attempt_metrics_.completed();
                provider_.complete(upstream_head->status_code);
            }
        } else {
            report_selection(true);
            attempt_metrics_.completed();
            provider_.complete(upstream_head->status_code);
        }
        co_return Result<void>{};
    }

    ProxyResponseBodyReader body_reader(upstream, request_plan_.max_response_body_size());
    ProxyResponseBodyWriter body_writer(exchange_, telemetry_);
    ResponseBodyStatsScope response_body_stats(provider_, body_reader, telemetry_, endpoint_);
    const http::HttpBodyPipeOptions pipe_options{
            .buffer_size = options_.response_body_chunk_size,
            .low_water = response_flush ? http::kUnbufferedBodyPipeLowWater
                                        : std::min(options_.response_body_chunk_size, http::kDefaultBodyPipeLowWater),
            .read_timeout = body_read_idle_timeout(proxy_.timeout_millis, options_.body_read_idle_floor),
            .write_timeout = options_.downstream_write_timeout,
    };
    // The response-body pipe is the second window where a downstream close is
    // otherwise invisible between writes: while the pipe waits on the upstream
    // for the next chunk. Racing the channel-closed waiter here attributes the
    // abort to the pipe stage; the pipe stays arm 0 so a same-turn tie still
    // prefers the completed transfer.
    auto piped = co_await async::when_any(
            [&]() {
                return http::pipe_http_body(http::make_http_body_pipe_reader(body_reader),
                                            http::make_http_body_pipe_writer(body_writer), pipe_options)
                        .select();
            },
            [this]() { return exchange_.wait_response_channel_closed(); });
    // Flush before the terminal provider calls below; data added after the
    // transaction completes is dropped. The stats are readable after either
    // arm wins: the abort arm destroys the pipe task first, and the pipe's
    // abort guard tears down both endpoints without touching the reader's
    // byte accounting.
    response_body_stats.record();
    if (piped.is<1>()) {
        auto closed = std::move(piped).get<1>();
        if (!closed && !exchange_.response_channel_closed()) {
            // Waiter registration failed without a real close; treat it as a
            // stage failure the way the retired whole-execute race did.
            attempt_metrics_.aborted();
            provider_.fail("canceled", closed.error());
            co_return std::unexpected(Err::from_error(closed.error()));
        }
        // Client abort mid-stream: the destroyed pipe task already aborted
        // both pipe endpoints, so the upstream connection is not pooled.
        // Canceled is not a stage defect, so no failure-phase metric and no
        // circuit-breaker charge.
        attempt_metrics_.aborted();
        provider_.fail_with_event("RespBodyErr.Read", "client_abort", "read_response_body", common::IoErr::Canceled);
        co_return std::unexpected(Err::from_error(common::IoErr::Canceled));
    }
    auto piped_result = std::move(piped).get<0>();
    if (!piped_result) {
        const http::HttpBodyPipeError pipe_error = piped_result.error();
        if (body_reader.limit_exceeded()) {
            telemetry_.record_proxy_failure(AccessProxyFailurePhase::ResponseBodyTooLarge);
            attempt_metrics_.aborted();
            provider_.fail_with_event("RespBodyErr.Read", common::io_err_name(pipe_error.code),
                                      "response_body_too_large", pipe_error.code);
        } else if (pipe_error.phase == http::HttpBodyPipePhase::Read) {
            // A body-read idle timeout is gateway policy cutting a silent but
            // plausibly healthy upstream (for example an SSE stream with no
            // events inside the window); unlike a mid-body transport abort it
            // must not charge the circuit breaker.
            if (pipe_error.code == common::IoErr::TimedOut) {
                telemetry_.record_proxy_body_idle_timeout(AccessBodyIdleDirection::ResponseBody);
            } else {
                report_selection(false);
            }
            record_provider_failure(provider_, telemetry_, attempt_metrics_,
                                    failure(ProxyFailurePhase::ReadResponseBody,
                                            "failed to read upstream response body", pipe_error.code),
                                    endpoint_);
        } else {
            const bool write_phase = pipe_error.phase == http::HttpBodyPipePhase::Write;
            telemetry_.record_proxy_failure(write_phase ? AccessProxyFailurePhase::WriteResponseBody
                                                        : AccessProxyFailurePhase::BuildResponseHeaders);
            attempt_metrics_.aborted();
            provider_.fail_with_event(write_phase ? "RespBodyErr.Write" : "RespBodyErr.Invalid",
                                      common::io_err_name(pipe_error.code),
                                      write_phase ? "write_response_body" : "build_response_headers", pipe_error.code);
            if (write_phase) {
                telemetry_.record_response_error(pipe_error.code);
            }
        }
        co_return std::unexpected(Err::from_error(pipe_error.code));
    }

    report_selection(true);
    attempt_metrics_.completed();
    provider_.complete(upstream_head->status_code);
    co_return Result<void>{};
}

} // namespace

std::chrono::milliseconds body_read_idle_timeout(std::int32_t timeout_millis,
                                                 std::chrono::milliseconds floor) noexcept {
    if (timeout_millis < 0) {
        return std::chrono::milliseconds::max();
    }
    return std::max(floor, std::chrono::milliseconds(timeout_millis));
}

ProxyExecutor::ProxyExecutor(http::StealableHttp1ConnectionPoolSet &pool, ProxyDnsResolver dns_resolver,
                             ProxyExecutorOptions options) noexcept :
    pool_(pool), dns_resolver_(dns_resolver), options_(options) {
    if (options_.request_body_chunk_size == 0) {
        options_.request_body_chunk_size = 64 * 1024;
    }
    if (options_.response_body_chunk_size == 0) {
        options_.response_body_chunk_size = 64 * 1024;
    }
}

AccessProxyAdapter ProxyExecutor::adapter() noexcept {
    return AccessProxyAdapter{
            .context = this,
            .execute = execute_adapter,
    };
}

async::Task<Result<void>> ProxyExecutor::execute_adapter(void *context, http::HttpExchange &exchange,
                                                         const CompiledProxyRoute &proxy, ProxyExecutionInput input,
                                                         AccessRequestTelemetry &telemetry) noexcept {
    return static_cast<ProxyExecutor *>(context)->execute(exchange, proxy, input, telemetry);
}

async::Task<Result<void>> ProxyExecutor::execute(http::HttpExchange &exchange, const CompiledProxyRoute &proxy,
                                                 ProxyExecutionInput input,
                                                 AccessRequestTelemetry &telemetry) noexcept {
    if (exchange.response_channel_closed()) {
        telemetry.record_proxy_execution(AccessProxyExecutionResult::Canceled);
        co_return Result<void>{};
    }

    // No whole-execute race: the exchange's channel-closed waiter slot is
    // single-occupancy and is reserved for the stage-level races inside
    // UpstreamAttempt::run (the upstream response-head wait and the
    // response-body pipe), the two windows where a client abort is otherwise
    // invisible. Every other stage either writes downstream or reads the
    // client, so a close surfaces as that operation's own error. An error
    // result with the channel already closed classifies as Canceled: the
    // client cannot observe anything this exchange could still do — unless
    // the close was the gateway's own act. The response-body pipe aborts a
    // still-healthy downstream itself on gateway-policy failures (body limit,
    // read idle timeout, upstream mid-body reset), latching
    // response_channel_self_abort so those classify as Failed instead of
    // vanishing into the canceled bucket.
    auto result = co_await execute_impl(exchange, proxy, input, telemetry);
    telemetry.record_proxy_execution(
            result ? AccessProxyExecutionResult::Completed
                   : (exchange.response_channel_closed() && !telemetry.response_channel_self_abort()
                              ? AccessProxyExecutionResult::Canceled
                              : AccessProxyExecutionResult::Failed));
    co_return result;
}

async::Task<Result<void>> ProxyExecutor::execute_impl(http::HttpExchange &exchange, const CompiledProxyRoute &proxy,
                                                      ProxyExecutionInput input,
                                                      AccessRequestTelemetry &telemetry) noexcept {
    FIBER_ASSERT(proxy.address_selector != nullptr);

    auto context_cluster = evaluate_proxy_context(proxy.context, input.template_evaluator, telemetry);
    if (!context_cluster) {
        telemetry.record_proxy_failure(AccessProxyFailurePhase::EvaluateContext);
        co_return std::unexpected(context_cluster.error());
    }
    std::optional<std::string_view> cluster_override;
    if (*context_cluster) {
        cluster_override = **context_cluster;
    }

    CompatAccessLogRequest access_log_request;
    init_compat_access_log_request(access_log_request, exchange, telemetry, proxy, cluster_override);
    const std::optional<std::string_view> fallback_cluster =
            cluster_fallback_target(*proxy.address_selector, cluster_override, options_.cluster_fallback);

    ProxyRequestPlan request_plan(exchange.pool(), exchange, proxy, options_.default_max_response_body_size);
    WebSocketMetricScope websocket_metrics(telemetry, request_plan.websocket_upgrade());
    // App identity for circuit-rejection series: selection failures have no
    // endpoint yet, so the selector's metrics-only name (static addresses)
    // or the service name (discovery) stands in for the app dimension.
    const std::string_view selector_metric_app = proxy.address_selector->metric_app();
    const std::string_view circuit_metric_app =
            !selector_metric_app.empty() ? selector_metric_app : proxy.address_selector->service_name();
    const auto record_circuit_rejection =
            [&telemetry, circuit_metric_app](
                    const std::expected<ProxyUpstreamEndpoint, ProxyAddressSelectError> &outcome) noexcept {
                if (!outcome && outcome.error().code == ProxyAddressSelectErrorCode::CircuitOpen) {
                    telemetry.record_circuit_rejection(circuit_metric_app);
                }
            };

    std::array<std::uint64_t, kMaxJavaAttempts> excluded_selection_tokens{};
    std::size_t excluded_selection_token_count = 0;
    std::optional<ProxyFailure> previous_failure;
    const UpstreamTlsTransportProfile *tls_profile = proxy.upstream_tls ? &*proxy.upstream_tls : nullptr;
    const UpstreamTlsClientPolicyView tls_policy =
            effective_upstream_tls_client_policy(options_.upstream_tls, tls_profile);

    for (std::size_t attempt = 0; attempt < kMaxJavaAttempts; ++attempt) {
        if (attempt > 0 && exchange.response_channel_closed()) {
            // The retired whole-execute race no longer cancels between connect
            // retries; stop dialing new upstreams for a client that is gone.
            // execute() classifies this Canceled from the closed channel.
            co_return std::unexpected(Err::from_error(common::IoErr::Canceled));
        }
        // Java allocates the AccessLog line before loadBalance: one line per
        // proxy attempt, timestamped at the attempt start. Attempts that fail
        // before a usable plan exists leave it unarmed (no line); connect and
        // later failures commit status 1 ("001").
        CompatAccessLogAttempt access_log(access_log_request, exchange);
        // The JSON access log records one entry per attempt, from selection until this
        // loop body is left. The scope closes it on every exit — after the attempt-scoped
        // objects above it have flushed their byte accounting into the entry.
        telemetry.begin_upstream_attempt();
        struct UpstreamAttemptLogScope final {
            AccessRequestTelemetry &telemetry;
            ~UpstreamAttemptLogScope() noexcept { telemetry.finish_upstream_attempt(); }
        } attempt_log{telemetry};
        auto selected = proxy.address_selector->select_address(
                cluster_override,
                std::span<const std::uint64_t>(excluded_selection_tokens.data(), excluded_selection_token_count));
        record_circuit_rejection(selected);
        bool fell_back = false;
        if (!selected && fallback_cluster &&
            options_.cluster_fallback.should_fallback(options_.cluster_fallback.context,
                                                      proxy.address_selector->service_name(), *fallback_cluster,
                                                      *cluster_override, selected.error().code)) {
            // Java decider fallback: re-select with the configured cluster. A
            // failed fallback selection reports its own error, matching the
            // second decide() call running with the original cluster.
            fell_back = true;
            auto fallback_selected = proxy.address_selector->select_address(
                    std::nullopt,
                    std::span<const std::uint64_t>(excluded_selection_tokens.data(), excluded_selection_token_count));
            record_circuit_rejection(fallback_selected);
            if (fallback_selected) {
                access_log_request.ultimate_cluster = *fallback_cluster;
                selected = std::move(fallback_selected);
            } else {
                selected = std::unexpected(fallback_selected.error());
            }
        }
        // Java ClusteredLoadBalancer.loadBalance: one LoadBalance event per
        // selection attempt (fallback re-selection included), completed before
        // the provider transaction starts.
        telemetry.record_cluster_selection(AccessClusterSelection{
                .service = proxy.address_selector->service_name(),
                .requested_cluster = cluster_override,
                .configured_cluster = proxy.address_selector->configured_cluster(),
                .fell_back = fell_back,
                .result = selected ? AccessClusterSelectionResult::Selected
                          : selected.error().code == ProxyAddressSelectErrorCode::CircuitOpen
                                  ? AccessClusterSelectionResult::CircuitBroken
                                  : AccessClusterSelectionResult::NoHosts,
        });
        if (!selected) {
            ProxyFailure selected_failure = previous_failure.value_or(from_select_error(selected.error()));
            if (!previous_failure) {
                telemetry.record_proxy_failure(metric_failure_phase(selected_failure.phase));
            }
            co_return proxy_failure_result(selected_failure);
        }
        if (selected->selection_token == 0) {
            const ProxyFailure selected_failure =
                    failure(ProxyFailurePhase::InvalidSelection,
                            "upstream selector returned an invalid selection token", common::IoErr::Invalid);
            telemetry.record_proxy_failure(metric_failure_phase(selected_failure.phase));
            co_return proxy_failure_result(selected_failure);
        }
        if (selected->connection_key == nullptr) {
            const ProxyFailure selected_failure =
                    failure(ProxyFailurePhase::InvalidSelection, "upstream cannot be used as a connection pool key",
                            common::IoErr::Invalid);
            telemetry.record_proxy_failure(metric_failure_phase(selected_failure.phase));
            co_return proxy_failure_result(selected_failure);
        }
        const http::HttpConnectionGroupKey &connection_key = *selected->connection_key;
        ProxyRequestPlanResult planned = request_plan.prepared()
                                                 ? request_plan.rebind_endpoint(*selected)
                                                 : request_plan.prepare(*selected, exchange, proxy, input, telemetry);
        if (!planned) {
            telemetry.record_proxy_failure(planned.error().phase == ProxyRequestPlanErrorPhase::BuildRequest
                                                   ? AccessProxyFailurePhase::BuildRequest
                                                   : AccessProxyFailurePhase::BuildHeaders);
            co_return std::unexpected(planned.error().error);
        }

        const std::string_view provider_name =
                selected->provider_name.empty() ? selected->host_header : selected->provider_name;
        access_log.arm(provider_name, connection_key.host(), request_plan.request_head().target);
        telemetry.record_upstream_selection(*selected);
        AccessProviderTransaction provider_transaction = telemetry.start_provider_transaction(provider_name);
        provider_transaction.add_upstream(selected->host_header, attempt + 1);
        provider_transaction.add_uri(request_plan.request_head().target);
        ProxyAttemptMetricScope attempt_metrics(telemetry);

        // Connect acquisition interval, per attempt: from the provider
        // transaction's start (the Java ConnRecorder's tx.getTimeNano()) until
        // the connection is usable — pool wait, DNS, happy-eyeballs/sequential
        // dialing, TLS handshake, and the ALPN check all fall inside. The Java
        // connect tag stops at TCP establishment (netty completes the
        // handshake asynchronously), so this value is a superset of it.
        const auto connect_started = event::EventLoop::current().now();
        auto connected = co_await acquire_proxy_upstream_connection(pool_, dns_resolver_, connection_key, tls_policy,
                                                                    options_.connect_timeout, options_.happy_eyeballs);
        if (!connected) {
            provider_transaction.add_connect(elapsed_since(connect_started));
            telemetry.record_proxy_connection(connected.error().observation);
            ProxyFailure connect_failure = from_connect_error(connected.error());
            record_provider_failure(provider_transaction, telemetry, attempt_metrics, connect_failure, *selected);
            proxy.address_selector->report_address(*selected, false);
            FIBER_ASSERT(excluded_selection_token_count < excluded_selection_tokens.size());
            excluded_selection_tokens[excluded_selection_token_count++] = selected->selection_token;
            previous_failure = connect_failure;
            continue;
        }
        telemetry.record_proxy_connection(connected->observation);
        // Java ConnRecorder: a reused connection reports the negated count of
        // requests it has served; a fresh one reports connect latency.
        const std::uint64_t served_requests = connected->connection->request_count();
        if (served_requests == 0) {
            provider_transaction.add_connect(elapsed_since(connect_started));
        }
        access_log.set_connect_nano(served_requests > 0 ? -static_cast<std::int64_t>(served_requests)
                                                        : access_log.elapsed_nano());
        UpstreamAttempt upstream_attempt(exchange, proxy, input, telemetry, request_plan, *selected, *connected,
                                         *proxy.address_selector, options_, provider_transaction, attempt_metrics,
                                         websocket_metrics, access_log);
        co_return co_await upstream_attempt.run();
    }

    if (!previous_failure) {
        telemetry.record_proxy_failure(AccessProxyFailurePhase::NoUpstreamHosts);
    }
    co_return proxy_failure_result(previous_failure.value_or(
            failure(ProxyFailurePhase::NoUpstreamHosts, "no usable upstream", common::IoErr::NotFound)));
}

} // namespace fiber::access_server
