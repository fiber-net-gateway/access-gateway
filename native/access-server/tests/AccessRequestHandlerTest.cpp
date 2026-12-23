#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstring>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fiber/async/Spawn.h>
#include <fiber/async/Watch.h>
#include <fiber/event/EventLoopGroup.h>
#include <fiber/http/Http1Connection.h>
#include <fiber/http/HttpBodySpec.h>
#include <fiber/http/HttpHeaderHash.h>
#include <fiber/tls/TlsInfo.h>
#include "HttpTransportStub.h"
#include "JsonAccessLogSupport.h"
#include "execution/AccessRequestHandler.h"
#include "execution/NetworkEntryHeaders.h"
#include "observability/AccessJsonLog.h"
#include "observability/AccessLogChannel.h"
#include "observability/AccessRequestTelemetry.h"
#include "routing/AccessScriptCompiler.h"
#include "runtime/AccessScriptRuntime.h"
#include "runtime/RouteConfigStore.h"
#include "support/ZlibReference.h"

namespace {

using namespace std::chrono_literals;

using fiber::access_server::AccessProxyAdapter;
using fiber::access_server::AccessRequestHandler;
using fiber::access_server::AccessRequestHandlerOptions;
using fiber::access_server::AccessRequestScriptAdapter;
using fiber::access_server::BodyType;
using fiber::access_server::ClientMetadataMode;
using fiber::access_server::ClientMetadataResolver;
using fiber::access_server::ClientMetadataResolverOptions;
using fiber::access_server::ConfigUpdateStatus;
using fiber::access_server::Err;
using fiber::access_server::Exception;
using fiber::access_server::HostConfigEntry;
using fiber::access_server::HostStrategyConfig;
using fiber::access_server::HttpsStrategy;
using fiber::access_server::PathVariable;
using fiber::access_server::ProjectConfig;
using fiber::access_server::ProxyExecutionInput;
using fiber::access_server::Result;
using fiber::access_server::RouteBodyConfig;
using fiber::access_server::RouteConfig;
using fiber::access_server::RouteConfigStore;
using fiber::access_server::RouteType;
using fiber::access_server::StringConfigEntry;

class AccessScriptRuntime final {
public:
    [[nodiscard]] fiber::access_server::ScriptCompilerAdapter compiler_adapter() noexcept {
        return compiler_.adapter();
    }
    [[nodiscard]] AccessRequestScriptAdapter request_adapter() noexcept { return runtime_.request_adapter(); }

private:
    fiber::access_server::AccessScriptCompiler compiler_;
    fiber::access_server::AccessScriptRuntime runtime_;
};

class RecordingTransport final : public fiber::test::HttpTransportStub {
public:
    // secure=true answers the two transport queries Http1Connection copies into the
    // exchange's connection info, which models a TLS listener without a handshake.
    // peer is the client address the exchange reports (JSON access log client_ip).
    RecordingTransport(fiber::event::EventLoop &loop, std::string input, std::string &output, bool secure = false,
                       fiber::net::SocketAddress peer = {}) :
        loop_(loop), input_(std::move(input)), output_(output), remote_addr_(peer), secure_(secure) {}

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
        std::array<iovec, 16> iov{};
        const int count = buffers.fill_write_iov(iov.data(), static_cast<int>(iov.size()));
        std::size_t size = 0;
        for (int i = 0; i < count; ++i) {
            const auto &entry = iov[static_cast<std::size_t>(i)];
            output_.append(static_cast<const char *>(entry.iov_base), entry.iov_len);
            size += entry.iov_len;
        }
        buffers.consume_and_compact(size);
        co_return size;
    }

    void close() override { closed_ = true; }
    [[nodiscard]] bool valid() const noexcept override { return !closed_; }
    [[nodiscard]] int fd() const noexcept override { return -1; }
    [[nodiscard]] std::string_view negotiated_alpn() const noexcept override { return {}; }
    [[nodiscard]] const fiber::net::SocketAddress &remote_addr() const noexcept override { return remote_addr_; }
    [[nodiscard]] bool is_tls() const noexcept override { return secure_; }
    [[nodiscard]] const fiber::net::SocketAddress &local_addr() const noexcept override {
        static const fiber::net::SocketAddress kPlain{fiber::net::IpAddress::v4({203, 0, 113, 10}), 80};
        static const fiber::net::SocketAddress kSecure{fiber::net::IpAddress::v4({203, 0, 113, 10}), 8443};
        return secure_ ? kSecure : kPlain;
    }
    [[nodiscard]] std::optional<fiber::tls::TlsInfoView> tls_info() const noexcept override {
        if (!secure_) {
            return std::nullopt;
        }
        return fiber::tls::TlsInfoView{
                .version = fiber::tls::TlsProtocolVersion::Tls13,
                .cipher = fiber::tls::TlsCipherSuiteId::TlsAes128GcmSha256,
                .sni = "api.example.com",
                .alpn = "http/1.1",
        };
    }
    [[nodiscard]] fiber::event::EventLoop &loop() const noexcept override { return loop_; }

private:
    fiber::event::EventLoop &loop_;
    std::string input_;
    std::string &output_;
    fiber::net::SocketAddress remote_addr_{};
    std::size_t input_offset_ = 0;
    bool closed_ = false;
    bool secure_ = false;
};

fiber::async::DetachedTask run_request_on_loop(fiber::event::EventLoop *loop, const RouteConfigStore *store,
                                               AccessRequestScriptAdapter script_adapter,
                                               AccessRequestHandlerOptions options, AccessProxyAdapter proxy_adapter,
                                               ClientMetadataResolverOptions client_metadata_options,
                                               bool connection_secure, std::string request, std::string *output,
                                               std::promise<void> *done) {
    auto transport = std::make_unique<RecordingTransport>(*loop, std::move(request), *output, connection_secure);
    AccessRequestHandler access_handler(store->snapshot_provider(), script_adapter, options, proxy_adapter);
    ClientMetadataResolver client_metadata_resolver(std::move(client_metadata_options));
    fiber::http::HttpHandler handler = [&access_handler, &client_metadata_resolver](
                                               fiber::http::HttpExchange &exchange) -> fiber::async::Task<void> {
        fiber::access_server::AccessRequestTelemetry telemetry(exchange, nullptr, nullptr, &client_metadata_resolver);
        co_await access_handler.handle(exchange, telemetry);
    };
    fiber::http::Http1Connection connection(std::move(transport), handler, {});
    co_await connection.run();
    done->set_value();
    co_return;
}

fiber::async::DetachedTask run_committed_response_on_loop(fiber::event::EventLoop *loop, std::string *output,
                                                          std::promise<void> *done) {
    auto transport = std::make_unique<RecordingTransport>(*loop,
                                                          "GET /committed HTTP/1.1\r\n"
                                                          "Host: api.example.com\r\n"
                                                          "Connection: close\r\n\r\n",
                                                          *output);
    fiber::http::HttpHandler handler = [](fiber::http::HttpExchange &exchange) -> fiber::async::Task<void> {
        fiber::access_server::AccessRequestTelemetry telemetry(exchange, nullptr, nullptr);
        auto sent = co_await exchange.send_header({
                .kind = fiber::http::OutgoingHeaderKind::Final,
                .status_code = 204,
                .body = fiber::http::HttpBodySpec::ContentLength(0),
                .end_stream = true,
        });
        if (sent) {
            fiber::access_server::ErrorResponder responder;
            (void) co_await responder.send(exchange, telemetry, Exception::entry_error());
        }
        co_return;
    };
    fiber::http::Http1Connection connection(std::move(transport), handler, {});
    co_await connection.run();
    done->set_value();
    co_return;
}

ClientMetadataResolverOptions legacy_client_metadata_options() {
    return ClientMetadataResolverOptions{
            .mode = ClientMetadataMode::LegacyHeaders,
    };
}

// One request run the way AccessWorkerResources::handle runs it — inbound capture,
// network-entry header synthesis, then telemetry — with the JSON access log captured
// in memory instead of the log pipeline.
using fiber::access_server::AccessJsonLogInbound;
using fiber::access_server::apply_network_entry_headers;
using fiber::access_server::capture_access_json_inbound;
using fiber::access_server::install_access_log_channel;
using fiber::access_server::set_access_json_log_sink;
using fiber::access_server::uninstall_access_log_channel;
using fiber::access_server::test::JsonAccessLogCapture;

struct JsonRequestRun {
    std::string response;
    std::vector<std::string> lines; // one JSON access line per request, without the newline
};

const fiber::net::SocketAddress kJsonPeer{fiber::net::IpAddress::v4({198, 51, 100, 9}), 51000};

fiber::async::DetachedTask run_json_request_on_loop(fiber::event::EventLoop *loop, const RouteConfigStore *store,
                                                    AccessRequestScriptAdapter script_adapter, std::string_view entry,
                                                    bool connection_secure, std::string request, std::string *output,
                                                    std::promise<void> *done) {
    auto transport =
            std::make_unique<RecordingTransport>(*loop, std::move(request), *output, connection_secure, kJsonPeer);
    AccessRequestHandler access_handler(store->snapshot_provider(), script_adapter, {}, {});
    ClientMetadataResolver client_metadata_resolver;
    fiber::http::HttpHandler handler = [&access_handler, &client_metadata_resolver,
                                        entry](fiber::http::HttpExchange &exchange) -> fiber::async::Task<void> {
        const std::optional<AccessJsonLogInbound> inbound = capture_access_json_inbound(exchange);
        (void) apply_network_entry_headers(const_cast<fiber::http::HttpHeaders &>(exchange.request_headers()),
                                           exchange.remote_addr().ip(), entry, exchange.is_tls());
        fiber::access_server::AccessRequestTelemetry telemetry(exchange, nullptr, nullptr, &client_metadata_resolver,
                                                               inbound ? &*inbound : nullptr);
        co_await access_handler.handle(exchange, telemetry);
    };
    fiber::http::Http1Connection connection(std::move(transport), handler, {});
    co_await connection.run();
    done->set_value();
    co_return;
}

JsonRequestRun run_json_request(const RouteConfigStore &store, std::string request,
                                AccessRequestScriptAdapter script_adapter = {}, std::string_view entry = {},
                                bool connection_secure = false) {
    JsonAccessLogCapture capture;
    fiber::event::EventLoopGroup group(1);
    group.start();

    std::string output;
    std::promise<void> done;
    auto completed = done.get_future();
    fiber::async::spawn(group.at(0), [&]() {
        return run_json_request_on_loop(&group.at(0), &store, script_adapter, entry, connection_secure,
                                        std::move(request), &output, &done);
    });

    EXPECT_EQ(completed.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
    return JsonRequestRun{.response = std::move(output), .lines = capture.lines()};
}

// connection_secure models a TLS listener through the recording transport. The
// product reads the serving connection's security from the exchange, the way it
// does for a real listener, so nothing else in the harness needs the flag.
std::string run_request(const RouteConfigStore &store, std::string request,
                        AccessRequestScriptAdapter script_adapter = {}, AccessRequestHandlerOptions options = {},
                        AccessProxyAdapter proxy_adapter = {},
                        ClientMetadataResolverOptions client_metadata_options = legacy_client_metadata_options(),
                        bool connection_secure = false) {
    fiber::event::EventLoopGroup group(1);
    group.start();

    std::string output;
    std::promise<void> done;
    auto completed = done.get_future();
    fiber::async::spawn(group.at(0), [&]() {
        return run_request_on_loop(&group.at(0), &store, script_adapter, options, proxy_adapter,
                                   std::move(client_metadata_options), connection_secure, std::move(request), &output,
                                   &done);
    });

    EXPECT_EQ(completed.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
    return output;
}

std::string run_committed_response() {
    fiber::event::EventLoopGroup group(1);
    group.start();

    std::string output;
    std::promise<void> done;
    auto completed = done.get_future();
    fiber::async::spawn(group.at(0), [&]() { return run_committed_response_on_loop(&group.at(0), &output, &done); });

    EXPECT_EQ(completed.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
    return output;
}

std::string_view response_body(std::string_view response) {
    const std::size_t separator = response.find("\r\n\r\n");
    if (separator == std::string_view::npos) {
        return {};
    }
    return response.substr(separator + 4);
}

std::optional<std::string> decode_chunked_body(std::string_view response) {
    const std::size_t separator = response.find("\r\n\r\n");
    if (separator == std::string_view::npos) {
        return std::nullopt;
    }
    std::string_view input = response.substr(separator + 4);
    std::string output;
    for (;;) {
        const std::size_t line_end = input.find("\r\n");
        if (line_end == std::string_view::npos) {
            return std::nullopt;
        }
        const std::string_view size_text = input.substr(0, line_end);
        const auto semicolon = size_text.find(';');
        const std::string_view size_value = size_text.substr(0, semicolon);
        std::size_t size = 0;
        const auto parsed = std::from_chars(size_value.data(), size_value.data() + size_value.size(), size, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != size_value.data() + size_value.size()) {
            return std::nullopt;
        }
        input.remove_prefix(line_end + 2);
        if (size == 0) {
            return output;
        }
        if (size > input.size() || size + 2 > input.size() || input[size] != '\r' || input[size + 1] != '\n') {
            return std::nullopt;
        }
        output.append(input.substr(0, size));
        input.remove_prefix(size + 2);
    }
}

std::optional<std::string> gunzip_body(std::string_view compressed) {
    const fiber::test::ZlibReferenceResult result = fiber::test::zlib_reference_gunzip(compressed);
    if (!result.ok || !result.stream_end) {
        return std::nullopt;
    }
    return std::move(result.output);
}

HostConfigEntry host(std::string pattern, HostStrategyConfig strategy = {}) {
    return HostConfigEntry{
            .pattern = std::move(pattern),
            .strategy = strategy,
    };
}

RouteConfig response_route(std::string path, std::string body, std::int32_t status = 200) {
    RouteConfig route;
    route.path = std::move(path);
    route.type = RouteType::Response;
    route.status = status;
    route.body = RouteBodyConfig{
            .type = BodyType::Template,
            .content = std::move(body),
    };
    return route;
}

RouteConfig proxy_route(std::string path, std::string service = "orders/gray") {
    RouteConfig route;
    route.path = std::move(path);
    route.service = std::move(service);
    return route;
}

RouteConfig script_route(std::string path, std::string source) {
    RouteConfig route;
    route.path = std::move(path);
    route.type = RouteType::Script;
    route.script = std::move(source);
    return route;
}

ProjectConfig project(HostStrategyConfig strategy, std::vector<std::optional<RouteConfig>> routes) {
    ProjectConfig config;
    config.version = 1;
    config.hosts = std::vector<HostConfigEntry>{host("api.example.com", strategy)};
    config.routes = std::move(routes);
    return config;
}

void publish(RouteConfigStore &store, ProjectConfig config) {
    auto result = store.apply("orders", config);
    ASSERT_TRUE(result) << result.error().message;
}

bool evaluate_condition(void *, fiber::http_script::ScriptExchangeCtx &script_context,
                        const fiber::script::Script &) noexcept {
    return script_context.exchange().uri().path.ends_with("/42");
}

Result<void> evaluate_template(void *, fiber::http_script::ScriptExchangeCtx &script_context,
                               const fiber::script::Script &, std::string_view expression,
                               std::string &output) noexcept {
    if (expression == "'fail'") {
        return std::unexpected(Err::from_exception(Exception{
                .name = "TEMPLATE_SCRIPT",
                .message = "error exec for template expression: fixture failure",
                .status = 500,
        }));
    }
    if (expression == "$req.method") {
        output.append(script_context.exchange().method_view());
        return {};
    }
    if (expression == "$path.id") {
        const std::string_view path = script_context.exchange().uri().path;
        const std::size_t slash = path.rfind('/');
        output.append(slash == std::string_view::npos ? path : path.substr(slash + 1));
        return {};
    }
    return {};
}

AccessRequestScriptAdapter script_adapter() {
    return AccessRequestScriptAdapter{
            .evaluate_condition = evaluate_condition,
            .evaluate_template = evaluate_template,
    };
}

struct SharedScriptContextState {
    fiber::http_script::ScriptExchangeCtx *context = nullptr;
    fiber::script::GcHeap *heap = nullptr;
    std::size_t condition_calls = 0;
    std::size_t template_calls = 0;
    bool reused = true;
};

void record_script_context(SharedScriptContextState &state, fiber::http_script::ScriptExchangeCtx &context) noexcept {
    if (!state.context) {
        state.context = &context;
        state.heap = &context.heap();
        return;
    }
    state.reused = state.reused && state.context == &context && state.heap == &context.heap();
}

bool reject_with_shared_context(void *opaque, fiber::http_script::ScriptExchangeCtx &context,
                                const fiber::script::Script &) noexcept {
    auto &state = *static_cast<SharedScriptContextState *>(opaque);
    record_script_context(state, context);
    ++state.condition_calls;
    return false;
}

Result<void> evaluate_with_shared_context(void *opaque, fiber::http_script::ScriptExchangeCtx &context,
                                          const fiber::script::Script &, std::string_view,
                                          std::string &output) noexcept {
    auto &state = *static_cast<SharedScriptContextState *>(opaque);
    record_script_context(state, context);
    ++state.template_calls;
    output.append("shared");
    return {};
}

struct CapturedProxyRequest {
    std::string service;
    std::optional<std::string> cluster;
    std::string call_source;
    std::string trace_cluster;
    std::string origin_host;
    fiber::http::HttpMethod method = fiber::http::HttpMethod::Unknown;
    std::string received_body;
    std::size_t max_request_body_size = 0;
    std::int32_t timeout_millis = 0;
    std::optional<std::int64_t> max_response_body_size;
    std::optional<std::int32_t> websocket_timeout_millis;
    std::size_t proxy_header_count = 0;
    std::size_t context_count = 0;
    bool rewrite_configured = false;
    bool flush = false;
    bool template_evaluator_configured = false;
    bool response_content_type = false;
    std::string response_content_type_value = "text/plain";
    std::string response_content_encoding;
    std::string response_body = "proxied";
};

fiber::async::Task<Result<void>>
capture_proxy_request(void *context, fiber::http::HttpExchange &exchange,
                      const fiber::access_server::CompiledProxyRoute &proxy, ProxyExecutionInput input,
                      fiber::access_server::AccessRequestTelemetry &telemetry) noexcept {
    auto &capture = *static_cast<CapturedProxyRequest *>(context);
    capture.service.assign(proxy.address_selector ? proxy.address_selector->service_name() : std::string_view{});
    const std::optional<std::string_view> configured_cluster =
            proxy.address_selector ? proxy.address_selector->configured_cluster() : std::nullopt;
    if (configured_cluster) {
        capture.cluster = std::string(*configured_cluster);
    } else {
        capture.cluster.reset();
    }
    capture.call_source.assign(input.call_source);
    if (const std::optional<std::string_view> trace_cluster = telemetry.trace_context("HI-TRACE-CLUSTER")) {
        capture.trace_cluster.assign(*trace_cluster);
    }
    capture.origin_host.assign(input.origin_host);
    capture.method = exchange.method();
    capture.max_request_body_size = input.max_request_body_size;
    capture.timeout_millis = proxy.timeout_millis;
    capture.max_response_body_size = proxy.max_response_body_size;
    capture.websocket_timeout_millis = proxy.websocket_timeout_millis;
    capture.proxy_header_count = proxy.proxy_headers.size();
    capture.context_count = proxy.context.size();
    capture.rewrite_configured = proxy.rewrite.has_value();
    capture.flush = proxy.flush.value_or(false);
    capture.template_evaluator_configured = input.template_evaluator.evaluate != nullptr;
    capture.received_body.clear();

    if (!exchange.request_body_spec().is_none()) {
        for (;;) {
            auto body = co_await exchange.read_body(64 * 1024);
            if (!body) {
                co_return std::unexpected(Err::from_error(body.error()));
            }
            const bool complete = body->complete();
            while (const fiber::mem::IoBuf *part = body->first_readable()) {
                capture.received_body.append(reinterpret_cast<const char *>(part->readable_data()), part->readable());
                body->consume_and_compact(part->readable());
            }
            if (complete) {
                break;
            }
        }
    }

    const std::string_view kBody = capture.response_body;
    fiber::http::HttpHeaders &response_headers = telemetry.response_headers();
    if (!response_headers.set("X-Proxy-Fixture", "captured") ||
        (capture.response_content_type && !response_headers.set("Content-Type", capture.response_content_type_value)) ||
        (!capture.response_content_encoding.empty() &&
         !response_headers.set("Content-Encoding", capture.response_content_encoding)) ||
        !telemetry.finalize_response_headers()) {
        co_return std::unexpected(Err::from_error(fiber::common::IoErr::NoMem));
    }
    auto sent_header = co_await telemetry.response_writer().send_header({
            .kind = fiber::http::OutgoingHeaderKind::Final,
            .status_code = 200,
            .headers = &response_headers,
            .body = fiber::http::HttpBodySpec::ContentLength(kBody.size()),
            .connection_mode = fiber::http::ResponseConnectionMode::Auto,
            .end_stream = false,
    });
    if (!sent_header) {
        co_return std::unexpected(Err::from_error(sent_header.error()));
    }
    auto sent_body = co_await telemetry.response_writer().write_all(
            reinterpret_cast<const std::uint8_t *>(kBody.data()), kBody.size(), true);
    if (!sent_body) {
        co_return std::unexpected(Err::from_error(sent_body.error()));
    }
    if (*sent_body != kBody.size()) {
        co_return std::unexpected(Err::from_error(fiber::common::IoErr::Invalid));
    }
    co_return Result<void>{};
}

AccessProxyAdapter proxy_adapter(CapturedProxyRequest &capture) {
    return AccessProxyAdapter{
            .context = &capture,
            .execute = capture_proxy_request,
    };
}

struct SnapshotRotationProxyState {
    std::weak_ptr<const fiber::access_server::AccessRouteSnapshot> old_snapshot;
    std::promise<void> suspended;
    fiber::async::Watch<bool> release{false};
    fiber::event::EventLoop::DeferEntry suspended_entry;
    CapturedProxyRequest capture;
    std::string service_before_suspend;
    std::string service_after_resume;
    std::string call_source_before_suspend;
    std::string call_source_after_resume;
    std::int32_t timeout_before_suspend = 0;
    std::int32_t timeout_after_resume = 0;
    bool old_snapshot_alive_after_resume = false;

    void signal_suspended() noexcept {
        fiber::event::EventLoop::current()
                .post_local<SnapshotRotationProxyState, &SnapshotRotationProxyState::suspended_entry,
                            &SnapshotRotationProxyState::on_suspended>(*this);
    }

    static void on_suspended(SnapshotRotationProxyState *state) noexcept { state->suspended.set_value(); }
};

fiber::async::Task<Result<void>>
rotate_snapshot_while_proxy_suspended(void *context, fiber::http::HttpExchange &exchange,
                                      const fiber::access_server::CompiledProxyRoute &proxy, ProxyExecutionInput input,
                                      fiber::access_server::AccessRequestTelemetry &telemetry) noexcept {
    auto &state = *static_cast<SnapshotRotationProxyState *>(context);
    state.service_before_suspend.assign(proxy.address_selector ? proxy.address_selector->service_name()
                                                               : std::string_view{});
    state.call_source_before_suspend.assign(input.call_source);
    state.timeout_before_suspend = proxy.timeout_millis;

    auto release = state.release.subscribe();
    const fiber::async::Watch<bool>::Snapshot release_snapshot = release.current();
    state.signal_suspended();
    (void) co_await release.next(release_snapshot.version);

    state.service_after_resume.assign(proxy.address_selector ? proxy.address_selector->service_name()
                                                             : std::string_view{});
    state.call_source_after_resume.assign(input.call_source);
    state.timeout_after_resume = proxy.timeout_millis;
    state.old_snapshot_alive_after_resume = !state.old_snapshot.expired();
    co_return co_await capture_proxy_request(&state.capture, exchange, proxy, input, telemetry);
}

AccessProxyAdapter snapshot_rotation_proxy_adapter(SnapshotRotationProxyState &state) {
    return AccessProxyAdapter{
            .context = &state,
            .execute = rotate_snapshot_while_proxy_suspended,
    };
}

fiber::async::Task<Result<void>> fail_proxy_before_response(void *, fiber::http::HttpExchange &,
                                                            const fiber::access_server::CompiledProxyRoute &,
                                                            ProxyExecutionInput,
                                                            fiber::access_server::AccessRequestTelemetry &) noexcept {
    co_return std::unexpected(Err::from_error(fiber::common::IoErr::NoMem));
}

fiber::async::Task<Result<void>>
fail_proxy_after_response_header(void *, fiber::http::HttpExchange &exchange,
                                 const fiber::access_server::CompiledProxyRoute &, ProxyExecutionInput,
                                 fiber::access_server::AccessRequestTelemetry &telemetry) noexcept {
    if (!telemetry.finalize_response_headers()) {
        co_return std::unexpected(Err::from_error(fiber::common::IoErr::NoMem));
    }
    auto sent = co_await telemetry.response_writer().send_header({
            .kind = fiber::http::OutgoingHeaderKind::Final,
            .status_code = 204,
            .headers = &telemetry.response_headers(),
            .body = fiber::http::HttpBodySpec::ContentLength(0),
            .connection_mode = fiber::http::ResponseConnectionMode::Auto,
            .end_stream = true,
    });
    if (!sent) {
        co_return std::unexpected(Err::from_error(sent.error()));
    }
    co_return std::unexpected(Err::from_error(fiber::common::IoErr::Invalid));
}

AccessProxyAdapter failing_proxy_adapter(AccessProxyAdapter::ExecuteFunction execute) {
    return AccessProxyAdapter{
            .execute = execute,
    };
}

TEST(AccessRequestHandlerTest, WritesLiveResponseAndExposesPathVariablesToScripts) {
    AccessScriptRuntime scripts;
    RouteConfig conditional = response_route("/items/:id", "item=${$path.id};method=${$req.method}", 201);
    conditional.condition = "$path.id === '42'";
    conditional.response_headers = {
            StringConfigEntry{.name = "X-Item", .value = "${$path.id}"},
            StringConfigEntry{.name = "Content-Length", .value = "999"},
            StringConfigEntry{.name = "Strict-Transport-Security", .value = "override"},
    };
    RouteConfig fallback = response_route("/items/:id", "fallback");

    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(conditional), std::move(fallback)}));

    const std::string response = run_request(store,
                                             "POST /items/42 HTTP/1.1\r\n"
                                             "Host: api.example.com\r\n"
                                             "X-Forwarded-Proto: https\r\n"
                                             "Content-Length: 3\r\n"
                                             "Connection: close\r\n\r\n"
                                             "abc",
                                             script_adapter());

    EXPECT_TRUE(response.starts_with("HTTP/1.1 201 Created\r\n"));
    EXPECT_NE(response.find("X-Item: 42\r\n"), std::string::npos);
    EXPECT_NE(response.find("Strict-Transport-Security: override\r\n"), std::string::npos);
    EXPECT_NE(response.find("Content-Length: 19\r\n"), std::string::npos);
    EXPECT_EQ(response_body(response), "item=42;method=POST");
}

TEST(AccessRequestHandlerTest, MatchesMethodBeforeConditionAndUsesAllMethodFallback) {
    RouteConfig get = response_route("/method", "get");
    get.method = "GET";
    RouteConfig post = response_route("/method", "post");
    post.method = "POST";
    RouteConfig fallback = response_route("/method", "fallback");

    RouteConfigStore store;
    publish(store, project({}, {std::move(get), std::move(post), std::move(fallback)}));

    const std::string get_response = run_request(store, "GET /method HTTP/1.1\r\n"
                                                        "Host: api.example.com\r\n"
                                                        "Connection: close\r\n\r\n");
    EXPECT_EQ(response_body(get_response), "get");
    const std::string post_response = run_request(store, "POST /method HTTP/1.1\r\n"
                                                         "Host: api.example.com\r\n"
                                                         "Connection: close\r\n\r\n");
    EXPECT_EQ(response_body(post_response), "post");
    const std::string put_response = run_request(store, "PUT /method HTTP/1.1\r\n"
                                                        "Host: api.example.com\r\n"
                                                        "Connection: close\r\n\r\n");
    EXPECT_EQ(response_body(put_response), "fallback");
}

TEST(AccessRequestHandlerTest, CombinesMethodAndConditionAsOrderedPredicates) {
    AccessScriptRuntime scripts;
    RouteConfig conditional = response_route("/method-condition", "conditional");
    conditional.method = "GET";
    conditional.condition = "$query.accept === 'yes'";
    RouteConfig fallback = response_route("/method-condition", "fallback");

    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(conditional), std::move(fallback)}));

    const std::string matched = run_request(store,
                                            "GET /method-condition?accept=yes HTTP/1.1\r\n"
                                            "Host: api.example.com\r\n"
                                            "Connection: close\r\n\r\n",
                                            scripts.request_adapter());
    EXPECT_EQ(response_body(matched), "conditional");
    const std::string condition_rejected = run_request(store,
                                                       "GET /method-condition HTTP/1.1\r\n"
                                                       "Host: api.example.com\r\n"
                                                       "Connection: close\r\n\r\n",
                                                       scripts.request_adapter());
    EXPECT_EQ(response_body(condition_rejected), "fallback");
    const std::string method_rejected = run_request(store,
                                                    "POST /method-condition?accept=yes HTTP/1.1\r\n"
                                                    "Host: api.example.com\r\n"
                                                    "Connection: close\r\n\r\n",
                                                    scripts.request_adapter());
    EXPECT_EQ(response_body(method_rejected), "fallback");
}

TEST(AccessRequestHandlerTest, ExecutesJavaScriptRouteWithExternalMethodAndPathPattern) {
    AccessScriptRuntime scripts;
    RouteConfig post = script_route(
            "/script/:id", "resp.setHeader('X-Script', $path.id); return {id: $path.id, method: $req.method};");
    post.method = "POST";
    RouteConfig fallback = response_route("/script/:id", "fallback");

    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(post), std::move(fallback)}));

    const std::string matched = run_request(store,
                                            "POST /script/42 HTTP/1.1\r\n"
                                            "Host: api.example.com\r\n"
                                            "Connection: close\r\n\r\n",
                                            scripts.request_adapter());
    EXPECT_TRUE(matched.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_NE(matched.find("X-Script: 42\r\n"), std::string::npos);
    EXPECT_EQ(response_body(matched), R"({"id":"42","method":"POST"})");

    const std::string skipped = run_request(store,
                                            "GET /script/42 HTTP/1.1\r\n"
                                            "Host: api.example.com\r\n"
                                            "Connection: close\r\n\r\n",
                                            scripts.request_adapter());
    EXPECT_EQ(response_body(skipped), "fallback");
}

TEST(AccessRequestHandlerTest, JavaScriptRouteCanSendAnAsyncResponse) {
    AccessScriptRuntime scripts;
    RouteConfig route = script_route("/script-send", "resp.send(202, 'accepted');");
    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(route)}));

    const std::string response = run_request(store,
                                             "GET /script-send HTTP/1.1\r\n"
                                             "Host: api.example.com\r\n"
                                             "Connection: close\r\n\r\n",
                                             scripts.request_adapter());
    EXPECT_TRUE(response.starts_with("HTTP/1.1 202 Accepted\r\n"));
    EXPECT_EQ(response_body(response), "accepted");
}

TEST(AccessRequestHandlerTest, CompressesScriptResponsesByDefaultAbove16KiB) {
    AccessScriptRuntime scripts;
    const std::string large_body(16 * 1024, 's');
    const std::string small_body(16 * 1024 - 1, 's');
    RouteConfig default_large =
            script_route("/gzip-script-default",
                         "resp.setHeader('Content-Type', 'text/plain'); resp.send(200, '" + large_body + "');");
    RouteConfig default_small =
            script_route("/gzip-script-small",
                         "resp.setHeader('Content-Type', 'text/plain'); resp.send(200, '" + small_body + "');");
    RouteConfig disabled_large =
            script_route("/gzip-script-disabled",
                         "resp.setHeader('Content-Type', 'text/plain'); resp.send(200, '" + large_body + "');");
    disabled_large.gzip = fiber::access_server::ResponseGzipConfig{.enabled = false};

    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(default_large), std::move(default_small), std::move(disabled_large)}));

    const std::string compressed_response = run_request(store,
                                                        "GET /gzip-script-default HTTP/1.1\r\n"
                                                        "Host: api.example.com\r\n"
                                                        "Accept-Encoding: gzip\r\n"
                                                        "Connection: close\r\n\r\n",
                                                        scripts.request_adapter());
    EXPECT_NE(compressed_response.find("Content-Encoding: gzip\r\n"), std::string::npos);
    EXPECT_NE(compressed_response.find("Transfer-Encoding: chunked\r\n"), std::string::npos);
    const auto compressed_wire_body = decode_chunked_body(compressed_response);
    ASSERT_TRUE(compressed_wire_body);
    EXPECT_EQ(gunzip_body(*compressed_wire_body), large_body);

    const std::string small_response = run_request(store,
                                                   "GET /gzip-script-small HTTP/1.1\r\n"
                                                   "Host: api.example.com\r\n"
                                                   "Accept-Encoding: gzip\r\n"
                                                   "Connection: close\r\n\r\n",
                                                   scripts.request_adapter());
    EXPECT_TRUE(small_response.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_EQ(small_response.find("Content-Encoding: gzip\r\n"), std::string::npos);
    EXPECT_EQ(response_body(small_response), small_body);

    const std::string disabled_response = run_request(store,
                                                      "GET /gzip-script-disabled HTTP/1.1\r\n"
                                                      "Host: api.example.com\r\n"
                                                      "Accept-Encoding: gzip\r\n"
                                                      "Connection: close\r\n\r\n",
                                                      scripts.request_adapter());
    EXPECT_TRUE(disabled_response.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_EQ(disabled_response.find("Content-Encoding: gzip\r\n"), std::string::npos);
    EXPECT_EQ(response_body(disabled_response), large_body);
}

TEST(AccessRequestHandlerTest, CompressesProxyResponsesByDefaultAbove16KiBAndBypassesBrotliOnlyRequests) {
    RouteConfig default_route = proxy_route("/gzip-proxy");
    RouteConfig disabled_route = proxy_route("/gzip-proxy-disabled");
    disabled_route.gzip = fiber::access_server::ResponseGzipConfig{.enabled = false};
    RouteConfigStore store;
    publish(store, project({}, {std::move(default_route), std::move(disabled_route)}));

    const std::string large_body(16 * 1024, 'p');
    for (const std::string_view mime: {"text/plain", "text/xml", "application/x-javascript", "application/xhtml+xml"}) {
        SCOPED_TRACE(mime);
        CapturedProxyRequest capture;
        capture.response_content_type = true;
        capture.response_content_type_value = std::string(mime);
        capture.response_body = large_body;
        const std::string response = run_request(store,
                                                 "GET /gzip-proxy HTTP/1.1\r\n"
                                                 "Host: api.example.com\r\n"
                                                 "Accept-Encoding: gzip\r\n"
                                                 "Connection: close\r\n\r\n",
                                                 {}, {}, proxy_adapter(capture));
        EXPECT_NE(response.find("Content-Encoding: gzip\r\n"), std::string::npos);
        const auto wire_body = decode_chunked_body(response);
        ASSERT_TRUE(wire_body);
        EXPECT_EQ(gunzip_body(*wire_body), large_body);
    }

    {
        CapturedProxyRequest small_capture;
        small_capture.response_content_type = true;
        small_capture.response_body = std::string(16 * 1024 - 1, 'p');
        const std::string response = run_request(store,
                                                 "GET /gzip-proxy HTTP/1.1\r\n"
                                                 "Host: api.example.com\r\n"
                                                 "Accept-Encoding: gzip\r\n"
                                                 "Connection: close\r\n\r\n",
                                                 {}, {}, proxy_adapter(small_capture));
        EXPECT_TRUE(response.starts_with("HTTP/1.1 200 OK\r\n"));
        EXPECT_EQ(response.find("Content-Encoding: gzip\r\n"), std::string::npos);
        EXPECT_EQ(response_body(response), small_capture.response_body);
    }

    {
        CapturedProxyRequest disabled_capture;
        disabled_capture.response_content_type = true;
        disabled_capture.response_body = large_body;
        const std::string response = run_request(store,
                                                 "GET /gzip-proxy-disabled HTTP/1.1\r\n"
                                                 "Host: api.example.com\r\n"
                                                 "Accept-Encoding: gzip\r\n"
                                                 "Connection: close\r\n\r\n",
                                                 {}, {}, proxy_adapter(disabled_capture));
        EXPECT_TRUE(response.starts_with("HTTP/1.1 200 OK\r\n"));
        EXPECT_EQ(response.find("Content-Encoding: gzip\r\n"), std::string::npos);
        EXPECT_EQ(response_body(response), large_body);
    }

    {
        // Clients accepting only br (or rejecting gzip and identity) must be
        // forwarded to upstream without a gateway-generated 406.
        CapturedProxyRequest br_capture;
        br_capture.response_content_type = true;
        br_capture.response_content_encoding = "br";
        br_capture.response_body = large_body;
        const std::string response = run_request(store,
                                                 "GET /gzip-proxy HTTP/1.1\r\n"
                                                 "Host: api.example.com\r\n"
                                                 "Accept-Encoding: br, *;q=0\r\n"
                                                 "Connection: close\r\n\r\n",
                                                 {}, {}, proxy_adapter(br_capture));
        EXPECT_TRUE(response.starts_with("HTTP/1.1 200 OK\r\n"));
        EXPECT_NE(response.find("Content-Encoding: br\r\n"), std::string::npos);
        EXPECT_EQ(response.find("Content-Encoding: gzip\r\n"), std::string::npos);
        EXPECT_EQ(response_body(response), large_body);
    }
}

TEST(AccessRequestHandlerTest, JavaScriptRouteMapsVoidAndExceptionResults) {
    AccessScriptRuntime scripts;
    RouteConfig no_content = script_route("/script-void", "let completed = true;");
    RouteConfig failure = script_route("/script-failure", "JSON.parse('{bad');");
    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(no_content), std::move(failure)}));

    const std::string no_content_response = run_request(store,
                                                        "GET /script-void HTTP/1.1\r\n"
                                                        "Host: api.example.com\r\n"
                                                        "Connection: close\r\n\r\n",
                                                        scripts.request_adapter());
    EXPECT_TRUE(no_content_response.starts_with("HTTP/1.1 204 No Content\r\n"));
    EXPECT_TRUE(response_body(no_content_response).empty());

    const std::string failure_response = run_request(store,
                                                     "GET /script-failure HTTP/1.1\r\n"
                                                     "Host: api.example.com\r\n"
                                                     "Connection: close\r\n\r\n",
                                                     scripts.request_adapter());
    EXPECT_TRUE(failure_response.starts_with("HTTP/1.1 500 Internal Server Error\r\n"));
    EXPECT_EQ(response_body(failure_response),
              R"({"name":"SCRIPT_EXECUTION","message":"route script execution failed","meta":null})");
    EXPECT_EQ(failure_response.find("{bad"), std::string::npos);
}

TEST(AccessRequestHandlerTest, JavaScriptRouteRejectsUnknownLengthRequestBodies) {
    AccessScriptRuntime scripts;
    RouteConfig route = script_route("/script-body", "return req.readBinary();");
    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(route)}));

    const std::string response = run_request(store,
                                             "POST /script-body HTTP/1.1\r\n"
                                             "Host: api.example.com\r\n"
                                             "Transfer-Encoding: chunked\r\n"
                                             "Connection: close\r\n\r\n"
                                             "1\r\na\r\n0\r\n\r\n",
                                             scripts.request_adapter());
    EXPECT_TRUE(response.starts_with("HTTP/1.1 413 Payload Too Large\r\n"));
    EXPECT_NE(response_body(response).find("REQ_BODY_TOO_LARGE"), std::string_view::npos);
}

TEST(AccessRequestHandlerTest, SkipsConditionalRouteWithoutScriptAdapter) {
    AccessScriptRuntime scripts;
    RouteConfig conditional = response_route("/items/:id", "conditional");
    conditional.condition = "true";
    RouteConfig fallback = response_route("/items/:id", "fallback");

    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(conditional), std::move(fallback)}));

    const std::string response = run_request(store, "GET /items/42 HTTP/1.1\r\n"
                                                    "Host: api.example.com\r\n"
                                                    "Connection: close\r\n\r\n");

    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_EQ(response_body(response), "fallback");
}

TEST(AccessRequestHandlerTest, ReusesOneScriptContextAcrossConditionAndTemplateInvocations) {
    AccessScriptRuntime scripts;
    RouteConfig rejected = response_route("/shared", "rejected");
    rejected.condition = "false";
    RouteConfig fallback = response_route("/shared", "${'shared'}");
    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(rejected), std::move(fallback)}));

    SharedScriptContextState state;
    const std::string response = run_request(store,
                                             "GET /shared HTTP/1.1\r\n"
                                             "Host: api.example.com\r\n"
                                             "Connection: close\r\n\r\n",
                                             AccessRequestScriptAdapter{
                                                     .context = &state,
                                                     .evaluate_condition = reject_with_shared_context,
                                                     .evaluate_template = evaluate_with_shared_context,
                                             });

    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_EQ(response_body(response), "shared");
    EXPECT_EQ(state.condition_calls, 1U);
    EXPECT_EQ(state.template_calls, 1U);
    EXPECT_TRUE(state.reused);
}

TEST(AccessRequestHandlerTest, ExecutesPrecompiledLocalConditionAndTemplates) {
    AccessScriptRuntime scripts;
    RouteConfig conditional = response_route(
            "/local/:id", "id=${$path.id};method=${$req.method};query=${$query.q};header=${$header.x_test}", 202);
    conditional.condition = "$path.id === '42'";
    RouteConfig fallback = response_route("/local/:id", "fallback");

    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(conditional), std::move(fallback)}));

    const std::string matched = run_request(store,
                                            "GET /local/42?q=ok HTTP/1.1\r\n"
                                            "Host: api.example.com\r\n"
                                            "X-Test: yes\r\n"
                                            "Connection: close\r\n\r\n",
                                            scripts.request_adapter());
    EXPECT_TRUE(matched.starts_with("HTTP/1.1 202 Accepted\r\n"));
    EXPECT_EQ(response_body(matched), "id=42;method=GET;query=ok;header=yes");

    const std::string fallback_response = run_request(store,
                                                      "GET /local/41 HTTP/1.1\r\n"
                                                      "Host: api.example.com\r\n"
                                                      "Connection: close\r\n\r\n",
                                                      scripts.request_adapter());
    EXPECT_TRUE(fallback_response.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_EQ(response_body(fallback_response), "fallback");
}

// nginx parity: the edge layer runs with underscores_in_headers on, and the
// Java gateway forwarded such headers verbatim. Pin that the HTTP/1 parser
// accepts underscore header names and stores them under their literal name
// (upstream forwarding iterates stored fields, so acceptance implies
// passthrough). A parser regression either rejects the request or silently
// drops the header; both surface as the 'missing' fallback.
TEST(AccessRequestHandlerTest, AcceptsUnderscoreRequestHeaderNames) {
    AccessScriptRuntime scripts;
    RouteConfig route = response_route("/underscore", "value=${$header.x_underscore_value || 'missing'}");
    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(route)}));

    const std::string response = run_request(store,
                                             "GET /underscore HTTP/1.1\r\n"
                                             "Host: api.example.com\r\n"
                                             "X_Underscore_Value: forwarded\r\n"
                                             "Connection: close\r\n\r\n",
                                             scripts.request_adapter());

    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_EQ(response_body(response), "value=forwarded");
}

TEST(AccessRequestHandlerTest, PathVarConditionSeesEachCandidatesOwnCapture) {
    // Two patterns both match "/api/foo" with the same variable name capturing
    // different text (/api/:id -> id=foo; /:id/foo -> id=api). The earlier
    // candidate's condition reads $path.id and fails; the later candidate must
    // observe its own capture, not a memoized value from the earlier one.
    // Guards the upstream fix (set_path_vars resets the constant memo on
    // rebind); Fiber pins it with RouteVarTest.PathVarRebindInvalidatesMemoizedConstant.
    AccessScriptRuntime scripts;
    RouteConfig first = response_route("/api/:id", "first");
    first.condition = "$path.id == 'never'";
    RouteConfig second = response_route("/:id/foo", "second-match");
    second.condition = "$path.id == 'api'";

    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(first), std::move(second)}));

    AccessRequestHandlerOptions options;
    const std::string response = run_request(store,
                                             "GET /api/foo HTTP/1.1\r\n"
                                             "Host: api.example.com\r\n"
                                             "Connection: close\r\n\r\n",
                                             scripts.request_adapter());

    EXPECT_NE(response.find(" 200 "), std::string::npos) << response;
    EXPECT_EQ(response_body(response), "second-match");
}

TEST(AccessRequestHandlerTest, MatchesRecordedConditionAndTemplateSyntaxSnapshot) {
    AccessScriptRuntime scripts;
    RouteConfig conditional =
            response_route("/corpus/*tail",
                           "tail=${$path.tail};host=${$header.host};host_case=${$header.Host};"
                           "header_default=${$header.hi_trace_cluster || 'stable'};"
                           "context=${$context.hi_trace_cluster || 'stable'};"
                           "cookie=${$cookie.cluster || 'stable'};query=${$query.redirect};"
                           "request_path=${$req.path};request_query=${$req.query};request_method=${$req.method};"
                           "origin=${$header.origin};forwarded_for=${$header.proxy_add_x_forwarded_for};"
                           "remote_addr=${$header.remote_addr}",
                           203);
    conditional.condition = "$header.hi_trace_cluster == 'header-blue' && $header.connection == 'close' && "
                            "$header.x_entry != 'internet' && $req.method == 'GET' && "
                            "strings.hasPrefix($path.tail, 'segment') && rand.random(1) <= 0";
    RouteConfig fallback = response_route("/corpus/*tail", "fallback");

    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(conditional), std::move(fallback)}));

    AccessRequestHandlerOptions options;
    options.test_mode = true;
    const std::string response = run_request(store,
                                             "GET /corpus/segment/rest?redirect=%2Fnext HTTP/1.1\r\n"
                                             "Host: api_context-blue.example.com\r\n"
                                             "HI-TRACE-CLUSTER: header-blue\r\n"
                                             "X-Entry: desktop\r\n"
                                             "Origin: https://origin.example.test\r\n"
                                             "Proxy-Add-X-Forwarded-For: 192.0.2.20\r\n"
                                             "Remote-Addr: 192.0.2.10\r\n"
                                             "Cookie: cluster=cookie-blue\r\n"
                                             "Connection: close\r\n\r\n",
                                             scripts.request_adapter(), options);

    EXPECT_TRUE(response.starts_with("HTTP/1.1 203 "));
    // Java ExtClusterNameFetcher parity: the "_context-blue" host suffix selects the cluster and
    // the exchange's Host header is rewritten to the stripped form, so $header.host observes
    // api.example.com (both spellings) exactly as the Java gateway would expose it.
    EXPECT_EQ(response_body(response),
              "tail=segment/rest;host=api.example.com;host_case=api.example.com;"
              "header_default=header-blue;context=context-blue;cookie=cookie-blue;query=/next;"
              "request_path=/corpus/segment/rest;request_query=redirect=%2Fnext;request_method=GET;"
              "origin=https://origin.example.test;forwarded_for=192.0.2.20;remote_addr=192.0.2.10");
}

// $req.host is the nginx $host equivalent: the pinned Fiber validates the request Host and
// hands scripts a lower-cased, port-less copy with one trailing dot removed. $header.host
// keeps the raw value, so forwarding ${$req.host} cannot leak a port or a non-canonical
// spelling into the Host-suffix routing of the service behind the gateway.
TEST(AccessRequestHandlerTest, ExposesNormalizedReqHostToRouteScripts) {
    AccessScriptRuntime scripts;
    RouteConfig canonical = response_route("/host", "req=${$req.host};raw=${$header.host}", 203);
    canonical.condition = "$req.host == 'api.example.com'";
    RouteConfig fallback = response_route("/host", "fallback");

    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(canonical), std::move(fallback)}));

    // Returns the body by value: a view would dangle once run_request's response is gone.
    const auto body_for = [&](std::string_view host, AccessRequestHandlerOptions options = {}) -> std::string {
        std::string request = "GET /host HTTP/1.1\r\nHost: ";
        request.append(host);
        request.append("\r\nConnection: close\r\n\r\n");
        return std::string(response_body(run_request(store, std::move(request), scripts.request_adapter(), options)));
    };

    EXPECT_EQ(body_for("api.example.com"), "req=api.example.com;raw=api.example.com");
    EXPECT_EQ(body_for("API.Example.COM:8080"), "req=api.example.com;raw=API.Example.COM:8080");
    EXPECT_EQ(body_for("api.example.com."), "req=api.example.com;raw=api.example.com.");
    // Test mode rewrites the "_cluster" host before any script runs, so both constants
    // observe the stripped spelling; only ploto-origin-host keeps the original.
    AccessRequestHandlerOptions test_mode;
    test_mode.test_mode = true;
    EXPECT_EQ(body_for("API_GRAY.Example.COM:8080", test_mode), "req=api.example.com;raw=API.Example.COM:8080");
}

// Routing keeps the Java HostMatchNameFetcher validation, which accepts any port suffix and
// any character outside the path/control set. $req.host applies the stricter pinned-Fiber
// validator and yields an empty string for the same request, so a matched project does not
// imply a non-empty $req.host.
TEST(AccessRequestHandlerTest, KeepsJavaHostValidationWhenReqHostIsRejected) {
    AccessScriptRuntime scripts;
    RouteConfig canonical = response_route("/host", "canonical", 203);
    canonical.condition = "$req.host == 'api.example.com'";
    RouteConfig fallback = response_route("/host", "fallback req=${$req.host};raw=${$header.host}");

    ProjectConfig config;
    config.version = 1;
    config.hosts = std::vector<HostConfigEntry>{host("api.example.com"), host("*.example.com")};
    config.routes = {std::move(canonical), std::move(fallback)};
    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, std::move(config));

    // Returns the body by value: a view would dangle once run_request's response is gone.
    const auto body_for = [&](std::string_view host) -> std::string {
        std::string request = "GET /host HTTP/1.1\r\nHost: ";
        request.append(host);
        request.append("\r\nConnection: close\r\n\r\n");
        return std::string(response_body(run_request(store, std::move(request), scripts.request_adapter())));
    };

    EXPECT_EQ(body_for("api.example.com:abc"), "fallback req=;raw=api.example.com:abc");
    EXPECT_EQ(body_for("api.example.com:99999"), "fallback req=;raw=api.example.com:99999");
    EXPECT_EQ(body_for("evil@api.example.com"), "fallback req=;raw=evil@api.example.com");
}

TEST(AccessRequestHandlerTest, RoutesCanUseLinearRegexScriptFunctions) {
    // strings.match / strings.findAll arrive with the pinned Fiber's regex
    // engine; this guards them through the real script runtime and handler
    // (the Fiber-owned suite does not compile on every deployment host).
    AccessScriptRuntime scripts;
    RouteConfig regex_route = response_route("/corpus/*tail", "regex-ok", 203);
    regex_route.condition = "strings.match($path.tail, 'gm') && strings.match($path.tail, '^segment/') && "
                            "strings.match($path.tail, '/rest$') && strings.match($path.tail, 'GM') == false && "
                            "strings.match($path.tail, 'z+') == false && "
                            "length(strings.findAll($path.tail, 'e')) == 3 && "
                            "length(strings.findAll($path.tail, 'zzz')) == 0";
    RouteConfig fallback = response_route("/corpus/*tail", "fallback");

    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(regex_route), std::move(fallback)}));

    const std::string response = run_request(store,
                                             "GET /corpus/segment/rest HTTP/1.1\r\n"
                                             "Host: api.example.com\r\n"
                                             "Connection: close\r\n\r\n",
                                             scripts.request_adapter());

    EXPECT_TRUE(response.starts_with("HTTP/1.1 203 "));
    EXPECT_EQ(response_body(response), "regex-ok");
}

TEST(AccessRequestHandlerTest, BindsBnrcContextAndGeneratedTraceParentBeforeRouteScripts) {
    AccessScriptRuntime scripts;
    RouteConfig conditional =
            response_route("/trace", "tenant=${$context.tenant};traceparent=${$header.traceparent}", 202);
    conditional.condition = "$context.tenant == 'blue'";
    RouteConfig fallback = response_route("/trace", "fallback");

    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(conditional), std::move(fallback)}));

    const std::string response = run_request(store,
                                             "GET /trace HTTP/1.1\r\n"
                                             "Host: api.example.com\r\n"
                                             "tracestate: bnrc=aL8nZlUy-1nka5V\r\n"
                                             "Connection: close\r\n\r\n",
                                             scripts.request_adapter());

    EXPECT_TRUE(response.starts_with("HTTP/1.1 202 Accepted\r\n"));
    const std::string_view body = response_body(response);
    constexpr std::string_view prefix = "tenant=blue;traceparent=";
    ASSERT_TRUE(body.starts_with(prefix));
    const std::string_view trace_parent(body.data() + prefix.size(), body.size() - prefix.size());
    EXPECT_EQ(trace_parent.size(), 55U);
    EXPECT_TRUE(trace_parent.starts_with("00-"));
    EXPECT_TRUE(trace_parent.ends_with("-01"));
}

TEST(AccessRequestHandlerTest, ReturnsJavaHostEntryPathAndCidrErrors) {
    HostStrategyConfig strategy;
    strategy.net_mask = fiber::access_server::kNetVdi;
    RouteConfig route = response_route("/allowed", "ok");
    route.allows = {
            std::optional<std::string>("10.0.0.0/8"),
    };
    RouteConfigStore store;
    publish(store, project(strategy, {std::move(route)}));

    const std::string host_error = run_request(store, "GET /allowed HTTP/1.1\r\n"
                                                      "Host: missing.example.com\r\n"
                                                      "Connection: close\r\n\r\n");
    EXPECT_TRUE(host_error.starts_with("HTTP/1.1 404 Not Found\r\n"));
    EXPECT_EQ(host_error.find("Strict-Transport-Security"), std::string::npos);
    EXPECT_EQ(response_body(host_error), R"({"name":"ROUTER_NOT_FOUND","message":"error find router","meta":null})");

    const std::string entry_error = run_request(store, "GET /allowed HTTP/1.1\r\n"
                                                       "Host: api.example.com\r\n"
                                                       "X-Entry: desktop\r\n"
                                                       "Connection: close\r\n\r\n");
    EXPECT_TRUE(entry_error.starts_with("HTTP/1.1 403 Forbidden\r\n"));
    EXPECT_NE(entry_error.find("Strict-Transport-Security: max-age=31536000\r\n"), std::string::npos);
    EXPECT_EQ(response_body(entry_error), R"({"name":"ENTRY_ERROR","message":"entry error","meta":null})");

    const std::string path_error = run_request(store, "GET /missing HTTP/1.1\r\n"
                                                      "Host: api.example.com\r\n"
                                                      "X-Entry: vdi\r\n"
                                                      "Connection: close\r\n\r\n");
    EXPECT_TRUE(path_error.starts_with("HTTP/1.1 404 Not Found\r\n"));
    EXPECT_EQ(response_body(path_error),
              R"({"name":"URL_NOT_MATCHED","message":"url not matched is project:orders","meta":null})");

    const std::string cidr_error = run_request(store, "GET /allowed HTTP/1.1\r\n"
                                                      "Host: api.example.com\r\n"
                                                      "X-Entry: vdi\r\n"
                                                      "X-Real-Ip: 192.168.1.1:8080\r\n"
                                                      "Connection: close\r\n\r\n");
    EXPECT_TRUE(cidr_error.starts_with("HTTP/1.1 403 Forbidden\r\n"));
    EXPECT_EQ(response_body(cidr_error), R"({"name":"NOT_ALLOW_IP","message":"source ip is not allowed","meta":null})");
}

TEST(AccessRequestHandlerTest, RedirectsWithConfiguredStatusBeforePathMatching) {
    const std::array<std::pair<HttpsStrategy, std::string_view>, 4> cases = {
            std::pair{HttpsStrategy::Redirect301, std::string_view{"301"}},
            std::pair{HttpsStrategy::Redirect302, std::string_view{"302"}},
            std::pair{HttpsStrategy::Redirect307, std::string_view{"307"}},
            std::pair{HttpsStrategy::Redirect308, std::string_view{"308"}},
    };

    for (const auto &[https_strategy, status]: cases) {
        SCOPED_TRACE(status);
        HostStrategyConfig strategy;
        strategy.https = https_strategy;
        RouteConfigStore store;
        publish(store, project(strategy, {response_route("/never", "never")}));

        const std::string response = run_request(store, "POST /missing?q=1 HTTP/1.1\r\n"
                                                        "Host: api.example.com:8080\r\n"
                                                        "Content-Length: 0\r\n"
                                                        "Connection: close\r\n\r\n");

        EXPECT_TRUE(response.starts_with("HTTP/1.1 " + std::string(status) + " "));
        EXPECT_NE(response.find("Strict-Transport-Security: max-age=31536000\r\n"), std::string::npos);
        EXPECT_NE(response.find("Location: https://api.example.com:8080/missing?q=1\r\n"), std::string::npos);
        EXPECT_EQ(response_body(response), "");
    }
}

TEST(AccessRequestHandlerTest, LegacyModeDoesNotRedirectForwardedHttps) {
    HostStrategyConfig strategy;
    strategy.https = HttpsStrategy::Redirect308;
    RouteConfigStore store;
    publish(store, project(strategy, {response_route("/ready", "ready")}));

    const std::string response = run_request(store, "GET /ready HTTP/1.1\r\n"
                                                    "Host: api.example.com\r\n"
                                                    "X-Forwarded-Proto: https\r\n"
                                                    "Connection: close\r\n\r\n");

    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 "));
    EXPECT_EQ(response.find("Location:"), std::string::npos);
    EXPECT_EQ(response_body(response), "ready");
}

// direct mode still derives the scheme from the listener, but CIDR policy
// follows the X-Real-Ip the entry layer synthesized (the worker's
// apply_network_entry_headers pass — see NetworkEntryHeadersTest for the
// spoofing guard) rather than the socket peer, so CDN-fronted clients match
// their real address.
TEST(AccessRequestHandlerTest, DirectModeFollowsEntryRealIpForCidrPolicy) {
    HostStrategyConfig strategy;
    strategy.https = HttpsStrategy::Redirect308;
    RouteConfigStore redirect_store;
    publish(redirect_store, project(strategy, {response_route("/ready", "ready")}));

    const std::string redirected = run_request(redirect_store,
                                               "GET /ready HTTP/1.1\r\n"
                                               "Host: api.example.com\r\n"
                                               "X-Forwarded-Proto: https\r\n"
                                               "Connection: close\r\n\r\n",
                                               {}, {}, {}, ClientMetadataResolverOptions{});
    EXPECT_TRUE(redirected.starts_with("HTTP/1.1 308 "));

    RouteConfig protected_route = response_route("/allowed", "allowed");
    protected_route.allows = {std::optional<std::string>("10.0.0.0/8")};
    RouteConfigStore cidr_store;
    publish(cidr_store, project({}, {std::move(protected_route)}));
    const std::string allowed = run_request(cidr_store,
                                            "GET /allowed HTTP/1.1\r\n"
                                            "Host: api.example.com\r\n"
                                            "X-Real-Ip: 10.1.2.3\r\n"
                                            "Connection: close\r\n\r\n",
                                            {}, {}, {}, ClientMetadataResolverOptions{});
    EXPECT_TRUE(allowed.starts_with("HTTP/1.1 200 "));
    EXPECT_EQ(response_body(allowed), "allowed");

    const std::string denied = run_request(cidr_store,
                                           "GET /allowed HTTP/1.1\r\n"
                                           "Host: api.example.com\r\n"
                                           "X-Real-Ip: 192.0.2.9\r\n"
                                           "Connection: close\r\n\r\n",
                                           {}, {}, {}, ClientMetadataResolverOptions{});
    EXPECT_TRUE(denied.starts_with("HTTP/1.1 403 Forbidden\r\n"));
    EXPECT_EQ(response_body(denied), R"({"name":"NOT_ALLOW_IP","message":"source ip is not allowed","meta":null})");
}

TEST(AccessRequestHandlerTest, TrustedProxyModeUsesOneClientResultForHttpsAndCidr) {
    auto trusted = fiber::access_server::Cidr::parse_strict("0.0.0.0/32", "trusted");
    ASSERT_TRUE(trusted);
    ClientMetadataResolverOptions metadata_options{
            .mode = ClientMetadataMode::TrustedProxy,
            .trusted_proxy_cidrs = {*trusted},
    };
    HostStrategyConfig strategy;
    strategy.https = HttpsStrategy::Redirect308;
    RouteConfig route = response_route("/allowed", "allowed");
    route.allows = {std::optional<std::string>("10.0.0.0/8")};
    RouteConfigStore store;
    publish(store, project(strategy, {std::move(route)}));

    const std::string response = run_request(store,
                                             "GET /allowed HTTP/1.1\r\n"
                                             "Host: api.example.com\r\n"
                                             "X-Real-Ip: 10.1.2.3\r\n"
                                             "X-Forwarded-Proto: https\r\n"
                                             "Connection: close\r\n\r\n",
                                             {}, {}, {}, std::move(metadata_options));
    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 "));
    EXPECT_EQ(response_body(response), "allowed");
}

TEST(AccessRequestHandlerTest, DirectTlsListenerIsHttpsWithoutForwardingHeaders) {
    HostStrategyConfig strategy;
    strategy.https = HttpsStrategy::Redirect308;
    RouteConfigStore store;
    publish(store, project(strategy, {response_route("/ready", "ready")}));
    ClientMetadataResolverOptions metadata_options{};

    const std::string response = run_request(store,
                                             "GET /ready HTTP/1.1\r\n"
                                             "Host: api.example.com\r\n"
                                             "Connection: close\r\n\r\n",
                                             {}, {}, {}, std::move(metadata_options), /*connection_secure=*/true);
    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 "));
    EXPECT_EQ(response_body(response), "ready");
}

// $conn.scheme and $conn.tls describe the connection that served the request. HTTP/1.x has no
// :scheme pseudo-header, so a rule that reads only :scheme reported an empty scheme and
// tls=false for every HTTP/1.x request, TLS listener included. The rest of $conn and $tls read
// the same connection info and resolve in templates, conditions, and script routes alike.
TEST(AccessRequestHandlerTest, DerivesConnectionSchemeAndTlsFromTheServingTransport) {
    AccessScriptRuntime scripts;
    RouteConfig describe = response_route(
            "/describe",
            "scheme=${$conn.scheme};tls=${$conn.tls};port=${$conn.local_port};addr=${$conn.local_addr};"
            "transport=[${$conn.transport}];version=[${$tls.version}];cipher=[${$tls.cipher}];sni=[${$tls.sni}]");
    RouteConfig secure_route = response_route("/gated", "secure");
    secure_route.condition = "$conn.tls";
    RouteConfig plain_route = response_route("/gated", "plain");
    RouteConfig tls13_route = response_route("/tls13", "tls13");
    tls13_route.condition = "$tls.version == 'TLSv1.3'";
    RouteConfig details = script_route("/details", R"(
resp.sendJson(200, {
    scheme: $conn.scheme,
    tls: $conn.tls,
    transport: $conn.transport,
    requests: $conn.requests,
    streamId: $conn.stream_id,
    tlsVersion: $tls.version
});
return;
)");

    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(describe), std::move(secure_route), std::move(plain_route),
                                std::move(tls13_route), std::move(details)}));

    // Returns the body by value: a view would dangle once run_request's response is gone.
    const auto body_for = [&](bool connection_secure, std::string_view path) -> std::string {
        std::string request = "GET ";
        request.append(path);
        request.append(" HTTP/1.1\r\nHost: api.example.com\r\nConnection: close\r\n\r\n");
        return std::string(response_body(run_request(store, std::move(request), scripts.request_adapter(), {}, {},
                                                     ClientMetadataResolverOptions{}, connection_secure)));
    };

    EXPECT_EQ(body_for(false, "/describe"),
              "scheme=http;tls=false;port=80;addr=203.0.113.10;transport=[tcp];version=[];cipher=[];sni=[]");
    EXPECT_EQ(body_for(true, "/describe"),
              "scheme=https;tls=true;port=8443;addr=203.0.113.10;transport=[tls];version=[TLSv1.3];"
              "cipher=[TLS_AES_128_GCM_SHA256];sni=[api.example.com]");
    EXPECT_EQ(body_for(false, "/gated"), "plain");
    EXPECT_EQ(body_for(true, "/gated"), "secure");
    // A false condition leaves the request unmatched (the gateway's 404 body).
    EXPECT_NE(body_for(false, "/tls13").find("URL_NOT_MATCHED"), std::string_view::npos);
    EXPECT_EQ(body_for(true, "/tls13"), "tls13");

    const std::string plain_details(body_for(false, "/details"));
    const std::string secure_details(body_for(true, "/details"));
    EXPECT_NE(plain_details.find("\"scheme\":\"http\""), std::string::npos);
    EXPECT_NE(plain_details.find("\"tls\":false"), std::string::npos);
    EXPECT_NE(plain_details.find("\"transport\":\"tcp\""), std::string::npos);
    EXPECT_NE(plain_details.find("\"tlsVersion\":null"), std::string::npos);
    EXPECT_NE(secure_details.find("\"scheme\":\"https\""), std::string::npos);
    EXPECT_NE(secure_details.find("\"tls\":true"), std::string::npos);
    EXPECT_NE(secure_details.find("\"transport\":\"tls\""), std::string::npos);
    EXPECT_NE(secure_details.find("\"tlsVersion\":\"TLSv1.3\""), std::string::npos);
    // One request on a fresh HTTP/1.1 connection: first request of the connection, no stream id.
    for (const std::string &details_body: {plain_details, secure_details}) {
        EXPECT_NE(details_body.find("\"requests\":1,"), std::string::npos);
        EXPECT_NE(details_body.find("\"streamId\":0"), std::string::npos);
    }
}

TEST(AccessRequestHandlerTest, DiscardsRouteHeadersOnLivePreparationErrors) {
    AccessScriptRuntime scripts;
    RouteConfig header_failure = response_route("/header-failure", "unreached");
    header_failure.response_headers = {
            StringConfigEntry{.name = "X-First", .value = "one"},
            StringConfigEntry{.name = "X-Fail", .value = "${'fail'}"},
    };
    RouteConfig body_failure = response_route("/body-failure", "${'fail'}");
    body_failure.response_headers = {
            StringConfigEntry{.name = "X-First", .value = "one"},
    };
    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(header_failure), std::move(body_failure)}));

    const std::string header_response = run_request(store,
                                                    "GET /header-failure HTTP/1.1\r\n"
                                                    "Host: api.example.com\r\n"
                                                    "Connection: close\r\n\r\n",
                                                    script_adapter());
    EXPECT_TRUE(header_response.starts_with("HTTP/1.1 500 Internal Server Error\r\n"));
    EXPECT_EQ(header_response.find("X-First: one\r\n"), std::string::npos);
    EXPECT_NE(header_response.find("Strict-Transport-Security: max-age=31536000\r\n"), std::string::npos);

    const std::string body_response = run_request(store,
                                                  "GET /body-failure HTTP/1.1\r\n"
                                                  "Host: api.example.com\r\n"
                                                  "Connection: close\r\n\r\n",
                                                  script_adapter());
    EXPECT_TRUE(body_response.starts_with("HTTP/1.1 500 Internal Server Error\r\n"));
    EXPECT_EQ(body_response.find("X-First: one\r\n"), std::string::npos);
    EXPECT_NE(body_response.find("Strict-Transport-Security: max-age=31536000\r\n"), std::string::npos);
}

TEST(AccessRequestHandlerTest, ChecksKnownBodyLengthBeforeCidr) {
    RouteConfig route = response_route("/limited", "unreached");
    route.allows = {
            std::optional<std::string>("10.0.0.0/8"),
    };
    RouteConfigStore store;
    publish(store, project({}, {std::move(route)}));

    AccessRequestHandlerOptions options;
    options.default_max_request_body_size = 4;
    const std::string response = run_request(store,
                                             "POST /limited HTTP/1.1\r\n"
                                             "Host: api.example.com\r\n"
                                             "X-Real-Ip: 192.168.1.1\r\n"
                                             "Content-Length: 5\r\n"
                                             "Connection: close\r\n\r\n"
                                             "12345",
                                             {}, options);

    EXPECT_TRUE(response.starts_with("HTTP/1.1 413 Payload Too Large\r\n"));
    EXPECT_EQ(response_body(response),
              R"({"name":"REQ_BODY_TOO_LARGE","message":"request body is too large","meta":null})");
}

TEST(AccessRequestHandlerTest, SendsKnownLengthErrorWithoutWaitingForRequestBody) {
    RouteConfigStore store;
    publish(store, project({}, {response_route("/limited", "unreached")}));

    AccessRequestHandlerOptions options;
    options.default_max_request_body_size = 4;
    const std::string response = run_request(store,
                                             "POST /limited HTTP/1.1\r\n"
                                             "Host: api.example.com\r\n"
                                             "Content-Length: 5\r\n"
                                             "Connection: close\r\n\r\n",
                                             {}, options);

    EXPECT_TRUE(response.starts_with("HTTP/1.1 413 Payload Too Large\r\n"));
    EXPECT_EQ(response_body(response),
              R"({"name":"REQ_BODY_TOO_LARGE","message":"request body is too large","meta":null})");
}

TEST(AccessRequestHandlerTest, AppliesRouteBodyLimitAndJavaNegativeUnlimitedRule) {
    RouteConfig positive = response_route("/positive", "positive");
    positive.max_client_body_size = 6;
    RouteConfig unlimited = response_route("/unlimited", "unlimited");
    unlimited.max_client_body_size = -1;
    RouteConfigStore store;
    publish(store, project({}, {std::move(positive), std::move(unlimited)}));

    AccessRequestHandlerOptions options;
    options.default_max_request_body_size = 4;
    const std::string positive_response = run_request(store,
                                                      "POST /positive HTTP/1.1\r\n"
                                                      "Host: api.example.com\r\n"
                                                      "Content-Length: 5\r\n"
                                                      "Connection: close\r\n\r\n"
                                                      "12345",
                                                      {}, options);
    EXPECT_TRUE(positive_response.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_EQ(response_body(positive_response), "positive");

    const std::string unlimited_response = run_request(store,
                                                       "POST /unlimited HTTP/1.1\r\n"
                                                       "Host: api.example.com\r\n"
                                                       "Content-Length: 5\r\n"
                                                       "Connection: close\r\n\r\n"
                                                       "12345",
                                                       {}, options);
    EXPECT_TRUE(unlimited_response.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_EQ(response_body(unlimited_response), "unlimited");
}

TEST(AccessRequestHandlerTest, DoesNotWriteAnErrorAfterResponseCommit) {
    const std::string response = run_committed_response();

    EXPECT_TRUE(response.starts_with("HTTP/1.1 204 No Content\r\n"));
    EXPECT_EQ(std::count(response.begin(), response.end(), '{'), 0);
    EXPECT_EQ(response.find("ENTRY_ERROR"), std::string::npos);
    EXPECT_EQ(response.find("HTTP/1.1", std::string_view("HTTP/1.1").size()), std::string::npos);
}

TEST(AccessRequestHandlerTest, RendersIoErrorAsUnknownErrorBeforeResponseCommit) {
    RouteConfigStore store;
    publish(store, project({}, {proxy_route("/failure")}));

    const std::string response = run_request(store,
                                             "GET /failure HTTP/1.1\r\n"
                                             "Host: api.example.com\r\n"
                                             "Connection: close\r\n\r\n",
                                             {}, {}, failing_proxy_adapter(fail_proxy_before_response));

    EXPECT_TRUE(response.starts_with("HTTP/1.1 500 Internal Server Error\r\n"));
    EXPECT_NE(response.find("Strict-Transport-Security: max-age=31536000\r\n"), std::string::npos);
    EXPECT_NE(response.find("Content-Type: application/json; charset=utf-8\r\n"), std::string::npos);
    EXPECT_EQ(response_body(response), R"({"name":"ACCESS_UNKNOWN_ERROR","message":"unknown error","meta":null})");
    EXPECT_EQ(response.find("HTTP/1.1", std::string_view("HTTP/1.1").size()), std::string::npos);
}

TEST(AccessRequestHandlerTest, DoesNotRenderIoErrorAfterResponseCommit) {
    RouteConfigStore store;
    publish(store, project({}, {proxy_route("/committed-failure")}));

    const std::string response = run_request(store,
                                             "GET /committed-failure HTTP/1.1\r\n"
                                             "Host: api.example.com\r\n"
                                             "Connection: close\r\n\r\n",
                                             {}, {}, failing_proxy_adapter(fail_proxy_after_response_header));

    EXPECT_TRUE(response.starts_with("HTTP/1.1 204 No Content\r\n"));
    EXPECT_EQ(response.find("ACCESS_UNKNOWN_ERROR"), std::string::npos);
    EXPECT_EQ(response.find("HTTP/1.1", std::string_view("HTTP/1.1").size()), std::string::npos);
}

TEST(AccessRequestHandlerTest, PassesPinnedProxyRouteAndExecutionInputToAdapter) {
    AccessScriptRuntime scripts;
    RouteConfig route = proxy_route("/v1/:id");
    route.cluster = "stable";
    route.timeout_millis = 123;
    route.max_client_body_size = 10;
    route.max_proxy_body_size = -1;
    route.websocket_timeout_millis = 500;
    route.flush = true;
    route.rewrite = "/items/${$path.id} /?#";
    route.proxy_headers = {
            StringConfigEntry{.name = "X-Item", .value = "${$path.id}"},
            StringConfigEntry{.name = "X-Empty", .value = "${null}"},
            StringConfigEntry{.name = "Host", .value = "internal.example:8080"},
            StringConfigEntry{.name = "Connection", .value = "keep-alive"},
            StringConfigEntry{.name = "Content-Length", .value = "999"},
            StringConfigEntry{.name = "X-Override", .value = "configured"},
            StringConfigEntry{.name = "X-Ploto-Source-App", .value = "spoofed"},
    };
    route.context = {
            StringConfigEntry{.name = "cluster", .value = "${$path.id}"},
            StringConfigEntry{.name = "remove-me", .value = "${null}"},
    };

    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(route)}));

    CapturedProxyRequest capture;
    const std::string response = run_request(store,
                                             "POST /v1/42?raw=%2F HTTP/1.1\r\n"
                                             "Host: api.example.com\r\n"
                                             "Content-Length: 4\r\n"
                                             "Connection: close\r\n"
                                             "X-Override: incoming\r\n"
                                             "x-empty: incoming\r\n"
                                             "X-Incoming: one\r\n"
                                             "X-Incoming: two\r\n"
                                             "X-Ploto-Source-App: incoming\r\n\r\n"
                                             "body",
                                             script_adapter(), {}, proxy_adapter(capture));

    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_NE(response.find("Strict-Transport-Security: max-age=31536000\r\n"), std::string::npos);
    EXPECT_EQ(response_body(response), "proxied");
    EXPECT_EQ(capture.service, "orders");
    ASSERT_TRUE(capture.cluster);
    EXPECT_EQ(*capture.cluster, "stable");
    EXPECT_EQ(capture.call_source, "orders.unifiedAccess");
    EXPECT_TRUE(capture.trace_cluster.empty());
    EXPECT_TRUE(capture.origin_host.empty());
    EXPECT_EQ(capture.method, fiber::http::HttpMethod::Post);
    EXPECT_EQ(capture.received_body, "body");
    EXPECT_EQ(capture.max_request_body_size, 10U);
    EXPECT_EQ(capture.timeout_millis, 123);
    ASSERT_TRUE(capture.max_response_body_size);
    EXPECT_EQ(*capture.max_response_body_size, -1);
    ASSERT_TRUE(capture.websocket_timeout_millis);
    EXPECT_EQ(*capture.websocket_timeout_millis, 500);
    EXPECT_EQ(capture.proxy_header_count, 7U);
    EXPECT_EQ(capture.context_count, 2U);
    EXPECT_TRUE(capture.rewrite_configured);
    EXPECT_TRUE(capture.flush);
    EXPECT_TRUE(capture.template_evaluator_configured);
}

TEST(AccessRequestHandlerTest, PinsRouteSnapshotAcrossSuspendedProxyExecutionDuringUpdate) {
    fiber::event::EventLoopGroup group(1);
    RouteConfig initial = proxy_route("/pinned", "orders/gray");
    initial.timeout_millis = 111;
    RouteConfigStore store(group);
    publish(store, project({}, {std::move(initial)}));

    std::shared_ptr<const fiber::access_server::AccessRouteSnapshot> initial_snapshot = store.pin();
    SnapshotRotationProxyState state{
            .old_snapshot = initial_snapshot,
    };
    initial_snapshot.reset();

    auto release = state.release.acquire_publisher();
    ASSERT_TRUE(release);
    auto suspended = state.suspended.get_future();
    group.start();

    std::string response;
    std::promise<void> done;
    auto completed = done.get_future();
    fiber::async::spawn(group.at(0), [&]() {
        return run_request_on_loop(&group.at(0), &store, {}, {}, snapshot_rotation_proxy_adapter(state),
                                   legacy_client_metadata_options(), /*connection_secure=*/false,
                                   "GET /pinned HTTP/1.1\r\n"
                                   "Host: api.example.com\r\n"
                                   "Connection: close\r\n\r\n",
                                   &response, &done);
    });

    const bool request_suspended = suspended.wait_for(2s) == std::future_status::ready;
    bool update_published = false;
    bool old_snapshot_alive_after_publish = false;
    if (request_suspended) {
        RouteConfig replacement = proxy_route("/pinned", "payments/canary");
        replacement.timeout_millis = 222;
        ProjectConfig next = project({}, {std::move(replacement)});
        next.version = 2;
        auto updated = store.apply("orders", next);
        update_published = updated && updated->status == ConfigUpdateStatus::Published;
        old_snapshot_alive_after_publish = !state.old_snapshot.expired();
        release->publish(true);
    }
    const bool request_completed = completed.wait_for(2s) == std::future_status::ready;
    group.stop();
    group.join();

    EXPECT_TRUE(request_suspended);
    EXPECT_TRUE(request_completed);
    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_EQ(response_body(response), "proxied");
    EXPECT_TRUE(update_published);
    EXPECT_TRUE(old_snapshot_alive_after_publish);
    EXPECT_TRUE(state.old_snapshot_alive_after_resume);
    EXPECT_EQ(state.service_before_suspend, "orders");
    EXPECT_EQ(state.service_after_resume, "orders");
    EXPECT_EQ(state.call_source_before_suspend, "orders.unifiedAccess");
    EXPECT_EQ(state.call_source_after_resume, "orders.unifiedAccess");
    EXPECT_EQ(state.timeout_before_suspend, 111);
    EXPECT_EQ(state.timeout_after_resume, 111);
    EXPECT_TRUE(state.old_snapshot.expired());

    CapturedProxyRequest current;
    const std::string current_response = run_request(store,
                                                     "GET /pinned HTTP/1.1\r\n"
                                                     "Host: api.example.com\r\n"
                                                     "Connection: close\r\n\r\n",
                                                     {}, {}, proxy_adapter(current));
    EXPECT_TRUE(current_response.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_EQ(current.service, "payments");
    ASSERT_TRUE(current.cluster);
    EXPECT_EQ(*current.cluster, "canary");
    EXPECT_EQ(current.timeout_millis, 222);
}

// Java parity: RouteExecutionBuilder.buildContextMap renames a declared "cluster" context key
// to HI-TRACE-CLUSTER at route-build time, and no Java reader exposes $context.cluster — only
// $context.hi_trace_cluster resolves, via the trace-context slot the entry-time put binds.
TEST(AccessRequestHandlerTest, PassesJavaTestHostClusterAndOriginHostToProxyExecutor) {
    AccessScriptRuntime scripts;
    RouteConfig route = proxy_route("/cluster");
    route.proxy_headers = {
            StringConfigEntry{.name = "X-Request-Cluster", .value = "${$context.hi_trace_cluster}"},
    };
    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(route)}));

    CapturedProxyRequest capture;
    AccessRequestHandlerOptions options;
    options.test_mode = true;
    const std::string response = run_request(store,
                                             "GET /cluster HTTP/1.1\r\n"
                                             "Host: api_gray.example.com\r\n"
                                             "Connection: close\r\n\r\n",
                                             scripts.request_adapter(), options, proxy_adapter(capture));

    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_EQ(capture.trace_cluster, "gray");
    EXPECT_EQ(capture.origin_host, "api_gray.example.com");
}

TEST(AccessRequestHandlerTest, UsesTestTraceHeaderWhenHostHasNoCluster) {
    RouteConfig route = proxy_route("/cluster");
    RouteConfigStore store;
    publish(store, project({}, {std::move(route)}));

    CapturedProxyRequest capture;
    AccessRequestHandlerOptions options;
    options.test_mode = true;
    const std::string response = run_request(store,
                                             "GET /cluster HTTP/1.1\r\n"
                                             "Host: api.example.com\r\n"
                                             "HI-TRACE-CLUSTER: canary\r\n"
                                             "Connection: close\r\n\r\n",
                                             {}, options, proxy_adapter(capture));

    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_EQ(capture.trace_cluster, "canary");
    EXPECT_TRUE(capture.origin_host.empty());
}

bool always_gray(void *, std::string_view, const fiber::access_server::ClientMetadata &) noexcept { return true; }

// Java UnifiedAccessModule parity: production installs InternalIpGrayInterceptor (order 10,
// before routing) instead of HeaderToCtxInterceptor. A match only writes
// HI-TRACE-CLUSTER=gray into the trace context — the single source of truth every later
// reader (cluster selection, access log, encoded tracestate) observes. Route context
// templates still apply after it (ProxyExecutorTest covers that step), so a declared
// cluster context overrides the gray value exactly as ProxyRouteExecution.exec does in Java.
TEST(AccessRequestHandlerTest, WritesGrayClusterToTraceContextInProduction) {
    RouteConfig route = proxy_route("/cluster", "orders/stable");
    RouteConfigStore store;
    publish(store, project({}, {std::move(route)}));

    CapturedProxyRequest capture;
    AccessRequestHandlerOptions options;
    options.gray_matcher = fiber::access_server::ProxyClusterMatcher{.matches = always_gray};
    const std::string response = run_request(store,
                                             "GET /cluster HTTP/1.1\r\n"
                                             "Host: api.example.com\r\n"
                                             "Connection: close\r\n\r\n",
                                             {}, options, proxy_adapter(capture));

    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_EQ(capture.trace_cluster, "gray");
}

// The two Java interceptors are mutually exclusive by environment: test mode runs
// HeaderToCtxInterceptor only, so the gray matcher must not even be consulted.
TEST(AccessRequestHandlerTest, SkipsGrayMatcherInTestMode) {
    RouteConfig route = proxy_route("/cluster", "orders/stable");
    RouteConfigStore store;
    publish(store, project({}, {std::move(route)}));

    CapturedProxyRequest capture;
    AccessRequestHandlerOptions options;
    options.test_mode = true;
    options.gray_matcher = fiber::access_server::ProxyClusterMatcher{.matches = always_gray};
    const std::string response = run_request(store,
                                             "GET /cluster HTTP/1.1\r\n"
                                             "Host: api.example.com\r\n"
                                             "Connection: close\r\n\r\n",
                                             {}, options, proxy_adapter(capture));

    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_TRUE(capture.trace_cluster.empty());
}

// Production mode never parses the "_cluster" host suffix: the underscore host matches the
// project literally, $header.host keeps the raw value, and no cluster or origin host is
// derived from it.
TEST(AccessRequestHandlerTest, KeepsRawUnderscoreHostOutsideTestMode) {
    AccessScriptRuntime scripts;
    RouteConfig route = response_route("/raw", "host=${$header.host}");
    ProjectConfig config;
    config.version = 1;
    config.hosts = std::vector<HostConfigEntry>{host("api_gray.example.com")};
    config.routes = {std::move(route)};
    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, std::move(config));

    const std::string response = run_request(store,
                                             "GET /raw HTTP/1.1\r\n"
                                             "Host: api_gray.example.com\r\n"
                                             "Connection: close\r\n\r\n",
                                             scripts.request_adapter());

    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_EQ(response_body(response), "host=api_gray.example.com");
}

// ---- JSON access log -------------------------------------------------------

using fiber::access_server::test::json_field;
using fiber::access_server::test::JsonAccessFields;
using fiber::access_server::test::parse_json_access_line;

// The one JSON access line of a run, decoded; the test fails on any other count
// or on a line that is not a JSON object.
JsonAccessFields only_line(const JsonRequestRun &run) {
    EXPECT_EQ(run.lines.size(), 1u);
    const std::optional<JsonAccessFields> fields =
            parse_json_access_line(run.lines.empty() ? std::string{} : run.lines.front());
    EXPECT_TRUE(fields.has_value()) << (run.lines.empty() ? std::string{} : run.lines.front());
    return fields.value_or(JsonAccessFields{});
}

// "@timestamp": 2025-10-09T16:53:20+08:00, the local offset the process runs with.
bool is_iso8601_second(std::string_view value) {
    const int offset = fiber::access_server::local_utc_offset_minutes();
    std::string expected_suffix(1, offset < 0 ? '-' : '+');
    const int magnitude = offset < 0 ? -offset : offset;
    for (const int part: {magnitude / 60 / 10, magnitude / 60 % 10, -1, magnitude % 60 / 10, magnitude % 60 % 10}) {
        if (part < 0) {
            expected_suffix.push_back(':');
        } else {
            expected_suffix.push_back(static_cast<char>('0' + part));
        }
    }
    if (value.size() != 25 || value[10] != 'T' || value[13] != ':' || value[16] != ':' || value[4] != '-' ||
        value[7] != '-') {
        return false;
    }
    if (value.substr(19) != expected_suffix) {
        return false;
    }
    for (const std::size_t index: {0u, 1u, 2u, 3u, 5u, 6u, 8u, 9u, 11u, 12u, 14u, 15u, 17u, 18u}) {
        if (value[index] < '0' || value[index] > '9') {
            return false;
        }
    }
    return true;
}

// "request_time": 0.003 — seconds with three decimals.
bool is_seconds_with_millis(std::string_view value) {
    if (value.size() < 5 || value[value.size() - 4] != '.') {
        return false;
    }
    for (const char character: value) {
        if (character != '.' && (character < '0' || character > '9')) {
            return false;
        }
    }
    return true;
}

// The JSON access log is one line per request with the keys of the nginx
// log_format. Request values are read as the client sent them; response values
// are read from what went out.
TEST(AccessRequestHandlerTest, WritesOneJsonAccessLinePerRequestWithTheNginxKeys) {
    RouteConfigStore store;
    publish(store, project({}, {response_route("/ready", "ready")}));

    const std::string request = "GET /ready?x=1&y=%2F HTTP/1.1\r\n"
                                "Host: api.example.com\r\n"
                                "Cookie: sid=\"q\"; theme=dark\r\n"
                                "Authorization: Basic YWxpY2U6c2VjcmV0\r\n"
                                "User-Agent: agent/1 \"quoted\"\r\n"
                                "Origin: https://origin.example\r\n"
                                "Upgrade: websocket\r\n"
                                "Referer: https://ref.example/page?r=\"1\"\r\n"
                                "X-Forwarded-For: 203.0.113.5\r\n"
                                "X-Forwarded-Proto: https\r\n"
                                "HI-SPAN-ID: access-span-1\r\n"
                                "traceparent: 00-11111111111111111111111111111111-2222222222222222-01\r\n"
                                "Connection: close\r\n\r\n";
    // The internet entry rewrites the forwarding headers for the upstream side; the
    // line keeps the client's own values.
    const JsonRequestRun run = run_json_request(store, request, {}, "internet");

    ASSERT_EQ(run.lines.size(), 1u) << run.lines.size();
    const JsonAccessFields fields = only_line(run);
    ASSERT_EQ(fields.size(), 48u);
    ASSERT_TRUE(run.response.starts_with("HTTP/1.1 200 OK\r\n")) << run.response;

    EXPECT_TRUE(is_iso8601_second(json_field(fields, "@timestamp"))) << json_field(fields, "@timestamp");
    EXPECT_EQ(json_field(fields, "server_addr"), "203.0.113.10");
    // server_name is the project that served the request.
    EXPECT_EQ(json_field(fields, "server_name"), "orders");
    EXPECT_EQ(json_field(fields, "server_port"), "80");
    EXPECT_EQ(json_field(fields, "server_protocol"), "HTTP/1.1");
    EXPECT_EQ(json_field(fields, "client_ip"), "198.51.100.9");
    // $remote_user: the Basic credential's user name.
    EXPECT_EQ(json_field(fields, "client_user"), "alice");
    EXPECT_EQ(json_field(fields, "status"), "200");
    EXPECT_EQ(json_field(fields, "request_method"), "GET");
    // The request head as received, in "Name: value" form: exactly what the client sent.
    EXPECT_EQ(json_field(fields, "request_length"), std::to_string(request.size()));
    EXPECT_TRUE(is_seconds_with_millis(json_field(fields, "request_time"))) << json_field(fields, "request_time");
    EXPECT_EQ(json_field(fields, "request_url"), "/ready?x=1&y=%2F");
    EXPECT_EQ(json_field(fields, "request_line"), "GET /ready?x=1&y=%2F HTTP/1.1");
    // Response body bytes. The response head is not measured, so send_client_size carries
    // the same number where nginx's $bytes_sent would include the head.
    EXPECT_EQ(json_field(fields, "send_client_body_size"), "5");
    EXPECT_EQ(json_field(fields, "send_client_size"), "5");

    // No PROXY protocol, cache, or document root in this gateway.
    EXPECT_EQ(json_field(fields, "proxy_protocol_addr"), "");
    EXPECT_EQ(json_field(fields, "upstream_cache_status"), "");
    EXPECT_EQ(json_field(fields, "realpath_root"), "");
    EXPECT_EQ(json_field(fields, "document_root"), "");
    // $proxy_add_x_forwarded_for: the client's header with the peer appended.
    EXPECT_EQ(json_field(fields, "proxy_add_x_forward"), "203.0.113.5, 198.51.100.9");

    // Header values verbatim, in the client's spelling.
    EXPECT_EQ(json_field(fields, "http_host"), "api.example.com");
    EXPECT_EQ(json_field(fields, "http_cookie"), "sid=\"q\"; theme=dark");
    EXPECT_EQ(json_field(fields, "http_user_agent"), "agent/1 \"quoted\"");
    EXPECT_EQ(json_field(fields, "http_origin"), "https://origin.example");
    EXPECT_EQ(json_field(fields, "http_upgrade"), "websocket");
    EXPECT_EQ(json_field(fields, "http_referer"), "https://ref.example/page?r=\"1\"");
    EXPECT_EQ(json_field(fields, "http_x_forward"), "203.0.113.5");
    // The entry synthesis replaced this header for the upstream request; the
    // line still reports that the client declared https.
    EXPECT_EQ(json_field(fields, "http_x_forwarded_proto"), "https");

    EXPECT_EQ(json_field(fields, "https"), "");
    EXPECT_EQ(json_field(fields, "http_scheme"), "http");
    EXPECT_EQ(json_field(fields, "ssl_protocol"), "");
    EXPECT_EQ(json_field(fields, "ssl_cipher"), "");
    EXPECT_EQ(json_field(fields, "gzip_ratio"), "");
    EXPECT_EQ(json_field(fields, "is_args"), "?");
    EXPECT_EQ(json_field(fields, "args"), "x=1&y=%2F");
    EXPECT_EQ(json_field(fields, "connection_requests"), "1");
    EXPECT_FALSE(json_field(fields, "connection_number").empty());
    EXPECT_EQ(json_field(fields, "connection_number").find_first_not_of("0123456789"), std::string::npos);

    // A RESPONSE route talks to no upstream.
    for (const std::string_view key:
         {"proxy_port", "proxy_host", "upstream_host", "upstream_status", "upstream_response_time",
          "upstream_header_time", "upstream_cookie_name", "upstream_response_length"}) {
        EXPECT_EQ(json_field(fields, key), "") << key;
    }

    // Trace ids follow the Java ledger: the inbound HI-SPAN-ID, and the traceparent
    // as the gateway uses it.
    EXPECT_EQ(json_field(fields, "hi_trace_id"), "access-span-1");
    EXPECT_EQ(json_field(fields, "trace_parent"), "00-11111111111111111111111111111111-2222222222222222-01");
    EXPECT_EQ(json_field(fields, "http_authorization"), "Basic YWxpY2U6c2VjcmV0");
}

TEST(AccessRequestHandlerTest, JsonAccessLogDescribesTheTlsListenerThatServedTheRequest) {
    RouteConfigStore store;
    publish(store, project({}, {response_route("/ready", "ready")}));

    const JsonRequestRun run =
            run_json_request(store, "GET /ready HTTP/1.1\r\nHost: api.example.com\r\nConnection: close\r\n\r\n", {},
                             "internet", /*connection_secure=*/true);

    const JsonAccessFields fields = only_line(run);
    ASSERT_EQ(fields.size(), 48u);
    EXPECT_EQ(json_field(fields, "server_addr"), "203.0.113.10");
    EXPECT_EQ(json_field(fields, "server_port"), "8443");
    EXPECT_EQ(json_field(fields, "https"), "on");
    EXPECT_EQ(json_field(fields, "http_scheme"), "https");
    EXPECT_EQ(json_field(fields, "ssl_protocol"), "TLSv1.3");
    EXPECT_EQ(json_field(fields, "ssl_cipher"), "TLS_AES_128_GCM_SHA256");
    // The client sent no forwarding header. The entry synthesis adds X-Forwarded-Proto
    // and X-Forwarded-For before routing; only the appended peer address shows up, in
    // $proxy_add_x_forwarded_for.
    EXPECT_EQ(json_field(fields, "http_x_forward"), "");
    EXPECT_EQ(json_field(fields, "http_x_forwarded_proto"), "");
    EXPECT_EQ(json_field(fields, "proxy_add_x_forward"), "198.51.100.9");
}

// Without the inbound HI-SPAN-ID and a CAT transaction there is no hi-trace-id,
// and the gateway mints the traceparent it sends upstream.
TEST(AccessRequestHandlerTest, JsonAccessLogMintsTheTraceparentAndLeavesHiTraceIdEmptyWithoutCat) {
    RouteConfigStore store;
    publish(store, project({}, {response_route("/ready", "ready")}));

    const JsonRequestRun run =
            run_json_request(store, "GET /ready HTTP/1.1\r\nHost: api.example.com\r\nConnection: close\r\n\r\n");

    const JsonAccessFields fields = only_line(run);
    ASSERT_EQ(fields.size(), 48u);
    EXPECT_EQ(json_field(fields, "hi_trace_id"), "");
    // "00-" trace-id "-" parent-id "-01": the generated W3C form.
    const std::string trace_parent = json_field(fields, "trace_parent");
    ASSERT_EQ(trace_parent.size(), 55u) << trace_parent;
    EXPECT_EQ(trace_parent.substr(0, 3), "00-");
    EXPECT_EQ(trace_parent.substr(35, 1), "-");
    EXPECT_EQ(trace_parent.substr(52), "-01");
    EXPECT_EQ(trace_parent.substr(3, 32).find_first_not_of("0123456789abcdef"), std::string::npos);
    EXPECT_EQ(trace_parent.substr(36, 16).find_first_not_of("0123456789abcdef"), std::string::npos);
    // Not all zero: a minted id, not the invalid traceparent.
    EXPECT_NE(trace_parent.substr(3, 32), std::string(32, '0'));
}

// The response byte counts are the body on the wire, for script responses and for compressed
// (chunked) responses as well; the response head is not measured, so send_client_size equals
// send_client_body_size.
TEST(AccessRequestHandlerTest, JsonAccessLogCountsTheResponseBodyOfScriptAndCompressedResponses) {
    AccessScriptRuntime scripts;
    RouteConfig json_route = script_route("/api", "resp.sendJson(200, {ok: true, name: 'x'});");
    const std::string large_body(16 * 1024, 's');
    RouteConfig gzip_route =
            script_route("/gz", "resp.setHeader('Content-Type', 'text/plain'); resp.send(200, '" + large_body + "');");
    RouteConfigStore store(scripts.compiler_adapter());
    publish(store, project({}, {std::move(json_route), std::move(gzip_route)}));

    const JsonRequestRun script =
            run_json_request(store, "GET /api HTTP/1.1\r\nHost: api.example.com\r\nConnection: close\r\n\r\n",
                             scripts.request_adapter());
    const JsonAccessFields script_fields = only_line(script);
    ASSERT_EQ(script_fields.size(), 48u);
    const std::string script_body(response_body(script.response));
    EXPECT_EQ(json_field(script_fields, "status"), "200");
    EXPECT_EQ(json_field(script_fields, "send_client_body_size"), std::to_string(script_body.size()));
    EXPECT_EQ(json_field(script_fields, "send_client_size"), std::to_string(script_body.size()));
    // Not compressed, so no ratio.
    EXPECT_EQ(json_field(script_fields, "gzip_ratio"), "");

    const JsonRequestRun gz = run_json_request(store,
                                               "GET /gz HTTP/1.1\r\nHost: api.example.com\r\nAccept-Encoding: gzip\r\n"
                                               "Connection: close\r\n\r\n",
                                               scripts.request_adapter());
    ASSERT_NE(gz.response.find("Content-Encoding: gzip\r\n"), std::string::npos) << gz.response;
    const auto compressed = decode_chunked_body(gz.response);
    ASSERT_TRUE(compressed.has_value());
    const JsonAccessFields gz_fields = only_line(gz);
    ASSERT_EQ(gz_fields.size(), 48u);
    // The body on the wire is the compressed stream; its framing is not counted.
    EXPECT_EQ(json_field(gz_fields, "send_client_body_size"), std::to_string(compressed->size()));
    EXPECT_EQ(json_field(gz_fields, "send_client_size"), std::to_string(compressed->size()));
    // $gzip_ratio: original size over compressed size.
    const std::string ratio_text = json_field(gz_fields, "gzip_ratio");
    const double ratio = std::stod(ratio_text);
    EXPECT_NEAR(ratio, static_cast<double>(large_body.size()) / static_cast<double>(compressed->size()), 0.006);
    EXPECT_GT(ratio, 1.0);
}

TEST(AccessRequestHandlerTest, JsonAccessLogCountsTheRequestBodyAndReportsUnmatchedRequests) {
    RouteConfigStore store;
    publish(store, project({}, {response_route("/ready", "ready")}));

    // A RESPONSE route discards the request body; the bytes the client sent are still
    // part of the request length.
    const std::string post = "POST /ready HTTP/1.1\r\nHost: api.example.com\r\nContent-Length: 12\r\n"
                             "Connection: close\r\n\r\nname=value&x";
    const JsonRequestRun uploaded = run_json_request(store, post);
    const JsonAccessFields uploaded_fields = only_line(uploaded);
    ASSERT_EQ(uploaded_fields.size(), 48u);
    ASSERT_TRUE(uploaded.response.starts_with("HTTP/1.1 200 OK\r\n")) << uploaded.response;
    EXPECT_EQ(json_field(uploaded_fields, "request_method"), "POST");
    EXPECT_EQ(json_field(uploaded_fields, "request_url"), "/ready");
    EXPECT_EQ(json_field(uploaded_fields, "is_args"), "");
    EXPECT_EQ(json_field(uploaded_fields, "request_length"), std::to_string(post.size()));

    // No project owns this Host: the error response is logged like any other, with
    // nothing to name.
    const JsonRequestRun unknown =
            run_json_request(store, "GET / HTTP/1.1\r\nHost: other.example\r\nConnection: close\r\n\r\n");
    ASSERT_TRUE(unknown.response.starts_with("HTTP/1.1 404 ")) << unknown.response;
    const JsonAccessFields unknown_fields = only_line(unknown);
    ASSERT_EQ(unknown_fields.size(), 48u);
    EXPECT_EQ(json_field(unknown_fields, "status"), "404");
    EXPECT_EQ(json_field(unknown_fields, "server_name"), "");
    EXPECT_EQ(json_field(unknown_fields, "http_host"), "other.example");
}

// With only the Java ledger configured, no request does any work for the JSON line.
TEST(AccessRequestHandlerTest, JsonAccessLogStaysSilentWithoutTheJsonLedger) {
    RouteConfigStore store;
    publish(store, project({}, {response_route("/ready", "ready")}));

    std::vector<std::string> lines;
    const auto sink = +[](void *context, std::string_view line) noexcept {
        static_cast<std::vector<std::string> *>(context)->emplace_back(line);
    };
    set_access_json_log_sink(sink, &lines);
    install_access_log_channel("access-server-test-entry");
    const std::string response =
            run_request(store, "GET /ready HTTP/1.1\r\nHost: api.example.com\r\nConnection: close\r\n\r\n");
    uninstall_access_log_channel();
    set_access_json_log_sink(nullptr, nullptr);

    ASSERT_TRUE(response.starts_with("HTTP/1.1 200 OK\r\n")) << response;
    EXPECT_TRUE(lines.empty());
}

} // namespace
