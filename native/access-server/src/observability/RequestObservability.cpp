#include "RequestObservability.h"

#include "AccessJsonLog.h"
#include "AccessLogChannel.h"
#include "ScriptExecutionContext.h"
#include "TracePropagation.h"

#include "../execution/AccessResult.h"
#include "../execution/ClientMetadata.h"
#include "../execution/ProxyUpstreamConnection.h"
#include "../routing/ProjectRouteSnapshot.h"
#include "../routing/ProxyAddressSelector.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <utility>

#include <fiber/cat/CatClient.h>
#include <fiber/cat/MessageTrace.h>
#include <fiber/cat/Status.h>
#include <fiber/event/EventLoop.h>
#include <fiber/http/HttpExchange.h>
#include <fiber/http/HttpHeaderHash.h>
#include <fiber/http/HttpHeaders.h>
#include <fiber/log/Log.h>

namespace fiber::access_server {
namespace {

constexpr std::string_view kTraceIdLowcaseHeader = "hi-trace-id";
constexpr std::uint64_t kTraceIdHeaderHash = http::http_header_name_hash(kTraceIdLowcaseHeader);
constexpr std::string_view kParentSpanIdLowcaseHeader = "hi-span-id-parent";
constexpr std::uint64_t kParentSpanIdHeaderHash = http::http_header_name_hash(kParentSpanIdLowcaseHeader);
constexpr std::string_view kSpanIdLowcaseHeader = "hi-span-id";
constexpr std::uint64_t kSpanIdHeaderHash = http::http_header_name_hash(kSpanIdLowcaseHeader);
constexpr std::size_t kMaxUserAgentBytes = 1024;

std::string_view integer_text(char *buffer, std::size_t capacity, std::int64_t value) noexcept {
    const auto converted = std::to_chars(buffer, buffer + capacity, value);
    if (converted.ec != std::errc{}) {
        return {};
    }
    return std::string_view(buffer, static_cast<std::size_t>(converted.ptr - buffer));
}

bool has_inbound_context(const cat::MessageTraceContext &context) noexcept {
    return !context.message_id.empty() || !context.root_message_id.empty() || !context.parent_message_id.empty();
}

// Wire protocol of the client connection, not the extended CONNECT :protocol.
std::string_view client_protocol_name(http::HttpVersion version) noexcept {
    switch (version) {
        case http::HttpVersion::HTTP_1_0:
        case http::HttpVersion::HTTP_1_1:
            return "h1";
        case http::HttpVersion::HTTP_2_0:
            return "h2";
        case http::HttpVersion::HTTP_3_0:
            return "h3";
        default:
            return {};
    }
}

cat::MessageTraceContext read_trace_context(const http::HttpHeaders &headers) noexcept {
    return {
            .message_id = headers.get(kSpanIdLowcaseHeader, kSpanIdHeaderHash),
            .root_message_id = headers.get(kTraceIdLowcaseHeader, kTraceIdHeaderHash),
            .parent_message_id = headers.get(kParentSpanIdLowcaseHeader, kParentSpanIdHeaderHash),
    };
}

} // namespace

RequestObservability::RequestObservability(http::HttpExchange &exchange, AccessServerMetrics::Worker *metrics,
                                           cat::CatClient *cat_client, const ClientMetadata &client_metadata,
                                           TracePropagation &trace, const AccessJsonLogInbound *json_inbound) noexcept :
    metrics_(metrics), started_(event::EventLoop::current().now()) {
    if (metrics_) {
        metrics_->request_started();
    }
    trace.initialize(exchange);
    // Before any script runs: the request head and URI are still what the client sent.
    json_log_.capture(exchange, json_inbound);
    if (!cat_client) {
        return;
    }

    const cat::MessageTraceContext inbound = read_trace_context(exchange.request_headers());
    const bool inherited = has_inbound_context(inbound);
    bool invalid_fallback = false;
    auto created =
            cat_client->create_isolated_transaction(exchange.pool(), "URL", exchange.uri().path, {.context = inbound});
    if (!created && inherited &&
        (created.error() == cat::RecordError::InvalidContext || created.error() == cat::RecordError::LimitExceeded)) {
        invalid_fallback = true;
        created = cat_client->create_isolated_transaction(exchange.pool(), "URL", exchange.uri().path);
    }
    if (!created) {
        return;
    }
    root_ = std::move(*created);
    trace.attach_cat(root_);

    (void) root_.set_data_separator(' ');
    add_root_data("method", exchange.method_view());
    add_root_data("host", exchange.header("Host"));
    add_root_data("path", exchange.uri().path);
    add_root_data("protocol", client_protocol_name(exchange.version()));
    add_root_data("content_type", exchange.header("Content-Type"));
    const std::string peer_ip = client_metadata.peer_address.to_string();
    const std::string client_ip =
            client_metadata.has_client_address ? client_metadata.client_address.to_string() : std::string{};
    add_root_data("realIp", client_ip);
    add_root_data("clientIp", client_ip);
    add_root_data("peerIp", peer_ip);
    add_root_data("clientScheme", client_metadata.external_scheme);
    add_root_data("clientAddressSource", client_address_source_name(client_metadata.address_source));
    add_root_data("clientSchemeSource", client_scheme_source_name(client_metadata.scheme_source));
    add_root_data("forwardingStatus", forwarding_status_name(client_metadata.forwarding_status));
    add_root_data("traceparent", trace.trace_parent());
    const std::string_view user_agent = exchange.header("User-Agent");
    if (!user_agent.empty()) {
        if (user_agent.size() > kMaxUserAgentBytes) {
            add_root_data("userAgentTruncated", "true");
        }
        add_root_data("userAgent", user_agent.substr(0, kMaxUserAgentBytes));
    }
    add_root_data("trace_context", invalid_fallback ? "invalid_fallback" : (inherited ? "continued" : "new"));
}

void RequestObservability::finish(http::HttpExchange &exchange) noexcept {
    if (finished_) {
        return;
    }
    finished_ = true;

    const auto finished = event::EventLoop::current().now();
    const auto duration = std::chrono::duration_cast<std::chrono::microseconds>(finished - started_);
    const http::HttpResponseStats &response = exchange.response_stats();
    // Exact status text shared by the root transaction data and the dynamic
    // route series: the delivered code, with the aborted bucket rendered as 0.
    std::array<char, std::numeric_limits<int>::digits10 + 3> status_buffer{};
    const auto status =
            std::to_chars(status_buffer.data(), status_buffer.data() + status_buffer.size(), response.status_code);
    const std::string_view status_text =
            status.ec == std::errc{} ? std::string_view(status_buffer.data(),
                                                        static_cast<std::size_t>(status.ptr - status_buffer.data()))
                                     : std::string_view("0");
    if (metrics_) {
        metrics_->request_finished(response, duration);
        metrics_->route_request_finished(host_pattern_, route_, status_text);
        // Body-transfer families. The downstream response bytes are the wire
        // bytes Fiber already accounted (post-compression, including truncated
        // transfers and static/error bodies); the other three legs come from the
        // proxy executor's accumulated reader/writer counts. Zero-byte legs stay
        // absent from the histograms and the dynamic series so bodyless traffic
        // neither skews the size distribution nor churns the LRU caps.
        metrics_->request_body_transferred(AccessBodySide::Downstream, request_body_downstream_bytes_);
        metrics_->request_body_transferred(AccessBodySide::Upstream, request_body_upstream_bytes_);
        metrics_->response_body_transferred(AccessBodySide::Upstream, response_body_upstream_bytes_);
        metrics_->response_body_transferred(AccessBodySide::Downstream, response.body_bytes_sent);
        metrics_->request_body_size(request_body_downstream_bytes_);
        metrics_->response_body_size(response_body_upstream_bytes_);
        metrics_->route_body_transferred(host_pattern_, route_, AccessBodyDirection::Request,
                                         request_body_downstream_bytes_);
        metrics_->route_body_transferred(host_pattern_, route_, AccessBodyDirection::Response,
                                         response.body_bytes_sent);
    }

    add_root_data("status", status_text);
    if (response.terminal_error != common::IoErr::None) {
        add_root_data("io_error", common::io_err_name(response.terminal_error));
    }
    // A tunnel still open when the request ends was aborted by a destroyed
    // proxy coroutine; the event must complete before the root transaction.
    if (websocket_event_.valid()) {
        finish_websocket_session(false);
    }
    if (root_.valid()) {
        const bool success = !execution_failed_ && response.completed && response.terminal_error == common::IoErr::None;
        (void) root_.complete(success ? cat::status::Success : cat::status::Error);
    }
    // Last, once every fact of the request is known.
    write_json_access_log(exchange, std::chrono::duration_cast<std::chrono::milliseconds>(finished - started_).count());
}

void RequestObservability::write_json_access_log(const http::HttpExchange &exchange,
                                                 std::int64_t request_millis) noexcept {
    if (!json_log_.enabled()) {
        return;
    }
    AccessLogChannel *const channel = access_log_channel();
    if (channel == nullptr) {
        return;
    }
    try {
        AccessJsonLogRecord record = json_log_.build_record(exchange, request_millis);
        record.utc_offset_minutes = channel->utc_offset_minutes();
        std::string line;
        encode_access_json_log_line(record, line);
        channel->submit_json(std::move(line));
    } catch (...) {
        // Logging must never fail a request.
    }
}

void RequestObservability::record_response_compression(bool compressed) noexcept {
    response_compression_ = compressed ? std::string_view("gzip") : std::string_view("identity");
    add_root_data("responseCompression", response_compression_);
    if (metrics_) {
        metrics_->response_compression_selected(compressed);
    }
}

void RequestObservability::record_response_compression_not_acceptable() noexcept {
    response_compression_ = "not_acceptable";
    add_root_data("responseCompression", response_compression_);
    if (metrics_) {
        metrics_->response_compression_not_acceptable();
    }
}

void RequestObservability::record_proxy_execution(AccessProxyExecutionResult result) noexcept {
    if (metrics_) {
        metrics_->proxy_execution_finished(result);
    }
}

void RequestObservability::record_proxy_attempt_started() noexcept {
    if (metrics_) {
        metrics_->proxy_attempt_started();
    }
}

void RequestObservability::record_proxy_attempt_finished(AccessProxyAttemptResult result) noexcept {
    if (metrics_) {
        metrics_->proxy_attempt_finished(result);
    }
}

void RequestObservability::record_proxy_failure(AccessProxyFailurePhase phase) noexcept {
    if (metrics_) {
        metrics_->proxy_failure(phase);
    }
}

void RequestObservability::record_proxy_connection(const ProxyConnectionObservation &observation) noexcept {
    if (!metrics_) {
        return;
    }
    if (observation.pool_hits != 0) {
        metrics_->proxy_pool_acquired(AccessProxyPoolResult::Hit, observation.pool_hits);
    }
    if (observation.pool_misses != 0) {
        metrics_->proxy_pool_acquired(AccessProxyPoolResult::Miss, observation.pool_misses);
    }
    if (observation.pool_shutdown != 0) {
        metrics_->proxy_pool_acquired(AccessProxyPoolResult::Shutdown, observation.pool_shutdown);
    }
    if (observation.dns_success != 0) {
        metrics_->proxy_dns_resolved(AccessProxyDnsResult::Success, observation.dns_success);
    }
    if (observation.dns_empty != 0) {
        metrics_->proxy_dns_resolved(AccessProxyDnsResult::Empty, observation.dns_empty);
    }
    if (observation.dns_failure != 0) {
        metrics_->proxy_dns_resolved(AccessProxyDnsResult::Failure, observation.dns_failure);
    }
    if (observation.dns_unavailable != 0) {
        metrics_->proxy_dns_resolved(AccessProxyDnsResult::Unavailable, observation.dns_unavailable);
    }
    if (observation.connect_success != 0) {
        metrics_->proxy_connect_attempted(AccessProxyConnectResult::Success, observation.connect_success);
    }
    if (observation.connect_failure != 0) {
        metrics_->proxy_connect_attempted(AccessProxyConnectResult::Failure, observation.connect_failure);
    }
    if (observation.tls_failure != 0) {
        metrics_->proxy_connect_attempted(AccessProxyConnectResult::TlsFailure, observation.tls_failure);
    }
    if (observation.create_failure != 0) {
        metrics_->proxy_connect_attempted(AccessProxyConnectResult::CreateFailure, observation.create_failure);
    }
    if (observation.connect_candidates != 0) {
        metrics_->proxy_connect_candidates_observed(observation.connect_candidates);
    }
    if (observation.happy_eyeballs_success != 0) {
        metrics_->happy_eyeballs_finished(AccessHappyEyeballsResult::Success, observation.happy_eyeballs_success);
    }
    if (observation.happy_eyeballs_failure != 0) {
        metrics_->happy_eyeballs_finished(AccessHappyEyeballsResult::Failure, observation.happy_eyeballs_failure);
    }
}

void RequestObservability::record_websocket_handshake(AccessWebSocketHandshakeResult result) noexcept {
    if (metrics_) {
        metrics_->websocket_handshake_finished(result);
    }
}

void RequestObservability::record_websocket_session_started() noexcept {
    if (metrics_) {
        metrics_->websocket_session_started();
    }
}

void RequestObservability::record_websocket_session_finished(AccessWebSocketSessionResult result) noexcept {
    if (metrics_) {
        metrics_->websocket_session_finished(result);
    }
}

void RequestObservability::record_proxy_body_idle_timeout(AccessBodyIdleDirection direction) noexcept {
    if (metrics_) {
        metrics_->proxy_body_idle_timeout(direction);
    }
}

void RequestObservability::record_provider_response(const ProxyUpstreamEndpoint &endpoint, int status_code) noexcept {
    if (metrics_ == nullptr) {
        return;
    }
    std::array<char, 12> status_buffer{};
    const std::string_view status_text = integer_text(status_buffer.data(), status_buffer.size(), status_code);
    if (status_text.empty()) {
        return;
    }
    metrics_->provider_response_received(endpoint.provider_name, endpoint.host_header, status_text);
}

void RequestObservability::record_proxy_transport_error(std::string_view app, std::string_view ip_port,
                                                        std::string_view error_label) noexcept {
    if (metrics_) {
        metrics_->proxy_transport_error(app, ip_port, error_label);
    }
}

void RequestObservability::record_circuit_rejection(std::string_view app) noexcept {
    if (metrics_) {
        metrics_->upstream_circuit_rejected(app);
    }
}

void RequestObservability::record_request_body_transfer(std::uint64_t downstream_bytes,
                                                        std::uint64_t upstream_bytes) noexcept {
    request_body_downstream_bytes_ += downstream_bytes;
    request_body_upstream_bytes_ += upstream_bytes;
}

void RequestObservability::record_response_body_upstream(std::uint64_t bytes) noexcept {
    response_body_upstream_bytes_ += bytes;
    json_log_.add_upstream_response_body_bytes(bytes);
}

void RequestObservability::record_provider_body_transfer(const ProxyUpstreamEndpoint &endpoint,
                                                         AccessBodyDirection direction, std::uint64_t bytes) noexcept {
    if (metrics_ != nullptr && bytes != 0) {
        metrics_->provider_body_transferred(endpoint.provider_name, endpoint.host_header, direction, bytes);
    }
}

void RequestObservability::record_edge_function_evaluated(std::string_view function,
                                                          std::string_view project) noexcept {
    if (metrics_) {
        metrics_->edge_function_evaluated(function, project);
    }
}

void RequestObservability::record_edge_function_duration(std::string_view function,
                                                         std::chrono::nanoseconds elapsed) noexcept {
    if (metrics_) {
        metrics_->edge_function_duration(function, elapsed);
    }
}

void RequestObservability::record_edge_function_error(std::string_view function, std::string_view reason) noexcept {
    if (metrics_) {
        metrics_->edge_function_error(function, reason);
    }
}

void RequestObservability::record_edge_function_event(std::string_view function, std::string_view event,
                                                      std::string_view label) noexcept {
    if (metrics_) {
        metrics_->edge_function_event(function, event, label);
    }
}

void RequestObservability::record_edge_function_report_overflow(std::string_view function) noexcept {
    if (metrics_) {
        metrics_->edge_function_report_overflow(function);
    }
}

void RequestObservability::record_edge_function_sampled_out(std::string_view function,
                                                            std::string_view project) noexcept {
    if (metrics_) {
        metrics_->edge_function_sampled_out(function, project);
    }
}

void RequestObservability::record_edge_function_body_buffered(std::uint64_t bytes) noexcept {
    if (metrics_) {
        metrics_->edge_function_body_buffered(bytes);
    }
}

void RequestObservability::record_response_compression_bytes(std::uint64_t raw_bytes,
                                                             std::uint64_t compressed_bytes) noexcept {
    json_log_.record_compression(raw_bytes, compressed_bytes);
    if (metrics_ != nullptr) {
        metrics_->response_compression_bytes(AccessCompressionStream::Raw, raw_bytes);
        metrics_->response_compression_bytes(AccessCompressionStream::Compressed, compressed_bytes);
    }
}

void RequestObservability::record_upstream_selection(const ProxyUpstreamEndpoint &endpoint) noexcept {
    json_log_.select_upstream(*endpoint.connection_key, endpoint.host_header);
}

void RequestObservability::set_project(ScriptExecutionContext &execution, std::string_view project,
                                       std::string_view effective_host, std::string_view context_cluster,
                                       std::string_view host_pattern) noexcept {
    project_ = execution.copy_to_request_pool(project);
    json_log_.set_project(project);
    // The configured pattern outlives the request only as long as the pinned
    // snapshot; copy it with the other request-scoped route fields.
    host_pattern_ = execution.copy_to_request_pool(host_pattern);
    add_root_data("project", project);
    add_root_data("effectiveHost", effective_host);
    if (!context_cluster.empty()) {
        add_root_data("cluster", context_cluster);
    }
    update_transaction_name(execution);
}

void RequestObservability::set_route(ScriptExecutionContext &execution, const CompiledRoute &route) noexcept {
    route_ = execution.copy_to_request_pool(route.path);
    add_root_data("route", route.path);
    update_transaction_name(execution);
}

void RequestObservability::mark_failed(ScriptExecutionContext &execution, std::string_view error) noexcept {
    execution_failed_ = true;
    if (failure_recorded_) {
        return;
    }
    failure_recorded_ = true;
    error_ = execution.copy_to_request_pool(error);
    add_root_data("error", error);
}

void RequestObservability::record_exception(ScriptExecutionContext &execution, const Exception &exception) noexcept {
    mark_failed(execution, exception.name);
    if (exception_recorded_) {
        return;
    }
    exception_recorded_ = true;
    if (root_.valid()) {
        auto event = root_.start_event("FiberException", exception.name);
        if (event) {
            (void) event->add_data(exception.message);
            (void) event->complete(cat::status::Error);
        }
    }
}

void RequestObservability::record_upstream_exception(ScriptExecutionContext &execution,
                                                     const Exception &exception) noexcept {
    mark_failed(execution, exception.name);
}

void RequestObservability::record_response_error(ScriptExecutionContext &execution, common::IoErr error) noexcept {
    // Mark-only: the stage-attributed provider events (CALL_ERROR /
    // ReqBodyErr / RespBodyErr) carry the stage and io-error detail; the root
    // keeps the shared RESPONSE_ERROR outcome marker.
    (void) error;
    mark_failed(execution, "RESPONSE_ERROR");
}

void RequestObservability::record_error_response_failure(ScriptExecutionContext &execution,
                                                         common::IoErr error) noexcept {
    mark_failed(execution, "RESPONSE_ERROR");
    if (!root_.valid()) {
        return;
    }
    // The error responder failing to deliver the error page is almost always
    // the client going away mid-render; record it with the same write_resp
    // stage attribution the proxy path uses, on the root transaction (no
    // provider attempt is active on this path).
    auto event = root_.start_event("CALL_ERROR", "write_resp");
    if (event) {
        (void) event->add_data("phase", "error_responder");
        (void) event->add_data("io_error", common::io_err_name(error));
        (void) event->complete(cat::status::Fail);
    }
}

void RequestObservability::mark_io_error(ScriptExecutionContext &execution, common::IoErr error) noexcept {
    mark_failed(execution, common::io_err_name(error));
}

void RequestObservability::set_upstream(ScriptExecutionContext &execution,
                                        const ProxyUpstreamEndpoint &endpoint) noexcept {
    // Access-log field only; the upstream belongs to the provider transaction.
    upstream_ = execution.copy_to_request_pool(endpoint.host_header);
}

void RequestObservability::record_cluster_selection(const AccessClusterSelection &selection) noexcept {
    // Java ClusteredLoadBalancer.loadBalance: one LoadBalance child event per
    // selection attempt with tags req/fallback/final and status SUC / "cbt" /
    // ERROR. Static address selectors have no Java HostSource counterpart (no
    // service name, no cluster) and record nothing.
    if (!root_.valid() || selection.service.empty()) {
        return;
    }
    auto event = root_.start_event("LoadBalance", selection.service);
    if (!event) {
        return;
    }
    std::string_view final_cluster{};
    if (selection.fell_back && selection.configured_cluster) {
        // The Java deciders reset ctx.cluster to the configured cluster before
        // re-selecting, so both outcomes of the fallback carry it.
        final_cluster = *selection.configured_cluster;
    } else if (selection.requested_cluster) {
        final_cluster = *selection.requested_cluster;
    } else if (selection.configured_cluster) {
        final_cluster = *selection.configured_cluster;
    }
    if (selection.requested_cluster && !selection.requested_cluster->empty()) {
        (void) event->add_data("req", *selection.requested_cluster);
    }
    if (selection.fell_back && selection.configured_cluster) {
        (void) event->add_data("fallback", *selection.configured_cluster);
    }
    (void) event->add_data("final", final_cluster);
    const std::string_view status = selection.result == AccessClusterSelectionResult::CircuitBroken
                                            ? std::string_view("cbt")
                                    : selection.result == AccessClusterSelectionResult::NoHosts ? cat::status::Error
                                                                                                : cat::status::Success;
    (void) event->complete(status);
}

AccessProviderTransaction RequestObservability::start_provider_transaction(std::string_view name) noexcept {
    if (!root_.valid()) {
        return {};
    }
    auto transaction = root_.start_transaction("Access.Provider", name);
    if (!transaction) {
        return {};
    }
    return AccessProviderTransaction(std::move(*transaction));
}

AccessEdgeFunctionTransaction RequestObservability::start_edge_function_transaction(std::string_view name) noexcept {
    if (!root_.valid()) {
        return {};
    }
    auto transaction = root_.start_transaction("Access.EdgeFunction", name);
    if (!transaction) {
        return {};
    }
    return AccessEdgeFunctionTransaction(std::move(*transaction));
}

void RequestObservability::start_websocket_session(std::string_view name, bool extended_connect) noexcept {
    if (!root_.valid() || websocket_event_.valid()) {
        return;
    }
    auto event = root_.start_event("Access.WebSocket", name);
    if (!event) {
        return;
    }
    websocket_event_ = std::move(*event);
    websocket_started_ = event::EventLoop::current().now();
    (void) websocket_event_.add_data("downstream", extended_connect ? "extended_connect" : "h1_upgrade");
}

void RequestObservability::finish_websocket_session(bool closed) noexcept {
    if (!websocket_event_.valid()) {
        return;
    }
    const auto finished = event::EventLoop::current().now();
    const auto duration = std::chrono::duration_cast<std::chrono::microseconds>(finished - websocket_started_);
    std::array<char, std::numeric_limits<std::int64_t>::digits10 + 3> duration_buffer{};
    const std::string_view duration_text =
            integer_text(duration_buffer.data(), duration_buffer.size(), std::max<std::int64_t>(duration.count(), 0));
    (void) websocket_event_.add_data("result", closed ? "closed" : "aborted");
    if (!duration_text.empty()) {
        (void) websocket_event_.add_data("duration_us", duration_text);
    }
    (void) websocket_event_.complete(closed ? cat::status::Success : cat::status::Error);
}

void RequestObservability::add_root_data(std::string_view key, std::string_view value) noexcept {
    if (root_.valid() && !value.empty()) {
        (void) root_.add_data(key, value);
    }
}

void RequestObservability::update_transaction_name(ScriptExecutionContext &execution) noexcept {
    if (!root_.valid() || project_.empty()) {
        return;
    }
    if (route_.empty()) {
        (void) root_.set_name(project_);
        return;
    }
    if (project_.size() > std::numeric_limits<std::size_t>::max() - route_.size()) {
        return;
    }
    const std::size_t size = project_.size() + route_.size();
    char *name = execution.pool().alloc<char>(size);
    if (!name) {
        return;
    }
    std::memcpy(name, project_.data(), project_.size());
    std::memcpy(name + project_.size(), route_.data(), route_.size());
    (void) root_.set_name(std::string_view(name, size));
}

} // namespace fiber::access_server
