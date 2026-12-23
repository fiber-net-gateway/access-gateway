#ifndef FIBER_ACCESS_SERVER_ACCESS_REQUEST_TELEMETRY_H
#define FIBER_ACCESS_SERVER_ACCESS_REQUEST_TELEMETRY_H

#include "../execution/ClientMetadata.h"
#include "../routing/RequestTraceServices.h"
#include "AccessEdgeFunctionTransaction.h"
#include "AccessJsonLog.h"
#include "AccessProviderTransaction.h"
#include "RequestObservability.h"
#include "ScriptExecutionContext.h"
#include "TracePropagation.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include <fiber/common/IoError.h>
#include <fiber/common/NonCopyable.h>
#include <fiber/common/NonMovable.h>
#include <fiber/http/GzipResponseWriter.h>
#include <fiber/http/HttpResponseWriter.h>

namespace fiber::cat {
class CatClient;
}

namespace fiber::http {
class HttpExchange;
}

namespace fiber::http_script {
class ConstPackage;
}

namespace fiber::access_server {

struct Exception;
struct CompiledRoute;
struct ProxyUpstreamEndpoint;
struct ProxyConnectionObservation;
class ClientMetadataResolver;

// Stable request-lifetime façade. By-value components keep request ownership in
// one place while separating scripting, propagation, and observability policy.
class AccessRequestTelemetry final : public common::NonCopyable, public common::NonMovable {
public:
    // json_inbound carries the request's forwarding headers as the client sent them, for the
    // JSON access log; see AccessJsonLogInbound.
    AccessRequestTelemetry(http::HttpExchange &exchange, AccessServerMetrics::Worker *metrics,
                           cat::CatClient *cat_client, const ClientMetadataResolver *client_metadata_resolver = nullptr,
                           const AccessJsonLogInbound *json_inbound = nullptr) noexcept;
    ~AccessRequestTelemetry() noexcept;

    void set_project(std::string_view project, std::string_view effective_host,
                     std::string_view host_pattern = {}) noexcept;
    void set_route(const CompiledRoute &route) noexcept { observability_.set_route(execution_, route); }
    void record_exception(const Exception &exception) noexcept {
        observability_.record_exception(execution_, exception);
    }
    void record_upstream_exception(const Exception &exception) noexcept {
        observability_.record_upstream_exception(execution_, exception);
    }
    void record_response_error(common::IoErr error) noexcept {
        observability_.record_response_error(execution_, error);
    }
    void record_error_response_failure(common::IoErr error) noexcept {
        observability_.record_error_response_failure(execution_, error);
    }
    void record_response_compression(bool compressed) noexcept {
        observability_.record_response_compression(compressed);
        response_compression_recorded_ = true;
    }
    void record_response_compression_not_acceptable() noexcept {
        observability_.record_response_compression_not_acceptable();
        response_compression_recorded_ = true;
    }
    void record_proxy_execution(AccessProxyExecutionResult result) noexcept {
        observability_.record_proxy_execution(result);
    }
    // The response-body pipe tears down a still-open downstream channel itself
    // on gateway-policy failures (body limit, idle timeout, upstream mid-body
    // reset). The latch lets the final execution-result classification tell
    // that self-inflicted teardown apart from a client-initiated close.
    void mark_response_channel_self_abort() noexcept { response_channel_self_abort_ = true; }
    [[nodiscard]] bool response_channel_self_abort() const noexcept { return response_channel_self_abort_; }
    void record_proxy_attempt_started() noexcept { observability_.record_proxy_attempt_started(); }
    void record_proxy_attempt_finished(AccessProxyAttemptResult result) noexcept {
        observability_.record_proxy_attempt_finished(result);
    }
    void record_proxy_failure(AccessProxyFailurePhase phase) noexcept { observability_.record_proxy_failure(phase); }
    void record_proxy_connection(const ProxyConnectionObservation &observation) noexcept {
        observability_.record_proxy_connection(observation);
    }
    void record_websocket_handshake(AccessWebSocketHandshakeResult result) noexcept {
        observability_.record_websocket_handshake(result);
    }
    void record_websocket_session_started() noexcept { observability_.record_websocket_session_started(); }
    void record_websocket_session_finished(AccessWebSocketSessionResult result) noexcept {
        observability_.record_websocket_session_finished(result);
    }
    void record_proxy_body_idle_timeout(AccessBodyIdleDirection direction) noexcept {
        observability_.record_proxy_body_idle_timeout(direction);
    }
    // Dynamic-series recorders; see RequestObservability for the semantics.
    void record_provider_response(const ProxyUpstreamEndpoint &endpoint, int status_code) noexcept {
        observability_.record_provider_response(endpoint, status_code);
    }
    void record_proxy_transport_error(std::string_view app, std::string_view ip_port,
                                      std::string_view error_label) noexcept {
        observability_.record_proxy_transport_error(app, ip_port, error_label);
    }
    void record_circuit_rejection(std::string_view app) noexcept { observability_.record_circuit_rejection(app); }
    // Body-transfer accounting; see RequestObservability for the semantics.
    void record_request_body_transfer(std::uint64_t downstream_bytes, std::uint64_t upstream_bytes) noexcept {
        observability_.record_request_body_transfer(downstream_bytes, upstream_bytes);
    }
    void record_response_body_upstream(std::uint64_t bytes) noexcept {
        observability_.record_response_body_upstream(bytes);
    }
    void record_provider_body_transfer(const ProxyUpstreamEndpoint &endpoint, AccessBodyDirection direction,
                                       std::uint64_t bytes) noexcept {
        observability_.record_provider_body_transfer(endpoint, direction, bytes);
    }
    // Edge-function execution families; see RequestObservability for the semantics.
    void record_edge_function_evaluated(std::string_view function, std::string_view project) noexcept {
        observability_.record_edge_function_evaluated(function, project);
    }
    void record_edge_function_duration(std::string_view function, std::chrono::nanoseconds elapsed) noexcept {
        observability_.record_edge_function_duration(function, elapsed);
    }
    void record_edge_function_error(std::string_view function, std::string_view reason) noexcept {
        observability_.record_edge_function_error(function, reason);
    }
    void record_edge_function_event(std::string_view function, std::string_view event,
                                    std::string_view label) noexcept {
        observability_.record_edge_function_event(function, event, label);
    }
    void record_edge_function_report_overflow(std::string_view function) noexcept {
        observability_.record_edge_function_report_overflow(function);
    }
    void record_edge_function_sampled_out(std::string_view function, std::string_view project) noexcept {
        observability_.record_edge_function_sampled_out(function, project);
    }
    void record_edge_function_body_buffered(std::uint64_t bytes) noexcept {
        observability_.record_edge_function_body_buffered(bytes);
    }
    void mark_io_error(common::IoErr error) noexcept { observability_.mark_io_error(execution_, error); }
    void set_upstream(const ProxyUpstreamEndpoint &endpoint) noexcept {
        observability_.set_upstream(execution_, endpoint);
    }
    void record_cluster_selection(const AccessClusterSelection &selection) noexcept {
        observability_.record_cluster_selection(selection);
    }
    [[nodiscard]] AccessProviderTransaction start_provider_transaction(std::string_view name) noexcept {
        return observability_.start_provider_transaction(name);
    }
    [[nodiscard]] AccessEdgeFunctionTransaction start_edge_function_transaction(std::string_view name) noexcept {
        return observability_.start_edge_function_transaction(name);
    }
    void start_websocket_session(std::string_view name, bool extended_connect) noexcept {
        observability_.start_websocket_session(name, extended_connect);
    }
    void finish_websocket_session(bool closed) noexcept { observability_.finish_websocket_session(closed); }
    // JSON access log. Each call is a no-op while that log is disabled.
    void begin_upstream_attempt() noexcept { observability_.begin_upstream_attempt(); }
    void record_upstream_selection(const ProxyUpstreamEndpoint &endpoint) noexcept {
        observability_.record_upstream_selection(endpoint);
    }
    void record_upstream_response(int status, const http::HttpHeaders &upstream_headers) noexcept {
        observability_.record_upstream_response(status, upstream_headers);
    }
    void record_upstream_failure(common::IoErr error) noexcept { observability_.record_upstream_failure(error); }
    void finish_upstream_attempt() noexcept { observability_.finish_upstream_attempt(); }
    // Request body bytes this executor read from the exchange itself. Readers that go through
    // prefetched_body() are counted there instead, so every byte is reported once.
    void record_request_body_read(std::uint64_t bytes) noexcept { observability_.note_request_body_bytes(bytes); }

    [[nodiscard]] std::string_view trace_id() const noexcept { return trace_.trace_id(); }
    [[nodiscard]] std::string_view trace_message_id() const noexcept { return trace_.trace_message_id(); }
    [[nodiscard]] std::string_view trace_parent() const noexcept { return trace_.trace_parent(); }
    [[nodiscard]] std::optional<std::string_view> trace_context(std::string_view key) const noexcept {
        return trace_.trace_context(key);
    }
    [[nodiscard]] common::IoResult<void> put_trace_context(std::string_view key, std::string_view value) noexcept {
        return trace_.put_trace_context(observability_.root_transaction(), key, value);
    }
    void remove_trace_context(std::string_view key) noexcept {
        trace_.remove_trace_context(observability_.root_transaction(), key);
    }
    // The worker attaches its script HTTP services after construction; until
    // then script upstream acquisition fails closed.
    void attach_script_services(http_script::HttpScriptServices &upstream) noexcept {
        trace_services_.attach_upstream(upstream);
    }
    [[nodiscard]] http_script::ScriptExchangeCtx &script_context() noexcept { return execution_.script_context(); }
    [[nodiscard]] const http_script::ScriptExchangeCtx &script_context() const noexcept {
        return execution_.script_context();
    }
    [[nodiscard]] PrefetchedRequestBody &prefetched_body() noexcept { return execution_.prefetched_body(); }
    [[nodiscard]] const PrefetchedRequestBody &prefetched_body() const noexcept { return execution_.prefetched_body(); }
    [[nodiscard]] http::HttpHeaders &response_headers() noexcept { return execution_.response_headers(); }
    [[nodiscard]] const http::HttpHeaders &response_headers() const noexcept { return execution_.response_headers(); }
    [[nodiscard]] http::HttpResponseWriter &response_writer() noexcept { return response_writer_; }
    [[nodiscard]] const http::HttpResponseWriter &response_writer() const noexcept { return response_writer_; }
    [[nodiscard]] common::IoResult<void> enable_response_compression(std::uint8_t level,
                                                                     bool request_accepts_gzip) noexcept;
    [[nodiscard]] const ClientMetadata &client_metadata() const noexcept { return client_metadata_; }
    [[nodiscard]] bool finalize_response_headers() noexcept {
        return trace_.finalize_response_headers(execution_.response_headers());
    }
    [[nodiscard]] bool inject_upstream_headers(http::HttpHeaders &headers,
                                               AccessProviderTransaction &provider) noexcept {
        return trace_.inject_upstream_headers(headers, execution_, observability_.root_transaction(), provider);
    }

private:
    // Construction order is a lifetime invariant: observability is destroyed
    // before the trace, metadata, and exchange-backed execution state it reads.
    ScriptExecutionContext execution_;
    http::HttpResponseWriter response_writer_;
    std::optional<http::GzipResponseWriter> gzip_writer_;
    bool response_compression_recorded_ = false;
    bool response_channel_self_abort_ = false;
    ClientMetadata client_metadata_;
    TracePropagation trace_;
    // Installed on the execution context in the constructor: the trace
    // constants ($context / $header.traceparent) read it through services().
    RequestTraceServices trace_services_;
    RequestObservability observability_;
};

} // namespace fiber::access_server

#endif // FIBER_ACCESS_SERVER_ACCESS_REQUEST_TELEMETRY_H
