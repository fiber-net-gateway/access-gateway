#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fiber/async/Spawn.h>
#include <fiber/cat/CatClient.h>
#include <fiber/cat/CatClientConfig.h>
#include <fiber/common/IoError.h>
#include <fiber/common/util/Crc32.h>
#include <fiber/event/EventLoopGroup.h>
#include <fiber/http/Http1Connection.h>
#include <fiber/http/HttpExchange.h>
#include <fiber/net/TcpListener.h>
#include <fiber/net/TcpStream.h>
#include <fiber/tls/TlsInfo.h>
#include <sys/socket.h>
#include "HttpTransportStub.h"
#include "config/AccessConfig.h"
#include "config/AccessConfigLimits.h"
#include "execution/AccessRequestHandler.h"
#include "execution/PrefetchedRequestBody.h"
#include "observability/AccessRequestTelemetry.h"
#include "routing/AccessScriptCompiler.h"
#include "routing/EdgeFunctionLibrary.h"
#include "routing/EdgeFunctionsSnapshot.h"
#include "runtime/AccessScriptRuntime.h"
#include "runtime/RouteConfigStore.h"

namespace {

using namespace std::chrono_literals;

using fiber::access_server::AccessRequestHandler;
using fiber::access_server::AccessRequestHandlerOptions;
using fiber::access_server::BodyType;
using fiber::access_server::ClientMetadataMode;
using fiber::access_server::ClientMetadataResolver;
using fiber::access_server::ClientMetadataResolverOptions;
using fiber::access_server::EdgeFunctionIndexEntry;
using fiber::access_server::EdgeFunctionLibrary;
using fiber::access_server::EdgeFunctionProgram;
using fiber::access_server::EdgeFunctionProjectsSelector;
using fiber::access_server::EdgeFunctionsState;
using fiber::access_server::HostConfigEntry;
using fiber::access_server::HostStrategyConfig;
using fiber::access_server::ProjectConfig;
using fiber::access_server::RouteBodyConfig;
using fiber::access_server::RouteConfig;
using fiber::access_server::RouteConfigStore;
using fiber::access_server::RouteType;

// ---- request rig (same shape as AccessRequestHandlerTest) ----

class RecordingTransport final : public fiber::test::HttpTransportStub {
public:
    // secure=true answers the TLS queries Http1Connection copies into the exchange's
    // connection info, which models a TLS listener without a handshake.
    RecordingTransport(fiber::event::EventLoop &loop, std::string input, std::string &output,
                       fiber::net::SocketAddress remote_addr = {}, bool secure = false) :
        loop_(loop), input_(std::move(input)), output_(output), remote_addr_(std::move(remote_addr)), secure_(secure) {}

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
    [[nodiscard]] std::optional<fiber::tls::TlsInfoView> tls_info() const noexcept override {
        if (!secure_) {
            return std::nullopt;
        }
        return fiber::tls::TlsInfoView{
                .version = fiber::tls::TlsProtocolVersion::Tls13,
                .cipher = fiber::tls::TlsCipherSuiteId::TlsAes128GcmSha256,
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
                                               std::string request, std::string *output, std::promise<void> *done,
                                               fiber::net::SocketAddress remote_addr = {},
                                               AccessRequestHandlerOptions handler_options = {},
                                               fiber::access_server::AccessProxyAdapter proxy_adapter = {},
                                               fiber::access_server::AccessRequestScriptAdapter script_adapter = {},
                                               bool connection_secure = false) {
    auto transport = std::make_unique<RecordingTransport>(*loop, std::move(request), *output, std::move(remote_addr),
                                                          connection_secure);
    fiber::access_server::AccessRequestHandler access_handler(store->snapshot_provider(), script_adapter,
                                                              handler_options, proxy_adapter);
    ClientMetadataResolver client_metadata_resolver(ClientMetadataResolverOptions{
            .mode = ClientMetadataMode::LegacyHeaders,
    });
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

std::string run_request(const RouteConfigStore &store, std::string request, fiber::net::SocketAddress remote_addr = {},
                        AccessRequestHandlerOptions handler_options = {},
                        fiber::access_server::AccessProxyAdapter proxy_adapter = {},
                        fiber::access_server::AccessRequestScriptAdapter script_adapter = {},
                        bool connection_secure = false) {
    fiber::event::EventLoopGroup group(1);
    group.start();

    std::string output;
    std::promise<void> done;
    auto completed = done.get_future();
    fiber::async::spawn(group.at(0), [&]() {
        return run_request_on_loop(&group.at(0), &store, std::move(request), &output, &done, std::move(remote_addr),
                                   handler_options, proxy_adapter, script_adapter, connection_secure);
    });

    EXPECT_EQ(completed.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
    return output;
}

// ---- project + edge-function state builders ----

void publish_response_route(RouteConfigStore &store) {
    ProjectConfig config;
    config.version = 1;
    config.hosts = std::vector<HostConfigEntry>{HostConfigEntry{
            .pattern = "api.example.com",
            .strategy = HostStrategyConfig{},
    }};
    RouteConfig route;
    route.path = "/anything";
    route.type = RouteType::Response;
    route.status = 200;
    route.body = RouteBodyConfig{
            .type = BodyType::Template,
            .content = "route-body",
    };
    config.routes = std::vector<std::optional<RouteConfig>>{std::move(route)};
    auto published = store.apply("orders", config);
    EXPECT_TRUE(published) << (published ? "" : published.error().message);
}

// How a test function is mounted; add_function copies it onto the index entry.
struct TestMount {
    EdgeFunctionProjectsSelector projects;
    std::int32_t priority = 0;
    std::int32_t ratio = fiber::access_server::kEdgeFunctionFullRatio;
    std::string replaces;
};

void apply_mount(EdgeFunctionIndexEntry &entry, TestMount mount) {
    entry.projects = std::move(mount.projects);
    entry.priority = mount.priority;
    entry.ratio = mount.ratio;
    entry.replaces = std::move(mount.replaces);
}

TestMount mounted_everywhere(std::int32_t priority) {
    return TestMount{
            .projects = EdgeFunctionProjectsSelector{.include = {"*"}},
            .priority = priority,
    };
}

TestMount mounted_everywhere(std::int32_t priority, std::int32_t ratio) {
    return TestMount{
            .projects = EdgeFunctionProjectsSelector{.include = {"*"}},
            .priority = priority,
            .ratio = ratio,
    };
}

TestMount canary_of(std::string target, std::int32_t priority, std::int32_t ratio) {
    return TestMount{
            .projects = EdgeFunctionProjectsSelector{.include = {"*"}},
            .priority = priority,
            .ratio = ratio,
            .replaces = std::move(target),
    };
}

// Same sticky-sampling bucket as the executor: crc32 over the raw client IP
// bytes % 10000. Deterministic, so fixture addresses with known buckets can
// be brute-forced at test time instead of hard-coded.
std::uint32_t sampling_bucket(const fiber::net::IpAddress &peer) {
    return fiber::util::Crc32::compute(std::span<const std::uint8_t>{peer.data(), peer.byte_size()}) %
           fiber::access_server::kEdgeFunctionFullRatio;
}

fiber::net::SocketAddress address_with_bucket(std::uint32_t wanted) {
    for (int a = 0; a < 256; ++a) {
        for (int b = 0; b < 256; ++b) {
            fiber::net::IpAddress ip;
            if (!fiber::net::IpAddress::parse("198.51." + std::to_string(a) + "." + std::to_string(b), ip)) {
                continue;
            }
            if (sampling_bucket(ip) == wanted) {
                return fiber::net::SocketAddress(ip, 52341);
            }
        }
    }
    return {};
}

TestMount mounted_on(std::string project_glob, std::int32_t priority) {
    return TestMount{
            .projects = EdgeFunctionProjectsSelector{.include = {std::move(project_glob)}},
            .priority = priority,
    };
}

void add_function(EdgeFunctionsState &state, EdgeFunctionLibrary &library, std::string name, std::string_view source,
                  TestMount mount) {
    auto compiled = library.compile(source);
    ASSERT_TRUE(compiled.has_value()) << (compiled ? "" : compiled.error().message);
    if (!compiled) {
        return;
    }
    state.total_script_bytes += source.size();
    state.programs.push_back(std::make_shared<EdgeFunctionProgram>(std::move(*compiled)));
    EdgeFunctionIndexEntry entry;
    entry.name = std::move(name);
    apply_mount(entry, std::move(mount));
    state.index.functions.push_back(std::move(entry));
}

std::string request() {
    return "GET /anything HTTP/1.1\r\n"
           "Host: api.example.com\r\n"
           "Connection: close\r\n"
           "\r\n";
}

std::string_view response_body(std::string_view response) {
    const std::size_t separator = response.find("\r\n\r\n");
    if (separator == std::string_view::npos) {
        return {};
    }
    return response.substr(separator + 4);
}

// ---- end-to-end: handler hook → mount table → executor ----

TEST(EdgeFunctionExecutor, ShortCircuitBeatsLaterFunctionsAndRouting) {
    RouteConfigStore store;
    publish_response_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "later", R"(resp.send(200, "later-function");)", {mounted_everywhere(2)});
    add_function(state, library, "blocker", R"(resp.send(403, "blocked-by-blocker");)", {mounted_everywhere(1)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    const std::string response = run_request(store, request());
    EXPECT_NE(response.find(" 403 "), std::string::npos) << response;
    EXPECT_NE(response_body(response).find("blocked-by-blocker"), std::string::npos) << response;
}

TEST(EdgeFunctionExecutor, RatioSamplingExecutesOnlySampledPeers) {
    // ratio 1: only peers whose sticky bucket is exactly 0 run the function;
    // everyone else flows straight to the route.
    RouteConfigStore store;
    publish_response_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "canary", R"(resp.send(403, "canary-blocked");)", {mounted_everywhere(0, 1)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    const std::string sampled = run_request(store, request(), address_with_bucket(0));
    EXPECT_NE(sampled.find(" 403 "), std::string::npos) << sampled;
    EXPECT_NE(response_body(sampled).find("canary-blocked"), std::string::npos) << sampled;

    const std::string skipped = run_request(store, request(), address_with_bucket(9999));
    EXPECT_NE(skipped.find(" 200 "), std::string::npos) << skipped;
    EXPECT_NE(response_body(skipped).find("route-body"), std::string::npos) << skipped;
}

TEST(EdgeFunctionExecutor, RatioZeroMountStaysDisabledButChainContinues) {
    // ratio 0 is mounted-but-disabled: the function never executes for any
    // peer, and the chain moves on to the next mounted function.
    RouteConfigStore store;
    publish_response_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "off", R"(resp.send(200, "never-off");)", {mounted_everywhere(1, 0)});
    add_function(state, library, "responder", R"(resp.send(403, "after-disabled");)", {mounted_everywhere(2)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    const std::string response = run_request(store, request(), address_with_bucket(0));
    EXPECT_NE(response.find(" 403 "), std::string::npos) << response;
    EXPECT_NE(response_body(response).find("after-disabled"), std::string::npos) << response;
    EXPECT_EQ(response.find("never-off"), std::string::npos) << response;
}

TEST(EdgeFunctionExecutor, SamplingFollowsTheResolvedClientAddress) {
    // Behind a proxy the socket peer is an intermediary shared by many clients,
    // so the draw must follow the resolved client address. The rig resolves
    // X-Real-Ip (legacy headers); without one the peer stands in, which is what
    // RatioSamplingExecutesOnlySampledPeers covers.
    RouteConfigStore store;
    publish_response_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "canary", R"(resp.send(403, "canary-blocked");)", {mounted_everywhere(0, 1)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    const fiber::net::SocketAddress hit = address_with_bucket(0);
    const fiber::net::SocketAddress miss = address_with_bucket(9999);
    const auto from_client = [](const fiber::net::SocketAddress &client) {
        return "GET /anything HTTP/1.1\r\n"
               "Host: api.example.com\r\n"
               "X-Real-Ip: " +
               client.ip().to_string() +
               "\r\n"
               "Connection: close\r\n"
               "\r\n";
    };

    const std::string sampled = run_request(store, from_client(hit), miss);
    EXPECT_NE(response_body(sampled).find("canary-blocked"), std::string::npos) << sampled;

    const std::string skipped = run_request(store, from_client(miss), hit);
    EXPECT_NE(response_body(skipped).find("route-body"), std::string::npos) << skipped;
}

TEST(EdgeFunctionExecutor, ReplacesRunsExactlyOneVersionPerClient) {
    // Each version answers, so whichever the chain reaches first would win if
    // the other's window leaked. Running both priority orders proves the
    // windows exclude each other in both directions.
    for (const auto &[stable_priority, canary_priority]: {std::pair{1, 2}, std::pair{2, 1}}) {
        RouteConfigStore store;
        publish_response_route(store);
        EdgeFunctionLibrary library;
        EdgeFunctionsState state;
        add_function(state, library, "auth-v1", R"(resp.send(200, "stable-version");)",
                     {mounted_everywhere(stable_priority)});
        add_function(state, library, "auth-v2", R"(resp.send(200, "canary-version");)",
                     {canary_of("auth-v1", canary_priority, 300)});
        store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

        for (const std::uint32_t bucket: {0U, 299U}) {
            const std::string response = run_request(store, request(), address_with_bucket(bucket));
            EXPECT_NE(response_body(response).find("canary-version"), std::string::npos)
                    << "bucket " << bucket << ": " << response;
        }
        for (const std::uint32_t bucket: {300U, 9999U}) {
            const std::string response = run_request(store, request(), address_with_bucket(bucket));
            EXPECT_NE(response_body(response).find("stable-version"), std::string::npos)
                    << "bucket " << bucket << ": " << response;
        }
    }
}

TEST(EdgeFunctionExecutor, FullRatioCanaryTakesEveryClient) {
    RouteConfigStore store;
    publish_response_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "auth-v1", R"(resp.send(200, "stable-version");)", {mounted_everywhere(1)});
    add_function(state, library, "auth-v2", R"(resp.send(200, "canary-version");)", {canary_of("auth-v1", 2, 10000)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    const std::string response = run_request(store, request(), address_with_bucket(9999));
    EXPECT_NE(response_body(response).find("canary-version"), std::string::npos) << response;
}

TEST(EdgeFunctionExecutor, CanaryMissRunsNothingWhereTheTargetIsNotMounted) {
    RouteConfigStore store;
    publish_response_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "auth-v1", R"(resp.send(200, "stable-version");)", {mounted_on("not-orders", 0)});
    add_function(state, library, "auth-v2", R"(resp.send(200, "canary-version");)", {canary_of("auth-v1", 0, 300)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    const std::string canary = run_request(store, request(), address_with_bucket(0));
    EXPECT_NE(response_body(canary).find("canary-version"), std::string::npos) << canary;

    const std::string miss = run_request(store, request(), address_with_bucket(9999));
    EXPECT_NE(response_body(miss).find("route-body"), std::string::npos) << miss;
}

TEST(EdgeFunctionExecutor, ExceptionFailsOpenToRouting) {
    RouteConfigStore store;
    publish_response_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    // ctx.report with a non-string argument raises inside the VM.
    add_function(state, library, "broken", R"(ctx.report(1, "x"); true)", {mounted_everywhere(0)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    const std::string response = run_request(store, request());
    EXPECT_NE(response.find(" 200 "), std::string::npos) << response;
    EXPECT_NE(response_body(response).find("route-body"), std::string::npos) << response;
}

TEST(EdgeFunctionExecutor, ExceptionContinuesChainToNextFunction) {
    RouteConfigStore store;
    publish_response_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "broken", R"(ctx.report(1, "x"); true)", {mounted_everywhere(1)});
    add_function(state, library, "responder", R"(resp.send(403, "second-function");)", {mounted_everywhere(2)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    const std::string response = run_request(store, request());
    EXPECT_NE(response.find(" 403 "), std::string::npos) << response;
    EXPECT_NE(response_body(response).find("second-function"), std::string::npos) << response;
}

TEST(EdgeFunctionExecutor, FailCloseRejectsWhenFunctionErrorsBeforeResponse) {
    // Strict posture (ACCESS_SERVER_EDGE_FUNCTION_FAIL_CLOSE=true): the first
    // function error rejects with 503 instead of failing open into routing.
    AccessRequestHandlerOptions options;
    options.edge_function_fail_close = true;

    RouteConfigStore store;
    publish_response_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "broken", R"(ctx.report(1, "x"); true)", {mounted_everywhere(1)});
    add_function(state, library, "responder", R"(resp.send(403, "second-function");)", {mounted_everywhere(2)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    const std::string response = run_request(store, request(), {}, options);
    EXPECT_NE(response.find(" 503 "), std::string::npos) << response;
    EXPECT_NE(response.find("EDGE_FUNCTION_FAIL_CLOSE"), std::string::npos) << response;
    // The chain stopped at the error: the later function never ran.
    EXPECT_EQ(response.find("second-function"), std::string::npos) << response;
    EXPECT_EQ(response_body(response).find("route-body"), std::string::npos) << response;
}

TEST(EdgeFunctionExecutor, FailCloseKeepsCommittedResponseAndDefaultStaysFailOpen) {
    RouteConfigStore store;
    publish_response_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    // resp.send commits the response; the exception afterwards cannot un-send
    // it, so even strict mode keeps the 403 the function already produced.
    add_function(state, library, "sent-then-broken", R"(resp.send(403, "already-sent"); ctx.report(1, "x"))",
                 {mounted_everywhere(1)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    AccessRequestHandlerOptions strict;
    strict.edge_function_fail_close = true;
    const std::string committed = run_request(store, request(), {}, strict);
    EXPECT_NE(committed.find(" 403 "), std::string::npos) << committed;
    EXPECT_NE(response_body(committed).find("already-sent"), std::string::npos) << committed;

    // Default (flag off) keeps the documented fail-open behavior.
    const std::string fail_open = run_request(store, request());
    EXPECT_NE(fail_open.find(" 403 "), std::string::npos) << fail_open;
    EXPECT_NE(response_body(fail_open).find("already-sent"), std::string::npos) << fail_open;
}

TEST(EdgeFunctionExecutor, ValueWithoutResponseContinues) {
    RouteConfigStore store;
    publish_response_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "observer", R"(return true;)", {mounted_everywhere(0)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    const std::string response = run_request(store, request());
    EXPECT_NE(response.find(" 200 "), std::string::npos) << response;
    EXPECT_NE(response_body(response).find("route-body"), std::string::npos) << response;
}

TEST(EdgeFunctionExecutor, UnmountedProjectBypassesFunctions) {
    RouteConfigStore store;
    publish_response_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "other", R"(resp.send(403, "never");)", {mounted_on("not-orders", 0)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    const std::string response = run_request(store, request());
    EXPECT_NE(response.find(" 200 "), std::string::npos) << response;
    EXPECT_NE(response_body(response).find("route-body"), std::string::npos) << response;
}

TEST(EdgeFunctionExecutor, EmptyIndexUnmountsAfterSet) {
    RouteConfigStore store;
    publish_response_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "blocker", R"(resp.send(403, "blocked");)", {mounted_everywhere(0)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));
    EXPECT_NE(run_request(store, request()).find(" 403 "), std::string::npos);

    store.set_edge_functions(std::make_shared<EdgeFunctionsState>());
    const std::string response = run_request(store, request());
    EXPECT_NE(response.find(" 200 "), std::string::npos) << response;
    EXPECT_NE(response_body(response).find("route-body"), std::string::npos) << response;
}

TEST(EdgeFunctionExecutor, FunctionSeesProjectAndHostContext) {
    RouteConfigStore store;
    publish_response_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    // Responds only when the mounted project and the request host match the
    // executor-provided context; otherwise the request flows to the route.
    add_function(state, library, "guard",
                 R"(if ($ctx.project == "orders" && $ctx.host == "api.example.com") {
    resp.send(403, "ctx-match");
}
return true;)",
                 {mounted_everywhere(0)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    const std::string response = run_request(store, request());
    EXPECT_NE(response.find(" 403 "), std::string::npos) << response;
    EXPECT_NE(response_body(response).find("ctx-match"), std::string::npos) << response;
}

TEST(EdgeFunctionExecutor, FunctionReadsHeaderAndQueryConstants) {
    RouteConfigStore store;
    publish_response_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    // $header/$query/$cookie constants resolve dynamically against the request
    // (RouteScriptExtension). Constant keys use the normalized spelling (lowercase,
    // '_' for '-'): $header.x_edge_token matches the x-edge-token request header.
    add_function(state, library, "guard",
                 R"(if ($header.x_edge_token == "s3cret" && $query.mode == "debug") {
    resp.send(403, "header-query-match");
}
return true;)",
                 {mounted_everywhere(0)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    const std::string blocked = "GET /anything?mode=debug HTTP/1.1\r\n"
                                "Host: api.example.com\r\n"
                                "x-edge-token: s3cret\r\n"
                                "Connection: close\r\n"
                                "\r\n";
    const std::string blocked_response = run_request(store, blocked);
    EXPECT_NE(blocked_response.find(" 403 "), std::string::npos) << blocked_response;
    EXPECT_NE(response_body(blocked_response).find("header-query-match"), std::string::npos) << blocked_response;

    // Without the header the function must not fire and the route answers.
    const std::string allowed = "GET /anything?mode=debug HTTP/1.1\r\n"
                                "Host: api.example.com\r\n"
                                "Connection: close\r\n"
                                "\r\n";
    const std::string allowed_response = run_request(store, allowed);
    EXPECT_NE(allowed_response.find(" 200 "), std::string::npos) << allowed_response;
    EXPECT_NE(response_body(allowed_response).find("route-body"), std::string::npos) << allowed_response;
}

// $conn and $tls read the exchange's connection info in an edge function exactly as in a
// route: transport security decides scheme/tls, and the $tls fields are null in plaintext.
TEST(EdgeFunctionExecutor, FunctionReadsConnectionAndTlsConstants) {
    RouteConfigStore store;
    publish_response_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "describe",
                 R"(resp.sendJson(200, {
    scheme: $conn.scheme,
    tls: $conn.tls,
    requests: $conn.requests,
    tlsVersion: $tls.version
});
return;)",
                 {mounted_everywhere(0)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    const std::string plain = run_request(store, request(), {}, {}, {}, {}, false);
    EXPECT_NE(plain.find(" 200 "), std::string::npos) << plain;
    EXPECT_NE(plain.find("\"scheme\":\"http\""), std::string::npos) << plain;
    EXPECT_NE(plain.find("\"tls\":false"), std::string::npos) << plain;
    EXPECT_NE(plain.find("\"requests\":1,"), std::string::npos) << plain;
    EXPECT_NE(plain.find("\"tlsVersion\":null"), std::string::npos) << plain;

    const std::string secure = run_request(store, request(), {}, {}, {}, {}, true);
    EXPECT_NE(secure.find(" 200 "), std::string::npos) << secure;
    EXPECT_NE(secure.find("\"scheme\":\"https\""), std::string::npos) << secure;
    EXPECT_NE(secure.find("\"tls\":true"), std::string::npos) << secure;
    EXPECT_NE(secure.find("\"tlsVersion\":\"TLSv1.3\""), std::string::npos) << secure;
}

// ---- lazy async $req.body end-to-end ----

void publish_proxy_route(RouteConfigStore &store) {
    ProjectConfig config;
    config.version = 1;
    config.hosts = std::vector<HostConfigEntry>{HostConfigEntry{
            .pattern = "api.example.com",
            .strategy = HostStrategyConfig{},
    }};
    RouteConfig route;
    route.path = "/anything";
    route.service = "orders/gray";
    config.routes = std::vector<std::optional<RouteConfig>>{std::move(route)};
    auto published = store.apply("orders", config);
    EXPECT_TRUE(published) << (published ? "" : published.error().message);
}

void publish_script_route(RouteConfigStore &store, std::string script_source) {
    ProjectConfig config;
    config.version = 1;
    config.hosts = std::vector<HostConfigEntry>{HostConfigEntry{
            .pattern = "api.example.com",
            .strategy = HostStrategyConfig{},
    }};
    RouteConfig route;
    route.path = "/anything";
    route.type = RouteType::Script;
    route.script = std::move(script_source);
    config.routes = std::vector<std::optional<RouteConfig>>{std::move(route)};
    auto published = store.apply("orders", config);
    EXPECT_TRUE(published) << (published ? "" : published.error().message);
}

// Mirrors ProxyRequestBodyReader's splice contract: drain the handler's
// PrefetchedRequestBody first, then keep reading until the body completes.
// received_body must equal the full client body either way.
struct CapturedBodyProxy {
    std::string received_body;
};

fiber::async::Task<fiber::access_server::Result<void>>
capture_spliced_body_proxy(void *context, fiber::http::HttpExchange &exchange,
                           const fiber::access_server::CompiledProxyRoute &,
                           fiber::access_server::ProxyExecutionInput input,
                           fiber::access_server::AccessRequestTelemetry &telemetry) noexcept {
    auto &capture = *static_cast<CapturedBodyProxy *>(context);
    capture.received_body.clear();
    if (!exchange.request_body_spec().is_none()) {
        for (;;) {
            auto body = input.prefetched_body != nullptr ? co_await input.prefetched_body->read_body(64U * 1024U)
                                                         : co_await exchange.read_body(64U * 1024U);
            if (!body) {
                co_return std::unexpected(fiber::access_server::Err::from_error(body.error()));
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
    const std::string_view echoed = capture.received_body;
    fiber::http::HttpHeaders &response_headers = telemetry.response_headers();
    if (!response_headers.set("X-Proxy-Fixture", "captured") || !telemetry.finalize_response_headers()) {
        co_return std::unexpected(fiber::access_server::Err::from_error(fiber::common::IoErr::NoMem));
    }
    auto sent_header = co_await telemetry.response_writer().send_header({
            .kind = fiber::http::OutgoingHeaderKind::Final,
            .status_code = 200,
            .headers = &response_headers,
            .body = fiber::http::HttpBodySpec::ContentLength(echoed.size()),
            .connection_mode = fiber::http::ResponseConnectionMode::Auto,
            .end_stream = echoed.empty(),
    });
    if (!sent_header) {
        co_return std::unexpected(fiber::access_server::Err::from_error(sent_header.error()));
    }
    if (echoed.empty()) {
        co_return fiber::access_server::Result<void>{};
    }
    auto sent_body = co_await telemetry.response_writer().write_all(
            reinterpret_cast<const std::uint8_t *>(echoed.data()), echoed.size(), true);
    if (!sent_body) {
        co_return std::unexpected(fiber::access_server::Err::from_error(sent_body.error()));
    }
    co_return fiber::access_server::Result<void>{};
}

fiber::access_server::AccessProxyAdapter body_proxy_adapter(CapturedBodyProxy &capture) {
    return fiber::access_server::AccessProxyAdapter{
            .context = &capture,
            .execute = capture_spliced_body_proxy,
    };
}

// The dialect has no infix `contains` inside an if-condition; textual body
// scans use strings.match (design §3.4 sample shape).
const char *kBodyGuardScript = R"(if (strings.match($req.body, "forbidden")) {
    resp.send(403, "body-blocked");
}
return true;)";

std::string post_body(std::string_view body, std::string_view content_type = "application/json") {
    std::string request = "POST /anything HTTP/1.1\r\n"
                          "Host: api.example.com\r\n";
    if (!content_type.empty()) {
        request += "Content-Type: ";
        request.append(content_type);
        request += "\r\n";
    }
    request += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    request += "Connection: close\r\n\r\n";
    request.append(body);
    return request;
}

TEST(EdgeFunctionExecutor, BodyConstantSeesBodyAndReplaysItToTheProxy) {
    RouteConfigStore store;
    publish_proxy_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "body-guard", kBodyGuardScript, {mounted_everywhere(0)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    CapturedBodyProxy capture;
    // Clean body passes inspection and is replayed verbatim to the proxy.
    const std::string clean = run_request(store, post_body("{\"ok\":true}"), {}, {}, body_proxy_adapter(capture));
    EXPECT_NE(clean.find(" 200 "), std::string::npos) << clean;
    EXPECT_EQ(response_body(clean), "{\"ok\":true}") << clean;
    EXPECT_EQ(capture.received_body, "{\"ok\":true}");

    // Forbidden content short-circuits before routing/proxying.
    const std::string blocked =
            run_request(store, post_body("{\"v\":\"forbidden\"}"), {}, {}, body_proxy_adapter(capture));
    EXPECT_NE(blocked.find(" 403 "), std::string::npos) << blocked;
    EXPECT_NE(response_body(blocked).find("body-blocked"), std::string::npos) << blocked;
}

TEST(EdgeFunctionExecutor, BodyConstantReadsAnyContentTypeWithoutWhitelist) {
    RouteConfigStore store;
    publish_proxy_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "body-guard", kBodyGuardScript, {mounted_everywhere(0)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    // Operators filter on $header.content_type in script if desired; the data
    // plane does not impose a hardcoded Content-Type whitelist.
    const std::string blocked = run_request(store, post_body("forbidden", "application/octet-stream"));
    EXPECT_NE(blocked.find(" 403 "), std::string::npos) << blocked;

    const std::string no_ct_blocked = run_request(store, post_body("forbidden", ""));
    EXPECT_NE(no_ct_blocked.find(" 403 "), std::string::npos) << no_ct_blocked;
}

TEST(EdgeFunctionExecutor, BodyConstantTruncatesToPrefixCapAndReplaysWholeBody) {
    RouteConfigStore store;
    publish_proxy_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "body-guard", kBodyGuardScript, {mounted_everywhere(0)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    AccessRequestHandlerOptions options;
    options.edge_function_body_prefix_bytes = 16;

    // Marker inside the first 16 bytes is caught even on a larger body.
    std::string prefix_hit = "xxforbiddenxxxx";
    prefix_hit.append(64, 'a');
    const std::string blocked = run_request(store, post_body(prefix_hit), {}, options);
    EXPECT_NE(blocked.find(" 403 "), std::string::npos) << blocked;

    // Marker past the 16-byte prefix cap is not seen by $req.body, and the
    // proxy still receives the entire body (prefetched prefix + unread tail).
    std::string tail_only(32, 'x');
    tail_only.append("forbidden");
    CapturedBodyProxy capture;
    const std::string allowed = run_request(store, post_body(tail_only), {}, options, body_proxy_adapter(capture));
    EXPECT_NE(allowed.find(" 200 "), std::string::npos) << allowed;
    EXPECT_EQ(capture.received_body, tail_only);
}

TEST(EdgeFunctionExecutor, StreamingBodyBeyondPrefixCapReplaysWholeBodyToProxy) {
    RouteConfigStore store;
    publish_proxy_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "body-guard", kBodyGuardScript, {mounted_everywhere(0)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    AccessRequestHandlerOptions options;
    options.edge_function_body_prefix_bytes = 16;

    std::string first_chunk(64, 'y');
    std::string request = "POST /anything HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Content-Type: application/json\r\n"
                          "Transfer-Encoding: chunked\r\n"
                          "Connection: close\r\n\r\n";
    request += std::format("{:x}\r\n", first_chunk.size());
    request += first_chunk;
    request += "\r\n5\r\ntail!\r\n0\r\n\r\n";

    CapturedBodyProxy capture;
    const std::string response = run_request(store, request, {}, options, body_proxy_adapter(capture));
    EXPECT_NE(response.find(" 200 "), std::string::npos) << response;
    EXPECT_EQ(capture.received_body, first_chunk + "tail!");
}

TEST(EdgeFunctionExecutor, BodyConstantJsonParseTruncationIsCatchableAndReplaysWholeBody) {
    RouteConfigStore store;
    publish_proxy_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "json-check", R"(try {
    let data = JSON.parse($req.body);
    if (data.bad == true) {
        resp.send(400, "bad-json-field");
    }
} catch (e) {
    // Truncated or non-JSON prefix: let downstream handle it.
}
return true;)",
                 {mounted_everywhere(0)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    AccessRequestHandlerOptions options;
    options.edge_function_body_prefix_bytes = 16;
    options.edge_function_fail_close = true;

    // Small JSON fits inside the cap and is parsed cleanly.
    const std::string blocked = run_request(store, post_body(R"({"bad":true})"), {}, options);
    EXPECT_NE(blocked.find(" 400 "), std::string::npos) << blocked;

    // Large JSON is truncated at 16 bytes -> JSON.parse throws catchable
    // SyntaxError; catch handles it (even under fail-close!) and the complete
    // JSON still arrives at the proxy.
    const std::string large_json = R"({"payload":"0123456789abcdef0123456789abcdef","ok":true})";
    CapturedBodyProxy capture;
    const std::string allowed = run_request(store, post_body(large_json), {}, options, body_proxy_adapter(capture));
    EXPECT_NE(allowed.find(" 200 "), std::string::npos) << allowed;
    EXPECT_EQ(capture.received_body, large_json);
}

TEST(EdgeFunctionExecutor, BodyConstantZeroPrefixCapDisablesPrefetch) {
    RouteConfigStore store;
    publish_proxy_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "body-guard", kBodyGuardScript, {mounted_everywhere(0)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    AccessRequestHandlerOptions options;
    options.edge_function_body_prefix_bytes = 0;

    CapturedBodyProxy capture;
    const std::string response = run_request(store, post_body("forbidden"), {}, options, body_proxy_adapter(capture));
    EXPECT_NE(response.find(" 200 "), std::string::npos) << response;
    EXPECT_EQ(capture.received_body, "forbidden");
}

TEST(EdgeFunctionExecutor, BodyConstantMemoizesAcrossFunctionsAndReplaysToScriptRoute) {
    fiber::access_server::AccessScriptCompiler script_compiler;
    RouteConfigStore store(script_compiler.adapter());
    publish_script_route(store, R"(let body = req.readJson();
resp.sendJson(200, { echoed: body.payload, ok: body.ok });)");
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "first", R"(if (strings.match($req.body, "forbidden")) { resp.send(403, "no"); })",
                 {mounted_everywhere(1)});
    add_function(state, library, "second", R"(if (strings.match($req.body, "blocked")) { resp.send(403, "no"); })",
                 {mounted_everywhere(2)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    AccessRequestHandlerOptions options;
    options.edge_function_body_prefix_bytes = 16;

    fiber::access_server::AccessScriptRuntime script_runtime;
    const std::string large_json = R"({"payload":"0123456789abcdef0123456789abcdef","ok":true})";
    const std::string response =
            run_request(store, post_body(large_json), {}, options, {}, script_runtime.request_adapter());
    EXPECT_NE(response.find(" 200 "), std::string::npos) << response;
    EXPECT_NE(response_body(response).find("0123456789abcdef0123456789abcdef"), std::string::npos) << response;
}

TEST(EdgeFunctionExecutor, BodyConstantReplaysPrefixToResponseRouteDiscardLimit) {
    RouteConfigStore store;
    ProjectConfig config;
    config.version = 1;
    config.hosts = std::vector<HostConfigEntry>{HostConfigEntry{
            .pattern = "api.example.com",
            .strategy = HostStrategyConfig{},
    }};
    RouteConfig route;
    route.path = "/anything";
    route.type = RouteType::Response;
    route.status = 200;
    route.max_client_body_size = 20;
    route.body = RouteBodyConfig{.type = BodyType::Text, .content = "ok"};
    config.routes = std::vector<std::optional<RouteConfig>>{std::move(route)};
    ASSERT_TRUE(store.apply("orders", config));

    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "peek", R"(return length($req.body) >= 0;)", {mounted_everywhere(0)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    AccessRequestHandlerOptions options;
    options.edge_function_body_prefix_bytes = 16;

    // Chunked body of 24 bytes (16 prefetched + 8 unread): ResponseExecutor's
    // discard_request_body must count both and reject with 413.
    const std::string too_large = "POST /anything HTTP/1.1\r\n"
                                  "Host: api.example.com\r\n"
                                  "Transfer-Encoding: chunked\r\n"
                                  "Connection: close\r\n\r\n"
                                  "10\r\n0123456789abcdef\r\n"
                                  "8\r\n12345678\r\n"
                                  "0\r\n\r\n";
    const std::string rejected = run_request(store, too_large, {}, options);
    EXPECT_NE(rejected.find(" 413 "), std::string::npos) << rejected;

    // Chunked body of 16 bytes (fully prefetched, within 20-byte limit): 200.
    const std::string within_limit = "POST /anything HTTP/1.1\r\n"
                                     "Host: api.example.com\r\n"
                                     "Transfer-Encoding: chunked\r\n"
                                     "Connection: close\r\n\r\n"
                                     "10\r\n0123456789abcdef\r\n"
                                     "0\r\n\r\n";
    const std::string accepted = run_request(store, within_limit, {}, options);
    EXPECT_NE(accepted.find(" 200 "), std::string::npos) << accepted;
    EXPECT_EQ(response_body(accepted), "ok");
}

TEST(EdgeFunctionExecutor, BodyConstantIsEmptyForEmptyPostAndGet) {
    RouteConfigStore store;
    publish_proxy_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "empty-guard", R"(if ($req.body == "") {
    resp.send(200, "empty-body-seen");
}
return true;)",
                 {mounted_everywhere(0)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    const std::string empty_post = run_request(store, post_body(""));
    EXPECT_NE(empty_post.find(" 200 "), std::string::npos) << empty_post;
    EXPECT_NE(response_body(empty_post).find("empty-body-seen"), std::string::npos) << empty_post;

    const std::string get_req =
            run_request(store, "GET /anything HTTP/1.1\r\nHost: api.example.com\r\nConnection: close\r\n\r\n");
    EXPECT_NE(get_req.find(" 200 "), std::string::npos) << get_req;
    EXPECT_NE(response_body(get_req).find("empty-body-seen"), std::string::npos) << get_req;
}

// ---- per-execution CAT transactions (Access.EdgeFunction) ----

fiber::common::IoResult<std::uint16_t> collector_port(int fd) {
    sockaddr_storage bound{};
    socklen_t length = sizeof(bound);
    if (::getsockname(fd, reinterpret_cast<sockaddr *>(&bound), &length) != 0) {
        return std::unexpected(fiber::common::IoErr::NotSupported);
    }
    fiber::net::SocketAddress address;
    if (!fiber::net::SocketAddress::from_sockaddr(reinterpret_cast<sockaddr *>(&bound), length, address)) {
        return std::unexpected(fiber::common::IoErr::NotSupported);
    }
    return address.port();
}

fiber::async::Task<fiber::common::IoResult<void>> read_exact(fiber::net::TcpStream &stream, std::uint8_t *data,
                                                             std::size_t size) noexcept {
    std::size_t offset = 0;
    while (offset < size) {
        auto read = co_await stream.read(data + offset, size - offset, 2s);
        if (!read) {
            co_return std::unexpected(read.error());
        }
        if (*read == 0) {
            co_return std::unexpected(fiber::common::IoErr::NotConnected);
        }
        offset += *read;
    }
    co_return fiber::common::IoResult<void>{};
}

// Accepts one collector connection and reads its first frame (4-byte
// big-endian length prefix + payload): the completed message tree of the
// request. Anything later on the connection is ignored.
fiber::async::DetachedTask run_frame_collector(fiber::event::EventLoop *loop, std::promise<std::uint16_t> *port_promise,
                                               std::promise<std::optional<std::vector<std::uint8_t>>> *frame_promise) {
    fiber::net::TcpListener listener(*loop);
    auto bound = listener.bind({fiber::net::IpAddress::loopback_v4(), 0}, {});
    if (!bound) {
        port_promise->set_value(0);
        frame_promise->set_value(std::nullopt);
        co_return;
    }
    const auto port = collector_port(listener.fd());
    if (!port) {
        port_promise->set_value(0);
        frame_promise->set_value(std::nullopt);
        co_return;
    }
    port_promise->set_value(*port);

    auto accepted = co_await listener.accept();
    if (!accepted) {
        frame_promise->set_value(std::nullopt);
        co_return;
    }
    fiber::net::TcpStream stream(*loop, accepted->release_fd(), accepted->take_peer());
    std::array<std::uint8_t, 4> prefix{};
    auto prefix_result = co_await read_exact(stream, prefix.data(), prefix.size());
    if (!prefix_result) {
        stream.close();
        listener.close();
        frame_promise->set_value(std::nullopt);
        co_return;
    }
    const std::size_t payload_size = static_cast<std::size_t>(prefix[0]) << 24 |
                                     static_cast<std::size_t>(prefix[1]) << 16 |
                                     static_cast<std::size_t>(prefix[2]) << 8 | prefix[3];
    if (payload_size == 0 || payload_size > (1U << 20)) {
        stream.close();
        listener.close();
        frame_promise->set_value(std::nullopt);
        co_return;
    }
    std::vector<std::uint8_t> frame(prefix.begin(), prefix.end());
    frame.resize(prefix.size() + payload_size);
    auto payload_result = co_await read_exact(stream, frame.data() + prefix.size(), payload_size);
    stream.close();
    listener.close();
    frame_promise->set_value(payload_result ? std::optional<std::vector<std::uint8_t>>{std::move(frame)}
                                            : std::nullopt);
}

// One request driven with a live CAT client whose collector is the fake above;
// the client is shut down before completion so the frame has been submitted.
fiber::async::DetachedTask run_request_with_cat(fiber::event::EventLoop *loop, std::uint16_t collector_port,
                                                const RouteConfigStore *store, std::string request, std::string *output,
                                                std::promise<void> *done,
                                                fiber::access_server::AccessProxyAdapter proxy_adapter) {
    fiber::cat::CatClientConfigParams params{
            .app_key = "edge-function-test",
            .hostname = "test-host",
            .ip = "127.0.0.1",
            .thread_group_name = "test",
            .thread_id = "0",
            .thread_name = "worker",
            .bootstrap_collectors =
                    {
                            fiber::net::SocketAddress(fiber::net::IpAddress::loopback_v4(), collector_port),
                    },
    };
    auto config = fiber::cat::CatClientConfig::create(std::move(params));
    if (!config) {
        ADD_FAILURE() << "failed to construct CAT test config";
        done->set_value();
        co_return;
    }
    fiber::cat::CatClientOptions options;
    options.collector_connect_timeout = 1s;
    options.collector_write_timeout = 1s;
    auto created = fiber::cat::CatClient::create(*loop, std::move(*config), options);
    if (!created) {
        ADD_FAILURE() << "failed to construct CAT test client";
        done->set_value();
        co_return;
    }
    std::unique_ptr<fiber::cat::CatClient> client = std::move(*created);
    if (!client->start()) {
        ADD_FAILURE() << "failed to start CAT test client";
        done->set_value();
        co_return;
    }

    auto transport = std::make_unique<RecordingTransport>(*loop, std::move(request), *output);
    fiber::access_server::AccessRequestHandler access_handler(store->snapshot_provider(), {}, {}, proxy_adapter);
    ClientMetadataResolver client_metadata_resolver(ClientMetadataResolverOptions{
            .mode = ClientMetadataMode::LegacyHeaders,
    });
    fiber::http::HttpHandler handler = [&access_handler, &client_metadata_resolver,
                                        &client](fiber::http::HttpExchange &exchange) -> fiber::async::Task<void> {
        fiber::access_server::AccessRequestTelemetry telemetry(exchange, nullptr, client.get(),
                                                               &client_metadata_resolver);
        co_await access_handler.handle(exchange, telemetry);
    };
    fiber::http::Http1Connection connection(std::move(transport), handler, {});
    co_await connection.run();
    co_await client->shutdown();
    done->set_value();
}

std::size_t count_of(std::string_view haystack, std::string_view needle) {
    std::size_t count = 0;
    for (std::size_t at = haystack.find(needle); at != std::string_view::npos;
         at = haystack.find(needle, at + needle.size())) {
        ++count;
    }
    return count;
}

TEST(EdgeFunctionExecutor, RecordsCatTransactionPerExecutionWithCostTags) {
    fiber::event::EventLoopGroup group(1);
    group.start();

    std::promise<std::uint16_t> port_promise;
    auto port_future = port_promise.get_future();
    std::promise<std::optional<std::vector<std::uint8_t>>> frame_promise;
    auto frame_future = frame_promise.get_future();
    fiber::async::spawn(group.at(0), [&] { return run_frame_collector(&group.at(0), &port_promise, &frame_promise); });

    const std::uint16_t port = port_future.wait_for(2s) == std::future_status::ready ? port_future.get() : 0;
    if (port == 0) {
        group.stop();
        group.join();
        FAIL() << "collector did not bind";
        return;
    }

    // Three mounted functions in priority order: a failing function (fails
    // open into the next), a quiet observer, and a responder that reads
    // $req.body. All three must produce Access.EdgeFunction transactions.
    RouteConfigStore store;
    publish_proxy_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "broken", R"(ctx.report(1, "x"); true)", {mounted_everywhere(1)});
    add_function(state, library, "observer", R"(return true;)", {mounted_everywhere(2)});
    add_function(state, library, "body-guard", R"(if ($req.body == "x") { resp.send(200, "cat-body-done"); })",
                 {mounted_everywhere(3)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    CapturedBodyProxy capture;
    std::string output;
    std::promise<void> done;
    auto completed = done.get_future();
    fiber::async::spawn(group.at(0), [&] {
        return run_request_with_cat(&group.at(0), port, &store, post_body("x"), &output, &done,
                                    body_proxy_adapter(capture));
    });

    const bool request_done = completed.wait_for(5s) == std::future_status::ready;
    const bool frame_ready = frame_future.wait_for(5s) == std::future_status::ready;
    group.stop();
    group.join();
    ASSERT_TRUE(request_done);
    ASSERT_TRUE(frame_ready);

    // The CAT-enabled path still serves the request through the short-circuit.
    EXPECT_NE(output.find(" 200 "), std::string::npos) << output;
    EXPECT_NE(response_body(output).find("cat-body-done"), std::string::npos) << output;

    const std::optional<std::vector<std::uint8_t>> frame = frame_future.get();
    ASSERT_TRUE(frame.has_value());
    ASSERT_GT(frame->size(), 7U);
    EXPECT_EQ(std::string_view(reinterpret_cast<const char *>(frame->data() + 4), 3), "NT1");
    const std::string payload(frame->begin() + 4, frame->end());

    EXPECT_EQ(count_of(payload, "Access.EdgeFunction"), 3U);
    EXPECT_EQ(count_of(payload, "phase="), 0U);
    EXPECT_EQ(count_of(payload, "alloc_bytes="), 3U);
    // result names the script result kind (ScriptResultKind, verbatim): the
    // failing function ends in exception, the observer returns a value, the
    // responder falls off the end (void).
    EXPECT_EQ(count_of(payload, "result=exception"), 1U);
    EXPECT_EQ(count_of(payload, "result=value"), 1U);
    EXPECT_EQ(count_of(payload, "result=void"), 1U);
    EXPECT_EQ(count_of(payload, "reason=exception"), 1U);
    EXPECT_EQ(count_of(payload, "reason=abort"), 0U);
    EXPECT_NE(payload.find("broken"), std::string::npos);
    EXPECT_NE(payload.find("observer"), std::string::npos);
    EXPECT_NE(payload.find("body-guard"), std::string::npos);
}

// ---- Expect: 100-continue interactive transport and tests ----

struct ExpectContinueRunResult {
    std::string output;
    std::size_t continue_count = 0;
    bool read_before_continue = false;
};

// Models an RFC 9110 Expect: 100-continue client: delivers only `head` until
// the server writes "HTTP/1.1 100 Continue\r\n\r\n", after which `body` is
// released. If `body_requires_continue` is true and the server attempts to
// read past `head` before sending 100 Continue (e.g., prefetch without
// continue or Http1Connection draining an unsent body), records
// `read_before_continue` and fails immediately with TimedOut instead of
// hanging.
class ContinueGatedTransport final : public fiber::test::HttpTransportStub {
public:
    ContinueGatedTransport(fiber::event::EventLoop &loop, std::string head, std::string body,
                           bool body_requires_continue, ExpectContinueRunResult &result) :
        loop_(loop), head_(std::move(head)), body_(std::move(body)), body_requires_continue_(body_requires_continue),
        result_(result) {}

    fiber::async::Task<fiber::common::IoResult<void>> shutdown(std::chrono::milliseconds) override {
        co_return fiber::common::IoResult<void>{};
    }

    fiber::async::Task<fiber::common::IoResult<void>> wait_readable(std::chrono::milliseconds) override {
        co_return fiber::common::IoResult<void>{};
    }

    fiber::async::Task<fiber::common::IoResult<std::size_t>> readv(std::size_t size, fiber::mem::IoBufChain &out,
                                                                   std::chrono::milliseconds) override {
        if (head_offset_ < head_.size()) {
            co_return copy_slice(head_, head_offset_, size, out);
        }
        if (body_requires_continue_ && result_.continue_count == 0) {
            result_.read_before_continue = true;
            co_return std::unexpected(fiber::common::IoErr::TimedOut);
        }
        if (body_offset_ < body_.size()) {
            co_return copy_slice(body_, body_offset_, size, out);
        }
        co_return static_cast<std::size_t>(0);
    }

    fiber::async::Task<fiber::common::IoResult<std::size_t>> writev(fiber::mem::IoBufChain &buffers,
                                                                    std::chrono::milliseconds) override {
        std::array<iovec, 16> iov{};
        const int count = buffers.fill_write_iov(iov.data(), static_cast<int>(iov.size()));
        std::size_t size = 0;
        for (int i = 0; i < count; ++i) {
            const auto &entry = iov[static_cast<std::size_t>(i)];
            result_.output.append(static_cast<const char *>(entry.iov_base), entry.iov_len);
            size += entry.iov_len;
        }
        buffers.consume_and_compact(size);
        result_.continue_count = count_of(result_.output, "HTTP/1.1 100 Continue\r\n\r\n");
        co_return size;
    }

    void close() override { closed_ = true; }
    [[nodiscard]] bool valid() const noexcept override { return !closed_; }
    [[nodiscard]] int fd() const noexcept override { return -1; }
    [[nodiscard]] std::string_view negotiated_alpn() const noexcept override { return {}; }
    [[nodiscard]] const fiber::net::SocketAddress &remote_addr() const noexcept override { return remote_addr_; }
    [[nodiscard]] fiber::event::EventLoop &loop() const noexcept override { return loop_; }

private:
    static fiber::common::IoResult<std::size_t> copy_slice(const std::string &src, std::size_t &offset,
                                                           std::size_t max_size, fiber::mem::IoBufChain &out) {
        const std::size_t count = std::min(max_size, src.size() - offset);
        if (count == 0) {
            return static_cast<std::size_t>(0);
        }
        auto buffer = fiber::mem::IoBuf::allocate(count);
        if (!buffer) {
            return std::unexpected(fiber::common::IoErr::NoMem);
        }
        std::memcpy(buffer.writable_data(), src.data() + offset, count);
        buffer.commit(count);
        if (!out.append(std::move(buffer))) {
            return std::unexpected(fiber::common::IoErr::NoMem);
        }
        offset += count;
        return count;
    }

    fiber::event::EventLoop &loop_;
    std::string head_;
    std::string body_;
    bool body_requires_continue_ = true;
    ExpectContinueRunResult &result_;
    fiber::net::SocketAddress remote_addr_{};
    std::size_t head_offset_ = 0;
    std::size_t body_offset_ = 0;
    bool closed_ = false;
};

fiber::async::DetachedTask
run_expect_continue_on_loop(fiber::event::EventLoop *loop, const RouteConfigStore *store, std::string head,
                            std::string body, bool body_requires_continue, ExpectContinueRunResult *result,
                            std::promise<void> *done, AccessRequestHandlerOptions handler_options,
                            fiber::access_server::AccessProxyAdapter proxy_adapter,
                            fiber::access_server::AccessRequestScriptAdapter script_adapter) {
    auto transport = std::make_unique<ContinueGatedTransport>(*loop, std::move(head), std::move(body),
                                                              body_requires_continue, *result);
    fiber::access_server::AccessRequestHandler access_handler(store->snapshot_provider(), script_adapter,
                                                              handler_options, proxy_adapter);
    ClientMetadataResolver client_metadata_resolver(ClientMetadataResolverOptions{
            .mode = ClientMetadataMode::LegacyHeaders,
    });
    fiber::http::HttpHandler handler = [&access_handler, &client_metadata_resolver](
                                               fiber::http::HttpExchange &exchange) -> fiber::async::Task<void> {
        fiber::access_server::AccessRequestTelemetry telemetry(exchange, nullptr, nullptr, &client_metadata_resolver);
        co_await access_handler.handle(exchange, telemetry);
    };
    // Enable drain_unread_body to match production AccessServer.cpp and verify
    // early rejections close the connection instead of trying to drain unsent
    // Expect: 100-continue bodies.
    fiber::http::Http1ServerOptions http1_options;
    http1_options.drain_unread_body = true;
    fiber::http::Http1Connection connection(std::move(transport), handler, http1_options);
    co_await connection.run();
    done->set_value();
    co_return;
}

ExpectContinueRunResult
run_expect_continue_request(const RouteConfigStore &store, std::string head, std::string body,
                            bool body_requires_continue = true, AccessRequestHandlerOptions handler_options = {},
                            fiber::access_server::AccessProxyAdapter proxy_adapter = {},
                            fiber::access_server::AccessRequestScriptAdapter script_adapter = {}) {
    fiber::event::EventLoopGroup group(1);
    group.start();

    ExpectContinueRunResult result;
    std::promise<void> done;
    auto completed = done.get_future();
    fiber::async::spawn(group.at(0), [&]() {
        return run_expect_continue_on_loop(&group.at(0), &store, std::move(head), std::move(body),
                                           body_requires_continue, &result, &done, handler_options, proxy_adapter,
                                           script_adapter);
    });

    EXPECT_EQ(completed.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
    return result;
}

std::string expect_continue_head(std::size_t content_length, std::string_view path = "/anything",
                                 std::string_view version = "HTTP/1.1", std::string_view expect = "100-continue") {
    std::string head = "POST ";
    head.append(path);
    head.append(" ");
    head.append(version);
    head.append("\r\nHost: api.example.com\r\nContent-Type: application/json\r\n");
    if (!expect.empty()) {
        head.append("Expect: ");
        head.append(expect);
        head.append("\r\n");
    }
    head.append("Content-Length: " + std::to_string(content_length) + "\r\nConnection: keep-alive\r\n\r\n");
    return head;
}

void publish_proxy_route_with_body_limit(RouteConfigStore &store, std::optional<std::size_t> max_client_body_size) {
    ProjectConfig config;
    config.version = 1;
    config.hosts = std::vector<HostConfigEntry>{HostConfigEntry{
            .pattern = "api.example.com",
            .strategy = HostStrategyConfig{},
    }};
    RouteConfig route;
    route.path = "/anything";
    route.service = "orders/gray";
    route.max_client_body_size = max_client_body_size;
    config.routes = std::vector<std::optional<RouteConfig>>{std::move(route)};
    auto published = store.apply("orders", config);
    EXPECT_TRUE(published) << (published ? "" : published.error().message);
}

TEST(EdgeFunctionExecutor, Expect100ContinueEdgeFunctionWithinDefaultMaxBodySendsContinueOnceAndReplays) {
    RouteConfigStore store;
    publish_proxy_route_with_body_limit(store, std::nullopt);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "body-guard", kBodyGuardScript, {mounted_everywhere(0)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    AccessRequestHandlerOptions options;
    options.default_max_request_body_size = 1024;
    options.edge_function_body_prefix_bytes = 16;

    // Allowed body: 100 Continue sent once during $req.body prefetch (never
    // duplicated after route policy), prefix + tail replayed cleanly to proxy.
    const std::string allowed_body = "ok-prefix-012345678901234567890123456789";
    CapturedBodyProxy capture;
    const ExpectContinueRunResult allowed = run_expect_continue_request(
            store, expect_continue_head(allowed_body.size()), allowed_body, true, options, body_proxy_adapter(capture));
    EXPECT_FALSE(allowed.read_before_continue);
    EXPECT_EQ(allowed.continue_count, 1U) << allowed.output;
    EXPECT_EQ(allowed.output.find("HTTP/1.1 100 Continue\r\n\r\n"), 0U) << allowed.output;
    EXPECT_NE(allowed.output.find("HTTP/1.1 200 OK"), std::string::npos) << allowed.output;
    EXPECT_EQ(capture.received_body, allowed_body);

    // Blocked body larger than prefix cap: 100 Continue sent once, edge
    // function blocks with 403, and the remaining body drains cleanly.
    std::string blocked_body = "xxforbiddenxxxx";
    blocked_body.append(48, 'b');
    CapturedBodyProxy blocked_capture;
    const ExpectContinueRunResult blocked =
            run_expect_continue_request(store, expect_continue_head(blocked_body.size()), blocked_body, true, options,
                                        body_proxy_adapter(blocked_capture));
    EXPECT_FALSE(blocked.read_before_continue);
    EXPECT_EQ(blocked.continue_count, 1U) << blocked.output;
    EXPECT_NE(blocked.output.find("HTTP/1.1 403 "), std::string::npos) << blocked.output;
    EXPECT_TRUE(blocked_capture.received_body.empty());
}

TEST(EdgeFunctionExecutor, Expect100ContinueExceedsDefaultMaxBodySkipsContinueInEdgeAndRejects413WithClose) {
    RouteConfigStore store;
    publish_proxy_route_with_body_limit(store, std::nullopt);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "assert-empty-body", R"(if ($req.body != "") {
    resp.send(403, "unexpected-body");
}
return true;)",
                 {mounted_everywhere(0)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    AccessRequestHandlerOptions options;
    options.default_max_request_body_size = 32;
    options.edge_function_body_prefix_bytes = 16;

    const std::string body(64, 'a');
    CapturedBodyProxy capture;
    const ExpectContinueRunResult res = run_expect_continue_request(store, expect_continue_head(body.size()), body,
                                                                    true, options, body_proxy_adapter(capture));
    EXPECT_FALSE(res.read_before_continue);
    EXPECT_EQ(res.continue_count, 0U) << res.output;
    EXPECT_NE(res.output.find("HTTP/1.1 413 "), std::string::npos) << res.output;
    EXPECT_NE(res.output.find("Connection: close\r\n"), std::string::npos) << res.output;
    EXPECT_TRUE(capture.received_body.empty());
}

TEST(EdgeFunctionExecutor, Expect100ContinueExceedsDefaultMaxBodyAdmittedByRouteOverrideSendsContinueAfterRouting) {
    RouteConfigStore store;
    publish_proxy_route_with_body_limit(store, 128);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "assert-empty-body", R"(if ($req.body != "") {
    resp.send(403, "unexpected-body");
}
return true;)",
                 {mounted_everywhere(0)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    AccessRequestHandlerOptions options;
    options.default_max_request_body_size = 32;
    options.edge_function_body_prefix_bytes = 16;

    // 64 > default(32) so $req.body skips 100 Continue and returns "", then
    // route override(128) admits the request and sends 100 Continue before proxy.
    const std::string body(64, 'z');
    CapturedBodyProxy capture;
    const ExpectContinueRunResult res = run_expect_continue_request(store, expect_continue_head(body.size()), body,
                                                                    true, options, body_proxy_adapter(capture));
    EXPECT_FALSE(res.read_before_continue);
    EXPECT_EQ(res.continue_count, 1U) << res.output;
    EXPECT_EQ(res.output.find("HTTP/1.1 100 Continue\r\n\r\n"), 0U) << res.output;
    EXPECT_NE(res.output.find("HTTP/1.1 200 OK"), std::string::npos) << res.output;
    EXPECT_EQ(capture.received_body, body);
}

TEST(EdgeFunctionExecutor, Expect100ContinueWithoutEdgeBodyAccessSendsContinueAfterRoutePolicy) {
    AccessRequestHandlerOptions options;
    options.default_max_request_body_size = 1024;

    // PROXY route without edge functions.
    {
        RouteConfigStore store;
        publish_proxy_route_with_body_limit(store, std::nullopt);
        const std::string body = "0123456789abcdef";
        CapturedBodyProxy capture;
        const ExpectContinueRunResult res = run_expect_continue_request(store, expect_continue_head(body.size()), body,
                                                                        true, options, body_proxy_adapter(capture));
        EXPECT_FALSE(res.read_before_continue);
        EXPECT_EQ(res.continue_count, 1U) << res.output;
        EXPECT_NE(res.output.find("HTTP/1.1 200 OK"), std::string::npos) << res.output;
        EXPECT_EQ(capture.received_body, body);
    }

    // RESPONSE route without edge functions.
    {
        RouteConfigStore store;
        publish_response_route(store);
        const std::string body = "discarded-body";
        const ExpectContinueRunResult res =
                run_expect_continue_request(store, expect_continue_head(body.size()), body, true, options);
        EXPECT_FALSE(res.read_before_continue);
        EXPECT_EQ(res.continue_count, 1U) << res.output;
        EXPECT_NE(res.output.find("HTTP/1.1 200 OK"), std::string::npos) << res.output;
        EXPECT_NE(res.output.find("route-body"), std::string::npos) << res.output;
    }

    // SCRIPT route without edge functions.
    {
        fiber::access_server::AccessScriptCompiler script_compiler;
        RouteConfigStore store(script_compiler.adapter());
        publish_script_route(store, R"(let data = req.readJson();
resp.sendJson(200, { echoed: data.msg });)");
        fiber::access_server::AccessScriptRuntime script_runtime;
        const std::string body = R"({"msg":"hello-continue"})";
        const ExpectContinueRunResult res = run_expect_continue_request(
                store, expect_continue_head(body.size()), body, true, options, {}, script_runtime.request_adapter());
        EXPECT_FALSE(res.read_before_continue);
        EXPECT_EQ(res.continue_count, 1U) << res.output;
        EXPECT_NE(res.output.find("HTTP/1.1 200 OK"), std::string::npos) << res.output;
        EXPECT_NE(res.output.find("hello-continue"), std::string::npos) << res.output;
    }
}

TEST(EdgeFunctionExecutor, Expect100ContinueEarlyResponsesCloseWithoutSendingContinueOrDraining) {
    AccessRequestHandlerOptions options;
    options.default_max_request_body_size = 1024;
    const std::string body(64, 'x');

    // 1. Edge function short-circuits via resp.send without reading $req.body.
    {
        RouteConfigStore store;
        publish_proxy_route_with_body_limit(store, std::nullopt);
        EdgeFunctionLibrary library;
        EdgeFunctionsState state;
        add_function(state, library, "early-block", R"(resp.send(403, "waf-blocked");)", {mounted_everywhere(0)});
        store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

        const ExpectContinueRunResult res =
                run_expect_continue_request(store, expect_continue_head(body.size()), body, true, options);
        EXPECT_FALSE(res.read_before_continue);
        EXPECT_EQ(res.continue_count, 0U) << res.output;
        EXPECT_NE(res.output.find("HTTP/1.1 403 "), std::string::npos) << res.output;
        EXPECT_NE(res.output.find("Connection: close\r\n"), std::string::npos) << res.output;
    }

    // 2. Route not matched (404).
    {
        RouteConfigStore store;
        publish_proxy_route_with_body_limit(store, std::nullopt);
        const ExpectContinueRunResult res =
                run_expect_continue_request(store, expect_continue_head(body.size(), "/missing"), body, true, options);
        EXPECT_FALSE(res.read_before_continue);
        EXPECT_EQ(res.continue_count, 0U) << res.output;
        EXPECT_NE(res.output.find("HTTP/1.1 404 "), std::string::npos) << res.output;
        EXPECT_NE(res.output.find("Connection: close\r\n"), std::string::npos) << res.output;
    }

    // 3. HTTPS redirect before edge functions and routing.
    {
        RouteConfigStore store;
        ProjectConfig config;
        config.version = 1;
        config.hosts = std::vector<HostConfigEntry>{HostConfigEntry{
                .pattern = "api.example.com",
                .strategy = HostStrategyConfig{.https = fiber::access_server::HttpsStrategy::Redirect302},
        }};
        RouteConfig route;
        route.path = "/anything";
        route.type = RouteType::Response;
        route.status = 200;
        config.routes = std::vector<std::optional<RouteConfig>>{std::move(route)};
        ASSERT_TRUE(store.apply("orders", config));

        const ExpectContinueRunResult res =
                run_expect_continue_request(store, expect_continue_head(body.size()), body, true, options);
        EXPECT_FALSE(res.read_before_continue);
        EXPECT_EQ(res.continue_count, 0U) << res.output;
        EXPECT_NE(res.output.find("HTTP/1.1 302 "), std::string::npos) << res.output;
        EXPECT_NE(res.output.find("Connection: close\r\n"), std::string::npos) << res.output;
    }

    // 4. SCRIPT route rejects Transfer-Encoding: chunked before 100 Continue.
    {
        fiber::access_server::AccessScriptCompiler script_compiler;
        RouteConfigStore store(script_compiler.adapter());
        publish_script_route(store, R"(resp.send(200, "ok");)");
        fiber::access_server::AccessScriptRuntime script_runtime;

        const std::string chunked_head = "POST /anything HTTP/1.1\r\n"
                                         "Host: api.example.com\r\n"
                                         "Expect: 100-continue\r\n"
                                         "Transfer-Encoding: chunked\r\n"
                                         "Connection: keep-alive\r\n\r\n";
        const ExpectContinueRunResult res = run_expect_continue_request(
                store, chunked_head, "4\r\nbody\r\n0\r\n\r\n", true, options, {}, script_runtime.request_adapter());
        EXPECT_FALSE(res.read_before_continue);
        EXPECT_EQ(res.continue_count, 0U) << res.output;
        EXPECT_NE(res.output.find("HTTP/1.1 413 "), std::string::npos) << res.output;
        EXPECT_NE(res.output.find("Connection: close\r\n"), std::string::npos) << res.output;
    }
}

TEST(EdgeFunctionExecutor, Expect100ContinueIgnoredForHttp10AndEmptyBody) {
    RouteConfigStore store;
    publish_proxy_route_with_body_limit(store, std::nullopt);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "body-guard", kBodyGuardScript, {mounted_everywhere(0)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    AccessRequestHandlerOptions options;
    options.default_max_request_body_size = 1024;

    // HTTP/1.0 must never receive 100 Continue (RFC 9110 §10.1.1).
    {
        const std::string body = "hello";
        CapturedBodyProxy capture;
        const ExpectContinueRunResult res =
                run_expect_continue_request(store, expect_continue_head(body.size(), "/anything", "HTTP/1.0"), body,
                                            false, options, body_proxy_adapter(capture));
        EXPECT_EQ(res.continue_count, 0U) << res.output;
        EXPECT_NE(res.output.find(" 200 "), std::string::npos) << res.output;
        EXPECT_EQ(capture.received_body, body);
    }

    // Content-Length: 0 carries no body and needs no 100 Continue.
    {
        CapturedBodyProxy capture;
        const ExpectContinueRunResult res = run_expect_continue_request(store, expect_continue_head(0), "", false,
                                                                        options, body_proxy_adapter(capture));
        EXPECT_EQ(res.continue_count, 0U) << res.output;
        EXPECT_NE(res.output.find("HTTP/1.1 200 OK"), std::string::npos) << res.output;
        EXPECT_TRUE(capture.received_body.empty());
    }
}

// ---- PrefetchedRequestBody IoBuf zero-copy & multi-node coalescing tests ----

class FragmentedBodyTransport final : public fiber::test::HttpTransportStub {
public:
    FragmentedBodyTransport(fiber::event::EventLoop &loop, std::string head, std::string body,
                            std::size_t max_body_read_chunk, std::string &output) :
        loop_(loop), head_(std::move(head)), body_(std::move(body)), max_body_read_chunk_(max_body_read_chunk),
        output_(output) {}

    fiber::async::Task<fiber::common::IoResult<void>> shutdown(std::chrono::milliseconds) override {
        co_return fiber::common::IoResult<void>{};
    }

    fiber::async::Task<fiber::common::IoResult<void>> wait_readable(std::chrono::milliseconds) override {
        co_return fiber::common::IoResult<void>{};
    }

    fiber::async::Task<fiber::common::IoResult<std::size_t>> readv(std::size_t size, fiber::mem::IoBufChain &out,
                                                                   std::chrono::milliseconds) override {
        if (head_offset_ < head_.size()) {
            const std::size_t count = std::min(size, head_.size() - head_offset_);
            auto buf = fiber::mem::IoBuf::allocate(count);
            if (!buf) {
                co_return std::unexpected(fiber::common::IoErr::NoMem);
            }
            std::memcpy(buf.writable_data(), head_.data() + head_offset_, count);
            buf.commit(count);
            if (!out.append(std::move(buf))) {
                co_return std::unexpected(fiber::common::IoErr::NoMem);
            }
            head_offset_ += count;
            co_return count;
        }
        if (body_offset_ < body_.size()) {
            const std::size_t count = std::min({size, max_body_read_chunk_, body_.size() - body_offset_});
            auto buf = fiber::mem::IoBuf::allocate(count);
            if (!buf) {
                co_return std::unexpected(fiber::common::IoErr::NoMem);
            }
            std::memcpy(buf.writable_data(), body_.data() + body_offset_, count);
            buf.commit(count);
            if (!out.append(std::move(buf))) {
                co_return std::unexpected(fiber::common::IoErr::NoMem);
            }
            body_offset_ += count;
            co_return count;
        }
        co_return static_cast<std::size_t>(0);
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
    [[nodiscard]] fiber::event::EventLoop &loop() const noexcept override { return loop_; }

private:
    fiber::event::EventLoop &loop_;
    std::string head_;
    std::string body_;
    std::size_t max_body_read_chunk_ = 0;
    std::string &output_;
    fiber::net::SocketAddress remote_addr_{};
    std::size_t head_offset_ = 0;
    std::size_t body_offset_ = 0;
    bool closed_ = false;
};

struct PrefetchInspectOutcome {
    std::string prefix;
    std::string replayed;
    bool same_storage = false;
    bool zero_copy_same_ptr = false;
    std::size_t replay_nodes_after_prefetch = 0;
    bool prefix_valid_after_release = true;
    std::uint32_t replay_use_count_after_release = 0;
};

PrefetchInspectOutcome run_prefetch_inspect(std::string body, std::size_t max_body_read_chunk,
                                            std::size_t max_prefix_bytes) {
    fiber::event::EventLoopGroup group(1);
    group.start();

    PrefetchInspectOutcome outcome;
    std::string output;
    std::promise<void> done;
    auto completed = done.get_future();

    const std::string head = "POST /anything HTTP/1.1\r\n"
                             "Host: api.example.com\r\n"
                             "Content-Length: " +
                             std::to_string(body.size()) +
                             "\r\n"
                             "Connection: close\r\n\r\n";

    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        auto transport =
                std::make_unique<FragmentedBodyTransport>(group.at(0), head, body, max_body_read_chunk, output);
        fiber::http::HttpHandler handler = [&](fiber::http::HttpExchange &exchange) -> fiber::async::Task<void> {
            fiber::access_server::PrefetchedRequestBody prefetched(exchange);
            auto prefix = co_await prefetched.prefetch_prefix(max_prefix_bytes, 5s);
            if (prefix) {
                outcome.prefix.assign(*prefix);
                const fiber::mem::IoBuf *first = prefetched.replay_buffer().first_readable();
                outcome.replay_nodes_after_prefetch = prefetched.replay_buffer().size();
                if (first != nullptr && prefetched.prefix_buf().valid()) {
                    outcome.same_storage = prefetched.prefix_buf().same_storage(*first);
                    outcome.zero_copy_same_ptr = prefetched.prefix_buf().readable_data() == first->readable_data();
                }
                prefetched.release_prefix_view();
                outcome.prefix_valid_after_release = prefetched.prefix_buf().valid();
                if (const fiber::mem::IoBuf *after = prefetched.replay_buffer().first_readable(); after != nullptr) {
                    outcome.replay_use_count_after_release = after->use_count();
                }
            }
            for (;;) {
                auto chunk = co_await prefetched.read_body(64U * 1024U, 5s);
                if (!chunk) {
                    break;
                }
                const bool complete = chunk->complete();
                while (const fiber::mem::IoBuf *part = chunk->first_readable()) {
                    outcome.replayed.append(reinterpret_cast<const char *>(part->readable_data()), part->readable());
                    chunk->consume_and_compact(part->readable());
                }
                if (complete) {
                    break;
                }
            }
            (void) co_await exchange.send_header({
                    .kind = fiber::http::OutgoingHeaderKind::Final,
                    .status_code = 200,
                    .body = fiber::http::HttpBodySpec::ContentLength(0),
                    .connection_mode = fiber::http::ResponseConnectionMode::Close,
                    .end_stream = true,
            });
        };
        fiber::http::Http1Connection connection(std::move(transport), handler, {});
        co_await connection.run();
        done.set_value();
        co_return;
    });

    EXPECT_EQ(completed.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
    return outcome;
}

TEST(EdgeFunctionExecutor, PrefetchedRequestBodySingleIoBufRetainsZeroCopyAndReleasesView) {
    const std::string body = "0123456789abcdef-tail-bytes";
    const PrefetchInspectOutcome out =
            run_prefetch_inspect(body, /*max_body_read_chunk=*/4096, /*max_prefix_bytes=*/16);
    EXPECT_EQ(out.prefix, "0123456789abcdef");
    EXPECT_EQ(out.replayed, body);
    EXPECT_EQ(out.replay_nodes_after_prefetch, 1U);
    EXPECT_TRUE(out.same_storage);
    EXPECT_TRUE(out.zero_copy_same_ptr);
    EXPECT_FALSE(out.prefix_valid_after_release);
}

TEST(EdgeFunctionExecutor, PrefetchedRequestBodyMultiNodeFragmentsCoalesceIntoSingleIoBuf) {
    const std::string body = "abcdefghijkl-remaining-body";
    // 3 bytes per transport read forces 4 separate IoBuf nodes for the 12-byte prefix.
    const PrefetchInspectOutcome out = run_prefetch_inspect(body, /*max_body_read_chunk=*/3, /*max_prefix_bytes=*/12);
    EXPECT_EQ(out.prefix, "abcdefghijkl");
    EXPECT_EQ(out.replayed, body);
    // Coalescing replaces the fragmented prefix nodes with one contiguous IoBuf
    // shared by prefix_buf_ and replay_buffer_; releasing prefix_buf_ drops
    // the refcount back to 1.
    EXPECT_EQ(out.replay_nodes_after_prefetch, 1U);
    EXPECT_TRUE(out.same_storage);
    EXPECT_TRUE(out.zero_copy_same_ptr);
    EXPECT_FALSE(out.prefix_valid_after_release);
    EXPECT_EQ(out.replay_use_count_after_release, 1U);
}

TEST(EdgeFunctionExecutor, EdgeFunctionExecutorReleasesPrefixIoBufBeforeEnteringProxy) {
    RouteConfigStore store;
    publish_proxy_route(store);
    EdgeFunctionLibrary library;
    EdgeFunctionsState state;
    add_function(state, library, "first", R"(if (strings.match($req.body, "bad")) { resp.send(403, "no"); })",
                 {mounted_everywhere(1)});
    add_function(state, library, "second", R"(if ($req.body != "hello-world") { resp.send(400, "mismatch"); })",
                 {mounted_everywhere(2)});
    store.set_edge_functions(std::make_shared<EdgeFunctionsState>(std::move(state)));

    struct PrefixReleaseCheckProxy {
        bool prefix_valid_in_proxy = true;
        std::string received_body;
    } check;

    auto proxy_fn = [](void *context, fiber::http::HttpExchange &exchange,
                       const fiber::access_server::CompiledProxyRoute &,
                       fiber::access_server::ProxyExecutionInput input,
                       fiber::access_server::AccessRequestTelemetry &telemetry) noexcept
            -> fiber::async::Task<fiber::access_server::Result<void>> {
        auto &state_ref = *static_cast<PrefixReleaseCheckProxy *>(context);
        state_ref.prefix_valid_in_proxy =
                input.prefetched_body != nullptr && input.prefetched_body->prefix_buf().valid();
        state_ref.received_body.clear();
        for (;;) {
            auto chunk = input.prefetched_body != nullptr ? co_await input.prefetched_body->read_body(64U * 1024U)
                                                          : co_await exchange.read_body(64U * 1024U);
            if (!chunk) {
                co_return std::unexpected(fiber::access_server::Err::from_error(chunk.error()));
            }
            const bool complete = chunk->complete();
            while (const fiber::mem::IoBuf *part = chunk->first_readable()) {
                state_ref.received_body.append(reinterpret_cast<const char *>(part->readable_data()), part->readable());
                chunk->consume_and_compact(part->readable());
            }
            if (complete) {
                break;
            }
        }
        auto sent = co_await telemetry.response_writer().send_header({
                .kind = fiber::http::OutgoingHeaderKind::Final,
                .status_code = 200,
                .body = fiber::http::HttpBodySpec::ContentLength(0),
                .connection_mode = fiber::http::ResponseConnectionMode::Close,
                .end_stream = true,
        });
        if (!sent) {
            co_return std::unexpected(fiber::access_server::Err::from_error(sent.error()));
        }
        co_return fiber::access_server::Result<void>{};
    };

    const std::string response =
            run_request(store, post_body("hello-world"), {}, {},
                        fiber::access_server::AccessProxyAdapter{.context = &check, .execute = proxy_fn});
    EXPECT_NE(response.find(" 200 "), std::string::npos) << response;
    EXPECT_FALSE(check.prefix_valid_in_proxy);
    EXPECT_EQ(check.received_body, "hello-world");
}

} // namespace
