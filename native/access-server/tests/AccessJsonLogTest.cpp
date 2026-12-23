#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <future>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <fiber/async/Spawn.h>
#include <fiber/event/EventLoopGroup.h>
#include <fiber/http/HttpConnectionGroupKey.h>
#include <fiber/http/HttpExchange.h>
#include <fiber/http/HttpHeaders.h>
#include <fiber/net/SocketAddress.h>

#include "JsonAccessLogSupport.h"
#include "observability/AccessJsonLog.h"
#include "observability/AccessLogChannel.h"

namespace fiber::access_server {
namespace {

using namespace std::chrono_literals;
using test::json_field;
using test::JsonAccessFields;
using test::parse_json_access_line;

const fiber::net::SocketAddress kPeer{fiber::net::IpAddress::v4({198, 51, 100, 7}), 40000};

// The 46 keys of the nginx log_format, in its order, followed by the two trace ids.
constexpr std::string_view kWireOrder[] = {
        "@timestamp",
        "server_addr",
        "server_name",
        "server_port",
        "server_protocol",
        "client_ip",
        "client_user",
        "status",
        "request_method",
        "request_length",
        "request_time",
        "request_url",
        "request_line",
        "send_client_size",
        "send_client_body_size",
        "proxy_protocol_addr",
        "proxy_add_x_forward",
        "proxy_port",
        "proxy_host",
        "upstream_host",
        "upstream_status",
        "upstream_cache_status",
        "upstream_response_time",
        "upstream_header_time",
        "upstream_cookie_name",
        "upstream_response_length",
        "http_host",
        "http_cookie",
        "http_user_agent",
        "http_origin",
        "http_upgrade",
        "http_referer",
        "http_x_forward",
        "http_x_forwarded_proto",
        "https",
        "http_scheme",
        "gzip_ratio",
        "realpath_root",
        "document_root",
        "is_args",
        "args",
        "connection_requests",
        "connection_number",
        "ssl_protocol",
        "http_authorization",
        "ssl_cipher",
        "hi_trace_id",
        "trace_parent",
};

void expect_wire_order(const JsonAccessFields &fields) {
    ASSERT_EQ(fields.size(), std::size(kWireOrder));
    for (std::size_t index = 0; index < std::size(kWireOrder); ++index) {
        EXPECT_EQ(fields[index].first, kWireOrder[index]) << "field " << index;
    }
}

std::string encode(const AccessJsonLogRecord &record) {
    std::string line;
    encode_access_json_log_line(record, line);
    return line;
}

// Runs `body` on an event loop thread and returns its line: the upstream
// attempt timings read the loop clock.
template<typename Body>
std::string encode_on_loop(Body body) {
    fiber::event::EventLoopGroup group(1);
    group.start();
    std::promise<std::string> line_promise;
    auto line_future = line_promise.get_future();
    fiber::async::spawn(group.at(0), [&]() -> fiber::async::DetachedTask {
        line_promise.set_value(body());
        co_return;
    });
    std::string line = line_future.get();
    group.stop();
    group.join();
    return line;
}

http::HttpConnectionGroupKey upstream_key(std::string_view host, std::uint16_t port,
                                          http::HttpConnectionGroupKey::Scheme scheme) {
    const std::optional<http::HttpConnectionGroupKey> key = http::HttpConnectionGroupKey::make(host, port, scheme);
    EXPECT_TRUE(key.has_value()) << host;
    return key ? *key
               : http::HttpConnectionGroupKey::make("127.0.0.1", 80, http::HttpConnectionGroupKey::Scheme::Http)
                           .value();
}

AccessJsonLogRecord full_record() {
    // Static: the record keeps a view of the array, which must outlive the call.
    static const AccessJsonUpstreamAttempt attempts[] = {
            {
                    .host = "192.0.2.10:8080",
                    .proxy_host = "192.0.2.10",
                    .proxy_port = 8080,
                    .status = 502,
                    .header_millis = 3,
                    .total_millis = 4,
                    .response_body_bytes = 0,
                    .set_cookie = {},
            },
            {
                    .host = "[2001:db8::11]:8080",
                    .proxy_host = "orders.internal.example",
                    .proxy_port = 8080,
                    .status = 200,
                    .header_millis = 12,
                    .total_millis = 1234,
                    .response_body_bytes = 2048,
                    .set_cookie = "sid=abc; Path=/, theme=dark; Path=/",
            },
    };
    AccessJsonLogRecord record{};
    record.timestamp_ms = 1760000000123;
    record.utc_offset_minutes = 480;
    record.server_addr = "192.0.2.1";
    record.server_port = 8080;
    record.server_name = "orders";
    record.server_protocol = "HTTP/1.1";
    record.client_ip = "198.51.100.7";
    record.client_user = "alice";
    record.status = 200;
    record.request_method = "GET";
    record.request_length = 286;
    record.request_millis = 123;
    record.request_url = "/p?x=1";
    record.request_line = "GET /p?x=1 HTTP/1.1";
    record.send_client_body_size = 20;
    record.x_forwarded_for = "203.0.113.5";
    record.upstream_attempts = attempts;
    record.http_host = "api.example.com";
    record.http_cookie = "a=1";
    record.http_user_agent = "curl/8.5.0";
    record.http_origin = "https://origin.example";
    record.http_upgrade = "websocket";
    record.http_referer = "https://ref.example/page";
    record.http_x_forwarded_proto = "https";
    record.https = true;
    record.gzip_raw_bytes = 71;
    record.gzip_compressed_bytes = 34;
    record.args = "x=1";
    record.connection_requests = 3;
    record.connection_number = 42;
    record.ssl_protocol = "TLSv1.3";
    record.http_authorization = "Basic dXNlcjpwYXNz";
    record.ssl_cipher = "TLS_AES_128_GCM_SHA256";
    record.hi_trace_id = "access-span-1";
    record.trace_parent = "00-11111111111111111111111111111111-2222222222222222-01";
    return record;
}

TEST(AccessJsonLogTest, EncodesEveryFieldInTheNginxKeyOrder) {
    EXPECT_EQ(
            encode(full_record()),
            R"json({"@timestamp":"2025-10-09T16:53:20+08:00","server_addr":"192.0.2.1","server_name":"orders","server_port":"8080","server_protocol":"HTTP/1.1","client_ip":"198.51.100.7","client_user":"alice","status":"200","request_method":"GET","request_length":"286","request_time":"0.123","request_url":"/p?x=1","request_line":"GET /p?x=1 HTTP/1.1","send_client_size":"20","send_client_body_size":"20","proxy_protocol_addr":"","proxy_add_x_forward":"203.0.113.5, 198.51.100.7","proxy_port":"8080","proxy_host":"orders.internal.example","upstream_host":"192.0.2.10:8080, [2001:db8::11]:8080","upstream_status":"502, 200","upstream_cache_status":"","upstream_response_time":"0.004, 1.234","upstream_header_time":"0.003, 0.012","upstream_cookie_name":"sid=abc; Path=/, theme=dark; Path=/","upstream_response_length":"0, 2048","http_host":"api.example.com","http_cookie":"a=1","http_user_agent":"curl/8.5.0","http_origin":"https://origin.example","http_upgrade":"websocket","http_referer":"https://ref.example/page","http_x_forward":"203.0.113.5","http_x_forwarded_proto":"https","https":"on","http_scheme":"https","gzip_ratio":"2.09","realpath_root":"","document_root":"","is_args":"?","args":"x=1","connection_requests":"3","connection_number":"42","ssl_protocol":"TLSv1.3","http_authorization":"Basic dXNlcjpwYXNz","ssl_cipher":"TLS_AES_128_GCM_SHA256","hi_trace_id":"access-span-1","trace_parent":"00-11111111111111111111111111111111-2222222222222222-01"}
)json");
}

// A value the gateway has no data for is an empty string, as with nginx's
// escape=json — never a "-" inside the quotes.
TEST(AccessJsonLogTest, EncodesAnEmptyRecordAsEmptyStrings) {
    const std::string line = encode(AccessJsonLogRecord{});
    EXPECT_EQ(
            line,
            R"json({"@timestamp":"1970-01-01T00:00:00+00:00","server_addr":"","server_name":"","server_port":"0","server_protocol":"","client_ip":"","client_user":"","status":"0","request_method":"","request_length":"0","request_time":"0.000","request_url":"","request_line":"","send_client_size":"0","send_client_body_size":"0","proxy_protocol_addr":"","proxy_add_x_forward":"","proxy_port":"","proxy_host":"","upstream_host":"","upstream_status":"","upstream_cache_status":"","upstream_response_time":"","upstream_header_time":"","upstream_cookie_name":"","upstream_response_length":"","http_host":"","http_cookie":"","http_user_agent":"","http_origin":"","http_upgrade":"","http_referer":"","http_x_forward":"","http_x_forwarded_proto":"","https":"","http_scheme":"http","gzip_ratio":"","realpath_root":"","document_root":"","is_args":"","args":"","connection_requests":"0","connection_number":"0","ssl_protocol":"","http_authorization":"","ssl_cipher":"","hi_trace_id":"","trace_parent":""}
)json");

    const std::optional<JsonAccessFields> fields = parse_json_access_line(line);
    ASSERT_TRUE(fields.has_value());
    expect_wire_order(*fields);
}

// Header values are attacker-controlled bytes. Whatever the client sends, the
// line has to stay one parsable JSON object.
TEST(AccessJsonLogTest, EscapesQuotesControlsAndBytesThatAreNotUtf8) {
    AccessJsonLogRecord record{};
    record.timestamp_ms = 0;
    const std::string controls = "a\"b\\c\nd\te\bf\fr\x01\x1f";
    record.http_user_agent = controls;
    record.http_cookie = "caf\xC3\xA9 \xE2\x98\x95"; // valid UTF-8 stays readable
    record.http_referer = "\x7f\xFF\xC0\x80\xED\xA0\x80\xE4\xB8"; // DEL, then four broken sequences
    record.http_origin = "\xE4\xB8\xAD\xF0\x9F\x98\x80\xF4\x8F\xBF\xBF"; // 中文, U+1F600, U+10FFFF
    record.hi_trace_id = "\";\t";

    const std::string line = encode(record);
    // Nothing below 0x20 and no raw quote-breaking byte reaches the file.
    for (std::size_t index = 0; index + 1 < line.size(); ++index) {
        ASSERT_GE(static_cast<unsigned char>(line[index]), 0x20U) << index;
    }
    const std::optional<JsonAccessFields> fields = parse_json_access_line(line);
    ASSERT_TRUE(fields.has_value());
    EXPECT_EQ(json_field(*fields, "http_user_agent"), controls);
    EXPECT_EQ(json_field(*fields, "http_cookie"), std::string("caf\xC3\xA9 \xE2\x98\x95"));
    EXPECT_EQ(json_field(*fields, "http_origin"), std::string("\xE4\xB8\xAD\xF0\x9F\x98\x80\xF4\x8F\xBF\xBF"));
    // A broken sequence is not dropped: each of its bytes becomes that code point.
    EXPECT_EQ(json_field(*fields, "http_referer"),
              std::string("\x7f\xC3\xBF\xC3\x80\xC2\x80\xC3\xAD\xC2\xA0\xC2\x80\xC3\xA4\xC2\xB8"));
    EXPECT_EQ(json_field(*fields, "hi_trace_id"), "\";\t");
}

TEST(AccessJsonLogTest, RendersGzipRatioAsOriginalOverCompressed) {
    struct Case {
        std::uint64_t raw;
        std::uint64_t compressed;
        std::string_view expected;
    };
    const Case cases[] = {
            {71, 34, "2.09"}, // the nginx reference line for this pair
            {1, 3, "0.33"},   {3, 1, "3.00"}, {1000, 3, "333.33"}, {2049, 200, "10.25"}, // 10.245 rounds half up
            {0, 34, ""}, // not compressed: nothing to report
            {71, 0, ""},
    };
    for (const Case &item: cases) {
        AccessJsonLogRecord record{};
        record.gzip_raw_bytes = item.raw;
        record.gzip_compressed_bytes = item.compressed;
        const std::optional<JsonAccessFields> fields = parse_json_access_line(encode(record));
        ASSERT_TRUE(fields.has_value());
        EXPECT_EQ(json_field(*fields, "gzip_ratio"), item.expected) << item.raw << '/' << item.compressed;
    }
}

TEST(AccessJsonLogTest, FormatsTheTimestampLikeNginxTimeIso8601) {
    struct Case {
        std::int64_t epoch_ms;
        int offset_minutes;
        std::string_view expected;
    };
    const Case cases[] = {
            {0, 0, "1970-01-01T00:00:00+00:00"},
            {0, 480, "1970-01-01T08:00:00+08:00"},
            {1760000000123, 480, "2025-10-09T16:53:20+08:00"},
            {1760000000123, -300, "2025-10-09T03:53:20-05:00"},
            // The millisecond part is dropped, the instant is not rounded up.
            {1760000000999, 0, "2025-10-09T08:53:20+00:00"},
            {-1, 0, "1969-12-31T23:59:59+00:00"},
            {1583020800000, 60, "2020-03-01T01:00:00+01:00"},
    };
    for (const Case &item: cases) {
        std::array<char, 64> buffer{};
        std::memset(buffer.data(), '#', buffer.size());
        const std::size_t length = format_access_json_timestamp(buffer.data(), item.epoch_ms, item.offset_minutes);
        ASSERT_EQ(length, 25u) << item.expected;
        EXPECT_EQ(std::string_view(buffer.data(), length), item.expected);
        // Exactly 25 characters are written.
        EXPECT_EQ(buffer[length], '#');
    }
}

TEST(AccessJsonLogTest, InboundCaptureIsOffUntilTheJsonAccessLogIsEnabled) {
    http::HttpExchange exchange{kPeer};
    EXPECT_FALSE(capture_access_json_inbound(exchange).has_value());

    // An access log channel without the JSON ledger is not enough.
    install_access_log_channel("access-server-test-entry");
    const std::optional<AccessJsonLogInbound> disabled = capture_access_json_inbound(exchange);
    uninstall_access_log_channel();
    EXPECT_FALSE(disabled.has_value());

    test::JsonAccessLogCapture capture;
    http::HttpHeaders &headers = exchange.request_headers();
    ASSERT_TRUE(headers.add("Host", "api.example.com") != nullptr);
    ASSERT_TRUE(headers.add("X-Forwarded-For", "203.0.113.5") != nullptr);
    ASSERT_TRUE(headers.add("X-Forwarded-Proto", "https") != nullptr);
    ASSERT_TRUE(headers.add("X-Forwarded-For", "198.51.100.7") != nullptr);
    exchange.uri().unparsed_uri = "/x";

    const std::optional<AccessJsonLogInbound> inbound = capture_access_json_inbound(exchange);
    ASSERT_TRUE(inbound.has_value());
    // Repeated lines are joined the way nginx renders them, in wire order.
    EXPECT_EQ(inbound->x_forwarded_for, "203.0.113.5, 198.51.100.7");
    EXPECT_EQ(inbound->x_forwarded_proto, "https");
    // Request line " /x  CRLF" (no method or version on this bare exchange), the four
    // fields as "Name: value", and the blank line.
    EXPECT_EQ(inbound->request_head_bytes, 6u + 23u + 30u + 26u + 31u + 2u);
}

TEST(AccessJsonLogTest, CaptureReadsTheRequestAsTheClientSentIt) {
    test::JsonAccessLogCapture capture;
    http::HttpExchange exchange{kPeer};
    http::HttpHeaders &headers = exchange.request_headers();
    ASSERT_TRUE(headers.add("Host", "API.Example.COM:8443") != nullptr);
    ASSERT_TRUE(headers.add("Authorization", "Basic YWxpY2U6c2VjcmV0") != nullptr);
    ASSERT_TRUE(headers.add("Cookie", "sid=\"q\\b\"; theme=dark") != nullptr);
    ASSERT_TRUE(headers.add("User-Agent", "agent/1") != nullptr);
    ASSERT_TRUE(headers.add("Origin", "https://origin.example") != nullptr);
    ASSERT_TRUE(headers.add("Upgrade", "websocket") != nullptr);
    ASSERT_TRUE(headers.add("Referer", "https://ref.example/page") != nullptr);
    ASSERT_TRUE(headers.add("X-Forwarded-For", "203.0.113.5") != nullptr);
    ASSERT_TRUE(headers.add("X-Forwarded-Proto", "https") != nullptr);
    exchange.uri().unparsed_uri = "/a?b=c";
    exchange.uri().query = "b=c";

    AccessJsonLogState state;
    EXPECT_FALSE(state.enabled());
    state.capture(exchange, nullptr);
    ASSERT_TRUE(state.enabled());
    state.set_project("orders");

    // The request head keeps changing after the capture (scripts, the test-mode
    // Host rewrite); the line must not follow.
    ASSERT_TRUE(headers.set("Host", "other.example") != nullptr);
    ASSERT_TRUE(headers.set("Cookie", "replaced") != nullptr);
    exchange.uri().unparsed_uri = "/rewritten";
    exchange.uri().query = "";

    const AccessJsonLogRecord record = state.build_record(exchange, 7);
    EXPECT_EQ(record.server_name, "orders");
    // $host: the Host header lowercased and without its port.
    EXPECT_EQ(record.http_host, "api.example.com");
    EXPECT_EQ(record.http_cookie, "sid=\"q\\b\"; theme=dark");
    EXPECT_EQ(record.http_authorization, "Basic YWxpY2U6c2VjcmV0");
    // $remote_user: the user of the Basic credential.
    EXPECT_EQ(record.client_user, "alice");
    EXPECT_EQ(record.http_user_agent, "agent/1");
    EXPECT_EQ(record.http_origin, "https://origin.example");
    EXPECT_EQ(record.http_upgrade, "websocket");
    EXPECT_EQ(record.http_referer, "https://ref.example/page");
    EXPECT_EQ(record.x_forwarded_for, "203.0.113.5");
    EXPECT_EQ(record.http_x_forwarded_proto, "https");
    EXPECT_EQ(record.request_url, "/a?b=c");
    EXPECT_EQ(record.args, "b=c");
    EXPECT_EQ(record.request_millis, 7);
    EXPECT_EQ(record.client_ip, "198.51.100.7");
    EXPECT_FALSE(record.https);
    EXPECT_EQ(record.ssl_protocol, "");
    EXPECT_EQ(record.status, 0);
    // The request head as received: its line, its nine fields, the blank line.
    EXPECT_EQ(record.request_length, 274u);

    const std::optional<JsonAccessFields> fields = parse_json_access_line(encode(record));
    ASSERT_TRUE(fields.has_value());
    expect_wire_order(*fields);
    EXPECT_EQ(json_field(*fields, "server_name"), "orders");
    EXPECT_EQ(json_field(*fields, "http_host"), "api.example.com");
    EXPECT_EQ(json_field(*fields, "client_user"), "alice");
    EXPECT_EQ(json_field(*fields, "http_cookie"), "sid=\"q\\b\"; theme=dark");
    EXPECT_EQ(json_field(*fields, "proxy_add_x_forward"), "203.0.113.5, 198.51.100.7");
    EXPECT_EQ(json_field(*fields, "is_args"), "?");
    EXPECT_EQ(json_field(*fields, "args"), "b=c");
    EXPECT_EQ(json_field(*fields, "https"), "");
    EXPECT_EQ(json_field(*fields, "http_scheme"), "http");
    EXPECT_EQ(json_field(*fields, "upstream_host"), "");
    EXPECT_EQ(json_field(*fields, "hi_trace_id"), "");
}

TEST(AccessJsonLogTest, IgnoresCredentialsThatAreNotBasicOrDoNotDecode) {
    test::JsonAccessLogCapture capture;
    const char *const authorizations[] = {"Bearer abc", "Basic", "Basic !!!!", "Basic YWxpY2U=", ""};
    for (const char *const authorization: authorizations) {
        http::HttpExchange exchange{kPeer};
        if (authorization[0] != '\0') {
            ASSERT_TRUE(exchange.request_headers().add("Authorization", authorization) != nullptr);
        }
        AccessJsonLogState state;
        state.capture(exchange, nullptr);
        EXPECT_EQ(state.build_record(exchange, 0).client_user, "") << authorization;
    }
    // A lowercase scheme and a padded credential still decode.
    http::HttpExchange exchange{kPeer};
    ASSERT_TRUE(exchange.request_headers().add("Authorization", "basic YWxpY2U6c2VjcmV0") != nullptr);
    AccessJsonLogState state;
    state.capture(exchange, nullptr);
    EXPECT_EQ(state.build_record(exchange, 0).client_user, "alice");
}

TEST(AccessJsonLogTest, RecordsUpstreamAttemptsWithTheStatusNginxReportsForFailures) {
    test::JsonAccessLogCapture capture;
    const std::string line = encode_on_loop([&]() {
        http::HttpExchange exchange{kPeer};
        AccessJsonLogState state;
        state.capture(exchange, nullptr);

        // No attempt yet: body bytes have nowhere to go.
        state.add_upstream_response_body_bytes(99);

        state.begin_upstream_attempt();
        state.select_upstream(upstream_key("192.0.2.10", 8080, http::HttpConnectionGroupKey::Scheme::Http),
                              "192.0.2.10:8080");
        state.record_upstream_failure(common::IoErr::TimedOut);
        state.finish_upstream_attempt();

        // Nothing could be selected: nginx keeps 502 for such an attempt.
        state.begin_upstream_attempt();
        state.finish_upstream_attempt();

        state.begin_upstream_attempt();
        state.select_upstream(upstream_key("192.0.2.12", 8080, http::HttpConnectionGroupKey::Scheme::Http),
                              "192.0.2.12:8080");
        state.record_upstream_failure(common::IoErr::Canceled);
        state.finish_upstream_attempt();

        http::HttpHeaders upstream_head{exchange.pool()};
        upstream_head.add("Set-Cookie", "sid=1; Path=/");
        upstream_head.add("Content-Type", "text/plain");
        upstream_head.add("Set-Cookie", "theme=dark; Path=/");
        state.begin_upstream_attempt();
        state.select_upstream(upstream_key("192.0.2.13", 8080, http::HttpConnectionGroupKey::Scheme::Http),
                              "192.0.2.13:8080");
        state.record_upstream_response(200, upstream_head);
        state.add_upstream_response_body_bytes(10);
        state.add_upstream_response_body_bytes(6);
        // A failure after the response head does not overwrite the upstream status.
        state.record_upstream_failure(common::IoErr::BrokenPipe);
        state.finish_upstream_attempt();

        // A fifth attempt is more than one request can make; nothing is recorded for it.
        state.begin_upstream_attempt();
        state.select_upstream(upstream_key("192.0.2.14", 8080, http::HttpConnectionGroupKey::Scheme::Http),
                              "192.0.2.14:8080");

        state.add_request_body_bytes(4096);
        return encode(state.build_record(exchange, 2500));
    });

    const std::optional<JsonAccessFields> fields = parse_json_access_line(line);
    ASSERT_TRUE(fields.has_value());
    EXPECT_EQ(json_field(*fields, "upstream_host"), "192.0.2.10:8080, , 192.0.2.12:8080, 192.0.2.13:8080");
    EXPECT_EQ(json_field(*fields, "upstream_status"), "504, 502, 499, 200");
    EXPECT_EQ(json_field(*fields, "upstream_response_length"), "0, 0, 0, 16");
    // proxy_host / proxy_port describe the upstream that was selected last.
    EXPECT_EQ(json_field(*fields, "proxy_host"), "192.0.2.13:8080");
    EXPECT_EQ(json_field(*fields, "proxy_port"), "8080");
    // Only the Set-Cookie fields, in wire order.
    EXPECT_EQ(json_field(*fields, "upstream_cookie_name"), "sid=1; Path=/, theme=dark; Path=/");
    EXPECT_EQ(json_field(*fields, "request_time"), "2.500");
    // 4096 body bytes plus the empty request head of this bare exchange (" " CRLF CRLF).
    EXPECT_EQ(json_field(*fields, "request_length"), "4102");
    // The response head is not measured: send_client_size is the body size alone.
    EXPECT_EQ(json_field(*fields, "send_client_size"), "0");
    EXPECT_EQ(json_field(*fields, "send_client_body_size"), "0");
    // Four attempts: every time is present and never negative.
    const std::string response_time = json_field(*fields, "upstream_response_time");
    const std::string header_time = json_field(*fields, "upstream_header_time");
    EXPECT_EQ(std::count(response_time.begin(), response_time.end(), ','), 3);
    EXPECT_EQ(std::count(header_time.begin(), header_time.end(), ','), 3);
    EXPECT_EQ(response_time.find('-'), std::string::npos);
    EXPECT_EQ(header_time.find('-'), std::string::npos);
}

TEST(AccessJsonLogTest, NamesTheDialedAddressOfPinnedKeysAndTheNameOfResolvedOnes) {
    test::JsonAccessLogCapture capture;
    const std::string line = encode_on_loop([&]() {
        http::HttpExchange exchange{kPeer};
        AccessJsonLogState state;
        state.capture(exchange, nullptr);
        const http::HttpConnectionGroupKey by_name =
                upstream_key("orders.internal.example", 8443, http::HttpConnectionGroupKey::Scheme::Https);
        const std::optional<http::HttpConnectionGroupKey> pinned = http::HttpConnectionGroupKey::make(
                "orders.internal.example", 8443, http::HttpConnectionGroupKey::Scheme::Https,
                net::IpAddress::v4({192, 0, 2, 13}));
        const http::HttpConnectionGroupKey literal_v6 =
                upstream_key("2001:db8::13", 8080, http::HttpConnectionGroupKey::Scheme::Http);
        if (!pinned) {
            return std::string("pinned key rejected");
        }
        state.begin_upstream_attempt();
        state.select_upstream(by_name, "orders.internal.example");
        state.finish_upstream_attempt();
        state.begin_upstream_attempt();
        state.select_upstream(*pinned, "orders.internal.example");
        state.finish_upstream_attempt();
        state.begin_upstream_attempt();
        state.select_upstream(literal_v6, "[2001:db8::13]:8080");
        state.finish_upstream_attempt();
        return encode(state.build_record(exchange, 0));
    });

    const std::optional<JsonAccessFields> fields = parse_json_access_line(line);
    ASSERT_TRUE(fields.has_value()) << line;
    // A name the pool resolves is all the log can show; a pinned or literal key
    // names the address that was dialed.
    EXPECT_EQ(json_field(*fields, "upstream_host"),
              "orders.internal.example:8443, 192.0.2.13:8443, [2001:db8::13]:8080");
    EXPECT_EQ(json_field(*fields, "proxy_host"), "[2001:db8::13]:8080");
}

} // namespace
} // namespace fiber::access_server
