#ifndef FIBER_ACCESS_SERVER_REQUEST_OBSERVABILITY_H
#define FIBER_ACCESS_SERVER_REQUEST_OBSERVABILITY_H

#include "AccessEdgeFunctionTransaction.h"
#include "AccessJsonLog.h"
#include "AccessProviderTransaction.h"
#include "AccessServerMetrics.h"

#include <chrono>
#include <cstddef>
#include <optional>
#include <string_view>

#include <fiber/cat/Transaction.h>
#include <fiber/common/IoError.h>

namespace fiber::cat {
class CatClient;
}

namespace fiber::http {
class HttpExchange;
class HttpHeaders;
} // namespace fiber::http

namespace fiber::access_server {

struct ClientMetadata;
struct CompiledRoute;
struct Exception;
struct ProxyConnectionObservation;
struct ProxyUpstreamEndpoint;
class ScriptExecutionContext;
class TracePropagation;

// Java ClusteredLoadBalancer.loadBalance records one LoadBalance event per
// address-selection attempt; the outcome maps to the Java statuses SUC / "cbt"
// / ERROR.
enum class AccessClusterSelectionResult : std::uint8_t {
    Selected,
    CircuitBroken,
    NoHosts,
};

// One address-selection attempt: the request-specified cluster (trace context
// or gray), the route's configured cluster, and whether the decider fell back
// to the configured cluster after the request-specified selection failed.
struct AccessClusterSelection {
    std::string_view service;
    std::optional<std::string_view> requested_cluster;
    std::optional<std::string_view> configured_cluster;
    bool fell_back = false;
    AccessClusterSelectionResult result = AccessClusterSelectionResult::Selected;
};

// Owns request metrics, CAT records, bounded log fields, and terminal request
// accounting. Request execution and trace propagation remain explicit inputs.
class RequestObservability final {
public:
    // json_inbound carries the pre-synthesis forwarding headers for the JSON access log
    // (see AccessJsonLogInbound); nullptr reads them from the exchange as it is now.
    RequestObservability(http::HttpExchange &exchange, AccessServerMetrics::Worker *metrics, cat::CatClient *cat_client,
                         const ClientMetadata &client_metadata, TracePropagation &trace,
                         const AccessJsonLogInbound *json_inbound = nullptr) noexcept;

    RequestObservability(const RequestObservability &) = delete;
    RequestObservability &operator=(const RequestObservability &) = delete;
    RequestObservability(RequestObservability &&) = delete;
    RequestObservability &operator=(RequestObservability &&) = delete;

    void finish(http::HttpExchange &exchange) noexcept;

    void set_project(ScriptExecutionContext &execution, std::string_view project, std::string_view effective_host,
                     std::string_view context_cluster, std::string_view host_pattern) noexcept;
    void set_route(ScriptExecutionContext &execution, const CompiledRoute &route) noexcept;
    void record_exception(ScriptExecutionContext &execution, const Exception &exception) noexcept;
    void record_upstream_exception(ScriptExecutionContext &execution, const Exception &exception) noexcept;
    // Failure mark only; the retired root-level ResponseError event is
    // superseded by the stage-attributed CALL_ERROR / ReqBodyErr / RespBodyErr
    // events on the provider transaction.
    void record_response_error(ScriptExecutionContext &execution, common::IoErr error) noexcept;
    // The error responder itself failing to deliver its page: a root-level
    // CALL_ERROR/write_resp event with the error_responder phase.
    void record_error_response_failure(ScriptExecutionContext &execution, common::IoErr error) noexcept;
    void record_response_compression(bool compressed) noexcept;
    void record_response_compression_not_acceptable() noexcept;
    void record_proxy_execution(AccessProxyExecutionResult result) noexcept;
    void record_proxy_attempt_started() noexcept;
    void record_proxy_attempt_finished(AccessProxyAttemptResult result) noexcept;
    void record_proxy_failure(AccessProxyFailurePhase phase) noexcept;
    void record_proxy_connection(const ProxyConnectionObservation &observation) noexcept;
    void record_websocket_handshake(AccessWebSocketHandshakeResult result) noexcept;
    void record_websocket_session_started() noexcept;
    void record_websocket_session_finished(AccessWebSocketSessionResult result) noexcept;
    void record_proxy_body_idle_timeout(AccessBodyIdleDirection direction) noexcept;
    // Dynamic-series recorders. The response metric fires at upstream
    // response-head arrival (per attempt); the transport-error label is the
    // coarse connect/request_timeout/io_err classification computed by the
    // proxy executor; circuit rejections fire per failed address selection.
    void record_provider_response(const ProxyUpstreamEndpoint &endpoint, int status_code) noexcept;
    void record_proxy_transport_error(std::string_view app, std::string_view ip_port,
                                      std::string_view error_label) noexcept;
    void record_circuit_rejection(std::string_view app) noexcept;
    // Body-transfer accounting. The two accumulate request-scoped totals that
    // finish() feeds into the fixed byte families, the size histograms, and the
    // route-labeled dynamic series; the per-attempt recorder emits the
    // provider-labeled dynamic series immediately (each attempt owns its own
    // endpoint labels). Zero-byte transfers record nothing.
    void record_request_body_transfer(std::uint64_t downstream_bytes, std::uint64_t upstream_bytes) noexcept;
    void record_response_body_upstream(std::uint64_t bytes) noexcept;
    void record_provider_body_transfer(const ProxyUpstreamEndpoint &endpoint, AccessBodyDirection direction,
                                       std::uint64_t bytes) noexcept;
    // Edge-function execution families. The edge executor fires these directly;
    // labels are the mounted function name and its project, plus the fixed
    // error reason vocabulary or the script-chosen event/label pair.
    void record_edge_function_evaluated(std::string_view function, std::string_view project) noexcept;
    void record_edge_function_duration(std::string_view function, std::chrono::nanoseconds elapsed) noexcept;
    void record_edge_function_error(std::string_view function, std::string_view reason) noexcept;
    void record_edge_function_event(std::string_view function, std::string_view event, std::string_view label) noexcept;
    void record_edge_function_report_overflow(std::string_view function) noexcept;
    // A mount skipped before execution by sticky ratio sampling; the function
    // stays mounted and observable, only this execution was excluded.
    void record_edge_function_sampled_out(std::string_view function, std::string_view project) noexcept;
    // Request-body prefix bytes lazily buffered for $req.body in edge functions.
    void record_edge_function_body_buffered(std::uint64_t bytes) noexcept;
    // Raw input versus compressed wire output of the gzip response path, read
    // from the gzip writer stats when the telemetry is destroyed.
    void record_response_compression_bytes(std::uint64_t raw_bytes, std::uint64_t compressed_bytes) noexcept;
    void mark_io_error(ScriptExecutionContext &execution, common::IoErr error) noexcept;
    void set_upstream(ScriptExecutionContext &execution, const ProxyUpstreamEndpoint &endpoint) noexcept;
    void record_cluster_selection(const AccessClusterSelection &selection) noexcept;
    // JSON access log. Every method below is a no-op while that log is disabled.
    // hi_trace_id is the inbound HI-SPAN-ID or the root transaction's message id, the value
    // the Java ledger logs in the same column; trace_parent is the W3C traceparent.
    void note_trace_ids(std::string_view hi_trace_id, std::string_view trace_parent) noexcept {
        json_log_.set_trace_ids(hi_trace_id, trace_parent);
    }
    // One upstream attempt, from selection until the executor leaves it.
    void begin_upstream_attempt() noexcept { json_log_.begin_upstream_attempt(); }
    void record_upstream_selection(const ProxyUpstreamEndpoint &endpoint) noexcept;
    void record_upstream_response(int status, const http::HttpHeaders &upstream_headers) noexcept {
        json_log_.record_upstream_response(status, upstream_headers);
    }
    void record_upstream_failure(common::IoErr error) noexcept { json_log_.record_upstream_failure(error); }
    void finish_upstream_attempt() noexcept { json_log_.finish_upstream_attempt(); }
    void note_request_body_bytes(std::uint64_t bytes) noexcept { json_log_.add_request_body_bytes(bytes); }
    [[nodiscard]] AccessProviderTransaction start_provider_transaction(std::string_view name) noexcept;
    // One child transaction per actually-executed edge function; the edge
    // executor owns its lifecycle (phase + cost tags + terminal status).
    [[nodiscard]] AccessEdgeFunctionTransaction start_edge_function_transaction(std::string_view name) noexcept;
    void start_websocket_session(std::string_view name, bool extended_connect) noexcept;
    void finish_websocket_session(bool closed) noexcept;

    [[nodiscard]] cat::Transaction &root_transaction() noexcept { return root_; }

private:
    void add_root_data(std::string_view key, std::string_view value) noexcept;
    void mark_failed(ScriptExecutionContext &execution, std::string_view error) noexcept;
    void update_transaction_name(ScriptExecutionContext &execution) noexcept;
    void write_json_access_log(const http::HttpExchange &exchange, std::int64_t request_millis) noexcept;

    AccessServerMetrics::Worker *metrics_ = nullptr;
    std::chrono::steady_clock::time_point started_{};
    cat::Transaction root_;
    cat::Event websocket_event_;
    std::chrono::steady_clock::time_point websocket_started_{};
    // Capture for the JSON access line written at finish().
    AccessJsonLogState json_log_;
    std::string_view project_;
    std::string_view host_pattern_;
    std::string_view route_;
    std::string_view upstream_;
    std::string_view response_compression_;
    std::string_view error_;
    // Request-scoped body byte totals accumulated by the proxy executor; fed
    // into the metrics families once at finish(), where the delivered response
    // stats and the route labels are all known.
    std::uint64_t request_body_downstream_bytes_ = 0;
    std::uint64_t request_body_upstream_bytes_ = 0;
    std::uint64_t response_body_upstream_bytes_ = 0;
    bool execution_failed_ = false;
    bool failure_recorded_ = false;
    bool exception_recorded_ = false;
    bool finished_ = false;
};

} // namespace fiber::access_server

#endif // FIBER_ACCESS_SERVER_REQUEST_OBSERVABILITY_H
