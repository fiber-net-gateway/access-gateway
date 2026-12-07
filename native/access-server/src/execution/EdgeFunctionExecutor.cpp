#include "EdgeFunctionExecutor.h"

#include "../observability/AccessEdgeFunctionTransaction.h"
#include "../observability/AccessRequestTelemetry.h"
#include "../observability/AccessServerLogCategories.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include <fiber/common/util/Crc32.h>
#include <fiber/http_script/ScriptExchangeCtx.h>
#include <fiber/log/Log.h>
#include <fiber/script/ScriptResult.h>

namespace fiber::access_server {
namespace {

DEFINE_LOGGER(LOG_EDGE_FUNCTION, kAccessServerEdgeFunctionLogger);

// Fixed reason vocabulary for access_server_function_errors_total.
constexpr std::string_view kErrorReasonException = "exception";
constexpr std::string_view kErrorReasonAbort = "abort";

// Lowercased ScriptResultKind name for the per-execution CAT transaction's
// "result" data tag — the executor's own result classification, verbatim.
constexpr std::string_view script_result_kind_name(script::ScriptResultKind kind) noexcept {
    switch (kind) {
        case script::ScriptResultKind::Value:
            return "value";
        case script::ScriptResultKind::Void:
            return "void";
        case script::ScriptResultKind::Exception:
            return "exception";
        case script::ScriptResultKind::Abort:
            return "abort";
    }
    return {};
}

// Sticky sampling bucket (design §3.1 挂载采样): CRC-32 over the client IP
// bytes (v4 or v6, branch-free), so the same client lands in the same bucket
// on every request and on every instance. The resolved client address is what
// makes that true behind a CDN or load balancer, where the socket peer is an
// intermediary; it falls back to the peer when none resolved. Computed at most
// once per request and shared by all sampled functions, which keeps cohorts
// monotone: raising a ratio only adds clients, never swaps them.
std::uint32_t sampling_bucket(const ClientMetadata &client) noexcept {
    const net::IpAddress &address = client.has_client_address ? client.client_address : client.peer_address;
    return fiber::util::Crc32::compute(std::span<const std::uint8_t>{address.data(), address.byte_size()}) %
           static_cast<std::uint32_t>(kEdgeFunctionFullRatio);
}

// Per-request edge context: backs ctx.report, the $ctx constants, and lazy
// $req.body prefix prefetching. The report budget is per function per
// execution, so begin_function() resets it for every mounted function on the
// chain.
class RequestEdgeContext final : public EdgeFunctionRequestContext {
public:
    RequestEdgeContext(AccessRequestTelemetry &telemetry, std::size_t body_prefix_bytes,
                       std::chrono::milliseconds body_read_timeout, std::size_t default_max_request_body_size,
                       std::chrono::milliseconds continue_write_timeout) noexcept :
        telemetry_(&telemetry), body_prefix_bytes_(body_prefix_bytes), body_read_timeout_(body_read_timeout),
        default_max_request_body_size_(default_max_request_body_size), continue_write_timeout_(continue_write_timeout) {
    }

    void report(std::string_view event, std::string_view label) noexcept override {
        if (overflow_recorded_) {
            return; // already over budget for this function; stay silent
        }
        if (reports_ >= kAccessConfigLimits.edge_functions.max_reports_per_execution) {
            overflow_recorded_ = true;
            telemetry_->record_edge_function_report_overflow(function);
            return;
        }
        ++reports_;
        telemetry_->record_edge_function_event(function, event, label);
        LOG(LOG_EDGE_FUNCTION, INFO) << "edge_function_report"
                                     << " trace_id=\"" << telemetry_->trace_id() << "\"" << " project=\"" << project
                                     << "\"" << " host=\"" << host << "\"" << " function=\"" << function << "\""
                                     << " event=\"" << event << "\"" << " label=\"" << label << "\"";
    }

    async::Task<common::IoResult<std::string_view>> read_request_body_prefix() noexcept override {
        PrefetchedRequestBody &prefetched = telemetry_->prefetched_body();
        const bool first_prefetch = !prefetched.prefetched();
        auto result = co_await prefetched.prefetch_prefix(body_prefix_bytes_, body_read_timeout_,
                                                          default_max_request_body_size_, continue_write_timeout_);
        if (first_prefetch && result && prefetched.prefetched_bytes() > 0) {
            telemetry_->record_edge_function_body_buffered(prefetched.prefetched_bytes());
        }
        co_return result;
    }

    void begin_function(std::string_view name) noexcept {
        function = name;
        reports_ = 0;
        overflow_recorded_ = false;
    }

private:
    AccessRequestTelemetry *telemetry_;
    std::size_t body_prefix_bytes_ = 0;
    std::chrono::milliseconds body_read_timeout_{60000};
    std::size_t default_max_request_body_size_ = 0;
    std::chrono::milliseconds continue_write_timeout_{30000};
    std::size_t reports_ = 0;
    bool overflow_recorded_ = false;
};

// Upgrades final responses sent via resp.* during edge function execution to
// ResponseConnectionMode::Close when the request still has an unacknowledged
// Expect: 100-continue body, preventing Http1Connection from stalling in
// drain_unread_body for bytes the client will never send (RFC 9110 §10.1.1).
class ExpectContinueResponseWriter final {
public:
    ExpectContinueResponseWriter(http::HttpResponseWriter inner, const PrefetchedRequestBody &prefetched) noexcept :
        inner_(inner), prefetched_(&prefetched) {}

    [[nodiscard]] http::HttpResponseWriter writer() noexcept {
        static const http::HttpResponseWriter::Ops kOps{
                .send_header = &ExpectContinueResponseWriter::send_header,
                .write_all_chain = &ExpectContinueResponseWriter::write_all_chain,
                .write_all_bytes = &ExpectContinueResponseWriter::write_all_bytes,
                .write_chain = &ExpectContinueResponseWriter::write_chain,
                .write_bytes = &ExpectContinueResponseWriter::write_bytes,
                .flush = &ExpectContinueResponseWriter::flush,
                .abort = &ExpectContinueResponseWriter::abort,
        };
        return http::HttpResponseWriter{this, kOps};
    }

private:
    static async::Task<common::IoResult<void>> send_header(void *ctx, const http::OutgoingHeaderBlockView &header,
                                                           std::chrono::milliseconds timeout) {
        auto *self = static_cast<ExpectContinueResponseWriter *>(ctx);
        if (header.kind == http::OutgoingHeaderKind::Final && self->prefetched_->should_close_without_continue()) {
            http::OutgoingHeaderBlockView adjusted = header;
            adjusted.connection_mode = http::ResponseConnectionMode::Close;
            co_return co_await self->inner_.send_header(adjusted, timeout);
        }
        co_return co_await self->inner_.send_header(header, timeout);
    }

    static async::Task<common::IoResult<std::size_t>> write_all_chain(void *ctx, mem::IoBufChain chunk,
                                                                      std::chrono::milliseconds timeout) noexcept {
        auto *self = static_cast<ExpectContinueResponseWriter *>(ctx);
        co_return co_await self->inner_.write_all(std::move(chunk), timeout);
    }

    static async::Task<common::IoResult<std::size_t>> write_all_bytes(void *ctx, const std::uint8_t *buf,
                                                                      std::size_t len, bool end,
                                                                      std::chrono::milliseconds timeout) noexcept {
        auto *self = static_cast<ExpectContinueResponseWriter *>(ctx);
        co_return co_await self->inner_.write_all(buf, len, end, timeout);
    }

    static async::Task<common::IoResult<std::size_t>> write_chain(void *ctx, mem::IoBufChain &chunk,
                                                                  std::chrono::milliseconds timeout) noexcept {
        auto *self = static_cast<ExpectContinueResponseWriter *>(ctx);
        co_return co_await self->inner_.write(chunk, timeout);
    }

    static async::Task<common::IoResult<std::size_t>> write_bytes(void *ctx, const std::uint8_t *buf, std::size_t len,
                                                                  bool end,
                                                                  std::chrono::milliseconds timeout) noexcept {
        auto *self = static_cast<ExpectContinueResponseWriter *>(ctx);
        co_return co_await self->inner_.write(buf, len, end, timeout);
    }

    static async::Task<common::IoResult<void>> flush(void *ctx, std::chrono::milliseconds timeout) noexcept {
        auto *self = static_cast<ExpectContinueResponseWriter *>(ctx);
        co_return co_await self->inner_.flush(timeout);
    }

    static common::IoResult<void> abort(void *ctx, common::IoErr reason) noexcept {
        auto *self = static_cast<ExpectContinueResponseWriter *>(ctx);
        return self->inner_.abort(reason);
    }

    http::HttpResponseWriter inner_;
    const PrefetchedRequestBody *prefetched_ = nullptr;
};

} // namespace

fiber::async::Task<EdgeFunctionOutcome>
EdgeFunctionExecutor::run(std::span<const EdgeFunctionMounted> mounted, http_script::ScriptExchangeCtx &script_context,
                          AccessRequestTelemetry &telemetry, std::string_view project, std::string_view host,
                          bool fail_close, std::size_t body_prefix_bytes, std::chrono::milliseconds body_read_timeout,
                          std::size_t default_max_request_body_size,
                          std::chrono::milliseconds continue_write_timeout) noexcept {
    if (mounted.empty()) {
        co_return EdgeFunctionOutcome::Continue;
    }
    RequestEdgeContext edge(telemetry, body_prefix_bytes, body_read_timeout, default_max_request_body_size,
                            continue_write_timeout);
    edge.project = project;
    edge.host = host;
    // Production installs the HTTP upstream services for the request's route
    // scripts; edge functions must see (and leave) the original pointer.
    http_script::HttpScriptServices *const previous_services = script_context.services();
    const http::HttpResponseWriter previous_writer = script_context.response_writer();
    ExpectContinueResponseWriter expect_writer(previous_writer, telemetry.prefetched_body());
    const bool intercept_expect_continue = telemetry.prefetched_body().should_close_without_continue();
    if (intercept_expect_continue) {
        script_context.set_response_writer(expect_writer.writer());
    }
    struct RunScopeGuard {
        http_script::ScriptExchangeCtx &ctx;
        http::HttpResponseWriter original;
        bool restore_writer;
        PrefetchedRequestBody &prefetched;
        ~RunScopeGuard() noexcept {
            if (restore_writer) {
                ctx.set_response_writer(original);
            }
            // $req.body is only visible during edge function execution; drop
            // the prefix IoBuf handle now so long-lived downstream responses do
            // not pin the underlying buffer after replay completes.
            prefetched.release_prefix_view();
        }
    } run_guard{script_context, previous_writer, intercept_expect_continue, telemetry.prefetched_body()};
    // Sampling happens before execution (design §3.2): a skipped function
    // leaves no GcHeap entry and only bumps the sampled_out counter. The draw
    // is lazy — full-ratio requests never compute it.
    std::optional<std::uint32_t> bucket;
    for (const EdgeFunctionMounted &entry: mounted) {
        if (!entry.always_runs()) {
            if (entry.never_runs()) {
                // Mounted but disabled, or fully taken over by a canary:
                // subscription and evidence stay live, execution stays off.
                telemetry.record_edge_function_sampled_out(entry.name, project);
                continue;
            }
            if (!bucket.has_value()) {
                bucket = sampling_bucket(telemetry.client_metadata());
            }
            if (*bucket < static_cast<std::uint32_t>(entry.bucket_begin) ||
                *bucket >= static_cast<std::uint32_t>(entry.bucket_end)) {
                telemetry.record_edge_function_sampled_out(entry.name, project);
                continue;
            }
        }
        edge.begin_function(entry.name);
        script_context.set_services(&edge);
        // Per-execution CAT transaction (a no-op without a CAT root): the
        // script heap is quiescent inside this window — only this function
        // allocates on it — so lifetime-counter deltas attribute cleanly.
        AccessEdgeFunctionTransaction transaction = telemetry.start_edge_function_transaction(entry.name);
        const script::GcHeapStats heap_before = script_context.heap().stats();
        const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
        script::JsValue root = script::JsValue::make_undefined();
        const script::ScriptResult result =
                co_await entry.program->program.exec_async(root, &script_context, script_context.heap());
        const std::chrono::nanoseconds elapsed = std::chrono::steady_clock::now() - started;
        script_context.set_services(previous_services);
        transaction.add_cost(heap_before, script_context.heap().stats());

        telemetry.record_edge_function_evaluated(entry.name, project);
        telemetry.record_edge_function_duration(entry.name, elapsed);
        if (script_context.response_header_sent()) {
            transaction.complete_success(script_result_kind_name(result.kind));
            LOG(LOG_EDGE_FUNCTION, INFO) << "edge_function_short_circuit"
                                         << " trace_id=\"" << telemetry.trace_id() << "\"" << " project=\"" << project
                                         << "\"" << " host=\"" << host << "\"" << " function=\"" << entry.name << "\"";
            co_return EdgeFunctionOutcome::Responded;
        }
        switch (result.kind) {
            case script::ScriptResultKind::Void:
            case script::ScriptResultKind::Value:
                // Completed without writing a response: continue the chain.
                transaction.complete_success(script_result_kind_name(result.kind));
                break;
            case script::ScriptResultKind::Exception:
                transaction.complete_error(script_result_kind_name(result.kind), kErrorReasonException);
                telemetry.record_edge_function_error(entry.name, kErrorReasonException);
                LOG(LOG_EDGE_FUNCTION, WARN)
                        << "edge_function_error"
                        << " trace_id=\"" << telemetry.trace_id() << "\"" << " project=\"" << project << "\""
                        << " function=\"" << entry.name << "\"" << " reason=\"" << kErrorReasonException << "\"";
                if (fail_close) {
                    co_return EdgeFunctionOutcome::Rejected;
                }
                break;
            case script::ScriptResultKind::Abort:
                transaction.complete_error(script_result_kind_name(result.kind), kErrorReasonAbort,
                                           script::abort_reason_name(result.abort().reason));
                telemetry.record_edge_function_error(entry.name, kErrorReasonAbort);
                LOG(LOG_EDGE_FUNCTION, WARN)
                        << "edge_function_error"
                        << " trace_id=\"" << telemetry.trace_id() << "\"" << " project=\"" << project << "\""
                        << " function=\"" << entry.name << "\"" << " reason=\"" << kErrorReasonAbort << "\" detail=\""
                        << script::abort_reason_name(result.abort().reason) << "\"";
                if (fail_close) {
                    co_return EdgeFunctionOutcome::Rejected;
                }
                break;
        }
    }
    co_return EdgeFunctionOutcome::Continue;
}

} // namespace fiber::access_server
