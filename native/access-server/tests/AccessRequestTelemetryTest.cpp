#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <fiber/async/Spawn.h>
#include <fiber/cat/CatClient.h>
#include <fiber/cat/CatClientConfig.h>
#include <fiber/cat/Transaction.h>
#include <fiber/event/EventLoopGroup.h>
#include <fiber/http/Http1Connection.h>
#include <fiber/http/HttpBodySpec.h>
#include <fiber/http/HttpHeaders.h>
#include <fiber/http_script/ConstPackage.h>
#include <fiber/script/JsValue.h>

#include "HttpTransportStub.h"
#include "execution/ClientMetadata.h"
#include "observability/AccessRequestTelemetry.h"
#include "observability/RequestObservability.h"
#include "observability/ScriptExecutionContext.h"
#include "observability/TracePropagation.h"
#include "routing/AccessScriptCompiler.h"
#include "routing/RequestTraceServices.h"

namespace {

using namespace std::chrono_literals;

class TelemetryTransport final : public fiber::test::HttpTransportStub {
public:
    TelemetryTransport(fiber::event::EventLoop &loop, std::string input) : loop_(loop), input_(std::move(input)) {}

    fiber::async::Task<fiber::common::IoResult<void>> shutdown(std::chrono::milliseconds) override {
        co_return fiber::common::IoResult<void>{};
    }

    fiber::async::Task<fiber::common::IoResult<void>> wait_readable(std::chrono::milliseconds) override {
        co_return fiber::common::IoResult<void>{};
    }

    fiber::async::Task<fiber::common::IoResult<std::size_t>> readv(std::size_t size, fiber::mem::IoBufChain &out,
                                                                   std::chrono::milliseconds) override {
        if (input_offset_ == input_.size()) {
            co_return static_cast<std::size_t>(0);
        }
        const std::size_t count = std::min(size, input_.size() - input_offset_);
        if (count == 0) {
            co_return static_cast<std::size_t>(0);
        }
        auto buffer = fiber::mem::IoBuf::allocate(count);
        if (!buffer) {
            co_return std::unexpected(fiber::common::IoErr::NoMem);
        }
        std::memcpy(buffer.writable_data(), input_.data() + input_offset_, count);
        buffer.commit(count);
        if (!out.append(std::move(buffer))) {
            co_return std::unexpected(fiber::common::IoErr::NoMem);
        }
        input_offset_ += count;
        co_return count;
    }

    fiber::async::Task<fiber::common::IoResult<std::size_t>> writev(fiber::mem::IoBufChain &buffers,
                                                                    std::chrono::milliseconds) override {
        const std::size_t size = buffers.readable_bytes();
        buffers.consume_and_compact(size);
        co_return size;
    }

    void close() override { closed_ = true; }
    [[nodiscard]] bool valid() const noexcept override { return !closed_; }
    [[nodiscard]] int fd() const noexcept override { return -1; }
    [[nodiscard]] std::string_view negotiated_alpn() const noexcept override { return {}; }
    [[nodiscard]] const fiber::net::SocketAddress &remote_addr() const noexcept override { return remote_addr_; }
    [[nodiscard]] fiber::event::EventLoop &loop() const noexcept override { return loop_; }

private:
    fiber::event::EventLoop &loop_;
    std::string input_;
    fiber::net::SocketAddress remote_addr_{};
    std::size_t input_offset_ = 0;
    bool closed_ = false;
};

// How the component request relates to a CAT client.
enum class ComponentCatMode {
    Disabled,
    // The client is attached to another loop than the request: every
    // transaction creation fails, as when CAT is unusable.
    WrongLoop,
    // A running client on the request loop.
    Running,
};

constexpr std::string_view kComponentRequest =
        "GET /telemetry HTTP/1.1\r\n"
        "Host: api.example.com\r\n"
        "traceparent: 00-11111111111111111111111111111111-2222222222222222-01\r\n"
        "tracestate: vendor=opaque,bnrc=aL8nZlUy-1nka5V\r\n"
        "Connection: close\r\n\r\n";

struct ComponentResult {
    bool trace_constants_compiled = false;
    bool context_updated = false;
    bool context_removed = false;
    bool upstream_injected = false;
    bool response_finalized = false;
    bool cat_disabled = false;
    bool cat_start_failed = false;
    bool provider_disabled = false;
    std::string initial_tenant;
    std::string bound_trace_parent;
    std::string updated_tenant;
    std::string removed_tenant;
    std::string trace_parent;
    std::string trace_message_id;
    std::string upstream_trace_state;
    std::string upstream_trace_id;
    std::string response_trace_id;
    std::string copied_value;
};

fiber::async::DetachedTask run_component_request(fiber::event::EventLoop *loop, fiber::cat::CatClient *cat_client,
                                                 ComponentResult *result, std::promise<void> *done, std::string request,
                                                 bool run_cat_client) {
    if (run_cat_client && !cat_client->start()) {
        result->cat_start_failed = true;
        done->set_value();
        co_return;
    }
    auto transport = std::make_unique<TelemetryTransport>(*loop, std::move(request));
    fiber::http::HttpHandler handler = [cat_client,
                                        result](fiber::http::HttpExchange &exchange) -> fiber::async::Task<void> {
        fiber::access_server::ScriptExecutionContext execution(exchange);
        fiber::access_server::ClientMetadataResolver resolver;
        const fiber::access_server::ClientMetadata metadata = resolver.resolve(exchange, false);
        fiber::access_server::TracePropagation trace(exchange.pool());
        fiber::access_server::RequestObservability observability(exchange, nullptr, cat_client, metadata, trace);

        // Read the trace constants through the production pipeline: compiled by
        // AccessScriptCompiler (TraceContextConstExtension) and resolved via the
        // per-request services pointer, exactly like AccessRequestTelemetry does.
        fiber::access_server::AccessScriptCompiler compiler;
        fiber::http_script::ConstPackage::Builder builder;
        const fiber::access_server::ScriptCompilerAdapter adapter = compiler.adapter();
        const auto tenant_program = adapter.compile_expression(adapter.context, builder, "$context.tenant", {});
        const auto trace_parent_program =
                adapter.compile_expression(adapter.context, builder, "$header.traceparent", {});
        result->trace_constants_compiled = tenant_program.has_value() && trace_parent_program.has_value();
        // Lifetime anchor: the compiled programs reference package storage.
        const std::shared_ptr<const fiber::http_script::ConstPackage> package = builder.build();
        fiber::access_server::RequestTraceServices services(trace);
        execution.script_context().set_services(&services);

        const auto read_constant = [&](const decltype(tenant_program) &program) -> std::string {
            if (!program || !package) {
                return {};
            }
            const fiber::script::ScriptResult evaluated =
                    program->exec_sync(fiber::script::JsValue::make_null(), &execution.script_context(),
                                       execution.script_context().heap());
            if (!evaluated.is_value() || !fiber::script::js_value_is_string(evaluated.value())) {
                return {};
            }
            const fiber::script::NativeStr string = fiber::script::js_value_native_string(evaluated.value());
            return std::string(string.data, string.len);
        };

        result->initial_tenant = read_constant(tenant_program);
        result->bound_trace_parent = read_constant(trace_parent_program);

        result->context_updated =
                trace.put_trace_context(observability.root_transaction(), "tenant", "green").has_value();
        result->updated_tenant = read_constant(tenant_program);
        trace.remove_trace_context(observability.root_transaction(), "tenant");
        result->removed_tenant = read_constant(tenant_program);
        result->context_removed = !trace.trace_context("tenant") && result->removed_tenant.empty();

        (void) trace.put_trace_context(observability.root_transaction(), "region", "east");
        fiber::http::HttpHeaders upstream_headers(execution.pool());
        fiber::access_server::AccessProviderTransaction provider;
        result->upstream_injected =
                trace.inject_upstream_headers(upstream_headers, execution, observability.root_transaction(), provider);
        result->upstream_trace_state.assign(upstream_headers.get("tracestate"));
        result->upstream_trace_id.assign(upstream_headers.get("hi-trace-id"));

        result->trace_parent.assign(trace.trace_parent());
        result->trace_message_id.assign(trace.trace_message_id());
        result->response_finalized = trace.finalize_response_headers(execution.response_headers());
        result->response_trace_id.assign(execution.response_headers().get("hi-trace-id"));
        result->cat_disabled = !observability.root_transaction().valid() && trace.trace_id().empty();
        result->provider_disabled = !observability.start_provider_transaction("disabled").valid();
        result->copied_value.assign(execution.copy_to_request_pool("request-owned"));

        auto sent = co_await exchange.send_header({
                .kind = fiber::http::OutgoingHeaderKind::Final,
                .status_code = 204,
                .body = fiber::http::HttpBodySpec::ContentLength(0),
                .end_stream = true,
        });
        (void) sent;
        observability.finish(exchange);
    };
    fiber::http::Http1Connection connection(std::move(transport), handler, {});
    co_await connection.run();
    if (run_cat_client) {
        co_await cat_client->shutdown();
    }
    done->set_value();
}

ComponentResult run_component_request(ComponentCatMode cat_mode = ComponentCatMode::Disabled,
                                      std::string_view request = kComponentRequest) {
    fiber::event::EventLoopGroup group(cat_mode == ComponentCatMode::WrongLoop ? 2 : 1);
    std::unique_ptr<fiber::cat::CatClient> cat_client;
    if (cat_mode != ComponentCatMode::Disabled) {
        fiber::cat::CatClientConfigParams params{
                .app_key = "telemetry-test",
                .hostname = "test-host",
                .ip = "127.0.0.1",
                .thread_group_name = "test",
                .thread_id = "0",
                .thread_name = "worker",
                .bootstrap_collectors =
                        {
                                fiber::net::SocketAddress(fiber::net::IpAddress::loopback_v4(), 1),
                        },
        };
        auto config = fiber::cat::CatClientConfig::create(std::move(params));
        if (!config) {
            ADD_FAILURE() << "failed to construct CAT test config";
            return {};
        }
        fiber::cat::CatClientOptions options;
        if (cat_mode == ComponentCatMode::Running) {
            // Nothing listens on the bootstrap address: message ids are minted
            // locally, and the short timers keep the shutdown drain inside the
            // test budget.
            options.enable_heartbeat = false;
            options.enable_system_stats = false;
            options.collector_connect_timeout = 10ms;
            options.collector_write_timeout = 10ms;
            options.reconnect_initial_delay = 10ms;
            options.reconnect_max_delay = 10ms;
            options.shutdown_drain_timeout = 20ms;
            options.aggregation_flush_interval = 10ms;
        }
        auto created = fiber::cat::CatClient::create(group.at(0), std::move(*config), options);
        if (!created) {
            ADD_FAILURE() << "failed to construct CAT test client";
            return {};
        }
        cat_client = std::move(*created);
    }
    group.start();
    ComponentResult result;
    std::promise<void> done;
    auto completed = done.get_future();
    const std::size_t request_worker = cat_mode == ComponentCatMode::WrongLoop ? 1 : 0;
    fiber::async::spawn(group.at(request_worker), [&]() {
        return run_component_request(&group.at(request_worker), cat_client.get(), &result, &done, std::string(request),
                                     cat_mode == ComponentCatMode::Running);
    });
    EXPECT_EQ(completed.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
    return result;
}

TEST(AccessRequestTelemetryTest, KeepsFacadeComposedOfRequestComponents) {
    EXPECT_GE(sizeof(fiber::access_server::AccessRequestTelemetry),
              sizeof(fiber::access_server::ScriptExecutionContext) + sizeof(fiber::http::HttpResponseWriter) +
                      sizeof(std::optional<fiber::http::GzipResponseWriter>) +
                      sizeof(fiber::access_server::ClientMetadata) + sizeof(fiber::access_server::TracePropagation) +
                      sizeof(fiber::access_server::RequestTraceServices) +
                      sizeof(fiber::access_server::RequestObservability));
    EXPECT_FALSE(std::is_polymorphic_v<fiber::access_server::ScriptExecutionContext>);
    // TracePropagation implements the TraceConstSource interface for the
    // $context / $header.traceparent script constants.
    EXPECT_TRUE(std::is_polymorphic_v<fiber::access_server::TracePropagation>);
    EXPECT_FALSE(std::is_polymorphic_v<fiber::access_server::RequestObservability>);
    EXPECT_FALSE(std::is_polymorphic_v<fiber::http::GzipResponseWriter>);
}

TEST(AccessRequestTelemetryTest, ComponentsPreserveW3cAndScriptStateWhenCatIsDisabled) {
    const ComponentResult result = run_component_request();

    EXPECT_TRUE(result.trace_constants_compiled);
    EXPECT_EQ(result.initial_tenant, "blue");
    EXPECT_EQ(result.bound_trace_parent, "00-11111111111111111111111111111111-2222222222222222-01");
    EXPECT_TRUE(result.context_updated);
    EXPECT_EQ(result.updated_tenant, "green");
    EXPECT_TRUE(result.context_removed);
    EXPECT_TRUE(result.upstream_injected);
    EXPECT_TRUE(result.upstream_trace_state.starts_with("vendor=opaque,bnrc="));
    EXPECT_TRUE(result.upstream_trace_id.empty());
    EXPECT_EQ(result.trace_parent, "00-11111111111111111111111111111111-2222222222222222-01");
    EXPECT_TRUE(result.response_finalized);
    EXPECT_TRUE(result.response_trace_id.empty());
    EXPECT_TRUE(result.cat_disabled);
    EXPECT_TRUE(result.trace_message_id.empty());
    EXPECT_TRUE(result.provider_disabled);
    EXPECT_EQ(result.copied_value, "request-owned");
}

TEST(AccessRequestTelemetryTest, CatCreationFailureDoesNotAffectW3cOrScriptState) {
    const ComponentResult result = run_component_request(ComponentCatMode::WrongLoop);

    EXPECT_TRUE(result.cat_disabled);
    EXPECT_TRUE(result.trace_message_id.empty());
    EXPECT_TRUE(result.provider_disabled);
    EXPECT_TRUE(result.trace_constants_compiled);
    EXPECT_EQ(result.initial_tenant, "blue");
    EXPECT_TRUE(result.upstream_injected);
    EXPECT_TRUE(result.upstream_trace_state.starts_with("vendor=opaque,bnrc="));
    EXPECT_TRUE(result.upstream_trace_id.empty());
}

// Java Trace.getCurrentRpcId(): the trace's rpc id is the inbound HI-SPAN-ID
// when present and a minted message id otherwise, whatever the root id is.
TEST(AccessRequestTelemetryTest, TraceMessageIdContinuesTheInboundSpanId) {
    const ComponentResult result = run_component_request(ComponentCatMode::Running, "GET /telemetry HTTP/1.1\r\n"
                                                                                    "Host: api.example.com\r\n"
                                                                                    "HI-TRACE-ID: telemetry-root-1\r\n"
                                                                                    "HI-SPAN-ID: telemetry-span-1\r\n"
                                                                                    "Connection: close\r\n\r\n");

    ASSERT_FALSE(result.cat_start_failed);
    ASSERT_FALSE(result.cat_disabled);
    EXPECT_EQ(result.trace_message_id, "telemetry-span-1");
    EXPECT_EQ(result.response_trace_id, "telemetry-root-1");
}

TEST(AccessRequestTelemetryTest, TraceMessageIdIsMintedUnderAnInboundRootId) {
    const ComponentResult result = run_component_request(ComponentCatMode::Running, "GET /telemetry HTTP/1.1\r\n"
                                                                                    "Host: api.example.com\r\n"
                                                                                    "HI-TRACE-ID: telemetry-root-2\r\n"
                                                                                    "Connection: close\r\n\r\n");

    ASSERT_FALSE(result.cat_start_failed);
    ASSERT_FALSE(result.cat_disabled);
    EXPECT_FALSE(result.trace_message_id.empty());
    // A child of the inbound root, not the root id itself.
    EXPECT_NE(result.trace_message_id, "telemetry-root-2");
    EXPECT_EQ(result.response_trace_id, "telemetry-root-2");
}

TEST(AccessRequestTelemetryTest, TraceMessageIdIsMintedWithoutInboundContext) {
    const ComponentResult result = run_component_request(ComponentCatMode::Running);

    ASSERT_FALSE(result.cat_start_failed);
    ASSERT_FALSE(result.cat_disabled);
    EXPECT_FALSE(result.trace_message_id.empty());
    // A new tree: the message id is its own root, so the response header
    // carries the same id.
    EXPECT_FALSE(result.response_trace_id.empty());
    EXPECT_EQ(result.trace_message_id, result.response_trace_id);
}

} // namespace
