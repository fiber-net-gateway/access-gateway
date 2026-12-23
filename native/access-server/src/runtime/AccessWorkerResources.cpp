#include "AccessWorkerResources.h"

#include "../execution/NetworkEntryHeaders.h"
#include "../observability/AccessJsonLog.h"
#include "../observability/AccessRequestTelemetry.h"

#include <utility>

#include <fiber/async/Spawn.h>
#include <fiber/cat/CatClient.h>
#include <fiber/common/Assert.h>
#include <fiber/event/EventLoop.h>

namespace fiber::access_server {

AccessWorkerResources::AccessWorkerResources(event::EventLoopGroup &workers, const RouteConfigStore &config_store,
                                             ProxyClusterMatcher cluster_matcher,
                                             AccessWorkerResourcesOptions options) :
    workers_(&workers), client_metadata_resolver_(std::move(options.client_metadata)),
    dns_(std::move(options.dns), options.dns_resolver_factory),
    // Idle-cache bounds are per worker shard: each event loop keeps up to 200
    // idle upstream connections per group and 20000 total for reuse, so the
    // process-wide idle ceiling scales with the worker count.
    pool_(workers,
          http::StealableHttp1ConnectionPoolSet::Options{
                  .max_idle_per_group = 200,
                  .max_idle_total = 20000,
          }),
    script_http_services_(pool_, dns_.adapter(), options.executor.upstream_tls, options.executor.happy_eyeballs),
    executor_(pool_, dns_.adapter(), std::move(options.executor)),
    handler_(config_store.snapshot_provider(), options.script_adapter,
             AccessRequestHandlerOptions{
                     .default_max_request_body_size = options.default_max_request_body_size,
                     .gray_matcher = cluster_matcher,
                     .test_mode = options.test_mode,
                     .edge_function_fail_close = options.edge_function_fail_close,
                     .edge_function_body_prefix_bytes = options.edge_function_body_prefix_bytes,
             },
             executor_.adapter()),
    metrics_(workers, options.runtime_metrics), cat_client_(options.cat_client),
    http3_alt_svc_(std::move(options.http3_alt_svc)), network_entry_(std::move(options.network_entry)) {
    FIBER_ASSERT(workers.size() > 0);
}

AccessWorkerResources::~AccessWorkerResources() {
    metrics_.stop_collecting();
    FIBER_ASSERT(!initialized_);
    FIBER_ASSERT(cat_detach_tasks_.empty());
}

async::Task<common::IoResult<void>> AccessWorkerResources::initialize() noexcept {
    if (initialized_) {
        co_return std::unexpected(common::IoErr::Already);
    }
    if (!metrics_.valid()) {
        co_return std::unexpected(common::IoErr::NoMem);
    }
    if (!co_await dns_.init(*workers_)) {
        co_return std::unexpected(common::IoErr::NoMem);
    }
    if (!pool_.init()) {
        co_await dns_.shutdown();
        co_return std::unexpected(common::IoErr::NoMem);
    }
    initialized_ = true;
    co_return common::IoResult<void>{};
}

async::Task<void> AccessWorkerResources::shutdown() noexcept {
    metrics_.stop_collecting();
    co_await metrics_.wait_for_idle();
    co_await detach_cat_workers();
    co_await pool_.shutdown_async();
    if (initialized_) {
        co_await dns_.shutdown();
    }
    initialized_ = false;
}

async::Task<void> AccessWorkerResources::handle(http::HttpExchange &exchange) noexcept {
    // Edge-proxy header synthesis must precede telemetry construction: client
    // metadata resolution, host entry policy, script conditions, gray
    // matching, and upstream forwarding all read these headers. Runs for
    // every request: with a configured entry it replaces the synthesized
    // headers, and with an empty entry it still strips a client-supplied
    // X-Entry, which must never reach the entry-policy gate. An allocation
    // failure must fail the request closed: proceeding would leave a
    // client-forgeable X-Real-Ip in place of the authoritative entry value
    // that CIDR policy now attributes the request to. Dropping the exchange
    // tears the connection down, which the client surfaces as a retryable
    // error.
    //
    // HttpExchange only exposes request_headers() as const; the exchange is
    // non-const here, so mutating through the reference is defined behavior.
    // TODO(upstream): replace with a mutable accessor on HttpExchange.
    // The JSON access log needs the client's own forwarding headers and the
    // request head as received, so they are copied before the synthesis below
    // rewrites them (nothing is copied while that log is off).
    const std::optional<AccessJsonLogInbound> json_inbound = capture_access_json_inbound(exchange);
    if (!apply_network_entry_headers(const_cast<http::HttpHeaders &>(exchange.request_headers()),
                                     exchange.remote_addr().ip(), network_entry_, exchange.is_tls())) {
        co_return;
    }
    AccessServerMetrics::Worker &worker = metrics_.worker(event::EventLoop::current().group_index());
    AccessRequestTelemetry telemetry(exchange, &worker, cat_client_, &client_metadata_resolver_,
                                     json_inbound ? &*json_inbound : nullptr);
    telemetry.attach_script_services(script_http_services_);
    if (!http3_alt_svc_.empty()) {
        (void) telemetry.response_headers().set("Alt-Svc", http3_alt_svc_);
    }
    co_await handler_.handle(exchange, telemetry);
}

async::DetachedTask AccessWorkerResources::detach_cat_worker() noexcept {
    if (cat_client_) {
        (void) co_await cat_client_->detach_current_event_loop();
    }
    cat_detach_tasks_.done();
}

async::Task<void> AccessWorkerResources::detach_cat_workers() noexcept {
    if (!cat_client_ || cat_client_->state() != cat::CatClientState::Running) {
        co_return;
    }
    cat_detach_tasks_.add(workers_->size());
    for (std::size_t i = 0; i < workers_->size(); ++i) {
        async::spawn(workers_->at(i), [this]() { return detach_cat_worker(); });
    }
    co_await cat_detach_tasks_.join();
}

} // namespace fiber::access_server
