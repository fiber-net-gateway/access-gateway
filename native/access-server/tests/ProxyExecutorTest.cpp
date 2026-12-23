#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <utility>
#include <vector>

#include <dirent.h>

#include <fiber/async/Sleep.h>
#include <fiber/async/Spawn.h>
#include <fiber/async/WaitGroup.h>
#include <fiber/common/util/Base64.h>
#include <fiber/event/EventLoopGroup.h>
#include <fiber/http/ClientHttp2Exchange.h>
#include <fiber/http/Http1Connection.h>
#include <fiber/http/Http2ClientConnection.h>
#include <fiber/http/Server.h>
#include <fiber/http/endpoint/Http1Endpoint.h>
#include <fiber/http/endpoint/Http2Endpoint.h>
#include <fiber/log/LogConfig.h>
#include <fiber/log/LoggerManager.h>
#include <fiber/net/SocketAddress.h>
#include <fiber/net/TcpListener.h>
#include <fiber/net/TcpStream.h>
#include <openssl/sha.h>
#include "HttpTransportStub.h"
#include "JsonAccessLogSupport.h"
#include "config/AccessConfig.h"
#include "config/AccessConfigLimits.h"
#include "execution/AccessRequestHandler.h"
#include "execution/ProxyExecutor.h"
#include "fiber/cat/CatClient.h"
#include "fiber/cat/CatClientConfig.h"
#include "observability/AccessLogChannel.h"
#include "observability/AccessProcessLogging.h"
#include "observability/AccessRequestTelemetry.h"
#include "routing/AccessScriptCompiler.h"
#include "routing/EdgeFunctionLibrary.h"
#include "routing/EdgeFunctionsSnapshot.h"
#include "runtime/AccessScriptRuntime.h"
#include "runtime/RouteConfigStore.h"

#include <unistd.h>

namespace {

using namespace std::chrono_literals;

struct ObservedUpstreamRequest {
    fiber::http::HttpMethod method = fiber::http::HttpMethod::Unknown;
    std::string target;
    std::string host;
    std::string content_length;
    std::string transfer_encoding;
    std::string source;
    std::string client_header;
    std::string attempt_header;
    std::string override_header;
    std::string empty_header;
    std::string origin_host;
    std::string connection;
    std::string upgrade;
    std::string websocket_key;
    std::string websocket_version;
    std::string trace_id;
    std::string parent_span_id;
    std::string span_id;
    std::string trace_parent;
    std::string trace_state;
    std::string body;
    std::uint16_t remote_port = 0;
};

struct UpstreamState {
    struct Response {
        int status = 201;
        std::optional<int> informational_status;
        std::vector<std::pair<std::string, std::string>> headers;
        std::optional<std::string> body;
        std::vector<std::string> body_chunks;
        std::optional<std::size_t> advertised_content_length;
        std::chrono::milliseconds delay{};
        std::chrono::milliseconds body_initial_delay{};
        std::chrono::milliseconds body_chunk_delay{};
        // Holds an incomplete body stream open this long before the fixture
        // aborts it, so an idle-cut fires before the transport ends.
        std::chrono::milliseconds body_tail_delay{};
        bool chunked = false;
        bool websocket = false;
        std::promise<void> *request_received = nullptr;
        std::promise<void> *first_body_chunk_sent = nullptr;
        std::promise<void> *completion = nullptr;
    };

    std::vector<ObservedUpstreamRequest> requests;
    std::string websocket_client_data;
    Response response;
};

struct ServiceSelectorState {
    std::uint16_t port = 0;
    std::string good_host_header;
    std::string bad_host_header;
    std::optional<fiber::http::HttpConnectionGroupKey> good_connection_key;
    std::optional<fiber::http::HttpConnectionGroupKey> bad_connection_key;
    std::size_t select_count = 0;
    std::optional<std::string> expected_cluster_override;
    std::optional<fiber::access_server::ProxyAddressSelectErrorCode> select_error;
    // When set, selections carrying a cluster override fail with this code and
    // override-free selections return the good instance directly.
    std::optional<fiber::access_server::ProxyAddressSelectErrorCode> override_select_error;
    std::vector<std::pair<std::uint64_t, bool>> reports;
};

struct ProxyResolverState {
    std::vector<fiber::net::IpAddress> addresses;
    std::size_t calls = 0;
};

fiber::async::Task<fiber::common::IoResult<std::vector<fiber::net::IpAddress>>>
resolve_proxy_addresses(void *context, std::string_view) noexcept {
    auto &state = *static_cast<ProxyResolverState *>(context);
    ++state.calls;
    co_return state.addresses;
}

struct FallbackPolicyState {
    std::string service;
    std::string configured_cluster;
    std::string requested_cluster;
    std::optional<fiber::access_server::ProxyAddressSelectErrorCode> error;
    bool fallback = true;
};

bool capture_fallback_policy(void *context, std::string_view service, std::string_view configured_cluster,
                             std::string_view requested_cluster,
                             fiber::access_server::ProxyAddressSelectErrorCode error) noexcept {
    auto &state = *static_cast<FallbackPolicyState *>(context);
    state.service = std::string(service);
    state.configured_cluster = std::string(configured_cluster);
    state.requested_cluster = std::string(requested_cluster);
    state.error = error;
    return state.fallback;
}

struct TemplateEvaluationState {
    std::size_t count = 0;
};

fiber::access_server::Result<void> evaluate_counted_template(void *context, fiber::http_script::ScriptExchangeCtx &,
                                                             const fiber::script::Script &, std::string_view expression,
                                                             std::string &output) noexcept {
    ++static_cast<TemplateEvaluationState *>(context)->count;
    if (expression == "'attempt'") {
        output.append("evaluated-once");
        return {};
    }
    if (expression == "'fail'") {
        return std::unexpected(fiber::access_server::Err::from_exception(fiber::access_server::Exception{
                .name = "TEMPLATE_SCRIPT",
                .message = "error exec for template expression: fixture failure",
                .status = 500,
        }));
    }
    return std::unexpected(fiber::access_server::Err::from_exception(fiber::access_server::Exception{
            .name = "TEMPLATE_SCRIPT",
            .message = "error exec for template expression: unexpected test expression",
            .status = 500,
    }));
}

struct CatFrameCapture {
    mutable std::mutex mutex;
    std::vector<std::vector<std::uint8_t>> frames;

    [[nodiscard]] bool contains(std::string_view first, std::string_view second = {}) const {
        std::lock_guard lock(mutex);
        for (const auto &frame: frames) {
            const bool contains_first =
                    std::search(frame.begin(), frame.end(), first.begin(), first.end()) != frame.end();
            const bool contains_second = second.empty() || std::search(frame.begin(), frame.end(), second.begin(),
                                                                       second.end()) != frame.end();
            if (contains_first && contains_second) {
                return true;
            }
        }
        return false;
    }

    // NT1 records are binary: a varint length sits between the close status
    // and the data blob, so '?' matches any single byte in the pattern.
    [[nodiscard]] bool contains_pattern(std::string_view pattern, std::string_view second = {}) const {
        std::lock_guard lock(mutex);
        for (const auto &frame: frames) {
            const bool contains_pattern =
                    std::search(frame.begin(), frame.end(), pattern.begin(), pattern.end(),
                                [](std::uint8_t byte, char expected) {
                                    return expected == '?' || byte == static_cast<std::uint8_t>(expected);
                                }) != frame.end();
            const bool contains_second = second.empty() || std::search(frame.begin(), frame.end(), second.begin(),
                                                                       second.end()) != frame.end();
            if (contains_pattern && contains_second) {
                return true;
            }
        }
        return false;
    }
};

// Scripted downstream input for tests that need the request to arrive in
// staged pieces: each segment becomes available after its delay, so a read
// parked at a segment boundary blocks exactly as it would behind a pausing
// client.
struct PacedInput {
    std::chrono::milliseconds delay{0};
    std::string data;
};

class RecordingTransport final : public fiber::test::HttpTransportStub {
public:
    RecordingTransport(fiber::event::EventLoop &loop, std::string input, std::string &output,
                       bool hold_open_after_input = false, bool fail_writes = false,
                       std::string_view observed_output = {}, std::promise<void> *output_observed = nullptr) :
        loop_(loop), input_(std::move(input)), output_(output), hold_open_after_input_(hold_open_after_input),
        fail_writes_(fail_writes), observed_output_(observed_output), output_observed_(output_observed) {}

    RecordingTransport(fiber::event::EventLoop &loop, std::vector<PacedInput> paced_input, std::string &output) :
        loop_(loop), output_(output), paced_input_(std::move(paced_input)) {}

    fiber::async::Task<fiber::common::IoResult<void>> shutdown(std::chrono::milliseconds) override {
        co_return fiber::common::IoResult<void>{};
    }

    fiber::async::Task<fiber::common::IoResult<void>> wait_readable(std::chrono::milliseconds) override {
        co_return fiber::common::IoResult<void>{};
    }

    fiber::async::Task<fiber::common::IoResult<std::size_t>> readv(std::size_t size, fiber::mem::IoBufChain &out,
                                                                   std::chrono::milliseconds timeout) override {
        if (paced_input_) {
            if (paced_segment_ < paced_input_->size()) {
                const PacedInput &segment = (*paced_input_)[paced_segment_];
                if (paced_offset_ == 0 && segment.delay > std::chrono::milliseconds::zero()) {
                    co_await fiber::async::sleep(segment.delay);
                }
                const std::size_t count = std::min(size, segment.data.size() - paced_offset_);
                if (count == 0) {
                    co_return static_cast<std::size_t>(0);
                }
                auto buffer = fiber::mem::IoBuf::allocate(count);
                if (!buffer) {
                    co_return std::unexpected(fiber::common::IoErr::NoMem);
                }
                std::memcpy(buffer.writable_data(), segment.data.data() + paced_offset_, count);
                buffer.commit(count);
                if (!out.append(std::move(buffer))) {
                    co_return std::unexpected(fiber::common::IoErr::NoMem);
                }
                paced_offset_ += count;
                if (paced_offset_ == segment.data.size()) {
                    ++paced_segment_;
                    paced_offset_ = 0;
                }
                co_return count;
            }
            co_return static_cast<std::size_t>(0);
        }
        if (input_offset_ == input_.size()) {
            if (hold_open_after_input_) {
                // Mirror real transports: a held-open read fails with TimedOut
                // once the caller's deadline elapses. Unbounded (or >10s)
                // reads keep the historical 10s hold followed by EOF.
                co_await fiber::async::sleep(std::min<std::chrono::milliseconds>(timeout, 10s));
                if (timeout <= 10s) {
                    co_return std::unexpected(fiber::common::IoErr::TimedOut);
                }
            }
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
        if (fail_writes_) {
            co_return std::unexpected(fiber::common::IoErr::ConnReset);
        }
        std::array<iovec, 16> iov{};
        const int count = buffers.fill_write_iov(iov.data(), static_cast<int>(iov.size()));
        std::size_t size = 0;
        for (int i = 0; i < count; ++i) {
            const iovec &entry = iov[static_cast<std::size_t>(i)];
            output_.append(static_cast<const char *>(entry.iov_base), entry.iov_len);
            size += entry.iov_len;
        }
        buffers.consume_and_compact(size);
        observe_output();
        co_return size;
    }

    void disconnect() noexcept {
        closed_ = true;
        notify_terminal(fiber::common::IoErr::ConnReset);
    }

    void close() override { closed_ = true; }
    [[nodiscard]] bool valid() const noexcept override { return !closed_; }
    [[nodiscard]] int fd() const noexcept override { return -1; }
    [[nodiscard]] std::string_view negotiated_alpn() const noexcept override { return {}; }
    [[nodiscard]] const fiber::net::SocketAddress &remote_addr() const noexcept override { return remote_addr_; }
    [[nodiscard]] fiber::event::EventLoop &loop() const noexcept override { return loop_; }

private:
    void observe_output() {
        if (!output_observed_ || output_observed_notified_ || observed_output_.empty() ||
            output_.find(observed_output_) == std::string::npos) {
            return;
        }
        output_observed_notified_ = true;
        output_observed_->set_value();
    }

    fiber::event::EventLoop &loop_;
    std::string input_;
    std::string &output_;
    fiber::net::SocketAddress remote_addr_{};
    std::size_t input_offset_ = 0;
    std::optional<std::vector<PacedInput>> paced_input_;
    std::size_t paced_segment_ = 0;
    std::size_t paced_offset_ = 0;
    bool closed_ = false;
    bool hold_open_after_input_ = false;
    bool fail_writes_ = false;
    std::string observed_output_;
    std::promise<void> *output_observed_ = nullptr;
    bool output_observed_notified_ = false;
};

fiber::common::IoResult<std::uint16_t> bound_port(int fd) {
    sockaddr_storage bound{};
    socklen_t length = sizeof(bound);
    if (::getsockname(fd, reinterpret_cast<sockaddr *>(&bound), &length) != 0) {
        return std::unexpected(fiber::common::io_err_from_errno(errno));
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
        auto read = co_await stream.read(data + offset, size - offset, 5s);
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

fiber::async::DetachedTask collect_cat_frames(fiber::net::TcpListener *listener, CatFrameCapture *capture,
                                              std::promise<void> *done) noexcept {
    auto accepted = co_await listener->accept();
    if (!accepted) {
        done->set_value();
        co_return;
    }
    listener->close();
    fiber::net::TcpStream stream(fiber::event::EventLoop::current(), accepted->release_fd(), accepted->take_peer());
    for (;;) {
        std::array<std::uint8_t, 4> prefix{};
        auto prefix_result = co_await read_exact(stream, prefix.data(), prefix.size());
        if (!prefix_result) {
            break;
        }
        const std::size_t payload_size = static_cast<std::size_t>(prefix[0]) << 24U |
                                         static_cast<std::size_t>(prefix[1]) << 16U |
                                         static_cast<std::size_t>(prefix[2]) << 8U | prefix[3];
        if (payload_size == 0 || payload_size > 2 * 1024 * 1024) {
            break;
        }
        std::vector<std::uint8_t> frame(prefix.begin(), prefix.end());
        frame.resize(prefix.size() + payload_size);
        auto payload_result = co_await read_exact(stream, frame.data() + prefix.size(), payload_size);
        if (!payload_result) {
            break;
        }
        std::lock_guard lock(capture->mutex);
        capture->frames.push_back(std::move(frame));
    }
    stream.close();
    done->set_value();
}

bool wait_for_cat_frame(const CatFrameCapture &capture, std::string_view first, std::string_view second = {}) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (capture.contains(first, second)) {
            return true;
        }
        std::this_thread::sleep_for(1ms);
    }
    return capture.contains(first, second);
}

bool wait_for_cat_pattern(const CatFrameCapture &capture, std::string_view pattern, std::string_view second = {}) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (capture.contains_pattern(pattern, second)) {
            return true;
        }
        std::this_thread::sleep_for(1ms);
    }
    return capture.contains_pattern(pattern, second);
}

// Matches a closed provider transaction record: 'T', the length-prefixed
// close status, the data-size varint, then the data blob starting at
// "upstream=". The varint grows from one byte to two once the data crosses
// 127 bytes — which the body-transfer fields did — so both widths are tried.
bool wait_for_provider_closed(const CatFrameCapture &capture, std::string_view close_status, std::string_view second) {
    std::string prefix;
    prefix.push_back('T');
    prefix.push_back(static_cast<char>(close_status.size()));
    prefix.append(close_status);
    return wait_for_cat_pattern(capture, prefix + "?upstream=", second) ||
           wait_for_cat_pattern(capture, prefix + "??upstream=", second);
}

std::string consume_chain(fiber::mem::IoBufChain chain) {
    std::string result;
    while (fiber::mem::IoBuf *part = chain.first_readable()) {
        result.append(reinterpret_cast<const char *>(part->readable_data()), part->readable());
        chain.consume_and_compact(part->readable());
    }
    return result;
}

template<typename Exchange>
fiber::async::Task<fiber::common::IoResult<std::string>> read_body(Exchange &exchange) {
    std::string result;
    for (;;) {
        auto body = co_await exchange.read_body(64 * 1024);
        if (!body) {
            co_return std::unexpected(body.error());
        }
        const bool complete = body->complete();
        result.append(consume_chain(std::move(*body)));
        if (complete) {
            co_return result;
        }
    }
}

fiber::async::DetachedTask collect_access_metrics(fiber::access_server::AccessServerMetrics *metrics,
                                                  std::promise<fiber::common::IoResult<std::string>> *done) {
    auto collected = co_await metrics->collect();
    fiber::common::IoErr error = fiber::common::IoErr::None;
    std::string output;
    if (collected) {
        output = consume_chain(std::move(*collected));
    } else {
        error = collected.error();
    }
    metrics->stop_collecting();
    co_await metrics->wait_for_idle();
    if (error == fiber::common::IoErr::None) {
        done->set_value(std::move(output));
    } else {
        done->set_value(std::unexpected(error));
    }
}

std::string websocket_accept(std::string_view key) {
    std::string source(key);
    source.append("258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
    std::array<std::uint8_t, SHA_DIGEST_LENGTH> digest{};
    if (SHA1(reinterpret_cast<const std::uint8_t *>(source.data()), source.size(), digest.data()) == nullptr) {
        return {};
    }
    std::string accept;
    accept.resize(fiber::util::base64_encoded_size(digest.size()));
    fiber::util::base64_encode_into(digest.data(), digest.size(), accept.data());
    return accept;
}

fiber::async::Task<void> serve_upstream(fiber::http::HttpExchange &exchange, UpstreamState *state) {
    ObservedUpstreamRequest observed;
    observed.method = exchange.method();
    observed.target.assign(exchange.uri().unparsed_uri);
    observed.host.assign(exchange.header("Host"));
    observed.content_length.assign(exchange.header("Content-Length"));
    observed.transfer_encoding.assign(exchange.header("Transfer-Encoding"));
    observed.source.assign(exchange.header("X-Ploto-Source-App"));
    observed.client_header.assign(exchange.header("X-Client"));
    observed.attempt_header.assign(exchange.header("X-Attempt"));
    observed.override_header.assign(exchange.header("X-Override"));
    observed.empty_header.assign(exchange.header("X-Empty"));
    observed.origin_host.assign(exchange.header("Ploto-Origin-Host"));
    observed.connection.assign(exchange.header("Connection"));
    observed.upgrade.assign(exchange.header("Upgrade"));
    observed.websocket_key.assign(exchange.header("Sec-WebSocket-Key"));
    observed.websocket_version.assign(exchange.header("Sec-WebSocket-Version"));
    observed.trace_id.assign(exchange.header("HI-TRACE-ID"));
    observed.parent_span_id.assign(exchange.header("HI-SPAN-ID-PARENT"));
    observed.span_id.assign(exchange.header("HI-SPAN-ID"));
    observed.trace_parent.assign(exchange.header("traceparent"));
    observed.trace_state.assign(exchange.header("tracestate"));
    observed.remote_port = exchange.remote_addr().port();

    auto body = co_await read_body(exchange);
    if (!body) {
        co_return;
    }
    observed.body = std::move(*body);
    state->requests.push_back(std::move(observed));
    if (state->response.request_received) {
        state->response.request_received->set_value();
    }

    if (state->response.delay > 0ms) {
        co_await fiber::async::sleep(state->response.delay);
    }

    if (state->response.websocket) {
        fiber::http::HttpHeaders headers(exchange.pool());
        headers.set("Connection", "Upgrade");
        headers.set("Upgrade", "websocket");
        headers.set("Sec-WebSocket-Accept", websocket_accept(exchange.header("Sec-WebSocket-Key")));
        auto sent = co_await exchange.send_header({
                .kind = fiber::http::OutgoingHeaderKind::Final,
                .status_code = 101,
                .headers = &headers,
                .body = fiber::http::HttpBodySpec::Raw(),
                .end_stream = false,
        });
        if (sent) {
            constexpr std::string_view server_frame = "server-frame";
            (void) co_await exchange.write_all(reinterpret_cast<const std::uint8_t *>(server_frame.data()),
                                               server_frame.size(), false);
            auto client_frame = co_await exchange.read_body(64 * 1024);
            if (client_frame) {
                state->websocket_client_data = consume_chain(std::move(*client_frame));
            }
            (void) co_await exchange.write_all(nullptr, 0, true);
        }
        if (state->response.completion) {
            state->response.completion->set_value();
        }
        co_return;
    }

    const std::string response_body =
            state->response.body.value_or("upstream-" + std::to_string(state->requests.size()));
    std::size_t response_body_size = response_body.size();
    if (!state->response.body_chunks.empty()) {
        response_body_size = 0;
        for (const std::string &chunk: state->response.body_chunks) {
            response_body_size += chunk.size();
        }
    }
    fiber::http::HttpHeaders headers(exchange.pool());
    headers.set("Content-Type", "text/plain");
    for (const auto &[name, value]: state->response.headers) {
        if (!headers.add(name, value)) {
            co_return;
        }
    }
    if (state->response.informational_status) {
        auto informational = co_await exchange.send_header({
                .kind = fiber::http::OutgoingHeaderKind::Informational,
                .status_code = *state->response.informational_status,
                .headers = &headers,
                .end_stream = false,
        });
        if (!informational) {
            co_return;
        }
    }
    const fiber::http::HttpBodySpec body_spec =
            state->response.chunked ? fiber::http::HttpBodySpec::Stream()
                                    : fiber::http::HttpBodySpec::ContentLength(
                                              state->response.advertised_content_length.value_or(response_body_size));
    auto sent = co_await exchange.send_header({
            .kind = fiber::http::OutgoingHeaderKind::Final,
            .status_code = state->response.status,
            .headers = &headers,
            .body = body_spec,
            .end_stream = false,
    });
    if (sent) {
        const bool complete = !state->response.advertised_content_length ||
                              *state->response.advertised_content_length == response_body_size;
        if (state->response.body_chunks.empty()) {
            (void) co_await exchange.write_all(reinterpret_cast<const std::uint8_t *>(response_body.data()),
                                               response_body.size(), complete);
        } else {
            if (state->response.body_initial_delay > 0ms) {
                co_await fiber::async::sleep(state->response.body_initial_delay);
            }
            for (std::size_t i = 0; i < state->response.body_chunks.size(); ++i) {
                if (i > 0 && state->response.body_chunk_delay > 0ms) {
                    co_await fiber::async::sleep(state->response.body_chunk_delay);
                }
                const std::string &chunk = state->response.body_chunks[i];
                const bool end = complete && i + 1 == state->response.body_chunks.size();
                auto written = co_await exchange.write_all(reinterpret_cast<const std::uint8_t *>(chunk.data()),
                                                           chunk.size(), end);
                if (!written) {
                    break;
                }
                if (i == 0 && state->response.first_body_chunk_sent) {
                    state->response.first_body_chunk_sent->set_value();
                }
            }
        }
        if (!complete) {
            if (state->response.body_tail_delay > 0ms) {
                co_await fiber::async::sleep(state->response.body_tail_delay);
            }
            (void) exchange.abort(fiber::common::IoErr::ConnReset);
        }
    }
    if (state->response.completion) {
        state->response.completion->set_value();
    }
}

// A loopback HTTP/1 fixture server plus the bookkeeping needed to tear it down
// safely: the fiber Server must outlive its serve() task, so shutdown() awaits
// this WaitGroup before destroying it.
struct TestHttpServer {
    fiber::http::Server *server = nullptr;
    std::unique_ptr<fiber::async::WaitGroup> serve_tasks = std::make_unique<fiber::async::WaitGroup>();
};

fiber::async::DetachedTask serve_fixture_server(fiber::http::Server *server, fiber::async::WaitGroup *serve_tasks) {
    co_await server->serve();
    serve_tasks->done();
}

fiber::async::DetachedTask start_server(fiber::event::EventLoop *loop, UpstreamState *state,
                                        std::promise<std::uint16_t> *port_promise,
                                        std::promise<TestHttpServer> *server_promise) {
    fiber::http::HttpHandler handler = [state](fiber::http::HttpExchange &exchange) {
        return serve_upstream(exchange, state);
    };
    auto *server = new (std::nothrow) fiber::http::Server(*loop, fiber::http::HttpHandler{});
    if (!server) {
        port_promise->set_value(0);
        server_promise->set_value({});
        co_return;
    }
    auto *endpoint = server->add_endpoint<fiber::http::Http1Endpoint>(fiber::http::Http1Endpoint::Options{
            .address = fiber::net::SocketAddress(fiber::net::IpAddress::loopback_v4(), 0),
            .handler = std::move(handler),
    });
    auto started = endpoint != nullptr ? server->start()
                                       : fiber::common::IoResult<void>(std::unexpected(fiber::common::IoErr::NoMem));
    if (!started) {
        delete server;
        port_promise->set_value(0);
        server_promise->set_value({});
        co_return;
    }
    TestHttpServer running;
    running.server = server;
    running.serve_tasks->add();
    fiber::async::WaitGroup *serve_tasks = running.serve_tasks.get();
    fiber::async::spawn(*loop, [server, serve_tasks] { return serve_fixture_server(server, serve_tasks); });
    port_promise->set_value(endpoint->local_addr().port());
    server_promise->set_value(std::move(running));
}

fiber::async::DetachedTask
run_downstream(fiber::event::EventLoop *loop, const fiber::access_server::RouteConfigStore *store,
               fiber::access_server::AccessProxyAdapter proxy_adapter, std::string request, std::string *output,
               std::promise<void> *done, std::promise<RecordingTransport *> *transport_ready = nullptr,
               bool hold_open_after_input = false, fiber::cat::CatClient *cat_client = nullptr,
               fiber::access_server::AccessRequestScriptAdapter script_adapter = {},
               fiber::access_server::AccessRequestHandlerOptions handler_options = {}, bool fail_writes = false,
               std::string_view observed_output = {}, std::promise<void> *output_observed = nullptr,
               fiber::access_server::AccessServerMetrics::Worker *metrics = nullptr) {
    auto transport = std::make_unique<RecordingTransport>(*loop, std::move(request), *output, hold_open_after_input,
                                                          fail_writes, observed_output, output_observed);
    if (transport_ready) {
        transport_ready->set_value(transport.get());
    }
    fiber::access_server::AccessRequestHandler handler(store->snapshot_provider(), script_adapter, handler_options,
                                                       proxy_adapter);
    fiber::access_server::ClientMetadataResolver client_metadata_resolver(
            fiber::access_server::ClientMetadataResolverOptions{
                    .mode = fiber::access_server::ClientMetadataMode::LegacyHeaders,
            });
    fiber::http::HttpHandler http_handler = [&handler, cat_client, metrics, &client_metadata_resolver](
                                                    fiber::http::HttpExchange &exchange) -> fiber::async::Task<void> {
        fiber::access_server::AccessRequestTelemetry telemetry(exchange, metrics, cat_client,
                                                               &client_metadata_resolver);
        co_await handler.handle(exchange, telemetry);
    };
    fiber::http::Http1Connection connection(std::move(transport), http_handler, {});
    co_await connection.run();
    done->set_value();
}

// Same handler wiring as run_downstream, but feeds the connection staged
// request input so tests can observe how the proxy paces upstream delivery
// while the downstream body is still arriving.
fiber::async::DetachedTask run_paced_downstream(fiber::event::EventLoop *loop,
                                                const fiber::access_server::RouteConfigStore *store,
                                                fiber::access_server::AccessProxyAdapter proxy_adapter,
                                                std::vector<PacedInput> paced_input, std::string *output,
                                                std::promise<void> *done,
                                                fiber::access_server::AccessRequestHandlerOptions options = {}) {
    auto transport = std::make_unique<RecordingTransport>(*loop, std::move(paced_input), *output);
    fiber::access_server::AccessRequestHandler handler(store->snapshot_provider(), {}, options, proxy_adapter);
    fiber::access_server::ClientMetadataResolver client_metadata_resolver(
            fiber::access_server::ClientMetadataResolverOptions{
                    .mode = fiber::access_server::ClientMetadataMode::LegacyHeaders,
            });
    fiber::http::HttpHandler http_handler =
            [&handler, &client_metadata_resolver](fiber::http::HttpExchange &exchange) -> fiber::async::Task<void> {
        fiber::access_server::AccessRequestTelemetry telemetry(exchange, nullptr, nullptr, &client_metadata_resolver);
        co_await handler.handle(exchange, telemetry);
    };
    fiber::http::Http1Connection connection(std::move(transport), http_handler, {});
    co_await connection.run();
    done->set_value();
}

// Serves the access handler over plaintext HTTP/2 with prior knowledge, so the
// extended-CONNECT (RFC 8441) downstream path runs through the real
// ServerHttp2Request parsing without needing TLS material.
fiber::async::DetachedTask
start_h2_downstream(fiber::event::EventLoop *loop, const fiber::access_server::RouteConfigStore *store,
                    fiber::access_server::AccessProxyAdapter proxy_adapter,
                    fiber::access_server::AccessServerMetrics *metrics, std::promise<std::uint16_t> *port_promise,
                    std::promise<TestHttpServer> *server_promise, fiber::cat::CatClient *cat_client = nullptr) {
    fiber::http::HttpHandler handler = [store, proxy_adapter, metrics,
                                        cat_client](fiber::http::HttpExchange &exchange) -> fiber::async::Task<void> {
        fiber::access_server::ClientMetadataResolver client_metadata_resolver(
                fiber::access_server::ClientMetadataResolverOptions{
                        .mode = fiber::access_server::ClientMetadataMode::LegacyHeaders,
                });
        fiber::access_server::AccessRequestTelemetry telemetry(exchange, &metrics->worker(0), cat_client,
                                                               &client_metadata_resolver);
        fiber::access_server::AccessRequestHandler request_handler(store->snapshot_provider(), {}, {}, proxy_adapter);
        co_await request_handler.handle(exchange, telemetry);
    };
    auto *server = new (std::nothrow) fiber::http::Server(*loop, fiber::http::HttpHandler{});
    if (!server) {
        port_promise->set_value(0);
        server_promise->set_value({});
        co_return;
    }
    auto *endpoint = server->add_endpoint<fiber::http::Http2Endpoint>(fiber::http::Http2Endpoint::Options{
            .address = fiber::net::SocketAddress(fiber::net::IpAddress::loopback_v4(), 0),
            .http2 = {.enable_connect_protocol = true},
            .allow_http1 = false,
            .handler = handler,
    });
    auto started = endpoint != nullptr ? server->start()
                                       : fiber::common::IoResult<void>(std::unexpected(fiber::common::IoErr::NoMem));
    if (!started) {
        delete server;
        port_promise->set_value(0);
        server_promise->set_value({});
        co_return;
    }
    TestHttpServer running;
    running.server = server;
    running.serve_tasks->add();
    fiber::async::WaitGroup *serve_tasks = running.serve_tasks.get();
    fiber::async::spawn(*loop, [server, serve_tasks] { return serve_fixture_server(server, serve_tasks); });
    port_promise->set_value(endpoint->local_addr().port());
    server_promise->set_value(std::move(running));
}

struct H2WebSocketClientResult {
    fiber::common::IoErr error = fiber::common::IoErr::None;
    bool extended_connect_enabled = false;
    int status_code = 0;
    std::string accept;
    std::string connection;
    std::string upgrade;
    std::string body;
};

fiber::async::DetachedTask run_h2_websocket_client(fiber::event::EventLoop *loop, std::uint16_t port, bool websocket,
                                                   bool end_stream_request,
                                                   std::promise<H2WebSocketClientResult> *promise) {
    H2WebSocketClientResult result;
    auto connection = std::make_shared<fiber::http::Http2ClientConnection>(*loop);
    auto connected =
            co_await connection->connect(fiber::net::SocketAddress(fiber::net::IpAddress::loopback_v4(), port), 5s);
    if (!connected) {
        result.error = connected.error();
        promise->set_value(std::move(result));
        co_return;
    }

    struct RunState {
        std::atomic_bool done{false};
    };
    auto run_state = std::make_shared<RunState>();
    fiber::async::spawn(*loop, [connection, run_state]() -> fiber::async::DetachedTask {
        (void) co_await connection->wait_closed();
        run_state->done.store(true, std::memory_order_release);
    });

    fiber::mem::BufPool pool;
    fiber::http::ClientHttp2Exchange exchange(*connection, pool);
    for (int i = 0; i < 500; ++i) {
        if (exchange.extended_connect_support() == fiber::http::Http2ExtendedConnectSupport::Enabled) {
            result.extended_connect_enabled = true;
            break;
        }
        co_await fiber::async::sleep(1ms);
    }
    if (!result.extended_connect_enabled) {
        result.error = fiber::common::IoErr::NotSupported;
    } else {
        fiber::http::HttpHeaders headers(pool);
        headers.set("Sec-WebSocket-Version", "13");
        auto sent = co_await exchange.send_request_header(
                {
                        .method = fiber::http::HttpMethod::Connect,
                        .scheme = "http",
                        .authority = "api.example.com",
                        .path = "/proxy",
                        .protocol = websocket ? "websocket" : std::string_view{},
                        .headers = &headers,
                },
                end_stream_request, 2s);
        if (!sent) {
            result.error = sent.error();
        } else {
            auto header = co_await exchange.read_header(2s);
            if (!header) {
                result.error = header.error();
            } else {
                result.status_code = (*header)->status_code;
                result.accept.assign((*header)->headers.get("sec-websocket-accept"));
                result.connection.assign((*header)->headers.get("connection"));
                result.upgrade.assign((*header)->headers.get("upgrade"));

                if (websocket && (*header)->status_code == 200) {
                    static constexpr std::string_view kClientFrame = "client-frame";
                    auto written =
                            co_await exchange.write_all(reinterpret_cast<const std::uint8_t *>(kClientFrame.data()),
                                                        kClientFrame.size(), false, 2s);
                    if (!written) {
                        result.error = written.error();
                    } else {
                        while (result.body.size() < std::string_view("server-frame").size()) {
                            auto body = co_await exchange.read_body(64, 2s);
                            if (!body) {
                                result.error = body.error();
                                break;
                            }
                            const bool complete = body->complete();
                            result.body.append(consume_chain(std::move(*body)));
                            if (complete) {
                                break;
                            }
                        }
                    }
                } else {
                    // No tunnel was established (plain proxy response).
                    auto body = co_await read_body(exchange);
                    if (!body) {
                        result.error = body.error();
                    } else {
                        result.body = std::move(*body);
                    }
                }
            }
        }
    }

    if (exchange.valid()) {
        (void) exchange.abort();
    }
    connection->shutdown();
    for (int i = 0; i < 500 && !run_state->done.load(std::memory_order_acquire); ++i) {
        co_await fiber::async::sleep(1ms);
    }
    promise->set_value(std::move(result));
}

fiber::async::Task<fiber::access_server::Result<void>>
recorded_upstream_failure(void *, fiber::http::HttpExchange &, const fiber::access_server::CompiledProxyRoute &,
                          fiber::access_server::ProxyExecutionInput,
                          fiber::access_server::AccessRequestTelemetry &telemetry) noexcept {
    const fiber::access_server::Exception exception{
            .name = "HTTP_CLIENT_CONNECT_ERROR",
            .message = "cannot connect to upstream",
            .status = 502,
    };
    auto provider = telemetry.start_provider_transaction("fixture-upstream");
    provider.add_upstream("127.0.0.2:8080", 1);
    provider.call_error(exception, "connect", fiber::common::IoErr::ConnRefused);
    co_return std::unexpected(fiber::access_server::Err::from_upstream_exception(exception));
}

fiber::async::Task<fiber::access_server::Result<void>>
local_execution_failure(void *, fiber::http::HttpExchange &, const fiber::access_server::CompiledProxyRoute &,
                        fiber::access_server::ProxyExecutionInput,
                        fiber::access_server::AccessRequestTelemetry &) noexcept {
    co_return std::unexpected(
            fiber::access_server::Err::from_exception(fiber::access_server::Exception::entry_error()));
}

fiber::async::DetachedTask disconnect_after(std::chrono::milliseconds delay, RecordingTransport *transport) {
    co_await fiber::async::sleep(delay);
    transport->disconnect();
}

fiber::async::DetachedTask shutdown(fiber::http::StealableHttp1ConnectionPoolSet *pool, TestHttpServer *running,
                                    std::promise<void> *done) {
    running->server->stop();
    co_await running->server->stop_and_wait();
    co_await running->serve_tasks->join();
    delete running->server;
    running->server = nullptr;
    co_await pool->shutdown_async();
    done->set_value();
}

// Two-server variant for the HTTP/2 downstream tests: stops the fixture
// upstream and the h2 downstream server, then drains the pool exactly once.
fiber::async::DetachedTask shutdown_pair(fiber::http::StealableHttp1ConnectionPoolSet *pool, TestHttpServer *upstream,
                                         TestHttpServer *downstream, std::promise<void> *done) {
    upstream->server->stop();
    co_await upstream->server->stop_and_wait();
    downstream->server->stop();
    co_await downstream->server->stop_and_wait();
    co_await upstream->serve_tasks->join();
    delete upstream->server;
    upstream->server = nullptr;
    co_await downstream->serve_tasks->join();
    delete downstream->server;
    downstream->server = nullptr;
    co_await pool->shutdown_async();
    done->set_value();
}

fiber::access_server::ProjectConfig project_config(std::uint16_t port) {
    fiber::access_server::RouteConfig route;
    route.path = "/proxy";
    route.addresses = {
            std::optional<std::string>("127.0.0.1:" + std::to_string(port)),
    };
    route.max_client_body_size = 64;
    route.timeout_millis = 2000;

    fiber::access_server::ProjectConfig config;
    config.version = 1;
    config.hosts = std::vector<fiber::access_server::HostConfigEntry>{
            fiber::access_server::HostConfigEntry{
                    .pattern = "api.example.com",
                    .strategy = fiber::access_server::HostStrategyConfig{},
            },
    };
    config.routes = std::vector<std::optional<fiber::access_server::RouteConfig>>{
            std::move(route),
    };
    return config;
}

fiber::access_server::ProjectConfig
proxy_response_project_config(std::uint16_t port, std::optional<std::int64_t> max_body = 64, bool flush = true) {
    auto config = project_config(port);
    auto &route = **config.routes->begin();
    route.max_proxy_body_size = max_body;
    route.flush = flush;
    route.response_headers = {
            {.name = "X-Override", .value = "configured"},
            {.name = "X-Empty", .value = ""},
            {.name = "X-Custom", .value = "response-template"},
    };
    return config;
}

fiber::access_server::ProjectConfig service_project_config() {
    fiber::access_server::RouteConfig route;
    route.path = "/proxy";
    route.service = "inventory/gray";
    route.cluster = "stable";
    route.timeout_millis = 2000;

    fiber::access_server::ProjectConfig config;
    config.version = 1;
    config.hosts = std::vector<fiber::access_server::HostConfigEntry>{
            fiber::access_server::HostConfigEntry{
                    .pattern = "api.example.com",
                    .strategy = fiber::access_server::HostStrategyConfig{},
            },
    };
    config.routes = std::vector<std::optional<fiber::access_server::RouteConfig>>{
            std::move(route),
    };
    return config;
}

class TestServiceAddressSelector final : public fiber::access_server::ProxyAddressSelector {
public:
    TestServiceAddressSelector(ServiceSelectorState &state, std::string service, std::string cluster) :
        state_(&state), service_(std::move(service)), cluster_(std::move(cluster)) {}

    std::expected<fiber::access_server::ProxyUpstreamEndpoint, fiber::access_server::ProxyAddressSelectError>
    select_address(std::optional<std::string_view> cluster_override,
                   std::span<const std::uint64_t> excluded_selection_tokens) noexcept override {
        if (state_->override_select_error) {
            ++state_->select_count;
            if (cluster_override) {
                const bool circuit_open = *state_->override_select_error ==
                                          fiber::access_server::ProxyAddressSelectErrorCode::CircuitOpen;
                return std::unexpected(fiber::access_server::ProxyAddressSelectError{
                        .code = *state_->override_select_error,
                        .io_error = fiber::common::IoErr::NotFound,
                        .message = circuit_open ? "service upstream circuit breaker is open"
                                                : "no available service instance",
                });
            }
            return fiber::access_server::ProxyUpstreamEndpoint{
                    .connection_key = &*state_->good_connection_key,
                    .host_header = std::string_view(state_->good_host_header),
                    .provider_name = service_,
                    .selection_token = 2U,
            };
        }
        const bool cluster_override_matches =
                state_->expected_cluster_override
                        ? cluster_override && *cluster_override == *state_->expected_cluster_override
                        : !cluster_override;
        if (service_ != "inventory" || !cluster_override_matches || cluster_ != "stable") {
            return std::unexpected(fiber::access_server::ProxyAddressSelectError{
                    .io_error = fiber::common::IoErr::Invalid,
                    .message = "unexpected service selector input",
            });
        }

        if (state_->select_error) {
            ++state_->select_count;
            const bool circuit_open =
                    *state_->select_error == fiber::access_server::ProxyAddressSelectErrorCode::CircuitOpen;
            return std::unexpected(fiber::access_server::ProxyAddressSelectError{
                    .code = *state_->select_error,
                    .io_error = fiber::common::IoErr::NotFound,
                    .message =
                            circuit_open ? "service upstream circuit breaker is open" : "no available service instance",
            });
        }

        const bool first = state_->select_count++ == 0;
        if (first) {
            if (!excluded_selection_tokens.empty()) {
                return std::unexpected(fiber::access_server::ProxyAddressSelectError{
                        .io_error = fiber::common::IoErr::Invalid,
                        .message = "first selection unexpectedly excluded an instance",
                });
            }
        } else if (excluded_selection_tokens.size() != 1 || excluded_selection_tokens.front() != 1U) {
            return std::unexpected(fiber::access_server::ProxyAddressSelectError{
                    .io_error = fiber::common::IoErr::Invalid,
                    .message = "retry did not exclude the failed instance",
            });
        }
        return fiber::access_server::ProxyUpstreamEndpoint{
                .connection_key = first ? &*state_->bad_connection_key : &*state_->good_connection_key,
                .host_header =
                        first ? std::string_view(state_->bad_host_header) : std::string_view(state_->good_host_header),
                .provider_name = service_,
                .selection_token = first ? 1U : 2U,
        };
    }

    void report_address(fiber::access_server::ProxyUpstreamEndpoint &endpoint, bool success) noexcept override {
        state_->reports.emplace_back(endpoint.selection_token, success);
    }

    [[nodiscard]] std::string_view service_name() const noexcept override { return service_; }

    [[nodiscard]] std::optional<std::string_view> configured_cluster() const noexcept override { return cluster_; }

private:
    ServiceSelectorState *state_ = nullptr;
    std::string service_;
    std::string cluster_;
};

fiber::access_server::ProxyAddressSelectorFactory::Result make_test_service_selector(void *context, std::string service,
                                                                                     std::string cluster) {
    std::shared_ptr<fiber::access_server::ProxyAddressSelector> selector = std::make_shared<TestServiceAddressSelector>(
            *static_cast<ServiceSelectorState *>(context), std::move(service), std::move(cluster));
    return selector;
}

std::size_t count_status(std::string_view response, std::string_view status) {
    std::size_t count = 0;
    std::size_t offset = 0;
    while ((offset = response.find(status, offset)) != std::string_view::npos) {
        ++count;
        offset += status.size();
    }
    return count;
}

std::size_t count_header(std::string_view response, std::string_view header) {
    std::size_t count = 0;
    std::size_t offset = 0;
    while ((offset = response.find(header, offset)) != std::string_view::npos) {
        ++count;
        offset += header.size();
    }
    return count;
}

TEST(ProxyExecutorTest, ReturnsStableRedactedTlsErrorForTrustStoreFailure) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());

    auto config = project_config(443);
    // A named https upstream: the missing trust store is detected before any
    // DNS resolution or dial, so no resolver is needed for this failure path.
    (**config.routes->begin()).addresses = {
            std::optional<std::string>("https://tls-upstream.example:443"),
    };
    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    constexpr std::string_view kMissingCaPath = "/missing/sensitive-upstream-ca.pem";
    fiber::access_server::ProxyExecutorOptions options;
    options.upstream_tls = {
            .verification = fiber::access_server::UpstreamTlsVerificationMode::CustomCa,
            .ca_file = std::string(kMissingCaPath),
    };
    fiber::access_server::ProxyExecutor executor(pool, {}, std::move(options));

    std::promise<void> request_promise;
    auto request_done = request_promise.get_future();
    std::string output;
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Connection: close\r\n\r\n";
    group.start();
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise);
    });
    ASSERT_EQ(request_done.wait_for(5s), std::future_status::ready);
    EXPECT_TRUE(output.starts_with("HTTP/1.1 502 Bad Gateway\r\n"));
    EXPECT_NE(output.find("HTTP_CLIENT_TLS_ERROR"), std::string::npos);
    EXPECT_EQ(output.find(kMissingCaPath), std::string::npos);

    std::promise<void> shutdown_promise;
    auto shutdown_done = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        co_await pool.shutdown_async();
        shutdown_promise.set_value();
    });
    ASSERT_EQ(shutdown_done.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, StreamsJavaCompatibleRequestsAndReusesTheUpstreamConnection) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());

    fiber::net::TcpListener cat_collector(group.at(0));
    ASSERT_TRUE(cat_collector.bind(fiber::net::SocketAddress(fiber::net::IpAddress::loopback_v4(), 0), {}));
    auto cat_port = bound_port(cat_collector.fd());
    ASSERT_TRUE(cat_port);
    fiber::cat::CatClientConfigParams cat_params{
            .app_key = "access-server-test",
            .hostname = "test-host",
            .ip = "127.0.0.1",
            .thread_group_name = "test",
            .thread_id = "0",
            .thread_name = "worker",
    };
    cat_params.bootstrap_collectors.emplace_back(fiber::net::IpAddress::loopback_v4(), *cat_port);
    auto cat_config = fiber::cat::CatClientConfig::create(std::move(cat_params));
    ASSERT_TRUE(cat_config);
    fiber::cat::CatClientOptions cat_options;
    cat_options.enable_heartbeat = false;
    cat_options.enable_system_stats = false;
    cat_options.collector_connect_timeout = 10ms;
    cat_options.collector_write_timeout = 10ms;
    cat_options.reconnect_initial_delay = 10ms;
    cat_options.reconnect_max_delay = 10ms;
    cat_options.shutdown_drain_timeout = 20ms;
    cat_options.aggregation_flush_interval = 10ms;
    auto created_cat_client =
            fiber::cat::CatClient::create(group.at(0), std::move(*cat_config), std::move(cat_options));
    ASSERT_TRUE(created_cat_client);
    std::unique_ptr<fiber::cat::CatClient> cat_client = std::move(*created_cat_client);
    CatFrameCapture cat_capture;
    std::promise<void> cat_capture_done_promise;
    auto cat_capture_done = cat_capture_done_promise.get_future();
    std::promise<bool> cat_started_promise;
    auto cat_started = cat_started_promise.get_future();

    group.start();
    fiber::async::spawn(group.at(0),
                        [&]() { return collect_cat_frames(&cat_collector, &cat_capture, &cat_capture_done_promise); });
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        cat_started_promise.set_value(cat_client->start().has_value());
        co_return;
    });
    ASSERT_EQ(cat_started.wait_for(2s), std::future_status::ready);
    ASSERT_TRUE(cat_started.get());

    UpstreamState upstream_state;
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    auto config = project_config(port);
    auto &route = **config.routes->begin();
    route.rewrite = "/items /?#";
    route.proxy_headers = {
            {.name = "Host", .value = "internal.example:8080"},
            {.name = "Connection", .value = "keep-alive"},
            {.name = "Content-Length", .value = "999"},
            {.name = "X-Override", .value = "configured"},
            {.name = "X-Empty", .value = ""},
            {.name = "X-Ploto-Source-App", .value = "spoofed"},
    };
    route.context = {
            {.name = "tenant", .value = "blue"},
    };
    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(pool);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string requests = "POST /proxy?item=1 HTTP/1.1\r\n"
                           "Host: api_gray.example.com\r\n"
                           "X-Client: first\r\n"
                           "X-Override: incoming\r\n"
                           "X-Empty: incoming\r\n"
                           "HI-TRACE-ID: access-root-1\r\n"
                           "HI-SPAN-ID-PARENT: access-parent-1\r\n"
                           "HI-SPAN-ID: access-span-1\r\n"
                           "traceparent: 00-11111111111111111111111111111111-2222222222222222-01\r\n"
                           "tracestate: vendor=opaque,bnrc=2F0tFt-1tSBej\r\n"
                           "Transfer-Encoding: chunked\r\n\r\n"
                           "3\r\nhel\r\n2\r\nlo\r\n0\r\n\r\n"
                           "POST /proxy?item=2 HTTP/1.1\r\n"
                           "Host: api_gray.example.com\r\n"
                           "X-Client: second\r\n"
                           "X-Override: incoming\r\n"
                           "X-Empty: incoming\r\n"
                           "HI-TRACE-ID: access-root-2\r\n"
                           "HI-SPAN-ID-PARENT: access-parent-2\r\n"
                           "HI-SPAN-ID: access-span-2\r\n"
                           "Content-Length: 5\r\n"
                           "Connection: close\r\n\r\n"
                           "world";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(requests), &output, &request_promise,
                              nullptr, false, cat_client.get(), {}, {.test_mode = true});
    });

    ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);
    ASSERT_EQ(upstream_state.requests.size(), 2U);

    const ObservedUpstreamRequest &first = upstream_state.requests[0];
    EXPECT_EQ(first.method, fiber::http::HttpMethod::Post);
    EXPECT_EQ(first.target, "/items%20/%3F%23?item=1");
    EXPECT_EQ(first.host, "internal.example:8080");
    EXPECT_TRUE(first.content_length.empty());
    EXPECT_EQ(first.transfer_encoding, "chunked");
    EXPECT_EQ(first.source, "orders.unifiedAccess");
    EXPECT_EQ(first.client_header, "first");
    EXPECT_EQ(first.override_header, "configured");
    EXPECT_TRUE(first.empty_header.empty());
    EXPECT_EQ(first.origin_host, "api_gray.example.com");
    EXPECT_TRUE(first.connection.empty());
    EXPECT_EQ(first.trace_id, "access-root-1");
    EXPECT_EQ(first.parent_span_id, "access-span-1");
    EXPECT_FALSE(first.span_id.empty());
    EXPECT_NE(first.span_id, first.parent_span_id);
    EXPECT_EQ(first.trace_parent, "00-11111111111111111111111111111111-2222222222222222-01");
    EXPECT_EQ(first.trace_state, "vendor=opaque,bnrc=2F0tFt-1tSBej-"
                                 "2COt9SEFZWpzngwogq7x4c-1tSBej-aL8nZlUy-1nka5V");
    EXPECT_EQ(first.body, "hello");

    const ObservedUpstreamRequest &second = upstream_state.requests[1];
    EXPECT_EQ(second.target, "/items%20/%3F%23?item=2");
    EXPECT_EQ(second.host, "internal.example:8080");
    EXPECT_EQ(second.content_length, "5");
    EXPECT_TRUE(second.transfer_encoding.empty());
    EXPECT_EQ(second.source, "orders.unifiedAccess");
    EXPECT_EQ(second.client_header, "second");
    EXPECT_EQ(second.trace_id, "access-root-2");
    EXPECT_EQ(second.parent_span_id, "access-span-2");
    EXPECT_FALSE(second.span_id.empty());
    EXPECT_NE(second.span_id, second.parent_span_id);
    EXPECT_NE(second.span_id, first.span_id);
    EXPECT_EQ(second.trace_parent.size(), 55U);
    EXPECT_TRUE(second.trace_parent.starts_with("00-"));
    EXPECT_TRUE(second.trace_parent.ends_with("-01"));
    EXPECT_EQ(second.trace_state, "bnrc=2COt9SEFZWpzngwogq7x4c-1tSBej-aL8nZlUy-1nka5V");
    EXPECT_EQ(second.body, "world");
    EXPECT_NE(first.remote_port, 0);
    EXPECT_EQ(second.remote_port, first.remote_port);
    EXPECT_EQ(count_status(output, "HTTP/1.1 201 Created\r\n"), 2U);
    EXPECT_NE(output.find("upstream-1"), std::string::npos);
    EXPECT_NE(output.find("upstream-2"), std::string::npos);
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "Access.Provider", "&reuse_count=0"));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "Access.Provider", "&reuse_count=1"));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "Access.Provider", "RemoteCall"));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "peerIp=0.0.0.0", "forwardingStatus=not_present"));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "forwardingStatus=not_present", "protocol=h1"));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "Access.Provider", "&uri=/items%20/%3F%23?item=1"));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "Access.Provider", "&uri=/items%20/%3F%23?item=2"));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "Access.Provider", "&req_body_bytes=5&req_body_us="));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "Access.Provider", "&resp_body_bytes=10&resp_body_us="));
    // Fresh-connection attempts carry the connect-acquisition latency between
    // the uri and the reuse count; the reused attempt does not.
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "Access.Provider", "?item=1&connect_us="));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "Access.Provider", "?item=2&reuse_count=1"));
    EXPECT_FALSE(cat_capture.contains("?item=2&connect_us="));
    // Root data uses the space separator; the provider's own data is '&'-joined.
    EXPECT_FALSE(cat_capture.contains(" upstream="));
    EXPECT_FALSE(cat_capture.contains("connection_request_count="));
    EXPECT_FALSE(cat_capture.contains("connection_reuse_count="));
    // Static-address selectors have no Java HostSource counterpart and record
    // no LoadBalance events (all requests in this test use static upstreams).
    EXPECT_FALSE(cat_capture.contains("LoadBalance"));

    const auto run_additional_request = [&](fiber::access_server::AccessProxyAdapter adapter,
                                            std::string &request_output, bool fail_writes = false) {
        std::promise<void> done_promise;
        auto done = done_promise.get_future();
        std::string request = "GET /proxy HTTP/1.1\r\n"
                              "Host: api.example.com\r\n"
                              "Connection: close\r\n\r\n";
        fiber::async::spawn(group.at(0), [&]() {
            return run_downstream(&group.at(0), &store, adapter, std::move(request), &request_output, &done_promise,
                                  nullptr, false, cat_client.get(), {}, {}, fail_writes);
        });
        return done.wait_for(5s) == std::future_status::ready;
    };

    upstream_state.response.status = 503;
    upstream_state.response.body = "upstream-unavailable";
    std::string upstream_503_output;
    ASSERT_TRUE(run_additional_request(executor.adapter(), upstream_503_output));
    EXPECT_TRUE(upstream_503_output.starts_with("HTTP/1.1 503 Service Unavailable\r\n"));
    const std::string root_success{'T', '\x01', '0'};
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "status=503", root_success));
    // The upstream finished the HTTP exchange when it answered 503; the code
    // stays in the data and the provider status remains a success.
    EXPECT_TRUE(wait_for_provider_closed(cat_capture, "0", "&status=503"));
    // The body-less GET still drains the empty request-body marker, so it
    // records zero bytes with a nonzero duration; the 503 body ("upstream-
    // unavailable", 20 bytes) still counts as a piped response body.
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "Access.Provider", "&req_body_bytes=0&req_body_us="));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "Access.Provider", "&resp_body_bytes=20&resp_body_us="));

    auto failed_upstream_config = project_config(port);
    (**failed_upstream_config.routes->begin()).addresses = {
            std::optional<std::string>("127.0.0.2:" + std::to_string(port)),
    };
    fiber::access_server::RouteConfigStore failed_upstream_store;
    auto failed_upstream_published = failed_upstream_store.apply("orders", std::move(failed_upstream_config));
    ASSERT_TRUE(failed_upstream_published) << failed_upstream_published.error().message;
    std::promise<void> upstream_failure_promise;
    auto upstream_failure_done = upstream_failure_promise.get_future();
    std::string upstream_failure_output;
    std::string upstream_failure_request = "GET /proxy HTTP/1.1\r\n"
                                           "Host: api.example.com\r\n"
                                           "Connection: close\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &failed_upstream_store, executor.adapter(),
                              std::move(upstream_failure_request), &upstream_failure_output, &upstream_failure_promise,
                              nullptr, false, cat_client.get());
    });
    ASSERT_EQ(upstream_failure_done.wait_for(5s), std::future_status::ready);
    EXPECT_TRUE(upstream_failure_output.starts_with("HTTP/1.1 502 Bad Gateway\r\n"));
    const std::string root_error{'T', '\x05', 'E', 'R', 'R', 'O', 'R'};
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "CALL_ERROR", root_error));
    // A connect failure is a genuine upstream flow failure: provider -1.
    const std::string provider_closed_failed =
            std::string({'T', '\x02', '-', '1', '?'}) + "upstream=127.0.0.2:" + std::to_string(port);
    EXPECT_TRUE(wait_for_cat_pattern(cat_capture, provider_closed_failed, "CALL_ERROR"));
    EXPECT_TRUE(cat_capture.contains("CALL_ERROR", "HTTP_CLIENT_CONNECT_ERROR"));
    EXPECT_FALSE(cat_capture.contains("FiberException", "HTTP_CLIENT_CONNECT_ERROR"));
    // The failed acquisition still reports the latency spent before failing,
    // ahead of the CALL_ERROR path data.
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "upstream=127.0.0.2:" + std::to_string(port), "&connect_us="));

    std::string response_failure_output;
    ASSERT_TRUE(run_additional_request(
            fiber::access_server::AccessProxyAdapter{
                    .execute = recorded_upstream_failure,
            },
            response_failure_output, true));
    EXPECT_TRUE(response_failure_output.empty());
    // The error page itself failed to write: the write_resp stage event with
    // the error_responder phase replaces the retired root-level ResponseError.
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "CALL_ERROR", "write_resp"));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "error_responder", "conn_reset"));
    EXPECT_FALSE(cat_capture.contains("ResponseError"));
    EXPECT_FALSE(cat_capture.contains("FiberException", "HTTP_CLIENT_CONNECT_ERROR"));

    std::string local_failure_output;
    ASSERT_TRUE(run_additional_request(
            fiber::access_server::AccessProxyAdapter{
                    .execute = local_execution_failure,
            },
            local_failure_output));
    EXPECT_TRUE(local_failure_output.starts_with("HTTP/1.1 403 Forbidden\r\n"));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "FiberException", "ENTRY_ERROR"));
    EXPECT_FALSE(cat_capture.contains("result="));

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    std::promise<void> cat_shutdown_promise;
    auto cat_shutdown = cat_shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        co_await cat_client->shutdown();
        cat_shutdown_promise.set_value();
    });
    ASSERT_EQ(cat_shutdown.wait_for(2s), std::future_status::ready);
    ASSERT_EQ(cat_capture_done.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, ReusesAnUpstreamConnectionAcrossWorkers) {
    fiber::event::EventLoopGroup group(2);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());

    UpstreamState upstream_state;
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    group.start();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", project_config(port));
    ASSERT_TRUE(published) << published.error().message;
    fiber::access_server::ProxyExecutor executor(pool);

    const auto run_request = [&](std::size_t worker_index, std::string &output) {
        std::promise<void> done_promise;
        auto done = done_promise.get_future();
        std::string request = "GET /proxy HTTP/1.1\r\n"
                              "Host: api.example.com\r\n"
                              "Connection: close\r\n\r\n";
        fiber::async::spawn(group.at(worker_index), [&]() {
            return run_downstream(&group.at(worker_index), &store, executor.adapter(), std::move(request), &output,
                                  &done_promise);
        });
        return done.wait_for(5s) == std::future_status::ready;
    };

    std::string first_output;
    ASSERT_TRUE(run_request(0, first_output));
    std::string second_output;
    ASSERT_TRUE(run_request(1, second_output));

    ASSERT_EQ(upstream_state.requests.size(), 2U);
    EXPECT_NE(upstream_state.requests[0].remote_port, 0);
    EXPECT_EQ(upstream_state.requests[1].remote_port, upstream_state.requests[0].remote_port);
    EXPECT_TRUE(first_output.starts_with("HTTP/1.1 201 Created\r\n"));
    EXPECT_TRUE(second_output.starts_with("HTTP/1.1 201 Created\r\n"));

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, RetriesAServiceSelectionBeforeSendingRequestHeaders) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    UpstreamState upstream_state;
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    ServiceSelectorState selector_state{
            .port = port,
            .good_host_header = "127.0.0.1:" + std::to_string(port),
            .bad_host_header = "127.0.0.2:" + std::to_string(port),
            .good_connection_key = fiber::http::HttpConnectionGroupKey::make(
                    "127.0.0.1", port, fiber::http::HttpConnectionGroupKey::Scheme::Http),
            .bad_connection_key = fiber::http::HttpConnectionGroupKey::make(
                    "unreachable.example", port, fiber::http::HttpConnectionGroupKey::Scheme::Http),
    };
    fiber::access_server::AccessScriptCompiler scripts;
    fiber::access_server::RouteConfigStore store(scripts.adapter(),
                                                 fiber::access_server::ProxyAddressSelectorFactory{
                                                         .context = &selector_state,
                                                         .create_service = make_test_service_selector,
                                                 });
    auto config = service_project_config();
    (**config.routes->begin()).proxy_headers = {
            {.name = "X-Attempt", .value = "${'attempt'}"},
    };
    (**config.routes->begin()).context = {
            {.name = "cluster", .value = "canary"},
    };
    selector_state.expected_cluster_override = "canary";
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    ProxyResolverState resolver{
            .addresses = {fiber::net::IpAddress::v4({127, 0, 0, 2}), fiber::net::IpAddress::v4({127, 0, 0, 3})},
    };
    fiber::access_server::ProxyExecutorOptions executor_options;
    executor_options.happy_eyeballs.connection_attempt_delay = 10ms;
    fiber::access_server::ProxyExecutor executor(pool,
                                                 fiber::access_server::ProxyDnsResolver{
                                                         .context = &resolver,
                                                         .resolve = resolve_proxy_addresses,
                                                 },
                                                 executor_options);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Connection: close\r\n\r\n";
    TemplateEvaluationState template_state;
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise,
                              nullptr, false, nullptr,
                              fiber::access_server::AccessRequestScriptAdapter{
                                      .context = &template_state,
                                      .evaluate_template = evaluate_counted_template,
                              });
    });

    ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);
    EXPECT_EQ(selector_state.select_count, 2U);
    EXPECT_EQ(resolver.calls, 1U);
    EXPECT_EQ(template_state.count, 1U);
    EXPECT_EQ(selector_state.reports, (std::vector<std::pair<std::uint64_t, bool>>{
                                              {1, false},
                                              {2, true},
                                      }));
    ASSERT_EQ(upstream_state.requests.size(), 1U);
    EXPECT_EQ(upstream_state.requests[0].host, selector_state.good_host_header);
    EXPECT_EQ(upstream_state.requests[0].attempt_header, "evaluated-once");
    EXPECT_EQ(upstream_state.requests[0].transfer_encoding, "chunked");
    EXPECT_TRUE(upstream_state.requests[0].body.empty());
    EXPECT_EQ(upstream_state.requests[0].trace_parent.size(), 55U);
    EXPECT_TRUE(upstream_state.requests[0].trace_parent.starts_with("00-"));
    EXPECT_TRUE(upstream_state.requests[0].trace_parent.ends_with("-01"));
    EXPECT_EQ(upstream_state.requests[0].trace_state, "bnrc=2COt9SEFZWpzngwogq7x4c-V1lDmE8X");
    EXPECT_EQ(count_status(output, "HTTP/1.1 201 Created\r\n"), 1U);
    EXPECT_NE(output.find("upstream-1"), std::string::npos);

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, PreservesPreConnectSelectionFailureKinds) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    ServiceSelectorState selector_state{
            .select_error = fiber::access_server::ProxyAddressSelectErrorCode::NoHosts,
    };
    fiber::access_server::RouteConfigStore store({}, fiber::access_server::ProxyAddressSelectorFactory{
                                                             .context = &selector_state,
                                                             .create_service = make_test_service_selector,
                                                     });
    auto published = store.apply("orders", service_project_config());
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(pool);
    const auto send_request = [&](fiber::access_server::ProxyAddressSelectErrorCode error_code, std::string &output) {
        selector_state.select_error = error_code;
        std::promise<void> request_promise;
        auto request_future = request_promise.get_future();
        std::string request = "GET /proxy HTTP/1.1\r\n"
                              "Host: api.example.com\r\n"
                              "Connection: close\r\n\r\n";
        fiber::async::spawn(group.at(0), [&]() {
            return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output,
                                  &request_promise);
        });
        return request_future.wait_for(2s) == std::future_status::ready;
    };

    std::string no_hosts_output;
    ASSERT_TRUE(send_request(fiber::access_server::ProxyAddressSelectErrorCode::NoHosts, no_hosts_output));
    EXPECT_NE(no_hosts_output.find("HTTP/1.1 503 Service Unavailable\r\n"), std::string::npos);
    EXPECT_NE(no_hosts_output.find(R"("name":"UPSTREAM_NO_HOSTS")"), std::string::npos);
    EXPECT_EQ(no_hosts_output.find("HTTP_CLIENT_CONNECT_ERROR"), std::string::npos);

    std::string circuit_output;
    ASSERT_TRUE(send_request(fiber::access_server::ProxyAddressSelectErrorCode::CircuitOpen, circuit_output));
    EXPECT_NE(circuit_output.find("HTTP/1.1 503 Service Unavailable\r\n"), std::string::npos);
    EXPECT_NE(circuit_output.find(R"("name":"UPSTREAM_CIRCUIT_BREAK")"), std::string::npos);
    EXPECT_EQ(circuit_output.find("HTTP_CLIENT_CONNECT_ERROR"), std::string::npos);
    EXPECT_EQ(selector_state.select_count, 2U);
    EXPECT_TRUE(selector_state.reports.empty());

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        co_await pool.shutdown_async();
        shutdown_promise.set_value();
    });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, FallsBackToConfiguredClusterWhenOverrideSelectionFails) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());

    UpstreamState upstream_state;
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    group.start();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    ServiceSelectorState selector_state{
            .port = port,
            .good_host_header = "127.0.0.1:" + std::to_string(port),
            .bad_host_header = "127.0.0.2:" + std::to_string(port),
            .good_connection_key = fiber::http::HttpConnectionGroupKey::make(
                    "127.0.0.1", port, fiber::http::HttpConnectionGroupKey::Scheme::Http),
            .bad_connection_key = fiber::http::HttpConnectionGroupKey::make(
                    "unreachable.example", port, fiber::http::HttpConnectionGroupKey::Scheme::Http),
            .override_select_error = fiber::access_server::ProxyAddressSelectErrorCode::NoHosts,
    };
    fiber::access_server::RouteConfigStore store({}, fiber::access_server::ProxyAddressSelectorFactory{
                                                             .context = &selector_state,
                                                             .create_service = make_test_service_selector,
                                                     });
    auto config = service_project_config();
    (**config.routes->begin()).context = {
            {.name = "cluster", .value = "canary"},
    };
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    FallbackPolicyState policy_state;
    fiber::access_server::ProxyExecutorOptions executor_options;
    executor_options.cluster_fallback = fiber::access_server::ProxyClusterFallback{
            .context = &policy_state,
            .should_fallback = capture_fallback_policy,
    };
    fiber::access_server::ProxyExecutor executor(pool, {}, executor_options);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Connection: close\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise);
    });

    ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);
    EXPECT_EQ(count_status(output, "HTTP/1.1 201 Created\r\n"), 1U);
    ASSERT_EQ(upstream_state.requests.size(), 1U);
    EXPECT_EQ(upstream_state.requests[0].host, selector_state.good_host_header);
    // One failed override selection, one configured-cluster selection.
    EXPECT_EQ(selector_state.select_count, 2U);
    EXPECT_EQ(policy_state.service, "inventory");
    EXPECT_EQ(policy_state.configured_cluster, "stable");
    EXPECT_EQ(policy_state.requested_cluster, "canary");
    EXPECT_EQ(policy_state.error, fiber::access_server::ProxyAddressSelectErrorCode::NoHosts);

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, KeepsOverrideFailureWhenFallbackPolicyDeclines) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    ServiceSelectorState selector_state{
            .override_select_error = fiber::access_server::ProxyAddressSelectErrorCode::NoHosts,
    };
    fiber::access_server::RouteConfigStore store({}, fiber::access_server::ProxyAddressSelectorFactory{
                                                             .context = &selector_state,
                                                             .create_service = make_test_service_selector,
                                                     });
    auto config = service_project_config();
    (**config.routes->begin()).context = {
            {.name = "cluster", .value = "canary"},
    };
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    FallbackPolicyState policy_state;
    policy_state.fallback = false;
    fiber::access_server::ProxyExecutorOptions executor_options;
    executor_options.cluster_fallback = fiber::access_server::ProxyClusterFallback{
            .context = &policy_state,
            .should_fallback = capture_fallback_policy,
    };
    fiber::access_server::ProxyExecutor executor(pool, {}, executor_options);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Connection: close\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise);
    });

    ASSERT_EQ(request_future.wait_for(2s), std::future_status::ready);
    EXPECT_NE(output.find("HTTP/1.1 503 Service Unavailable\r\n"), std::string::npos);
    EXPECT_NE(output.find(R"("name":"UPSTREAM_NO_HOSTS")"), std::string::npos);
    EXPECT_EQ(selector_state.select_count, 1U);
    EXPECT_EQ(policy_state.requested_cluster, "canary");
    EXPECT_EQ(policy_state.configured_cluster, "stable");

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        co_await pool.shutdown_async();
        shutdown_promise.set_value();
    });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

// Java ClusteredLoadBalancer.loadBalance records one LoadBalance CAT event per
// selection attempt with tags req/fallback/final and status SUC / "cbt" /
// ERROR; the fallback re-selection stays inside the same event.
TEST(ProxyExecutorTest, RecordsJavaLoadBalanceEventsForClusterSelections) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());

    fiber::net::TcpListener cat_collector(group.at(0));
    ASSERT_TRUE(cat_collector.bind(fiber::net::SocketAddress(fiber::net::IpAddress::loopback_v4(), 0), {}));
    auto cat_port = bound_port(cat_collector.fd());
    ASSERT_TRUE(cat_port);
    fiber::cat::CatClientConfigParams cat_params{
            .app_key = "access-server-test",
            .hostname = "test-host",
            .ip = "127.0.0.1",
            .thread_group_name = "test",
            .thread_id = "0",
            .thread_name = "worker",
    };
    cat_params.bootstrap_collectors.emplace_back(fiber::net::IpAddress::loopback_v4(), *cat_port);
    auto cat_config = fiber::cat::CatClientConfig::create(std::move(cat_params));
    ASSERT_TRUE(cat_config);
    fiber::cat::CatClientOptions cat_options;
    cat_options.enable_heartbeat = false;
    cat_options.enable_system_stats = false;
    cat_options.collector_connect_timeout = 10ms;
    cat_options.collector_write_timeout = 10ms;
    cat_options.reconnect_initial_delay = 10ms;
    cat_options.reconnect_max_delay = 10ms;
    cat_options.shutdown_drain_timeout = 20ms;
    cat_options.aggregation_flush_interval = 10ms;
    auto created_cat_client =
            fiber::cat::CatClient::create(group.at(0), std::move(*cat_config), std::move(cat_options));
    ASSERT_TRUE(created_cat_client);
    std::unique_ptr<fiber::cat::CatClient> cat_client = std::move(*created_cat_client);
    CatFrameCapture cat_capture;
    std::promise<void> cat_capture_done_promise;
    auto cat_capture_done = cat_capture_done_promise.get_future();
    std::promise<bool> cat_started_promise;
    auto cat_started = cat_started_promise.get_future();

    group.start();
    fiber::async::spawn(group.at(0),
                        [&]() { return collect_cat_frames(&cat_collector, &cat_capture, &cat_capture_done_promise); });
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        cat_started_promise.set_value(cat_client->start().has_value());
        co_return;
    });
    ASSERT_EQ(cat_started.wait_for(2s), std::future_status::ready);
    ASSERT_TRUE(cat_started.get());

    UpstreamState upstream_state;
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });
    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    ServiceSelectorState selector_state{
            .port = port,
            .good_host_header = "127.0.0.1:" + std::to_string(port),
            .bad_host_header = "127.0.0.2:" + std::to_string(port),
            .good_connection_key = fiber::http::HttpConnectionGroupKey::make(
                    "127.0.0.1", port, fiber::http::HttpConnectionGroupKey::Scheme::Http),
            .bad_connection_key = fiber::http::HttpConnectionGroupKey::make(
                    "unreachable.example", port, fiber::http::HttpConnectionGroupKey::Scheme::Http),
            .override_select_error = fiber::access_server::ProxyAddressSelectErrorCode::NoHosts,
    };
    fiber::access_server::RouteConfigStore store({}, fiber::access_server::ProxyAddressSelectorFactory{
                                                             .context = &selector_state,
                                                             .create_service = make_test_service_selector,
                                                     });
    auto config = service_project_config();
    (**config.routes->begin()).context = {
            {.name = "cluster", .value = "canary"},
    };
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    FallbackPolicyState policy_state;
    fiber::access_server::ProxyExecutorOptions executor_options;
    executor_options.cluster_fallback = fiber::access_server::ProxyClusterFallback{
            .context = &policy_state,
            .should_fallback = capture_fallback_policy,
    };
    fiber::access_server::ProxyExecutor executor(pool, {}, executor_options);

    // First request: the override selection fails with NoHosts and the decider
    // falls back to the configured cluster — one event, all three tags, SUC.
    std::string fallback_output;
    std::promise<void> fallback_promise;
    auto fallback_future = fallback_promise.get_future();
    std::string fallback_request = "GET /proxy HTTP/1.1\r\n"
                                   "Host: api.example.com\r\n"
                                   "Connection: close\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(fallback_request), &fallback_output,
                              &fallback_promise, nullptr, false, cat_client.get());
    });
    ASSERT_EQ(fallback_future.wait_for(5s), std::future_status::ready);
    EXPECT_EQ(count_status(fallback_output, "HTTP/1.1 201 Created\r\n"), 1U);
    // Event data is '&'-joined in Java addTag order: req, fallback, final. The
    // status string follows the event name in the NT1 record.
    const std::string success_status = std::string("inventory") + std::string{'\x01', '0'};
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "LoadBalance", "req=canary&fallback=stable&final=stable"));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "LoadBalance", success_status));

    // Second request: the override selection fails with CircuitOpen and the
    // policy declines the fallback — same event shape, no fallback tag, final
    // keeps the requested cluster, status "cbt".
    selector_state.override_select_error = fiber::access_server::ProxyAddressSelectErrorCode::CircuitOpen;
    policy_state.fallback = false;
    std::string circuit_output;
    std::promise<void> circuit_promise;
    auto circuit_future = circuit_promise.get_future();
    std::string circuit_request = "GET /proxy HTTP/1.1\r\n"
                                  "Host: api.example.com\r\n"
                                  "Connection: close\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(circuit_request), &circuit_output,
                              &circuit_promise, nullptr, false, cat_client.get());
    });
    ASSERT_EQ(circuit_future.wait_for(5s), std::future_status::ready);
    EXPECT_NE(circuit_output.find("HTTP/1.1 503 Service Unavailable\r\n"), std::string::npos);
    EXPECT_NE(circuit_output.find(R"("name":"UPSTREAM_CIRCUIT_BREAK")"), std::string::npos);
    const std::string circuit_status = std::string("inventory") + std::string{'\x03', 'c', 'b', 't'};
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "LoadBalance", "req=canary&final=canary"));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "LoadBalance", circuit_status));
    // Request one ran two selections (failed override, fallback re-selection)
    // but records a single event; request two ran one selection. Three
    // selections, two LoadBalance events.
    EXPECT_EQ(selector_state.select_count, 3U);

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    std::promise<void> cat_shutdown_promise;
    auto cat_shutdown = cat_shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        co_await cat_client->shutdown();
        cat_shutdown_promise.set_value();
    });
    ASSERT_EQ(cat_shutdown.wait_for(2s), std::future_status::ready);
    ASSERT_EQ(cat_capture_done.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, StopsBeforeConnectionAcquisitionWhenRequestHeadPreparationFails) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    constexpr std::uint16_t kUnusedPort = 1;
    ServiceSelectorState selector_state{
            .port = kUnusedPort,
            .good_host_header = "127.0.0.1:1",
            .bad_host_header = "127.0.0.2:1",
            .good_connection_key = fiber::http::HttpConnectionGroupKey::make(
                    "127.0.0.1", kUnusedPort, fiber::http::HttpConnectionGroupKey::Scheme::Http),
            .bad_connection_key = fiber::http::HttpConnectionGroupKey::make(
                    "127.0.0.2", kUnusedPort, fiber::http::HttpConnectionGroupKey::Scheme::Http),
    };
    fiber::access_server::AccessScriptCompiler scripts;
    fiber::access_server::RouteConfigStore store(scripts.adapter(),
                                                 fiber::access_server::ProxyAddressSelectorFactory{
                                                         .context = &selector_state,
                                                         .create_service = make_test_service_selector,
                                                 });
    auto config = service_project_config();
    (**config.routes->begin()).proxy_headers = {
            {.name = "X-Failure", .value = "${'fail'}"},
    };
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(pool);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Connection: close\r\n\r\n";
    TemplateEvaluationState template_state;
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise,
                              nullptr, false, nullptr,
                              fiber::access_server::AccessRequestScriptAdapter{
                                      .context = &template_state,
                                      .evaluate_template = evaluate_counted_template,
                              });
    });

    ASSERT_EQ(request_future.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(template_state.count, 1U);
    EXPECT_EQ(selector_state.select_count, 1U);
    EXPECT_TRUE(selector_state.reports.empty());
    EXPECT_NE(output.find("HTTP/1.1 500 Internal Server Error\r\n"), std::string::npos);
    EXPECT_NE(output.find("TEMPLATE_SCRIPT"), std::string::npos);

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        co_await pool.shutdown_async();
        shutdown_promise.set_value();
    });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, DoesNotPenalizeUpstreamForDownstreamRequestBodyLimit) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    UpstreamState upstream_state;
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    ServiceSelectorState selector_state{
            .port = port,
            .good_host_header = "127.0.0.1:" + std::to_string(port),
            .bad_host_header = "127.0.0.2:" + std::to_string(port),
            .good_connection_key = fiber::http::HttpConnectionGroupKey::make(
                    "127.0.0.1", port, fiber::http::HttpConnectionGroupKey::Scheme::Http),
            .bad_connection_key = fiber::http::HttpConnectionGroupKey::make(
                    "127.0.0.2", port, fiber::http::HttpConnectionGroupKey::Scheme::Http),
    };
    fiber::access_server::RouteConfigStore store({}, fiber::access_server::ProxyAddressSelectorFactory{
                                                             .context = &selector_state,
                                                             .create_service = make_test_service_selector,
                                                     });
    auto config = service_project_config();
    (**config.routes->begin()).max_client_body_size = 4;
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(pool);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string request = "POST /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Transfer-Encoding: chunked\r\n"
                          "Connection: close\r\n\r\n"
                          "5\r\nhello\r\n0\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise);
    });

    ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);
    EXPECT_EQ(selector_state.reports, (std::vector<std::pair<std::uint64_t, bool>>{
                                              {1, false},
                                      }));
    EXPECT_NE(output.find("HTTP/1.1 413 Payload Too Large\r\n"), std::string::npos);

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, BridgesJavaCompatibleResponseHeadersAndBody) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    UpstreamState upstream_state{
            .response =
                    {
                            .status = 202,
                            .headers =
                                    {
                                            {"Location", "http://127.0.0.1/next?q=1"},
                                            {"Refresh", "5;url=http://127.0.0.1/refresh"},
                                            {"Proxy-Authenticate", "upstream-secret"},
                                            {"X-Upstream", "kept"},
                                            {"X-Override", "upstream"},
                                            {"X-Empty", "upstream"},
                                    },
                            .body = "bridge-body",
                    },
    };
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", proxy_response_project_config(port));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(pool);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "X-Forwarded-Proto: https\r\n"
                          "Connection: close\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise);
    });

    ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);
    EXPECT_NE(output.find("HTTP/1.1 202 Accepted\r\n"), std::string::npos);
    EXPECT_NE(output.find("Location: https://api.example.com/next?q=1\r\n"), std::string::npos);
    EXPECT_NE(output.find("Refresh: 5;url=https://api.example.com/refresh\r\n"), std::string::npos);
    EXPECT_NE(output.find("X-Upstream: kept\r\n"), std::string::npos);
    EXPECT_NE(output.find("X-Override: configured\r\n"), std::string::npos);
    EXPECT_NE(output.find("X-Custom: response-template\r\n"), std::string::npos);
    EXPECT_NE(output.find("X-Accel-Buffering: no\r\n"), std::string::npos);
    EXPECT_NE(output.find("Content-Length: 11\r\n"), std::string::npos);
    EXPECT_EQ(output.find("Proxy-Authenticate:"), std::string::npos);
    EXPECT_EQ(output.find("X-Empty:"), std::string::npos);
    EXPECT_EQ(output.find("X-Override: upstream\r\n"), std::string::npos);
    EXPECT_EQ(count_header(output, "X-Override:"), 1U);
    EXPECT_NE(output.find("bridge-body"), std::string::npos) << output;

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

// proxy_headers Host: ${$req.host} forwards the validated request host the way nginx
// forwards $host — lower case and without the client's port — where ${$header.host} would
// pass the raw spelling through to a service that selects its environment by Host suffix.
// The Java-compatible project matching still accepts a malformed port, but the rejected
// constant renders empty, so that header is skipped and the upstream sees the selected
// endpoint's own Host.
TEST(ProxyExecutorTest, ForwardsNormalizedReqHostAsUpstreamHost) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    UpstreamState upstream_state;
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    auto config = project_config(port);
    (**config.routes->begin()).proxy_headers = {
            {.name = "Host", .value = "${$req.host}"},
    };
    fiber::access_server::AccessScriptCompiler scripts;
    fiber::access_server::AccessScriptRuntime script_runtime;
    fiber::access_server::RouteConfigStore store(scripts.adapter());
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(pool);
    const auto proxy = [&](std::string host) {
        std::string output;
        std::promise<void> request_promise;
        auto request_future = request_promise.get_future();
        std::string request = "GET /proxy HTTP/1.1\r\nHost: " + host + "\r\nConnection: close\r\n\r\n";
        fiber::async::spawn(group.at(0), [&]() {
            return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output,
                                  &request_promise, nullptr, false, nullptr, script_runtime.request_adapter());
        });
        return request_future.wait_for(5s);
    };

    ASSERT_EQ(proxy("API.Example.COM:8080"), std::future_status::ready);
    ASSERT_EQ(proxy("api.example.com:abc"), std::future_status::ready);
    ASSERT_EQ(upstream_state.requests.size(), 2U);
    EXPECT_EQ(upstream_state.requests[0].host, "api.example.com");
    EXPECT_EQ(upstream_state.requests[1].host, "127.0.0.1:" + std::to_string(port));

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, FlushControlsCrossReadResponseBodyAggregation) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    constexpr std::string_view first_chunk = "first-flush-chunk";
    constexpr std::string_view second_chunk = "second-flush-chunk";
    UpstreamState upstream_state{
            .response =
                    {
                            .body_chunks = {std::string(first_chunk), std::string(second_chunk)},
                            .body_initial_delay = 50ms,
                            .body_chunk_delay = 500ms,
                            .chunked = true,
                    },
    };
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    fiber::access_server::ProxyExecutor executor(pool);
    for (const bool flush: {false, true}) {
        fiber::access_server::RouteConfigStore store;
        auto published = store.apply("orders", proxy_response_project_config(port, 64, flush));
        ASSERT_TRUE(published) << published.error().message;

        std::string output;
        std::promise<void> first_chunk_sent_promise;
        std::promise<void> output_observed_promise;
        std::promise<void> request_promise;
        auto first_chunk_sent = first_chunk_sent_promise.get_future();
        auto output_observed = output_observed_promise.get_future();
        auto request_done = request_promise.get_future();
        upstream_state.response.first_body_chunk_sent = &first_chunk_sent_promise;
        std::string request = "GET /proxy HTTP/1.1\r\n"
                              "Host: api.example.com\r\n"
                              "Connection: close\r\n\r\n";
        fiber::async::spawn(group.at(0), [&]() {
            return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output,
                                  &request_promise, nullptr, false, nullptr, {}, {}, false, first_chunk,
                                  &output_observed_promise);
        });

        ASSERT_EQ(first_chunk_sent.wait_for(2s), std::future_status::ready);
        if (flush) {
            EXPECT_EQ(output_observed.wait_for(300ms), std::future_status::ready);
        } else {
            EXPECT_EQ(output_observed.wait_for(100ms), std::future_status::timeout);
        }
        ASSERT_EQ(request_done.wait_for(2s), std::future_status::ready);
        upstream_state.response.first_body_chunk_sent = nullptr;
        EXPECT_EQ(output_observed.wait_for(0ms), std::future_status::ready);
        EXPECT_NE(output.find(first_chunk), std::string::npos);
        EXPECT_NE(output.find(second_chunk), std::string::npos);
        if (flush) {
            EXPECT_NE(output.find("X-Accel-Buffering: no\r\n"), std::string::npos);
        } else {
            EXPECT_EQ(output.find("X-Accel-Buffering:"), std::string::npos);
        }
    }

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, UpstreamAccelBufferingOverridesRouteFlushAndPassesThrough) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    constexpr std::string_view first_chunk = "first-accel-chunk";
    constexpr std::string_view second_chunk = "second-accel-chunk";
    UpstreamState upstream_state{
            .response =
                    {
                            .body_chunks = {std::string(first_chunk), std::string(second_chunk)},
                            .body_initial_delay = 50ms,
                            .body_chunk_delay = 500ms,
                            .chunked = true,
                    },
    };
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    struct Case {
        const char *name;
        bool route_flush;
        std::vector<std::pair<std::string, std::string>> upstream_headers;
        bool expect_flush;
        std::vector<std::string> expect_downstream_lines;
        std::size_t expect_header_count;
    };
    const std::vector<Case> cases = {
            {
                    .name = "upstream_no_overrides_route_false",
                    .route_flush = false,
                    .upstream_headers = {{"X-Accel-Buffering", "no"}},
                    .expect_flush = true,
                    .expect_downstream_lines = {"X-Accel-Buffering: no\r\n"},
                    .expect_header_count = 1U,
            },
            {
                    .name = "upstream_uppercase_NO_overrides_route_false",
                    .route_flush = false,
                    .upstream_headers = {{"X-Accel-Buffering", "NO"}},
                    .expect_flush = true,
                    .expect_downstream_lines = {"X-Accel-Buffering: NO\r\n"},
                    .expect_header_count = 1U,
            },
            {
                    .name = "upstream_yes_overrides_route_true",
                    .route_flush = true,
                    .upstream_headers = {{"X-Accel-Buffering", "yes"}},
                    .expect_flush = false,
                    .expect_downstream_lines = {"X-Accel-Buffering: yes\r\n"},
                    .expect_header_count = 1U,
            },
            {
                    .name = "upstream_uppercase_YES_overrides_route_true",
                    .route_flush = true,
                    .upstream_headers = {{"X-Accel-Buffering", "YES"}},
                    .expect_flush = false,
                    .expect_downstream_lines = {"X-Accel-Buffering: YES\r\n"},
                    .expect_header_count = 1U,
            },
            {
                    .name = "upstream_invalid_falls_back_to_route_true_and_passes_through",
                    .route_flush = true,
                    .upstream_headers = {{"X-Accel-Buffering", "invalid"}},
                    .expect_flush = true,
                    .expect_downstream_lines = {"X-Accel-Buffering: invalid\r\n"},
                    .expect_header_count = 1U,
            },
            {
                    .name = "upstream_invalid_falls_back_to_route_false_and_passes_through",
                    .route_flush = false,
                    .upstream_headers = {{"X-Accel-Buffering", "invalid"}},
                    .expect_flush = false,
                    .expect_downstream_lines = {"X-Accel-Buffering: invalid\r\n"},
                    .expect_header_count = 1U,
            },
            {
                    .name = "multiple_headers_last_valid_yes_wins",
                    .route_flush = false,
                    .upstream_headers = {{"X-Accel-Buffering", "no"}, {"X-Accel-Buffering", "yes"}},
                    .expect_flush = false,
                    .expect_downstream_lines = {"X-Accel-Buffering: no\r\n", "X-Accel-Buffering: yes\r\n"},
                    .expect_header_count = 2U,
            },
            {
                    .name = "multiple_headers_last_valid_no_wins_over_trailing_invalid",
                    .route_flush = false,
                    .upstream_headers = {{"X-Accel-Buffering", "yes"},
                                         {"X-Accel-Buffering", "no"},
                                         {"X-Accel-Buffering", "bogus"}},
                    .expect_flush = true,
                    .expect_downstream_lines = {"X-Accel-Buffering: yes\r\n", "X-Accel-Buffering: no\r\n",
                                                "X-Accel-Buffering: bogus\r\n"},
                    .expect_header_count = 3U,
            },
    };

    fiber::access_server::ProxyExecutor executor(pool);
    for (const Case &test_case: cases) {
        SCOPED_TRACE(test_case.name);
        upstream_state.response.headers = test_case.upstream_headers;
        fiber::access_server::RouteConfigStore store;
        auto published = store.apply("orders", proxy_response_project_config(port, 64, test_case.route_flush));
        ASSERT_TRUE(published) << published.error().message;

        std::string output;
        std::promise<void> first_chunk_sent_promise;
        std::promise<void> output_observed_promise;
        std::promise<void> request_promise;
        auto first_chunk_sent = first_chunk_sent_promise.get_future();
        auto output_observed = output_observed_promise.get_future();
        auto request_done = request_promise.get_future();
        upstream_state.response.first_body_chunk_sent = &first_chunk_sent_promise;
        std::string request = "GET /proxy HTTP/1.1\r\n"
                              "Host: api.example.com\r\n"
                              "Connection: close\r\n\r\n";
        fiber::async::spawn(group.at(0), [&]() {
            return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output,
                                  &request_promise, nullptr, false, nullptr, {}, {}, false, first_chunk,
                                  &output_observed_promise);
        });

        ASSERT_EQ(first_chunk_sent.wait_for(2s), std::future_status::ready);
        if (test_case.expect_flush) {
            EXPECT_EQ(output_observed.wait_for(300ms), std::future_status::ready);
        } else {
            EXPECT_EQ(output_observed.wait_for(100ms), std::future_status::timeout);
        }
        ASSERT_EQ(request_done.wait_for(2s), std::future_status::ready);
        upstream_state.response.first_body_chunk_sent = nullptr;
        EXPECT_EQ(output_observed.wait_for(0ms), std::future_status::ready);
        EXPECT_NE(output.find(first_chunk), std::string::npos);
        EXPECT_NE(output.find(second_chunk), std::string::npos);
        EXPECT_EQ(count_header(output, "X-Accel-Buffering:"), test_case.expect_header_count) << output;
        for (const std::string &expected_line: test_case.expect_downstream_lines) {
            EXPECT_NE(output.find(expected_line), std::string::npos) << output;
        }
    }

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

// Raw HTTP/1 upstream for request-direction pacing tests: it accumulates the
// raw request bytes as they arrive, signals head_received once the request
// head is drained and first_body_byte the moment any byte lands after the
// head's blank line, then answers a fixed response once the terminal chunk
// arrives (or the read side ends). Every promise is satisfied on every exit
// path so a failed accept cannot hang the test futures.
fiber::async::DetachedTask serve_request_timing_upstream(fiber::net::TcpListener *listener,
                                                         std::promise<void> *head_received,
                                                         std::promise<void> *first_body_byte,
                                                         std::promise<std::string> *raw_request,
                                                         std::promise<void> *done) noexcept {
    bool head_signalled = false;
    bool body_signalled = false;
    const auto signal_head = [&]() {
        if (!head_signalled) {
            head_signalled = true;
            head_received->set_value();
        }
    };
    const auto signal_body = [&]() {
        if (!body_signalled) {
            body_signalled = true;
            first_body_byte->set_value();
        }
    };

    auto accepted = co_await listener->accept();
    if (!accepted) {
        signal_head();
        signal_body();
        raw_request->set_value({});
        done->set_value();
        co_return;
    }
    listener->close();
    fiber::net::TcpStream stream(fiber::event::EventLoop::current(), accepted->release_fd(), accepted->take_peer());

    std::string raw;
    std::size_t head_end = std::string::npos;
    for (;;) {
        std::array<std::uint8_t, 4096> buffer{};
        auto read = co_await stream.read(buffer.data(), buffer.size(), 5s);
        if (!read || *read == 0) {
            break;
        }
        raw.append(reinterpret_cast<const char *>(buffer.data()), *read);
        if (head_end == std::string::npos) {
            head_end = raw.find("\r\n\r\n");
            if (head_end != std::string::npos) {
                signal_head();
            }
        }
        if (head_end != std::string::npos && raw.size() > head_end + 4) {
            signal_body();
        }
        if (head_end != std::string::npos && raw.find("0\r\n\r\n", head_end + 4) != std::string::npos) {
            break;
        }
    }

    const std::string_view response = "HTTP/1.1 200 OK\r\n"
                                      "Content-Type: text/plain\r\n"
                                      "Content-Length: 2\r\n"
                                      "Connection: close\r\n"
                                      "\r\nok";
    (void) co_await stream.write(response.data(), response.size(), 5s);
    co_await fiber::async::sleep(50ms);
    stream.close();
    signal_head();
    signal_body();
    raw_request->set_value(std::move(raw));
    done->set_value();
}

// The route flush knob also governs request-body forwarding, mirroring the
// response pipe: with the default (aggregating) mode a paused downloader
// below the low-water mark delivers nothing upstream until the body
// completes, and separate downstream chunks coalesce into one upstream
// chunked frame; with flush:true each downstream chunk is framed and
// forwarded as soon as it arrives.
TEST(ProxyExecutorTest, FlushControlsCrossReadRequestBodyAggregation) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    fiber::access_server::ProxyExecutor executor(pool);
    for (const bool flush: {false, true}) {
        fiber::net::TcpListener listener(group.at(0));
        ASSERT_TRUE(listener.bind(fiber::net::SocketAddress(fiber::net::IpAddress::loopback_v4(), 0), {}));
        auto port = bound_port(listener.fd());
        ASSERT_TRUE(port);

        std::promise<void> head_received_promise;
        std::promise<void> first_body_byte_promise;
        std::promise<std::string> raw_request_promise;
        std::promise<void> upstream_done_promise;
        auto head_received = head_received_promise.get_future();
        auto first_body_byte = first_body_byte_promise.get_future();
        auto raw_request = raw_request_promise.get_future();
        auto upstream_done = upstream_done_promise.get_future();
        fiber::async::spawn(group.at(0), [&]() {
            return serve_request_timing_upstream(&listener, &head_received_promise, &first_body_byte_promise,
                                                 &raw_request_promise, &upstream_done_promise);
        });

        auto config = project_config(*port);
        auto &route = **config.routes->begin();
        route.flush = flush;
        fiber::access_server::RouteConfigStore store;
        auto published = store.apply("orders", std::move(config));
        ASSERT_TRUE(published) << published.error().message;

        std::string output;
        std::promise<void> request_promise;
        auto request_done = request_promise.get_future();
        // The first body chunk lands in its own transport read shortly after
        // the head so the downstream read_body returns it alone, while the
        // second half and its terminal chunk only become readable 600ms
        // later. The flush:false window below then observes the pipe parked
        // in a read with buffered data below the low-water mark. Keeping the
        // first chunk in the head's segment would instead park inside the
        // downstream read_body itself, which aggregates up to one transport
        // read per call regardless of the flush knob.
        std::vector<PacedInput> paced_input = {
                PacedInput{.delay = 0ms,
                           .data = "POST /proxy HTTP/1.1\r\n"
                                   "Host: api.example.com\r\n"
                                   "Transfer-Encoding: chunked\r\n"
                                   "Connection: close\r\n"
                                   "\r\n"},
                PacedInput{.delay = 50ms, .data = "5\r\nhello\r\n"},
                PacedInput{.delay = 600ms, .data = "6\r\nworld!\r\n0\r\n\r\n"},
        };
        fiber::async::spawn(group.at(0), [&]() {
            return run_paced_downstream(&group.at(0), &store, executor.adapter(), std::move(paced_input), &output,
                                        &request_promise);
        });

        ASSERT_EQ(head_received.wait_for(2s), std::future_status::ready);
        if (flush) {
            EXPECT_EQ(first_body_byte.wait_for(300ms), std::future_status::ready);
        } else {
            EXPECT_EQ(first_body_byte.wait_for(300ms), std::future_status::timeout);
        }
        ASSERT_EQ(request_done.wait_for(5s), std::future_status::ready);
        EXPECT_NE(output.find("HTTP/1.1 200 OK\r\n"), std::string::npos) << output;

        ASSERT_EQ(upstream_done.wait_for(5s), std::future_status::ready);
        const std::string raw = raw_request.get();
        EXPECT_NE(raw.find("hello"), std::string::npos) << raw;
        EXPECT_NE(raw.find("world!"), std::string::npos) << raw;
        if (flush) {
            EXPECT_NE(raw.find("5\r\nhello\r\n"), std::string::npos) << raw;
        } else {
            EXPECT_EQ(raw.find("5\r\nhello\r\n"), std::string::npos) << raw;
            EXPECT_NE(raw.find("b\r\nhelloworld!\r\n0\r\n\r\n"), std::string::npos) << raw;
        }
    }

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        co_await pool.shutdown_async();
        shutdown_promise.set_value();
    });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, SplicesHandlerPrefetchedBodyIntoTheUpstreamRequest) {
    // End-to-end for the body-phase splice (design §7), in two rounds against
    // real upstreams:
    //  A) fail-close: the mounted request_body-phase function raises, proving
    //     the handler entered the buffering branch and EXECUTED the function
    //     (only the body chain is mounted).
    //  B) fail-open pass-through: the same gates pass, so the prefetch also
    //     happened, and the real request-body pipe must forward the
    //     prefetched bytes upstream with correct framing — the only path
    //     those bytes can take is the splice.
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    const auto mount_body_function = [](fiber::access_server::RouteConfigStore &store, std::string_view source) {
        fiber::access_server::EdgeFunctionLibrary library;
        fiber::access_server::EdgeFunctionsState state;
        auto compiled = library.compile(source);
        EXPECT_TRUE(compiled.has_value()) << (compiled ? "" : compiled.error().message);
        if (!compiled) {
            return;
        }
        state.total_script_bytes += source.size();
        state.programs.push_back(std::make_shared<fiber::access_server::EdgeFunctionProgram>(std::move(*compiled)));
        fiber::access_server::EdgeFunctionIndexEntry entry;
        entry.name = "probe";
        entry.projects = fiber::access_server::EdgeFunctionProjectsSelector{.include = {"*"}};
        state.index.functions.push_back(std::move(entry));
        store.set_edge_functions(std::make_shared<fiber::access_server::EdgeFunctionsState>(std::move(state)));
    };
    const auto publish_route = [&](fiber::access_server::RouteConfigStore &store, std::uint16_t port) {
        auto config = project_config(port);
        auto published = store.apply("orders", std::move(config));
        ASSERT_TRUE(published) << published.error().message;
    };
    const auto paced_chunked_post = [] {
        return std::vector<PacedInput>{
                PacedInput{.delay = 0ms,
                           .data = "POST /proxy HTTP/1.1\r\n"
                                   "Host: api.example.com\r\n"
                                   "Content-Type: application/json\r\n"
                                   "Transfer-Encoding: chunked\r\n"
                                   "Connection: close\r\n"
                                   "\r\n"},
                PacedInput{.delay = 50ms, .data = "5\r\nhello\r\n"},
                PacedInput{.delay = 100ms, .data = "6\r\nworld!\r\n0\r\n\r\n"},
        };
    };

    fiber::access_server::ProxyExecutor executor(pool);
    fiber::access_server::AccessRequestHandlerOptions fail_close_options;
    fail_close_options.edge_function_fail_close = true;

    // Round A: the function executes and raises; fail-close must reject.
    {
        fiber::net::TcpListener listener(group.at(0));
        ASSERT_TRUE(listener.bind(fiber::net::SocketAddress(fiber::net::IpAddress::loopback_v4(), 0), {}));
        auto port = bound_port(listener.fd());
        ASSERT_TRUE(port);

        std::promise<void> head_received_promise;
        std::promise<void> first_body_byte_promise;
        std::promise<std::string> raw_request_promise;
        std::promise<void> upstream_done_promise;
        auto upstream_done = upstream_done_promise.get_future();
        fiber::async::spawn(group.at(0), [&]() {
            return serve_request_timing_upstream(&listener, &head_received_promise, &first_body_byte_promise,
                                                 &raw_request_promise, &upstream_done_promise);
        });

        fiber::access_server::RouteConfigStore store;
        publish_route(store, *port);
        // ctx.report with a non-string argument raises inside the VM.
        mount_body_function(store, "ctx.report(1, \"boom\"); return true;");

        std::string output;
        std::promise<void> request_promise;
        auto request_done = request_promise.get_future();
        fiber::async::spawn(group.at(0), [&]() {
            return run_paced_downstream(&group.at(0), &store, executor.adapter(), paced_chunked_post(), &output,
                                        &request_promise, fail_close_options);
        });
        ASSERT_EQ(request_done.wait_for(5s), std::future_status::ready);
        EXPECT_NE(output.find(" 503 "), std::string::npos) << output;
        // Fail-close rejects before the proxy connects, so no upstream ever
        // arrives: close the listener (on its loop) to release the parked
        // accept.
        fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
            listener.close();
            co_return;
        });
        ASSERT_EQ(upstream_done.wait_for(5s), std::future_status::ready);
    }

    // Round B: pass-through; the spliced bytes must arrive upstream whole.
    {
        fiber::net::TcpListener listener(group.at(0));
        ASSERT_TRUE(listener.bind(fiber::net::SocketAddress(fiber::net::IpAddress::loopback_v4(), 0), {}));
        auto port = bound_port(listener.fd());
        ASSERT_TRUE(port);

        std::promise<void> head_received_promise;
        std::promise<void> first_body_byte_promise;
        std::promise<std::string> raw_request_promise;
        std::promise<void> upstream_done_promise;
        auto upstream_done = upstream_done_promise.get_future();
        auto raw_request = raw_request_promise.get_future();
        fiber::async::spawn(group.at(0), [&]() {
            return serve_request_timing_upstream(&listener, &head_received_promise, &first_body_byte_promise,
                                                 &raw_request_promise, &upstream_done_promise);
        });

        fiber::access_server::RouteConfigStore store;
        publish_route(store, *port);
        // Evaluate $req.body so the prefix is prefetched, then pass through.
        mount_body_function(store, "return length($req.body) > 0;");

        std::string output;
        std::promise<void> request_promise;
        auto request_done = request_promise.get_future();
        fiber::async::spawn(group.at(0), [&]() {
            return run_paced_downstream(&group.at(0), &store, executor.adapter(), paced_chunked_post(), &output,
                                        &request_promise);
        });
        ASSERT_EQ(request_done.wait_for(5s), std::future_status::ready);
        EXPECT_NE(output.find("HTTP/1.1 200 OK\r\n"), std::string::npos) << output;

        ASSERT_EQ(upstream_done.wait_for(5s), std::future_status::ready);
        const std::string raw = raw_request.get();
        // Default aggregation coalesces the spliced bytes into one chunk.
        EXPECT_NE(raw.find("b\r\nhelloworld!\r\n0\r\n\r\n"), std::string::npos) << raw;
    }

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        co_await pool.shutdown_async();
        shutdown_promise.set_value();
    });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

// A raw HTTP/1 upstream whose chunked framing deliberately crosses transport
// read boundaries: the response headers arrive alone, the chunk-size line is
// split mid-line, and the payload of the already-parsed chunk arrives only in a
// later read. Regression guard for ClientHttp1Exchange::read_body returning an
// empty, non-complete body (or failing the exchange) for chunked responses —
// the proxy pipe treats both as protocol errors and aborts the downstream
// response.
fiber::async::DetachedTask serve_split_framing_upstream(fiber::net::TcpListener *listener,
                                                        std::promise<void> *done) noexcept {
    auto accepted = co_await listener->accept();
    if (!accepted) {
        done->set_value();
        co_return;
    }
    listener->close();
    fiber::net::TcpStream stream(fiber::event::EventLoop::current(), accepted->release_fd(), accepted->take_peer());

    // Drain the request head so the proxy's upstream exchange moves to reading.
    std::array<std::uint8_t, 4096> request_buf{};
    (void) co_await stream.read(request_buf.data(), request_buf.size(), 5s);

    const auto send = [&stream](std::string_view bytes) -> fiber::async::Task<fiber::common::IoResult<std::size_t>> {
        co_return co_await stream.write(bytes.data(), bytes.size(), 5s);
    };

    (void) co_await send("HTTP/1.1 200 OK\r\n"
                         "Content-Type: text/plain\r\n"
                         "Transfer-Encoding: chunked\r\n"
                         "\r\n");
    co_await fiber::async::sleep(20ms);
    (void) co_await send("2");
    co_await fiber::async::sleep(20ms);
    (void) co_await send("8\r\n");
    co_await fiber::async::sleep(20ms);
    (void) co_await send("0123456789ABCDEFGHIJ0123456789ABCDEFGHIJ");
    co_await fiber::async::sleep(20ms);
    (void) co_await send("\r\n0\r\n\r\n");
    co_await fiber::async::sleep(50ms);
    stream.close();
    done->set_value();
}

TEST(ProxyExecutorTest, StreamsChunkedUpstreamWhoseFramingArrivesSeparatelyFromPayload) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());

    fiber::net::TcpListener listener(group.at(0));
    ASSERT_TRUE(listener.bind(fiber::net::SocketAddress(fiber::net::IpAddress::loopback_v4(), 0), {}));
    auto port = bound_port(listener.fd());
    ASSERT_TRUE(port);

    std::promise<void> upstream_done_promise;
    auto upstream_done = upstream_done_promise.get_future();

    group.start();
    fiber::async::spawn(group.at(0), [&]() { return serve_split_framing_upstream(&listener, &upstream_done_promise); });

    auto config = project_config(*port);
    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(pool);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Connection: close\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise);
    });

    ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);
    EXPECT_NE(output.find("HTTP/1.1 200 OK\r\n"), std::string::npos) << output;
    EXPECT_NE(output.find("0123456789ABCDEFGHIJ0123456789ABCDEFGHIJ"), std::string::npos) << output;

    ASSERT_EQ(upstream_done.wait_for(5s), std::future_status::ready);
    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        co_await pool.shutdown_async();
        shutdown_promise.set_value();
    });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, ForwardsFinalStatusAndHonorsNoBodyResponses) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    UpstreamState upstream_state;
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", proxy_response_project_config(port));
    ASSERT_TRUE(published) << published.error().message;
    fiber::access_server::ProxyExecutor executor(pool);

    struct StatusCase {
        std::string_view method;
        int status;
        std::optional<int> informational_status;
        std::string_view status_line;
        std::string_view body;
    };
    const std::array cases{
            StatusCase{"GET", 200, 103, "HTTP/1.1 200 OK\r\n", "after-informational"},
            StatusCase{"GET", 302, std::nullopt, "HTTP/1.1 302 Found\r\n", "redirect-body"},
            StatusCase{"GET", 404, std::nullopt, "HTTP/1.1 404 Not Found\r\n", "client-error"},
            StatusCase{"GET", 503, std::nullopt, "HTTP/1.1 503 Service Unavailable\r\n", "server-error"},
            StatusCase{"GET", 204, std::nullopt, "HTTP/1.1 204 No Content\r\n", ""},
            StatusCase{"GET", 304, std::nullopt, "HTTP/1.1 304 Not Modified\r\n", ""},
            StatusCase{"HEAD", 200, std::nullopt, "HTTP/1.1 200 OK\r\n", ""},
    };

    for (const StatusCase &item: cases) {
        upstream_state.response = {
                .status = item.status,
                .informational_status = item.informational_status,
                .body = std::string(item.body),
        };
        std::string output;
        std::promise<void> request_promise;
        auto request_future = request_promise.get_future();
        std::string request(item.method);
        request.append(" /proxy HTTP/1.1\r\n"
                       "Host: api.example.com\r\n"
                       "Connection: close\r\n\r\n");
        fiber::async::spawn(group.at(0), [&]() {
            return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output,
                                  &request_promise);
        });

        ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);
        EXPECT_NE(output.find(item.status_line), std::string::npos) << output;
        EXPECT_EQ(output.find("HTTP/1.1 103"), std::string::npos) << output;
        EXPECT_EQ(count_status(output, "HTTP/1.1 "), 1U) << output;
        if (item.body.empty()) {
            EXPECT_EQ(output.find("after-informational"), std::string::npos);
            EXPECT_EQ(output.find("redirect-body"), std::string::npos);
            EXPECT_EQ(output.find("client-error"), std::string::npos);
            EXPECT_EQ(output.find("server-error"), std::string::npos);
        } else {
            EXPECT_NE(output.find(item.body), std::string::npos) << output;
        }
    }
    EXPECT_EQ(upstream_state.requests.size(), cases.size());

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, RejectsKnownOversizedResponseBeforeCommittingUpstreamStatus) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    UpstreamState upstream_state{
            .response =
                    {
                            .body = "hello",
                    },
    };
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", proxy_response_project_config(port, 4, false));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(pool);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Connection: close\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise);
    });

    ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);
    EXPECT_NE(output.find("HTTP/1.1 500 Internal Server Error\r\n"), std::string::npos);
    EXPECT_NE(output.find(R"("name":"READ_RESP_BODY")"), std::string::npos);
    EXPECT_NE(output.find("body size is too big：5"), std::string::npos);
    EXPECT_EQ(output.find("HTTP/1.1 201 Created\r\n"), std::string::npos);
    EXPECT_EQ(count_status(output, "HTTP/1.1 "), 1U);

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, AbortsCommittedChunkedResponseWhenDynamicLimitIsExceeded) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    UpstreamState upstream_state{
            .response =
                    {
                            .body = "hello",
                            .chunked = true,
                    },
    };
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", proxy_response_project_config(port, 4, false));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(pool);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Connection: close\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise);
    });

    ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);
    EXPECT_NE(output.find("HTTP/1.1 201 Created\r\n"), std::string::npos);
    EXPECT_EQ(output.find("hello"), std::string::npos);
    EXPECT_EQ(output.find("READ_RESP_BODY"), std::string::npos);
    EXPECT_EQ(count_status(output, "HTTP/1.1 "), 1U);

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, AppliesServerDefaultResponseBodyLimitWhenRouteOmitsIt) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    UpstreamState upstream_state{
            .response =
                    {
                            .body = "hello",
                    },
    };
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", proxy_response_project_config(port, std::nullopt, false));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutorOptions executor_options;
    executor_options.default_max_response_body_size = 4;
    fiber::access_server::ProxyExecutor executor(pool, {}, executor_options);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Connection: close\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise);
    });

    ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);
    EXPECT_NE(output.find("HTTP/1.1 500 Internal Server Error\r\n"), std::string::npos);
    EXPECT_NE(output.find(R"("name":"READ_RESP_BODY")"), std::string::npos);
    EXPECT_NE(output.find("body size is too big：5"), std::string::npos);
    EXPECT_EQ(output.find("HTTP/1.1 201 Created\r\n"), std::string::npos);
    EXPECT_EQ(count_status(output, "HTTP/1.1 "), 1U);

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, ServerDefaultResponseBodyLimitAllowsExactSizeAndZeroDisablesIt) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    UpstreamState upstream_state{
            .response =
                    {
                            .body = "hello",
                    },
    };
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", proxy_response_project_config(port, std::nullopt, false));
    ASSERT_TRUE(published) << published.error().message;

    // Five received bytes against a default of exactly five must pass.
    fiber::access_server::ProxyExecutorOptions exact_options;
    exact_options.default_max_response_body_size = 5;
    fiber::access_server::ProxyExecutor exact_executor(pool, {}, exact_options);
    std::string exact_output;
    std::promise<void> exact_promise;
    auto exact_future = exact_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Connection: close\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, exact_executor.adapter(), std::move(request), &exact_output,
                              &exact_promise);
    });

    ASSERT_EQ(exact_future.wait_for(5s), std::future_status::ready);
    EXPECT_NE(exact_output.find("HTTP/1.1 201 Created\r\n"), std::string::npos);
    EXPECT_NE(exact_output.find("hello"), std::string::npos);
    EXPECT_EQ(exact_output.find("READ_RESP_BODY"), std::string::npos);
    EXPECT_EQ(count_status(exact_output, "HTTP/1.1 "), 1U);
    ASSERT_EQ(upstream_state.requests.size(), 1U);

    // Zero keeps the legacy unlimited behavior for routes without a limit.
    fiber::access_server::ProxyExecutorOptions disabled_options;
    disabled_options.default_max_response_body_size = 0;
    fiber::access_server::ProxyExecutor disabled_executor(pool, {}, disabled_options);
    std::string disabled_output;
    std::promise<void> disabled_promise;
    auto disabled_future = disabled_promise.get_future();
    std::string disabled_request = "GET /proxy HTTP/1.1\r\n"
                                   "Host: api.example.com\r\n"
                                   "Connection: close\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, disabled_executor.adapter(), std::move(disabled_request),
                              &disabled_output, &disabled_promise);
    });

    ASSERT_EQ(disabled_future.wait_for(5s), std::future_status::ready);
    EXPECT_NE(disabled_output.find("HTTP/1.1 201 Created\r\n"), std::string::npos);
    EXPECT_NE(disabled_output.find("hello"), std::string::npos);
    EXPECT_EQ(disabled_output.find("READ_RESP_BODY"), std::string::npos);
    EXPECT_EQ(count_status(disabled_output, "HTTP/1.1 "), 1U);
    EXPECT_EQ(upstream_state.requests.size(), 2U);

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, AppliesServerDefaultResponseBodyLimitToChunkedResponses) {
    fiber::event::EventLoopGroup group(1);
    fiber::access_server::AccessServerMetrics metrics(group);
    ASSERT_TRUE(metrics.valid());
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    UpstreamState upstream_state{
            .response =
                    {
                            .body = "hello",
                            .chunked = true,
                    },
    };
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", proxy_response_project_config(port, std::nullopt, false));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutorOptions executor_options;
    executor_options.default_max_response_body_size = 4;
    fiber::access_server::ProxyExecutor executor(pool, {}, executor_options);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Connection: close\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise,
                              nullptr, false, nullptr, {}, {}, false, {}, nullptr, &metrics.worker(0));
    });

    ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);
    EXPECT_NE(output.find("HTTP/1.1 201 Created\r\n"), std::string::npos);
    EXPECT_EQ(output.find("hello"), std::string::npos);
    EXPECT_EQ(output.find("READ_RESP_BODY"), std::string::npos);
    EXPECT_EQ(count_status(output, "HTTP/1.1 "), 1U);

    std::promise<fiber::common::IoResult<std::string>> metrics_promise;
    auto metrics_future = metrics_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return collect_access_metrics(&metrics, &metrics_promise); });
    ASSERT_EQ(metrics_future.wait_for(2s), std::future_status::ready);
    auto metric_text = metrics_future.get();
    ASSERT_TRUE(metric_text);
    // The truncation teardown closes a healthy downstream channel, but it is
    // the gateway's own act: the execution is a failure, not a cancellation.
    EXPECT_NE(metric_text->find("access_server_proxy_executions_total{result=\"failed\"} 1"), std::string::npos);
    EXPECT_EQ(metric_text->find("access_server_proxy_executions_total{result=\"canceled\"} 1"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_proxy_failures_total{phase=\"response_body_too_large\"} 1"),
              std::string::npos);
    // Dynamic series: the provider head arrived (recorded at header time, before
    // the body cut), and the route series keeps the delivered status even though
    // the gateway truncated the body. The addresses route carries the metrics-only
    // <project>.project app label.
    EXPECT_NE(metric_text->find("access_server_provider_responses_total{app=\"orders.ups\",ip_port=\"127.0.0.1:" +
                                std::to_string(port) + "\",status_code=\"201\"} 1"),
              std::string::npos);
    EXPECT_NE(metric_text->find("access_server_route_requests_total{host=\"api.example.com\",path=\"/proxy\","
                                "status_code=\"201\"} 1"),
              std::string::npos);
    // Body-transfer accounting: the oversize chunk counts on the upstream leg
    // (the response reader accounts it before rejecting), nothing reached the
    // client, and both bodyless directions of the route series stay absent.
    EXPECT_NE(metric_text->find("access_server_response_body_bytes_total{side=\"upstream\"} 5"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_response_body_bytes_total{side=\"downstream\"} 0"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_request_body_bytes_total{side=\"downstream\"} 0"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_provider_body_bytes_total{app=\"orders.ups\",ip_port=\"127.0.0.1:" +
                                std::to_string(port) + "\",direction=\"response\"} 5"),
              std::string::npos);
    EXPECT_NE(metric_text->find("access_server_response_body_size_bytes_count 1"), std::string::npos);
    EXPECT_EQ(metric_text->find("access_server_route_body_bytes_total"), std::string::npos);
    // The cut is gateway policy, not an upstream transport error: no proxy_error
    // series and no circuit rejection may exist (empty LRU families emit nothing).
    EXPECT_EQ(metric_text->find("access_server_proxy_errors_total"), std::string::npos);
    EXPECT_EQ(metric_text->find("access_server_upstream_circuit_rejections_total"), std::string::npos);

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, AccountsBodyTransferBytesAcrossAllProxyLegs) {
    fiber::event::EventLoopGroup group(1);
    fiber::access_server::AccessServerMetrics metrics(group);
    ASSERT_TRUE(metrics.valid());
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    UpstreamState upstream_state{
            .response =
                    {
                            .status = 200,
                            .body = "bridge-body",
                    },
    };
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", proxy_response_project_config(port));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(pool);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string request = "POST /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Content-Length: 5\r\n"
                          "Connection: close\r\n\r\n"
                          "hello";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise,
                              nullptr, false, nullptr, {}, {}, false, {}, nullptr, &metrics.worker(0));
    });

    ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);
    EXPECT_NE(output.find("HTTP/1.1 200"), std::string::npos);
    EXPECT_NE(output.find("bridge-body"), std::string::npos);

    std::promise<fiber::common::IoResult<std::string>> metrics_promise;
    auto metrics_future = metrics_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return collect_access_metrics(&metrics, &metrics_promise); });
    ASSERT_EQ(metrics_future.wait_for(2s), std::future_status::ready);
    auto metric_text = metrics_future.get();
    ASSERT_TRUE(metric_text);
    // All four legs of a complete proxied exchange agree with the payload
    // sizes: 5 request bytes from the client and to the upstream, 11 response
    // bytes from the upstream and to the client.
    EXPECT_NE(metric_text->find("access_server_request_body_bytes_total{side=\"downstream\"} 5"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_request_body_bytes_total{side=\"upstream\"} 5"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_response_body_bytes_total{side=\"upstream\"} 11"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_response_body_bytes_total{side=\"downstream\"} 11"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_request_body_size_bytes_count 1"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_response_body_size_bytes_count 1"), std::string::npos);
    // Route attribution uses the matched host pattern and route path with a
    // request/response direction label per leg.
    EXPECT_NE(metric_text->find("access_server_route_body_bytes_total{host=\"api.example.com\",path=\"/proxy\","
                                "direction=\"request\"} 5"),
              std::string::npos);
    EXPECT_NE(metric_text->find("access_server_route_body_bytes_total{host=\"api.example.com\",path=\"/proxy\","
                                "direction=\"response\"} 11"),
              std::string::npos);
    // Provider attribution carries the static-route metrics-only app label and
    // the upstream endpoint, per attempt and per direction.
    EXPECT_NE(metric_text->find("access_server_provider_body_bytes_total{app=\"orders.ups\",ip_port=\"127.0.0.1:" +
                                std::to_string(port) + "\",direction=\"request\"} 5"),
              std::string::npos);
    EXPECT_NE(metric_text->find("access_server_provider_body_bytes_total{app=\"orders.ups\",ip_port=\"127.0.0.1:" +
                                std::to_string(port) + "\",direction=\"response\"} 11"),
              std::string::npos);

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, RecordsProviderErrorSeriesWhenTheUpstreamRefusesConnections) {
    fiber::event::EventLoopGroup group(1);
    fiber::access_server::AccessServerMetrics metrics(group);
    ASSERT_TRUE(metrics.valid());
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    UpstreamState upstream_state;
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    // Stop the fixture to free the port: the route's only address now refuses
    // connections, so the proxy dials once, retries selection, and exhausts the
    // static selector (exclusion of the only instance surfaces as CircuitOpen).
    std::promise<void> dead_promise;
    auto dead_future = dead_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        server.server->stop();
        co_await server.server->stop_and_wait();
        co_await server.serve_tasks->join();
        delete server.server;
        server.server = nullptr;
        dead_promise.set_value();
    });
    ASSERT_EQ(dead_future.wait_for(2s), std::future_status::ready);

    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", proxy_response_project_config(port, std::nullopt, false));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(pool);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Connection: close\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise,
                              nullptr, false, nullptr, {}, {}, false, {}, nullptr, &metrics.worker(0));
    });

    ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);
    EXPECT_NE(output.find("HTTP/1.1 502 Bad Gateway\r\n"), std::string::npos);
    EXPECT_NE(output.find(R"("name":"HTTP_CLIENT_CONNECT_ERROR")"), std::string::npos);

    std::promise<fiber::common::IoResult<std::string>> metrics_promise;
    auto metrics_future = metrics_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return collect_access_metrics(&metrics, &metrics_promise); });
    ASSERT_EQ(metrics_future.wait_for(2s), std::future_status::ready);
    auto metric_text = metrics_future.get();
    ASSERT_TRUE(metric_text);
    const std::string address = "127.0.0.1:" + std::to_string(port);
    // The refused dial is a connect-class transport failure against the only
    // upstream address, and the follow-up selection surfaces the exhausted
    // selector as a circuit rejection; no provider response head ever arrived.
    EXPECT_NE(metric_text->find("access_server_proxy_errors_total{app=\"orders.ups\",ip_port=\"" + address +
                                "\",error=\"connect\"} 1"),
              std::string::npos);
    EXPECT_NE(metric_text->find("access_server_upstream_circuit_rejections_total{app=\"orders.ups\"} 1"),
              std::string::npos);
    EXPECT_NE(metric_text->find("access_server_route_requests_total{host=\"api.example.com\",path=\"/proxy\","
                                "status_code=\"502\"} 1"),
              std::string::npos);
    EXPECT_EQ(metric_text->find("access_server_provider_responses_total"), std::string::npos);

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        co_await pool.shutdown_async();
        shutdown_promise.set_value();
    });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, AbortsDownstreamAfterAnUpstreamBodyEndsEarly) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    UpstreamState upstream_state{
            .response =
                    {
                            .body = "hello",
                            .advertised_content_length = 10,
                    },
    };
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    ServiceSelectorState selector_state{
            .port = port,
            .good_host_header = "127.0.0.1:" + std::to_string(port),
            .bad_host_header = "127.0.0.2:" + std::to_string(port),
            .good_connection_key = fiber::http::HttpConnectionGroupKey::make(
                    "127.0.0.1", port, fiber::http::HttpConnectionGroupKey::Scheme::Http),
            .bad_connection_key = fiber::http::HttpConnectionGroupKey::make(
                    "127.0.0.2", port, fiber::http::HttpConnectionGroupKey::Scheme::Http),
    };
    fiber::access_server::RouteConfigStore store({}, fiber::access_server::ProxyAddressSelectorFactory{
                                                             .context = &selector_state,
                                                             .create_service = make_test_service_selector,
                                                     });
    auto published = store.apply("orders", service_project_config());
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(pool);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Connection: close\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise);
    });

    ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);
    EXPECT_NE(output.find("HTTP/1.1 201 Created\r\n"), std::string::npos);
    EXPECT_NE(output.find("Content-Length: 10\r\n"), std::string::npos);
    EXPECT_NE(output.find("hello"), std::string::npos);
    EXPECT_EQ(output.find("READ_RESP_BODY"), std::string::npos);
    EXPECT_EQ(count_status(output, "HTTP/1.1 "), 1U);
    EXPECT_EQ(selector_state.reports, (std::vector<std::pair<std::uint64_t, bool>>{
                                              {1, false},
                                              {2, false},
                                      }));

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, BodyReadIdleTimeoutFloorsBelowTheRouteTimeout) {
    const std::chrono::milliseconds floor{60000};
    EXPECT_EQ(fiber::access_server::body_read_idle_timeout(0, floor), floor);
    EXPECT_EQ(fiber::access_server::body_read_idle_timeout(5, floor), floor);
    EXPECT_EQ(fiber::access_server::body_read_idle_timeout(59999, floor), floor);
    EXPECT_EQ(fiber::access_server::body_read_idle_timeout(60000, floor), floor);
    EXPECT_EQ(fiber::access_server::body_read_idle_timeout(300000, floor), std::chrono::milliseconds{300000});
    EXPECT_EQ(fiber::access_server::body_read_idle_timeout(-1, floor), std::chrono::milliseconds::max());
}

TEST(ProxyExecutorTest, CutsIdleUpstreamResponseBodyWithoutChargingTheUpstream) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    UpstreamState upstream_state{
            .response =
                    {
                            .status = 200,
                            .body_chunks = {"data: event-1\n\n"},
                            // Mismatched length keeps the chunked stream open;
                            // body_tail_delay holds it silent until the cut.
                            .advertised_content_length = 1000,
                            .body_tail_delay = 1500ms,
                            .chunked = true,
                    },
    };
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    ServiceSelectorState selector_state{
            .port = port,
            .good_host_header = "127.0.0.1:" + std::to_string(port),
            .bad_host_header = "127.0.0.2:" + std::to_string(port),
            .good_connection_key = fiber::http::HttpConnectionGroupKey::make(
                    "127.0.0.1", port, fiber::http::HttpConnectionGroupKey::Scheme::Http),
            .bad_connection_key = fiber::http::HttpConnectionGroupKey::make(
                    "127.0.0.2", port, fiber::http::HttpConnectionGroupKey::Scheme::Http),
    };
    fiber::access_server::RouteConfigStore store({}, fiber::access_server::ProxyAddressSelectorFactory{
                                                             .context = &selector_state,
                                                             .create_service = make_test_service_selector,
                                                     });
    auto config = service_project_config();
    // 200ms route timeout over a 150ms floor: the cut fires well before the
    // fixture's tail abort, and the whole test stays inside its budgets.
    (**config.routes->begin()).timeout_millis = 200;
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(
            pool, {}, fiber::access_server::ProxyExecutorOptions{.body_read_idle_floor = 150ms});
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Connection: close\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise);
    });

    ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);
    EXPECT_NE(output.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_NE(output.find("data: event-1"), std::string::npos);
    EXPECT_EQ(output.find("READ_RESP_BODY"), std::string::npos);
    EXPECT_EQ(count_status(output, "HTTP/1.1 "), 1U);
    // The good instance already served the response head and a body chunk; the
    // idle cut is gateway policy, not an upstream transport failure.
    EXPECT_EQ(selector_state.reports, (std::vector<std::pair<std::uint64_t, bool>>{
                                              {1, false},
                                      }));

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(5s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, CutsIdleDownstreamRequestBodyWithoutChargingTheUpstream) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    UpstreamState upstream_state;
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    ServiceSelectorState selector_state{
            .port = port,
            .good_host_header = "127.0.0.1:" + std::to_string(port),
            .bad_host_header = "127.0.0.2:" + std::to_string(port),
            .good_connection_key = fiber::http::HttpConnectionGroupKey::make(
                    "127.0.0.1", port, fiber::http::HttpConnectionGroupKey::Scheme::Http),
            .bad_connection_key = fiber::http::HttpConnectionGroupKey::make(
                    "127.0.0.2", port, fiber::http::HttpConnectionGroupKey::Scheme::Http),
    };
    fiber::access_server::RouteConfigStore store({}, fiber::access_server::ProxyAddressSelectorFactory{
                                                             .context = &selector_state,
                                                             .create_service = make_test_service_selector,
                                                     });
    auto config = service_project_config();
    (**config.routes->begin()).timeout_millis = 200;
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(
            pool, {}, fiber::access_server::ProxyExecutorOptions{.body_read_idle_floor = 150ms});
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    // Five of the promised twenty body bytes, then the transport stalls.
    std::string request = "POST /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Content-Length: 20\r\n"
                          "Connection: close\r\n\r\n"
                          "hello";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise,
                              nullptr, true);
    });

    ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);
    // The idle read surfaces as a generic 500 io-error response (the Java
    // body-size mapping only applies to malformed bodies), and the upstream
    // that was already selected must not be charged for the client's stall.
    EXPECT_NE(output.find("HTTP/1.1 500"), std::string::npos);
    EXPECT_EQ(selector_state.reports, (std::vector<std::pair<std::uint64_t, bool>>{
                                              {1, false},
                                      }));

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, CancelsUpstreamWhenDownstreamClosesBeforeResponseHeaders) {
    fiber::event::EventLoopGroup group(1);
    fiber::access_server::AccessServerMetrics metrics(group);
    ASSERT_TRUE(metrics.valid());
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    std::promise<void> response_promise;
    auto response_future = response_promise.get_future();
    std::promise<void> request_received_promise;
    auto request_received_future = request_received_promise.get_future();
    UpstreamState upstream_state{
            .response =
                    {
                            .body = "late-response",
                            .delay = 250ms,
                            .request_received = &request_received_promise,
                            .completion = &response_promise,
                    },
    };
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    fiber::access_server::RouteConfigStore store;
    auto config = proxy_response_project_config(port);
    (**config.routes->begin()).addresses = {
            std::optional<std::string>("http://upstream.example:" + std::to_string(port)),
    };
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    ProxyResolverState resolver{
            .addresses = {fiber::net::IpAddress::loopback_v6(), fiber::net::IpAddress::loopback_v4()},
    };
    fiber::access_server::ProxyExecutorOptions options;
    options.happy_eyeballs.connection_attempt_delay = 10ms;
    fiber::access_server::ProxyExecutor executor(pool,
                                                 fiber::access_server::ProxyDnsResolver{
                                                         .context = &resolver,
                                                         .resolve = resolve_proxy_addresses,
                                                 },
                                                 options);
    std::string output;
    std::promise<void> request_promise;
    std::promise<RecordingTransport *> transport_promise;
    auto request_future = request_promise.get_future();
    auto transport_future = transport_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise,
                              &transport_promise, false, nullptr, {}, {}, false, {}, nullptr, &metrics.worker(0));
    });

    RecordingTransport *transport = transport_future.get();
    ASSERT_NE(transport, nullptr);
    ASSERT_EQ(request_received_future.wait_for(1s), std::future_status::ready);
    fiber::async::spawn(group.at(0), [transport]() { return disconnect_after(10ms, transport); });

    ASSERT_EQ(request_future.wait_for(1s), std::future_status::ready);
    EXPECT_TRUE(output.empty());
    ASSERT_EQ(response_future.wait_for(1s), std::future_status::ready);

    std::promise<fiber::common::IoResult<std::string>> metrics_promise;
    auto metrics_future = metrics_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return collect_access_metrics(&metrics, &metrics_promise); });
    ASSERT_EQ(metrics_future.wait_for(2s), std::future_status::ready);
    auto metric_text = metrics_future.get();
    ASSERT_TRUE(metric_text);
    EXPECT_NE(metric_text->find("access_server_proxy_executions_total{result=\"canceled\"} 1"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_proxy_attempts_total{result=\"aborted\"} 1"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_proxy_attempts_inflight 0"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_proxy_dns_resolutions_total{result=\"success\"} 1"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_proxy_connect_candidates_total 2"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_proxy_happy_eyeballs_total{result=\"success\"} 1"), std::string::npos);
    EXPECT_EQ(resolver.calls, 1U);

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

// The two windows where a client abort is otherwise invisible each attribute to
// their own stage event: waiting on the upstream response head records
// CALL_ERROR/client_abort on phase=read_response_header, and a close while the
// response-body pipe waits on the next upstream chunk records
// RespBodyErr.Read/client_abort on phase=read_response_body.
TEST(ProxyExecutorTest, RecordsClientAbortCatEventsAtTheBlockedStages) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());

    fiber::net::TcpListener cat_collector(group.at(0));
    ASSERT_TRUE(cat_collector.bind(fiber::net::SocketAddress(fiber::net::IpAddress::loopback_v4(), 0), {}));
    auto cat_port = bound_port(cat_collector.fd());
    ASSERT_TRUE(cat_port);
    fiber::cat::CatClientConfigParams cat_params{
            .app_key = "access-server-test",
            .hostname = "test-host",
            .ip = "127.0.0.1",
            .thread_group_name = "test",
            .thread_id = "0",
            .thread_name = "worker",
    };
    cat_params.bootstrap_collectors.emplace_back(fiber::net::IpAddress::loopback_v4(), *cat_port);
    auto cat_config = fiber::cat::CatClientConfig::create(std::move(cat_params));
    ASSERT_TRUE(cat_config);
    fiber::cat::CatClientOptions cat_options;
    cat_options.enable_heartbeat = false;
    cat_options.enable_system_stats = false;
    cat_options.collector_connect_timeout = 10ms;
    cat_options.collector_write_timeout = 10ms;
    cat_options.reconnect_initial_delay = 10ms;
    cat_options.reconnect_max_delay = 10ms;
    cat_options.shutdown_drain_timeout = 20ms;
    cat_options.aggregation_flush_interval = 10ms;
    auto created_cat_client =
            fiber::cat::CatClient::create(group.at(0), std::move(*cat_config), std::move(cat_options));
    ASSERT_TRUE(created_cat_client);
    std::unique_ptr<fiber::cat::CatClient> cat_client = std::move(*created_cat_client);
    CatFrameCapture cat_capture;
    std::promise<void> cat_capture_done_promise;
    auto cat_capture_done = cat_capture_done_promise.get_future();
    std::promise<bool> cat_started_promise;
    auto cat_started = cat_started_promise.get_future();

    group.start();
    fiber::async::spawn(group.at(0),
                        [&]() { return collect_cat_frames(&cat_collector, &cat_capture, &cat_capture_done_promise); });
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        cat_started_promise.set_value(cat_client->start().has_value());
        co_return;
    });
    ASSERT_EQ(cat_started.wait_for(2s), std::future_status::ready);
    ASSERT_TRUE(cat_started.get());

    std::promise<void> response_promise;
    auto response_future = response_promise.get_future();
    std::promise<void> request_received_promise;
    auto request_received_future = request_received_promise.get_future();
    UpstreamState upstream_state{
            .response =
                    {
                            .body = "late-response",
                            .delay = 250ms,
                            .request_received = &request_received_promise,
                            .completion = &response_promise,
                    },
    };
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    fiber::access_server::RouteConfigStore store;
    auto config = proxy_response_project_config(port);
    (**config.routes->begin()).addresses = {
            std::optional<std::string>("http://upstream.example:" + std::to_string(port)),
    };
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    ProxyResolverState resolver{
            .addresses = {fiber::net::IpAddress::loopback_v6(), fiber::net::IpAddress::loopback_v4()},
    };
    fiber::access_server::ProxyExecutorOptions options;
    options.happy_eyeballs.connection_attempt_delay = 10ms;
    fiber::access_server::ProxyExecutor executor(pool,
                                                 fiber::access_server::ProxyDnsResolver{
                                                         .context = &resolver,
                                                         .resolve = resolve_proxy_addresses,
                                                 },
                                                 options);

    // First scenario: the client disconnects while the gateway waits for the
    // upstream response head — the read_response_header race window.
    std::string output;
    std::promise<void> request_promise;
    std::promise<RecordingTransport *> transport_promise;
    auto request_future = request_promise.get_future();
    auto transport_future = transport_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise,
                              &transport_promise, false, cat_client.get());
    });

    RecordingTransport *transport = transport_future.get();
    ASSERT_NE(transport, nullptr);
    ASSERT_EQ(request_received_future.wait_for(1s), std::future_status::ready);
    fiber::async::spawn(group.at(0), [transport]() { return disconnect_after(10ms, transport); });

    ASSERT_EQ(request_future.wait_for(1s), std::future_status::ready);
    EXPECT_TRUE(output.empty());
    ASSERT_EQ(response_future.wait_for(1s), std::future_status::ready);

    // Second scenario: the head and the first body chunk are already
    // downstream; the client disconnects while the pipe waits on the next
    // upstream chunk.
    std::promise<void> chunk_observed_promise;
    auto chunk_observed = chunk_observed_promise.get_future();
    upstream_state.response = UpstreamState::Response{
            .body_chunks = {"data: event-1\n\n", "data: event-2\n\n"},
            .advertised_content_length = 1000,
            .body_chunk_delay = 250ms,
            .chunked = true,
    };
    std::string body_output;
    std::promise<void> body_request_promise;
    std::promise<RecordingTransport *> body_transport_promise;
    auto body_request_future = body_request_promise.get_future();
    auto body_transport_future = body_transport_promise.get_future();
    std::string body_request = "GET /proxy HTTP/1.1\r\n"
                               "Host: api.example.com\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(body_request), &body_output,
                              &body_request_promise, &body_transport_promise, false, cat_client.get(), {}, {}, false,
                              "data: event-1", &chunk_observed_promise);
    });
    RecordingTransport *body_transport = body_transport_future.get();
    ASSERT_NE(body_transport, nullptr);
    ASSERT_EQ(chunk_observed.wait_for(1s), std::future_status::ready);
    fiber::async::spawn(group.at(0), [body_transport]() { return disconnect_after(10ms, body_transport); });
    ASSERT_EQ(body_request_future.wait_for(2s), std::future_status::ready);
    EXPECT_NE(body_output.find("data: event-1"), std::string::npos);

    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "CALL_ERROR", "client_abort"));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "RespBodyErr", "client_abort"));
    EXPECT_TRUE(wait_for_provider_closed(cat_capture, "-1", "phase=read_response_header"));
    EXPECT_TRUE(wait_for_provider_closed(cat_capture, "-1", "phase=read_response_body"));

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    std::promise<void> cat_shutdown_promise;
    auto cat_shutdown = cat_shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        co_await cat_client->shutdown();
        cat_shutdown_promise.set_value();
    });
    ASSERT_EQ(cat_shutdown.wait_for(2s), std::future_status::ready);
    ASSERT_EQ(cat_capture_done.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, RelaysWebSocketUpgradeAndRawBytesInBothDirections) {
    fiber::event::EventLoopGroup group(1);
    fiber::access_server::AccessServerMetrics metrics(group);
    ASSERT_TRUE(metrics.valid());
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    std::promise<void> response_promise;
    auto response_future = response_promise.get_future();
    UpstreamState upstream_state{
            .response =
                    {
                            .websocket = true,
                            .completion = &response_promise,
                    },
    };
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    fiber::net::TcpListener cat_collector(group.at(0));
    ASSERT_TRUE(cat_collector.bind(fiber::net::SocketAddress(fiber::net::IpAddress::loopback_v4(), 0), {}));
    auto cat_port = bound_port(cat_collector.fd());
    ASSERT_TRUE(cat_port);
    fiber::cat::CatClientConfigParams cat_params{
            .app_key = "access-server-test",
            .hostname = "test-host",
            .ip = "127.0.0.1",
            .thread_group_name = "test",
            .thread_id = "0",
            .thread_name = "worker",
    };
    cat_params.bootstrap_collectors.emplace_back(fiber::net::IpAddress::loopback_v4(), *cat_port);
    auto cat_config = fiber::cat::CatClientConfig::create(std::move(cat_params));
    ASSERT_TRUE(cat_config);
    fiber::cat::CatClientOptions cat_options;
    cat_options.enable_heartbeat = false;
    cat_options.enable_system_stats = false;
    cat_options.collector_connect_timeout = 10ms;
    cat_options.collector_write_timeout = 10ms;
    cat_options.reconnect_initial_delay = 10ms;
    cat_options.reconnect_max_delay = 10ms;
    cat_options.shutdown_drain_timeout = 20ms;
    cat_options.aggregation_flush_interval = 10ms;
    auto created_cat_client =
            fiber::cat::CatClient::create(group.at(0), std::move(*cat_config), std::move(cat_options));
    ASSERT_TRUE(created_cat_client);
    std::unique_ptr<fiber::cat::CatClient> cat_client = std::move(*created_cat_client);
    CatFrameCapture cat_capture;
    std::promise<void> cat_capture_done_promise;
    auto cat_capture_done = cat_capture_done_promise.get_future();
    std::promise<bool> cat_started_promise;
    auto cat_started = cat_started_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return collect_cat_frames(&cat_collector, &cat_capture, &cat_capture_done_promise); });
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        cat_started_promise.set_value(cat_client->start().has_value());
        co_return;
    });
    ASSERT_EQ(cat_started.wait_for(2s), std::future_status::ready);
    ASSERT_TRUE(cat_started.get());

    auto config = proxy_response_project_config(port);
    (**config.routes->begin()).websocket_timeout_millis = 1000;
    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(pool);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Connection: upgrade\r\n"
                          "Upgrade: websocket\r\n"
                          "Sec-WebSocket-Version: 13\r\n"
                          "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n"
                          "client-frame";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise,
                              nullptr, false, cat_client.get(), {}, {}, false, {}, nullptr, &metrics.worker(0));
    });

    ASSERT_EQ(response_future.wait_for(2s), std::future_status::ready);
    ASSERT_EQ(request_future.wait_for(2s), std::future_status::ready);
    ASSERT_EQ(upstream_state.requests.size(), 1U);
    EXPECT_EQ(upstream_state.requests[0].connection, "Upgrade");
    EXPECT_EQ(upstream_state.requests[0].upgrade, "websocket");
    EXPECT_EQ(upstream_state.requests[0].websocket_key, "dGhlIHNhbXBsZSBub25jZQ==");
    EXPECT_EQ(upstream_state.websocket_client_data, "client-frame");
    EXPECT_NE(output.find("HTTP/1.1 101 Switching Protocols\r\n"), std::string::npos);
    EXPECT_NE(output.find("Connection: Upgrade\r\n"), std::string::npos);
    EXPECT_NE(output.find("Upgrade: websocket\r\n"), std::string::npos);
    EXPECT_NE(output.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"), std::string::npos);
    EXPECT_NE(output.find("X-Custom: response-template\r\n"), std::string::npos);
    EXPECT_EQ(output.find("Content-Length:"), std::string::npos);
    EXPECT_EQ(output.find("X-Accel-Buffering:"), std::string::npos);
    EXPECT_NE(output.find("server-frame"), std::string::npos);

    std::promise<fiber::common::IoResult<std::string>> metrics_promise;
    auto metrics_future = metrics_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return collect_access_metrics(&metrics, &metrics_promise); });
    ASSERT_EQ(metrics_future.wait_for(2s), std::future_status::ready);
    auto metric_text = metrics_future.get();
    ASSERT_TRUE(metric_text);
    EXPECT_NE(metric_text->find("access_server_proxy_executions_total{result=\"completed\"} 1"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_proxy_attempts_total{result=\"completed\"} 1"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_proxy_attempts_inflight 0"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_proxy_pool_acquires_total{result=\"miss\"} 1"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_proxy_connect_attempts_total{result=\"success\"} 1"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_websocket_handshakes_total{result=\"accepted\"} 1"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_websocket_sessions_total{result=\"closed\"} 1"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_websocket_sessions_inflight 0"), std::string::npos);
    // The route family carries the configured host pattern (not the raw client
    // Host), and both dynamic families record the exact 101 status under the
    // metrics-only <project>.project app label.
    EXPECT_NE(metric_text->find("access_server_route_requests_total{host=\"api.example.com\",path=\"/proxy\","
                                "status_code=\"101\"} 1"),
              std::string::npos);
    EXPECT_NE(metric_text->find("access_server_provider_responses_total{app=\"orders.ups\",ip_port=\"127.0.0.1:" +
                                std::to_string(port) + "\",status_code=\"101\"} 1"),
              std::string::npos);

    // The upstream finished its HTTP flow with the 101 handshake, so the
    // provider transaction succeeds regardless of the tunnel that follows.
    EXPECT_TRUE(wait_for_provider_closed(cat_capture, "0", "&status=101"));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "Access.WebSocket", "downstream=h1_upgrade"));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "Access.WebSocket", "&result=closed"));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "Access.WebSocket", "duration_us="));

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    std::promise<void> cat_shutdown_promise;
    auto cat_shutdown = cat_shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        co_await cat_client->shutdown();
        cat_shutdown_promise.set_value();
    });
    ASSERT_EQ(cat_shutdown.wait_for(2s), std::future_status::ready);
    ASSERT_EQ(cat_capture_done.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

// A websocket handshake that aborts between the validated upstream 101 and the
// downstream delivery fails the provider transaction with its stage data. The
// provider used to complete at the upstream 101, and completing a CAT
// transaction invalidates its handle, so the terminal fail()/call_error() on
// these paths was silently dropped and CAT showed a successful status=101
// provider call for a handshake the client never received. The failing
// response-header template makes the abort deterministic.
TEST(ProxyExecutorTest, FailsProviderWhenWebSocketHandshakeAbortsBeforeClientDelivery) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());

    fiber::net::TcpListener cat_collector(group.at(0));
    ASSERT_TRUE(cat_collector.bind(fiber::net::SocketAddress(fiber::net::IpAddress::loopback_v4(), 0), {}));
    auto cat_port = bound_port(cat_collector.fd());
    ASSERT_TRUE(cat_port);
    fiber::cat::CatClientConfigParams cat_params{
            .app_key = "access-server-test",
            .hostname = "test-host",
            .ip = "127.0.0.1",
            .thread_group_name = "test",
            .thread_id = "0",
            .thread_name = "worker",
    };
    cat_params.bootstrap_collectors.emplace_back(fiber::net::IpAddress::loopback_v4(), *cat_port);
    auto cat_config = fiber::cat::CatClientConfig::create(std::move(cat_params));
    ASSERT_TRUE(cat_config);
    fiber::cat::CatClientOptions cat_options;
    cat_options.enable_heartbeat = false;
    cat_options.enable_system_stats = false;
    cat_options.collector_connect_timeout = 10ms;
    cat_options.collector_write_timeout = 10ms;
    cat_options.reconnect_initial_delay = 10ms;
    cat_options.reconnect_max_delay = 10ms;
    cat_options.shutdown_drain_timeout = 20ms;
    cat_options.aggregation_flush_interval = 10ms;
    auto created_cat_client =
            fiber::cat::CatClient::create(group.at(0), std::move(*cat_config), std::move(cat_options));
    ASSERT_TRUE(created_cat_client);
    std::unique_ptr<fiber::cat::CatClient> cat_client = std::move(*created_cat_client);
    CatFrameCapture cat_capture;
    std::promise<void> cat_capture_done_promise;
    auto cat_capture_done = cat_capture_done_promise.get_future();
    std::promise<bool> cat_started_promise;
    auto cat_started = cat_started_promise.get_future();

    group.start();
    fiber::async::spawn(group.at(0),
                        [&]() { return collect_cat_frames(&cat_collector, &cat_capture, &cat_capture_done_promise); });
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        cat_started_promise.set_value(cat_client->start().has_value());
        co_return;
    });
    ASSERT_EQ(cat_started.wait_for(2s), std::future_status::ready);
    ASSERT_TRUE(cat_started.get());

    std::promise<void> response_promise;
    auto response_future = response_promise.get_future();
    UpstreamState upstream_state{
            .response =
                    {
                            .websocket = true,
                            .completion = &response_promise,
                    },
    };
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    fiber::access_server::AccessScriptCompiler scripts;
    fiber::access_server::RouteConfigStore store(scripts.adapter());
    auto config = proxy_response_project_config(port);
    auto &route = **config.routes->begin();
    route.websocket_timeout_millis = 1000;
    route.response_headers = {
            {.name = "X-Fail", .value = "${'fail'}"},
    };
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(pool);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Connection: upgrade\r\n"
                          "Upgrade: websocket\r\n"
                          "Sec-WebSocket-Version: 13\r\n"
                          "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
    TemplateEvaluationState template_state;
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise,
                              nullptr, false, cat_client.get(),
                              fiber::access_server::AccessRequestScriptAdapter{
                                      .context = &template_state,
                                      .evaluate_template = evaluate_counted_template,
                              });
    });

    ASSERT_EQ(response_future.wait_for(2s), std::future_status::ready);
    ASSERT_EQ(request_future.wait_for(2s), std::future_status::ready);
    ASSERT_EQ(upstream_state.requests.size(), 1U);
    EXPECT_EQ(template_state.count, 1U);
    // The template failure surfaces as the mapped 500, not the upstream 101.
    EXPECT_NE(output.find("HTTP/1.1 500 Internal Server Error\r\n"), std::string::npos);
    EXPECT_NE(output.find("TEMPLATE_SCRIPT"), std::string::npos);
    EXPECT_EQ(output.find("101 Switching Protocols"), std::string::npos);

    // The provider transaction fails with the abort stage data instead of
    // closing as a successful 101: nothing in the trace records status=101.
    EXPECT_TRUE(wait_for_provider_closed(cat_capture, "-1", "phase=aborted"));
    EXPECT_FALSE(cat_capture.contains("&status=101"));

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    std::promise<void> cat_shutdown_promise;
    auto cat_shutdown = cat_shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        co_await cat_client->shutdown();
        cat_shutdown_promise.set_value();
    });
    ASSERT_EQ(cat_shutdown.wait_for(2s), std::future_status::ready);
    ASSERT_EQ(cat_capture_done.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, RelaysWebSocketExtendedConnectOverHttp2) {
    fiber::event::EventLoopGroup group(1);
    fiber::access_server::AccessServerMetrics metrics(group);
    ASSERT_TRUE(metrics.valid());
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    std::promise<void> response_promise;
    auto response_future = response_promise.get_future();
    UpstreamState upstream_state{
            .response =
                    {
                            .websocket = true,
                            .completion = &response_promise,
                    },
    };
    std::promise<std::uint16_t> upstream_port_promise;
    std::promise<TestHttpServer> upstream_server_promise;
    auto upstream_port_future = upstream_port_promise.get_future();
    auto upstream_server_future = upstream_server_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() {
        return start_server(&group.at(0), &upstream_state, &upstream_port_promise, &upstream_server_promise);
    });

    TestHttpServer upstream_server = upstream_server_future.get();
    ASSERT_NE(upstream_server.server, nullptr);
    const std::uint16_t upstream_port = upstream_port_future.get();
    ASSERT_NE(upstream_port, 0);

    fiber::net::TcpListener cat_collector(group.at(0));
    ASSERT_TRUE(cat_collector.bind(fiber::net::SocketAddress(fiber::net::IpAddress::loopback_v4(), 0), {}));
    auto cat_port = bound_port(cat_collector.fd());
    ASSERT_TRUE(cat_port);
    fiber::cat::CatClientConfigParams cat_params{
            .app_key = "access-server-test",
            .hostname = "test-host",
            .ip = "127.0.0.1",
            .thread_group_name = "test",
            .thread_id = "0",
            .thread_name = "worker",
    };
    cat_params.bootstrap_collectors.emplace_back(fiber::net::IpAddress::loopback_v4(), *cat_port);
    auto cat_config = fiber::cat::CatClientConfig::create(std::move(cat_params));
    ASSERT_TRUE(cat_config);
    fiber::cat::CatClientOptions cat_options;
    cat_options.enable_heartbeat = false;
    cat_options.enable_system_stats = false;
    cat_options.collector_connect_timeout = 10ms;
    cat_options.collector_write_timeout = 10ms;
    cat_options.reconnect_initial_delay = 10ms;
    cat_options.reconnect_max_delay = 10ms;
    cat_options.shutdown_drain_timeout = 20ms;
    cat_options.aggregation_flush_interval = 10ms;
    auto created_cat_client =
            fiber::cat::CatClient::create(group.at(0), std::move(*cat_config), std::move(cat_options));
    ASSERT_TRUE(created_cat_client);
    std::unique_ptr<fiber::cat::CatClient> cat_client = std::move(*created_cat_client);
    CatFrameCapture cat_capture;
    std::promise<void> cat_capture_done_promise;
    auto cat_capture_done = cat_capture_done_promise.get_future();
    std::promise<bool> cat_started_promise;
    auto cat_started = cat_started_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return collect_cat_frames(&cat_collector, &cat_capture, &cat_capture_done_promise); });
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        cat_started_promise.set_value(cat_client->start().has_value());
        co_return;
    });
    ASSERT_EQ(cat_started.wait_for(2s), std::future_status::ready);
    ASSERT_TRUE(cat_started.get());

    auto config = proxy_response_project_config(upstream_port);
    (**config.routes->begin()).websocket_timeout_millis = 1000;
    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(pool);
    std::promise<std::uint16_t> downstream_port_promise;
    std::promise<TestHttpServer> downstream_server_promise;
    auto downstream_port_future = downstream_port_promise.get_future();
    auto downstream_server_future = downstream_server_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() {
        return start_h2_downstream(&group.at(0), &store, executor.adapter(), &metrics, &downstream_port_promise,
                                   &downstream_server_promise, cat_client.get());
    });

    TestHttpServer downstream_server = downstream_server_future.get();
    ASSERT_NE(downstream_server.server, nullptr);
    const std::uint16_t downstream_port = downstream_port_future.get();
    ASSERT_NE(downstream_port, 0);

    std::promise<H2WebSocketClientResult> client_promise;
    auto client_future = client_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() {
        return run_h2_websocket_client(&group.at(0), downstream_port, true, false, &client_promise);
    });

    ASSERT_EQ(response_future.wait_for(2s), std::future_status::ready);
    ASSERT_EQ(client_future.wait_for(5s), std::future_status::ready);
    const H2WebSocketClientResult client = client_future.get();
    EXPECT_EQ(client.error, fiber::common::IoErr::None);
    EXPECT_TRUE(client.extended_connect_enabled);
    EXPECT_EQ(client.status_code, 200);
    // The extended-CONNECT response must not carry HTTP/1.1 handshake fields.
    EXPECT_TRUE(client.accept.empty());
    EXPECT_TRUE(client.connection.empty());
    EXPECT_TRUE(client.upgrade.empty());
    EXPECT_EQ(client.body, "server-frame");

    ASSERT_EQ(upstream_state.requests.size(), 1U);
    EXPECT_EQ(upstream_state.requests[0].method, fiber::http::HttpMethod::Get);
    EXPECT_EQ(upstream_state.requests[0].target, "/proxy");
    EXPECT_EQ(upstream_state.requests[0].connection, "Upgrade");
    EXPECT_EQ(upstream_state.requests[0].upgrade, "websocket");
    // The gateway generated the key itself (16 random bytes, base64 => 24 chars).
    EXPECT_EQ(upstream_state.requests[0].websocket_key.size(), 24U);
    EXPECT_EQ(upstream_state.requests[0].websocket_version, "13");
    EXPECT_EQ(upstream_state.websocket_client_data, "client-frame");

    std::promise<fiber::common::IoResult<std::string>> metrics_promise;
    auto metrics_future = metrics_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return collect_access_metrics(&metrics, &metrics_promise); });
    ASSERT_EQ(metrics_future.wait_for(2s), std::future_status::ready);
    auto metric_text = metrics_future.get();
    ASSERT_TRUE(metric_text);
    EXPECT_NE(metric_text->find("access_server_proxy_executions_total{result=\"completed\"} 1"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_websocket_handshakes_total{result=\"accepted\"} 1"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_websocket_sessions_total{result=\"closed\"} 1"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_websocket_sessions_inflight 0"), std::string::npos);

    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "forwardingStatus=not_present", "protocol=h2"));
    EXPECT_TRUE(wait_for_provider_closed(cat_capture, "0", "&status=101"));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "Access.WebSocket", "downstream=extended_connect"));
    EXPECT_TRUE(wait_for_cat_frame(cat_capture, "Access.WebSocket", "&result=closed"));

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() {
        return shutdown_pair(&pool, &upstream_server, &downstream_server, &shutdown_promise);
    });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    std::promise<void> cat_shutdown_promise;
    auto cat_shutdown = cat_shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        co_await cat_client->shutdown();
        cat_shutdown_promise.set_value();
    });
    ASSERT_EQ(cat_shutdown.wait_for(2s), std::future_status::ready);
    ASSERT_EQ(cat_capture_done.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, ExtendedConnectWithoutWebsocketTimeoutStaysAPlainProxy) {
    fiber::event::EventLoopGroup group(1);
    fiber::access_server::AccessServerMetrics metrics(group);
    ASSERT_TRUE(metrics.valid());
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    std::promise<void> response_promise;
    auto response_future = response_promise.get_future();
    UpstreamState upstream_state{
            .response =
                    {
                            .completion = &response_promise,
                    },
    };
    std::promise<std::uint16_t> upstream_port_promise;
    std::promise<TestHttpServer> upstream_server_promise;
    auto upstream_port_future = upstream_port_promise.get_future();
    auto upstream_server_future = upstream_server_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() {
        return start_server(&group.at(0), &upstream_state, &upstream_port_promise, &upstream_server_promise);
    });

    TestHttpServer upstream_server = upstream_server_future.get();
    ASSERT_NE(upstream_server.server, nullptr);
    const std::uint16_t upstream_port = upstream_port_future.get();
    ASSERT_NE(upstream_port, 0);

    // No websocket_timeout_millis: the route must not carry WebSocket sessions.
    auto config = proxy_response_project_config(upstream_port);
    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(pool);
    std::promise<std::uint16_t> downstream_port_promise;
    std::promise<TestHttpServer> downstream_server_promise;
    auto downstream_port_future = downstream_port_promise.get_future();
    auto downstream_server_future = downstream_server_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() {
        return start_h2_downstream(&group.at(0), &store, executor.adapter(), &metrics, &downstream_port_promise,
                                   &downstream_server_promise);
    });

    TestHttpServer downstream_server = downstream_server_future.get();
    ASSERT_NE(downstream_server.server, nullptr);
    const std::uint16_t downstream_port = downstream_port_future.get();
    ASSERT_NE(downstream_port, 0);

    std::promise<H2WebSocketClientResult> client_promise;
    auto client_future = client_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() {
        return run_h2_websocket_client(&group.at(0), downstream_port, true, true, &client_promise);
    });

    ASSERT_EQ(response_future.wait_for(2s), std::future_status::ready);
    ASSERT_EQ(client_future.wait_for(5s), std::future_status::ready);
    const H2WebSocketClientResult client = client_future.get();
    EXPECT_EQ(client.error, fiber::common::IoErr::None);
    EXPECT_EQ(client.status_code, 201);
    EXPECT_EQ(client.body, "upstream-1");

    ASSERT_EQ(upstream_state.requests.size(), 1U);
    EXPECT_EQ(upstream_state.requests[0].method, fiber::http::HttpMethod::Connect);
    EXPECT_TRUE(upstream_state.requests[0].upgrade.empty());
    EXPECT_TRUE(upstream_state.requests[0].websocket_key.empty());

    std::promise<fiber::common::IoResult<std::string>> metrics_promise;
    auto metrics_future = metrics_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return collect_access_metrics(&metrics, &metrics_promise); });
    ASSERT_EQ(metrics_future.wait_for(2s), std::future_status::ready);
    auto metric_text = metrics_future.get();
    ASSERT_TRUE(metric_text);
    EXPECT_NE(metric_text->find("access_server_websocket_handshakes_total{result=\"accepted\"} 0"), std::string::npos);
    EXPECT_NE(metric_text->find("access_server_websocket_sessions_inflight 0"), std::string::npos);

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() {
        return shutdown_pair(&pool, &upstream_server, &downstream_server, &shutdown_promise);
    });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, AbortsUpgradeBeforeRenderingAResponseTemplateFailure) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    std::promise<void> response_promise;
    auto response_future = response_promise.get_future();
    UpstreamState upstream_state{
            .response =
                    {
                            .websocket = true,
                            .completion = &response_promise,
                    },
    };
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    auto config = proxy_response_project_config(port);
    auto &route = **config.routes->begin();
    route.websocket_timeout_millis = 1000;
    route.response_headers = {
            {.name = "X-Fail", .value = "${null}"},
    };
    fiber::access_server::AccessScriptCompiler scripts;
    fiber::access_server::RouteConfigStore store(scripts.adapter());
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(pool);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Connection: upgrade\r\n"
                          "Upgrade: websocket\r\n"
                          "Sec-WebSocket-Version: 13\r\n"
                          "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise);
    });

    ASSERT_EQ(request_future.wait_for(2s), std::future_status::ready);
    ASSERT_EQ(response_future.wait_for(2s), std::future_status::ready);
    EXPECT_NE(output.find("HTTP/1.1 500 Internal Server Error\r\n"), std::string::npos);
    EXPECT_NE(output.find(R"("name":"TEMPLATE_SCRIPT")"), std::string::npos);
    EXPECT_EQ(output.find("HTTP/1.1 101 Switching Protocols\r\n"), std::string::npos);
    EXPECT_EQ(count_status(output, "HTTP/1.1 "), 1U);

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

TEST(ProxyExecutorTest, AppliesConfiguredWebSocketTunnelTimeout) {
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());
    group.start();

    std::promise<void> response_promise;
    auto response_future = response_promise.get_future();
    UpstreamState upstream_state{
            .response =
                    {
                            .websocket = true,
                            .completion = &response_promise,
                    },
    };
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    auto config = proxy_response_project_config(port);
    (**config.routes->begin()).websocket_timeout_millis = 20;
    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", std::move(config));
    ASSERT_TRUE(published) << published.error().message;

    fiber::access_server::ProxyExecutor executor(pool);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string request = "GET /proxy HTTP/1.1\r\n"
                          "Host: api.example.com\r\n"
                          "Connection: upgrade\r\n"
                          "Upgrade: websocket\r\n"
                          "Sec-WebSocket-Version: 13\r\n"
                          "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
    const auto started_at = std::chrono::steady_clock::now();
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request), &output, &request_promise,
                              nullptr, true);
    });

    ASSERT_EQ(request_future.wait_for(2s), std::future_status::ready);
    ASSERT_EQ(response_future.wait_for(2s), std::future_status::ready);
    EXPECT_GE(std::chrono::steady_clock::now() - started_at, 15ms);
    EXPECT_NE(output.find("HTTP/1.1 101 Switching Protocols\r\n"), std::string::npos);
    EXPECT_NE(output.find("server-frame"), std::string::npos);
    EXPECT_TRUE(upstream_state.websocket_client_data.empty());

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();
}

// End-to-end check of the Java-compatible access log: a real proxy attempt
// through the executor must emit one ploto.ACCESS_LOG line per attempt with the
// ServiceExchange field semantics (inbound trace headers, X-Real-IP client,
// path without query, response-head status, reused-connection negative
// connect count) and the hiTraceId rule of Java Trace.getCurrentRpcId(): the
// inbound HI-SPAN-ID, or the message id minted for the request when absent.
TEST(ProxyExecutorTest, WritesJavaCompatibleAccessLogLinesPerProxyAttempt) {
    // Mirrors the production logging setup: access lines ride the shared
    // LogWorker pipeline onto a MessageOnly file appender behind a dedicated
    // non-additive logger. This is the only test in the binary that may
    // initialize the process-global LoggerManager.
    class LoggingAndDirectoryGuard final {
    public:
        LoggingAndDirectoryGuard() {
            std::string pattern = "/tmp/access-log-executor-test-XXXXXX";
            std::vector<char> buffer(pattern.begin(), pattern.end());
            buffer.push_back('\0');
            created_ = ::mkdtemp(buffer.data()) != nullptr;
            if (!created_) {
                return;
            }
            directory_ = buffer.data();
            // The production builder shared by access-server and
            // idc-access-server. It must bind the access file appender to the
            // logger AccessLogChannel writes to: a differently named logger
            // leaves this file empty and sends the ledger to the console.
            auto logging = fiber::access_server::make_access_process_logging_config(
                    {
                            .console_appender = "access_server_test_stderr",
                            .access_appender = "access_server_test_access_log",
                    },
                    directory_);
            if (!logging) {
                return;
            }
            auto started = fiber::log::LoggerManager::global().initialize(std::move(logging->config));
            if (!started) {
                return;
            }
            initialized_ = true;
            fiber::access_server::install_access_log_channel("access-server-test-entry");
            ready_ = fiber::access_server::access_log_channel() != nullptr;
        }

        ~LoggingAndDirectoryGuard() {
            fiber::access_server::uninstall_access_log_channel();
            if (initialized_) {
                fiber::log::LoggerManager::global().shutdown();
            }
            if (created_) {
                if (DIR *handle = ::opendir(directory_.c_str()); handle != nullptr) {
                    while (const dirent *item = ::readdir(handle)) {
                        const std::string_view name(item->d_name);
                        if (name != "." && name != "..") {
                            (void) ::unlink((directory_ + "/" + std::string(name)).c_str());
                        }
                    }
                    ::closedir(handle);
                }
                (void) ::rmdir(directory_.c_str());
            }
        }

        [[nodiscard]] bool ready() const noexcept { return ready_; }
        [[nodiscard]] const std::string &directory() const noexcept { return directory_; }

    private:
        std::string directory_;
        bool created_ = false;
        bool initialized_ = false;
        bool ready_ = false;
    };

    LoggingAndDirectoryGuard guard;
    ASSERT_TRUE(guard.ready());

    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());

    // A running CAT client: the hiTraceId fallback is the root transaction's
    // message id, which only exists with a CAT transaction.
    fiber::cat::CatClientConfigParams cat_params{
            .app_key = "access-server-test",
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
    auto cat_config = fiber::cat::CatClientConfig::create(std::move(cat_params));
    ASSERT_TRUE(cat_config);
    fiber::cat::CatClientOptions cat_options;
    cat_options.enable_heartbeat = false;
    cat_options.enable_system_stats = false;
    cat_options.collector_connect_timeout = 10ms;
    cat_options.collector_write_timeout = 10ms;
    cat_options.reconnect_initial_delay = 10ms;
    cat_options.reconnect_max_delay = 10ms;
    cat_options.shutdown_drain_timeout = 20ms;
    cat_options.aggregation_flush_interval = 10ms;
    auto created_cat_client =
            fiber::cat::CatClient::create(group.at(0), std::move(*cat_config), std::move(cat_options));
    ASSERT_TRUE(created_cat_client);
    std::unique_ptr<fiber::cat::CatClient> cat_client = std::move(*created_cat_client);
    std::promise<bool> cat_started_promise;
    auto cat_started = cat_started_promise.get_future();

    group.start();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        cat_started_promise.set_value(cat_client->start().has_value());
        co_return;
    });
    ASSERT_EQ(cat_started.wait_for(2s), std::future_status::ready);
    ASSERT_TRUE(cat_started.get());

    UpstreamState upstream_state;
    upstream_state.response = {.status = 200, .body = std::string("ok")};
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", proxy_response_project_config(port));
    ASSERT_TRUE(published) << published.error().message;
    fiber::access_server::ProxyExecutor executor(pool);

    // Three requests on one downstream connection, all recorded with CAT: the
    // first continues an inbound span id, the second carries only the root id,
    // the third no trace context. Every proxy attempt after the first reuses
    // the pooled upstream connection, so its connect field must be a negative
    // served count.
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    std::string requests = "GET /proxy?token=secret-value HTTP/1.1\r\n"
                           "Host: api.example.com\r\n"
                           "X-B3-TraceId: 3f2a1c9d0b7e4f5a\r\n"
                           "HI-SPAN-ID: access-span-1\r\n"
                           "traceparent: 00-11111111111111111111111111111111-2222222222222222-01\r\n"
                           "X-Real-IP: 203.0.113.77\r\n"
                           "\r\n"
                           "GET /proxy HTTP/1.1\r\n"
                           "Host: api.example.com\r\n"
                           "HI-TRACE-ID: access-root-2\r\n"
                           "\r\n"
                           "GET /proxy HTTP/1.1\r\n"
                           "Host: api.example.com\r\n"
                           "Connection: close\r\n"
                           "\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(requests), &output, &request_promise,
                              nullptr, false, cat_client.get());
    });

    ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);

    // A fourth request, served only once the connection above is done so the
    // line order stays deterministic: a connection without a CAT client has
    // nothing minted for it.
    std::string output_without_cat;
    std::promise<void> request_without_cat_promise;
    auto request_without_cat_future = request_without_cat_promise.get_future();
    std::string request_without_cat = "GET /proxy HTTP/1.1\r\n"
                                      "Host: api.example.com\r\n"
                                      "Connection: close\r\n"
                                      "\r\n";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), std::move(request_without_cat),
                              &output_without_cat, &request_without_cat_promise);
    });
    ASSERT_EQ(request_without_cat_future.wait_for(5s), std::future_status::ready);
    ASSERT_EQ(upstream_state.requests.size(), 4U);

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    std::promise<void> cat_shutdown_promise;
    auto cat_shutdown = cat_shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        co_await cat_client->shutdown();
        cat_shutdown_promise.set_value();
    });
    ASSERT_EQ(cat_shutdown.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();

    // A synchronous flush guarantees the file is complete here: lines can sit
    // in the appender's flush buffer until the interval elapses, and the flush
    // control runs on the log loop after every already-submitted record.
    fiber::log::LoggerManager::global().flush();
    std::ifstream access_log(guard.directory() + "/access.log", std::ios::binary);
    const std::string content((std::istreambuf_iterator<char>(access_log)), std::istreambuf_iterator<char>());
    ASSERT_FALSE(content.empty());
    std::vector<std::string> lines;
    for (std::size_t position = 0; position < content.size();) {
        const std::size_t newline = content.find('\n', position);
        ASSERT_NE(newline, std::string::npos);
        lines.push_back(content.substr(position, newline - position));
        position = newline + 1;
    }
    // One line per proxy attempt: three recorded with CAT, one without.
    ASSERT_EQ(lines.size(), 4u) << content;

    const auto columns = [](const std::string &line) {
        std::vector<std::string> fields;
        for (std::size_t position = 0; position <= line.size();) {
            const std::size_t tab = line.find('\t', position);
            fields.push_back(line.substr(position, tab == std::string::npos ? std::string::npos : tab - position));
            if (tab == std::string::npos) {
                break;
            }
            position = tab + 1;
        }
        return fields;
    };
    // 20 columns: timestamp, log header, then the 18 Java fields.
    const std::vector<std::string> first = columns(lines[0]);
    const std::vector<std::string> second = columns(lines[1]);
    const std::vector<std::string> third = columns(lines[2]);
    const std::vector<std::string> fourth = columns(lines[3]);
    for (const std::string &line: lines) {
        ASSERT_EQ(columns(line).size(), 20u) << line;
    }

    // Case-insensitive header lookup inside one HTTP/1.1 response head.
    const auto lowercase = [](std::string text) {
        std::transform(text.begin(), text.end(), text.begin(),
                       [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
        return text;
    };
    const auto response_header = [&lowercase](std::string_view response, std::string_view name) {
        const std::string head = lowercase(std::string(response.substr(0, response.find("\r\n\r\n"))));
        const std::string needle = "\r\n" + lowercase(std::string(name)) + ":";
        const std::size_t at = head.find(needle);
        if (at == std::string::npos) {
            return std::string();
        }
        std::size_t value = at + needle.size();
        while (value < response.size() && response[value] == ' ') {
            ++value;
        }
        const std::size_t end = response.find("\r\n", value);
        return std::string(response.substr(value, end == std::string_view::npos ? end : end - value));
    };

    EXPECT_EQ(first[1], "[INFO ploto.ACCESS_LOG] - -");
    EXPECT_EQ(first[2], "access-server-test-entry");
    EXPECT_EQ(first[3], "3f2a1c9d0b7e4f5a");
    // Java Trace.getCurrentRpcId(): an inbound HI-SPAN-ID is logged as is.
    EXPECT_EQ(first[4], "access-span-1");
    EXPECT_EQ(first[5], "00-11111111111111111111111111111111-2222222222222222-01");
    EXPECT_EQ(first[6], "GET");
    EXPECT_EQ(first[7], "api.example.com");
    EXPECT_EQ(first[8], "203.0.113.77");
    // receivedPath never carries the query string.
    EXPECT_EQ(first[9], "/proxy");
    EXPECT_FALSE(first[10].empty());
    // Static addresses route: appName is the stable project-scoped identity
    // ("<project>.ups"); the concrete address lives in backendIp (first[15]).
    EXPECT_EQ(first[11], "orders.ups");
    EXPECT_EQ(first[12], "default");
    EXPECT_EQ(first[13], "-");
    EXPECT_EQ(first[14], "default");
    EXPECT_EQ(first[15], "127.0.0.1");
    EXPECT_NE(first[16].find("/proxy"), std::string::npos) << first[16];
    EXPECT_EQ(first[17], "200");
    // Fresh connection: positive microsecond-grid nanoseconds.
    const std::int64_t first_connect = std::stoll(first[18]);
    EXPECT_GE(first_connect, 0);
    EXPECT_GE(std::stoll(first[19]), 0);

    // Only the root id came inbound: the logged hiTraceId is the message id
    // minted for this request — a child of the root, equal to the parent span
    // id the upstream received — not the root id itself.
    EXPECT_EQ(second[2], "access-server-test-entry");
    EXPECT_EQ(upstream_state.requests[1].trace_id, "access-root-2");
    EXPECT_FALSE(second[4].empty());
    EXPECT_NE(second[4], "-");
    EXPECT_NE(second[4], "access-root-2");
    EXPECT_EQ(second[4], upstream_state.requests[1].parent_span_id);
    EXPECT_EQ(second[17], "200");
    EXPECT_LT(std::stoll(second[18]), 0) << second[18];

    // The third request had no trace or real-IP headers: the B3 trace id is a
    // generated 16-char lowercase hex value, the hiTraceId is the message id
    // of a new tree — its own root, so the upstream parent span id and the
    // response Hi-Trace-Id carry the same id — and the client falls back to
    // the transport's peer address (the recording transport reports the
    // unspecified address); the reused upstream connection reports a negative
    // served count.
    EXPECT_EQ(third[2], "access-server-test-entry");
    EXPECT_EQ(third[3].size(), 16u);
    EXPECT_TRUE(std::all_of(third[3].begin(), third[3].end(), [](char character) {
        return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
    })) << third[3];
    EXPECT_FALSE(third[4].empty());
    EXPECT_EQ(third[4], upstream_state.requests[2].parent_span_id);
    EXPECT_EQ(third[4], upstream_state.requests[2].trace_id);
    const std::size_t third_response = output.rfind("HTTP/1.1 ");
    ASSERT_NE(third_response, std::string::npos) << output;
    EXPECT_EQ(third[4], response_header(std::string_view(output).substr(third_response), "Hi-Trace-Id"));
    EXPECT_EQ(third[6], "GET");
    EXPECT_EQ(third[7], "api.example.com");
    EXPECT_FALSE(third[8].empty());
    EXPECT_EQ(third[9], "/proxy");
    EXPECT_EQ(third[17], "200");
    EXPECT_LT(std::stoll(third[18]), 0) << third[18];
    EXPECT_GE(std::stoll(third[19]), 0);

    // Served without a CAT client: nothing is minted. Java logs its Noop
    // placeholder "1" here; that is deliberately not replicated and the column
    // keeps its "-" default.
    EXPECT_EQ(fourth[2], "access-server-test-entry");
    EXPECT_EQ(fourth[3].size(), 16u);
    EXPECT_EQ(fourth[4], "-");
    EXPECT_EQ(fourth[17], "200");
    EXPECT_LT(std::stoll(fourth[18]), 0) << fourth[18];
}

// ---- JSON access log -------------------------------------------------------

using fiber::access_server::test::json_field;
using fiber::access_server::test::JsonAccessFields;
using fiber::access_server::test::parse_json_access_line;

std::vector<std::string> read_log_lines(const std::string &path) {
    std::ifstream file(path, std::ios::binary);
    const std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    std::vector<std::string> lines;
    for (std::size_t position = 0; position < content.size();) {
        const std::size_t newline = content.find('\n', position);
        lines.push_back(
                content.substr(position, newline == std::string::npos ? std::string::npos : newline - position));
        if (newline == std::string::npos) {
            break;
        }
        position = newline + 1;
    }
    return lines;
}

// A proxied request produces one JSON access line. Its upstream fields describe
// the attempt that served it: the address dialed, the upstream status, the
// upstream's Set-Cookie fields, and the bytes and time of the exchange.
TEST(ProxyExecutorTest, RecordsTheUpstreamAttemptOfAProxiedRequestInTheJsonAccessLog) {
    fiber::access_server::test::JsonAccessLogCapture capture;
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());

    UpstreamState upstream_state;
    upstream_state.response = {
            .status = 200,
            .headers = {{"Set-Cookie", "sid=1; Path=/"},
                        {"Content-Type", "text/plain"},
                        {"Set-Cookie", "theme=dark; Path=/"}},
            .body = std::string("hello"),
    };
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    group.start();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", proxy_response_project_config(port));
    ASSERT_TRUE(published) << published.error().message;
    fiber::access_server::ProxyExecutor executor(pool);

    const std::string address = "127.0.0.1:" + std::to_string(port);
    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    const std::string request = "POST /proxy HTTP/1.1\r\n"
                                "Host: api.example.com\r\n"
                                "X-Forwarded-For: 203.0.113.5\r\n"
                                "Content-Length: 5\r\n"
                                "Connection: close\r\n\r\n"
                                "world";
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(), request, &output, &request_promise);
    });
    ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);
    EXPECT_NE(output.find("HTTP/1.1 200"), std::string::npos) << output;

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();

    ASSERT_EQ(capture.lines().size(), 1u) << capture.lines().size();
    const std::optional<JsonAccessFields> fields = parse_json_access_line(capture.lines().front());
    ASSERT_TRUE(fields.has_value()) << capture.lines().front();
    ASSERT_EQ(fields->size(), 48u);
    EXPECT_EQ(json_field(*fields, "server_name"), "orders");
    EXPECT_EQ(json_field(*fields, "status"), "200");
    EXPECT_EQ(json_field(*fields, "request_method"), "POST");
    EXPECT_EQ(json_field(*fields, "request_url"), "/proxy");
    // The request body read from the client is part of the request length.
    EXPECT_EQ(json_field(*fields, "request_length"), std::to_string(request.size()));
    EXPECT_EQ(json_field(*fields, "send_client_body_size"), "5");
    EXPECT_EQ(json_field(*fields, "http_x_forward"), "203.0.113.5");
    EXPECT_EQ(json_field(*fields, "upstream_host"), address);
    EXPECT_EQ(json_field(*fields, "upstream_status"), "200");
    EXPECT_EQ(json_field(*fields, "upstream_response_length"), "5");
    // Only the Set-Cookie fields of the upstream response, in wire order.
    EXPECT_EQ(json_field(*fields, "upstream_cookie_name"), "sid=1; Path=/, theme=dark; Path=/");
    // A static-address route proxies to the instance itself.
    EXPECT_EQ(json_field(*fields, "proxy_host"), address);
    EXPECT_EQ(json_field(*fields, "proxy_port"), std::to_string(port));
    const std::string response_time = json_field(*fields, "upstream_response_time");
    const std::string header_time = json_field(*fields, "upstream_header_time");
    EXPECT_EQ(response_time.find(','), std::string::npos) << response_time;
    EXPECT_EQ(header_time.find(','), std::string::npos) << header_time;
    // The header arrives before the body is done.
    EXPECT_LE(std::stod(header_time), std::stod(response_time));
    // No CAT client and no inbound HI-SPAN-ID: nothing to log for hi_trace_id.
    EXPECT_EQ(json_field(*fields, "hi_trace_id"), "");
}

// A refused dial is an attempt with no upstream response. nginx reports it in
// $upstream_status with the status the client would have seen (502), and so does
// the line; the re-selection that finds nothing is one more such attempt.
TEST(ProxyExecutorTest, ReportsRefusedUpstreamDialsInTheJsonAccessLog) {
    fiber::access_server::test::JsonAccessLogCapture capture;
    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());

    UpstreamState upstream_state;
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    group.start();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    // Stop the fixture to free the port: the route's only address now refuses
    // connections.
    std::promise<void> dead_promise;
    auto dead_future = dead_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        server.server->stop();
        co_await server.server->stop_and_wait();
        co_await server.serve_tasks->join();
        delete server.server;
        server.server = nullptr;
        dead_promise.set_value();
    });
    ASSERT_EQ(dead_future.wait_for(2s), std::future_status::ready);

    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", proxy_response_project_config(port));
    ASSERT_TRUE(published) << published.error().message;
    fiber::access_server::ProxyExecutor executor(pool);

    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(),
                              "GET /proxy HTTP/1.1\r\nHost: api.example.com\r\nConnection: close\r\n\r\n", &output,
                              &request_promise);
    });
    ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);
    EXPECT_NE(output.find("HTTP/1.1 502 Bad Gateway\r\n"), std::string::npos);

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        co_await pool.shutdown_async();
        shutdown_promise.set_value();
    });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();

    const std::string address = "127.0.0.1:" + std::to_string(port);
    ASSERT_EQ(capture.lines().size(), 1u) << capture.lines().size();
    const std::optional<JsonAccessFields> fields = parse_json_access_line(capture.lines().front());
    ASSERT_TRUE(fields.has_value()) << capture.lines().front();
    ASSERT_EQ(fields->size(), 48u);
    EXPECT_EQ(json_field(*fields, "status"), "502");
    // The refused dial, then the selection that found no other address (an empty
    // $upstream_addr element).
    EXPECT_EQ(json_field(*fields, "upstream_host"), address + ", ");
    EXPECT_EQ(json_field(*fields, "upstream_status"), "502, 502");
    EXPECT_EQ(json_field(*fields, "upstream_response_length"), "0, 0");
    EXPECT_EQ(json_field(*fields, "upstream_cookie_name"), "");
    EXPECT_EQ(json_field(*fields, "proxy_host"), address);
    EXPECT_EQ(json_field(*fields, "proxy_port"), std::to_string(port));
    for (const std::string_view key: {"upstream_response_time", "upstream_header_time"}) {
        const std::string times = json_field(*fields, key);
        EXPECT_EQ(std::count(times.begin(), times.end(), ','), 1) << key;
        EXPECT_EQ(times.find('-'), std::string::npos) << times;
    }
}

// End-to-end through the production logging configuration: the JSON ledger is a
// second MessageOnly file beside the Java one, each bound to its own logger.
// Like the Java-ledger test, this initializes the process-global LoggerManager.
TEST(ProxyExecutorTest, WritesTheJsonAccessLogBesideTheJavaLedger) {
    class JsonLedgerLoggingGuard final {
    public:
        JsonLedgerLoggingGuard() {
            std::string pattern = "/tmp/access-json-log-executor-test-XXXXXX";
            std::vector<char> buffer(pattern.begin(), pattern.end());
            buffer.push_back('\0');
            created_ = ::mkdtemp(buffer.data()) != nullptr;
            if (!created_) {
                return;
            }
            directory_ = buffer.data();
            auto logging = fiber::access_server::make_access_process_logging_config(
                    {
                            .console_appender = "access_server_test_stderr",
                            .access_appender = "access_server_test_access_log",
                            .json_access_appender = "access_server_test_access_json_log",
                    },
                    directory_, /*json_access_log=*/true);
            if (!logging || logging->access_appender == fiber::log::kInvalidAppenderId ||
                logging->json_access_appender == fiber::log::kInvalidAppenderId) {
                return;
            }
            if (!fiber::log::LoggerManager::global().initialize(std::move(logging->config))) {
                return;
            }
            initialized_ = true;
            fiber::access_server::install_access_log_channel("access-server-test-entry", /*json_access_log=*/true);
            ready_ = fiber::access_server::access_log_channel() != nullptr;
        }

        ~JsonLedgerLoggingGuard() {
            fiber::access_server::uninstall_access_log_channel();
            if (initialized_) {
                fiber::log::LoggerManager::global().shutdown();
            }
            if (created_) {
                if (DIR *handle = ::opendir(directory_.c_str()); handle != nullptr) {
                    while (const dirent *item = ::readdir(handle)) {
                        const std::string_view name(item->d_name);
                        if (name != "." && name != "..") {
                            (void) ::unlink((directory_ + "/" + std::string(name)).c_str());
                        }
                    }
                    ::closedir(handle);
                }
                (void) ::rmdir(directory_.c_str());
            }
        }

        JsonLedgerLoggingGuard(const JsonLedgerLoggingGuard &) = delete;
        JsonLedgerLoggingGuard &operator=(const JsonLedgerLoggingGuard &) = delete;

        [[nodiscard]] bool ready() const noexcept { return ready_; }
        [[nodiscard]] const std::string &directory() const noexcept { return directory_; }

    private:
        std::string directory_;
        bool created_ = false;
        bool initialized_ = false;
        bool ready_ = false;
    };

    JsonLedgerLoggingGuard guard;
    ASSERT_TRUE(guard.ready());

    fiber::event::EventLoopGroup group(1);
    fiber::http::StealableHttp1ConnectionPoolSet pool(group);
    ASSERT_TRUE(pool.init());

    UpstreamState upstream_state;
    upstream_state.response = {.status = 200, .body = std::string("ok")};
    std::promise<std::uint16_t> port_promise;
    std::promise<TestHttpServer> server_promise;
    auto port_future = port_promise.get_future();
    auto server_future = server_promise.get_future();
    group.start();
    fiber::async::spawn(group.at(0),
                        [&]() { return start_server(&group.at(0), &upstream_state, &port_promise, &server_promise); });

    TestHttpServer server = server_future.get();
    ASSERT_NE(server.server, nullptr);
    const std::uint16_t port = port_future.get();
    ASSERT_NE(port, 0);

    fiber::access_server::RouteConfigStore store;
    auto published = store.apply("orders", proxy_response_project_config(port));
    ASSERT_TRUE(published) << published.error().message;
    fiber::access_server::ProxyExecutor executor(pool);

    std::string output;
    std::promise<void> request_promise;
    auto request_future = request_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() {
        return run_downstream(&group.at(0), &store, executor.adapter(),
                              "GET /proxy HTTP/1.1\r\nHost: api.example.com\r\nConnection: close\r\n\r\n", &output,
                              &request_promise);
    });
    ASSERT_EQ(request_future.wait_for(5s), std::future_status::ready);

    std::promise<void> shutdown_promise;
    auto shutdown_future = shutdown_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() { return shutdown(&pool, &server, &shutdown_promise); });
    ASSERT_EQ(shutdown_future.wait_for(2s), std::future_status::ready);
    group.stop();
    group.join();

    // A synchronous flush guarantees both files are complete here.
    fiber::log::LoggerManager::global().flush();
    const std::vector<std::string> json_lines = read_log_lines(guard.directory() + "/access-json.log");
    const std::vector<std::string> java_lines = read_log_lines(guard.directory() + "/access.log");
    ASSERT_EQ(json_lines.size(), 1u);
    ASSERT_EQ(java_lines.size(), 1u);

    const std::optional<JsonAccessFields> fields = parse_json_access_line(json_lines.front());
    ASSERT_TRUE(fields.has_value()) << json_lines.front();
    EXPECT_EQ(fields->size(), 48u);
    EXPECT_EQ(json_field(*fields, "status"), "200");
    EXPECT_EQ(json_field(*fields, "upstream_host"), "127.0.0.1:" + std::to_string(port));
    EXPECT_EQ(json_field(*fields, "upstream_status"), "200");
    EXPECT_EQ(json_field(*fields, "upstream_response_length"), "2");
    EXPECT_EQ(json_field(*fields, "server_name"), "orders");

    // The Java ledger is untouched by the JSON one: still one tab-separated line
    // per attempt, with the same upstream status in its own column.
    EXPECT_NE(java_lines.front().find("[INFO ploto.ACCESS_LOG] - -"), std::string::npos);
    EXPECT_EQ(std::count(java_lines.front().begin(), java_lines.front().end(), '\t'), 19);
    EXPECT_NE(java_lines.front().find("\t200\t"), std::string::npos) << java_lines.front();
}

} // namespace
