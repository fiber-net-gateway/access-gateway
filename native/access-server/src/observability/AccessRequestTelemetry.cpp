#include "AccessRequestTelemetry.h"

#include <fiber/http/HttpExchange.h>

#include <array>

namespace fiber::access_server {
namespace {

constexpr std::string_view kTraceCluster = "HI-TRACE-CLUSTER";

// access-server deliberately keeps this list fixed. It covers the text and
// structured-data representations emitted by the gateway while avoiding
// already-compressed media and arbitrary binary payloads.
constexpr std::array<std::string_view, 13> kGzipMimeTypes{
        "text/html",
        "text/plain",
        "text/css",
        "text/javascript",
        "text/xml",
        "application/javascript",
        "application/x-javascript",
        "application/json",
        "application/xml",
        "application/xhtml+xml",
        "application/rss+xml",
        "application/wasm",
        "image/svg+xml",
};

constexpr std::size_t kMinDynamicGzipBytes = 16 * 1024;

const ClientMetadataResolver &default_client_metadata_resolver() noexcept {
    static const ClientMetadataResolver resolver;
    return resolver;
}

} // namespace

AccessRequestTelemetry::AccessRequestTelemetry(http::HttpExchange &exchange, AccessServerMetrics::Worker *metrics,
                                               cat::CatClient *cat_client,
                                               const ClientMetadataResolver *client_metadata_resolver,
                                               const AccessJsonLogInbound *json_inbound) noexcept :
    execution_(exchange), response_writer_(http::make_http_response_writer(exchange)),
    client_metadata_((client_metadata_resolver ? *client_metadata_resolver : default_client_metadata_resolver())
                             .resolve(exchange)),
    trace_(exchange.pool()), trace_services_(trace_),
    observability_(exchange, metrics, cat_client, client_metadata_, trace_, json_inbound) {
    // Trace constants ($context / $header.traceparent) resolve through the
    // services pointer, so it is installed before any script can run.
    execution_.script_context().set_services(&trace_services_);
}

AccessRequestTelemetry::~AccessRequestTelemetry() noexcept {
    if (gzip_writer_) {
        // Byte accounting is independent of the decision recording below: a
        // bypassed writer reports zeros for both streams and stays silent, and
        // an explicitly recorded decision (static RESPONSE routes) must not
        // suppress the compression byte counters.
        const http::GzipResponseWriterStats &gzip_stats = gzip_writer_->stats();
        if (gzip_stats.input_bytes != 0 || gzip_stats.output_bytes != 0) {
            observability_.record_response_compression_bytes(gzip_stats.input_bytes, gzip_stats.output_bytes);
        }
        if (!response_compression_recorded_) {
            switch (gzip_stats.decision) {
                case http::GzipResponseDecision::Active:
                case http::GzipResponseDecision::Completed:
                    observability_.record_response_compression(true);
                    break;
                case http::GzipResponseDecision::Bypassed:
                    observability_.record_response_compression(false);
                    break;
                case http::GzipResponseDecision::Undecided:
                case http::GzipResponseDecision::Failed:
                    break;
            }
        }
    }
    // Facts the JSON access line reads at the end; no-ops while that log is off.
    observability_.note_request_body_bytes(execution_.prefetched_body().exchange_read_bytes());
    observability_.note_trace_ids(trace_.trace_message_id(), trace_.trace_parent());
    observability_.finish(execution_.exchange());
}

common::IoResult<void> AccessRequestTelemetry::enable_response_compression(std::uint8_t level,
                                                                           bool request_accepts_gzip) noexcept {
    if (level < 1 || level > 9) {
        return std::unexpected(common::IoErr::Invalid);
    }
    if (gzip_writer_) {
        return std::unexpected(common::IoErr::Already);
    }

    const http::GzipResponseWriterOptions options{
            .enabled = true,
            .any_type = false,
            .types = {},
            .type_views = kGzipMimeTypes,
            .min_length = kMinDynamicGzipBytes,
            .compression_level = static_cast<int>(level),
            .request_accepts_gzip = request_accepts_gzip,
            .all_body_statuses = true,
    };
    gzip_writer_.emplace(execution_.exchange(), response_writer_, options);
    response_writer_ = gzip_writer_->writer();
    execution_.script_context().set_response_writer(response_writer_);
    return {};
}

void AccessRequestTelemetry::set_project(std::string_view project, std::string_view effective_host,
                                         std::string_view host_pattern) noexcept {
    // The trace context is the single source of truth after the entry-time put: the value is
    // the request-specified cluster when present and the tracestate-propagated one otherwise,
    // matching the Java gateway's root "cluster" data.
    const std::optional<std::string_view> context_cluster = trace_.trace_context(kTraceCluster);
    observability_.set_project(execution_, project, effective_host, context_cluster.value_or(std::string_view{}),
                               host_pattern);
}

} // namespace fiber::access_server
