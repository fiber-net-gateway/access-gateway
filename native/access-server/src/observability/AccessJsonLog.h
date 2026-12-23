#ifndef FIBER_ACCESS_SERVER_ACCESS_JSON_LOG_H
#define FIBER_ACCESS_SERVER_ACCESS_JSON_LOG_H

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <fiber/common/IoError.h>
#include <fiber/common/mem/BufPool.h>
#include <fiber/http/HttpConnectionGroupKey.h>
#include <fiber/net/IpAddress.h>

namespace fiber::http {
class HttpExchange;
class HttpHeaders;
} // namespace fiber::http

namespace fiber::access_server {

// One proxy attempt as the JSON access log records it. Every view is static text or a copy in
// the request's buffer pool, so a record stays readable until the request ends.
struct AccessJsonUpstreamAttempt {
    // "upstream_host" ($upstream_addr): the dialed address as "ip:port", bracketed for IPv6.
    std::string_view host;
    // "proxy_host" ($proxy_host): the authority the gateway sends upstream as the Host header.
    std::string_view proxy_host;
    std::uint16_t proxy_port = 0;
    // "upstream_status": the upstream status code. An attempt that failed before a response
    // head arrived keeps the status a client would have seen (502, 504 on timeout, 499 on
    // client abort), the way nginx reports them.
    int status = 0;
    // Milliseconds; negative while the moment has not come.
    std::int64_t header_millis = -1;
    std::int64_t total_millis = -1;
    // "upstream_response_length": response body bytes read from the upstream.
    std::uint64_t response_body_bytes = 0;
    // "upstream_cookie_name": the upstream response's Set-Cookie fields joined with ", ".
    std::string_view set_cookie;
};

// Everything one JSON access line needs. Request-scoped text must outlive the encode call.
struct AccessJsonLogRecord {
    std::int64_t timestamp_ms = 0;
    int utc_offset_minutes = 0;
    std::string_view server_addr;
    std::uint16_t server_port = 0;
    std::string_view server_name;
    std::string_view server_protocol;
    std::string_view client_ip;
    std::string_view client_user;
    int status = 0;
    std::string_view request_method;
    std::uint64_t request_length = 0;
    std::int64_t request_millis = 0;
    std::string_view request_url;
    std::string_view request_line;
    // Response body bytes sent to the client. The line reports it for "send_client_body_size"
    // and for "send_client_size": the response head is not measured, so unlike nginx's
    // $bytes_sent the latter does not include it.
    std::uint64_t send_client_body_size = 0;
    // The client's own X-Forwarded-For ("http_x_forward"); "proxy_add_x_forward" is this
    // value with the peer address appended.
    std::string_view x_forwarded_for;
    std::span<const AccessJsonUpstreamAttempt> upstream_attempts;
    std::string_view http_host;
    std::string_view http_cookie;
    std::string_view http_user_agent;
    std::string_view http_origin;
    std::string_view http_upgrade;
    std::string_view http_referer;
    std::string_view http_x_forwarded_proto;
    bool https = false;
    // Both non-zero once the response was gzip-compressed.
    std::uint64_t gzip_raw_bytes = 0;
    std::uint64_t gzip_compressed_bytes = 0;
    std::string_view args;
    std::uint64_t connection_requests = 0;
    std::uint64_t connection_number = 0;
    std::string_view ssl_protocol;
    std::string_view http_authorization;
    std::string_view ssl_cipher;
    std::string_view hi_trace_id;
    std::string_view trace_parent;
};

// Appends one JSON object plus '\n'. Every value is a string; an absent value is "". The
// result is always well-formed JSON: control characters, quotes, backslashes, and bytes that
// are not valid UTF-8 are escaped. Throws std::bad_alloc when the line cannot be allocated,
// so the caller must guard the call the way it guards every logging failure.
void encode_access_json_log_line(const AccessJsonLogRecord &record, std::string &output);

// ISO 8601 local time with the UTC offset, e.g. 2025-10-09T16:53:20+08:00 (nginx
// $time_iso8601). Writes at most 25 characters and returns their count.
std::size_t format_access_json_timestamp(char *buffer, std::int64_t epoch_ms, int utc_offset_minutes) noexcept;

// What the JSON access log must read before the network-entry header synthesis runs, because
// the synthesis replaces these headers: the client's own forwarding headers and the size of
// the request head as received.
struct AccessJsonLogInbound {
    std::string_view x_forwarded_for;
    std::string_view x_forwarded_proto;
    std::size_t request_head_bytes = 0;
};

// Copies the inbound values above from the exchange into its buffer pool. Returns nullopt
// while the JSON access log is off, so callers do no work for it.
std::optional<AccessJsonLogInbound> capture_access_json_inbound(http::HttpExchange &exchange) noexcept;

// Per-request capture for the JSON access log. Values are observed once, when they are known,
// and copied into the exchange's buffer pool; the line is encoded from them at request end.
// Every method other than capture() is a no-op until capture() finds the log enabled.
class AccessJsonLogState final {
public:
    AccessJsonLogState() noexcept = default;

    AccessJsonLogState(const AccessJsonLogState &) = delete;
    AccessJsonLogState &operator=(const AccessJsonLogState &) = delete;
    AccessJsonLogState(AccessJsonLogState &&) = delete;
    AccessJsonLogState &operator=(AccessJsonLogState &&) = delete;

    // Snapshot for the request entering the handler. `inbound` carries the pre-synthesis
    // values when the network-entry header synthesis runs first; nullptr reads the exchange
    // as it is now.
    void capture(http::HttpExchange &exchange, const AccessJsonLogInbound *inbound) noexcept;

    [[nodiscard]] bool enabled() const noexcept { return enabled_; }

    void set_project(std::string_view project) noexcept;
    // hi_trace_id is the rule of the Java ledger's hiTraceId column: the inbound
    // HI-SPAN-ID header when the request carries one, otherwise `minted_trace_id`
    // (the root transaction's message id, empty without CAT). trace_parent is the
    // W3C traceparent the gateway uses for this request.
    void set_trace_ids(std::string_view minted_trace_id, std::string_view trace_parent) noexcept;

    // Upstream attempts, in selection order.
    void begin_upstream_attempt() noexcept;
    void select_upstream(const http::HttpConnectionGroupKey &key, std::string_view authority) noexcept;
    void record_upstream_response(int status, const http::HttpHeaders &upstream_headers) noexcept;
    void record_upstream_failure(common::IoErr error) noexcept;
    void finish_upstream_attempt() noexcept;
    void add_upstream_response_body_bytes(std::uint64_t bytes) noexcept;

    // Request body bytes read from the client.
    void add_request_body_bytes(std::uint64_t bytes) noexcept;
    void record_compression(std::uint64_t raw_bytes, std::uint64_t compressed_bytes) noexcept;

    [[nodiscard]] AccessJsonLogRecord build_record(const http::HttpExchange &exchange,
                                                   std::int64_t request_millis) noexcept;

private:
    [[nodiscard]] bool has_open_attempt() const noexcept { return open_attempt_ < attempts_.size(); }
    std::string_view copy(std::string_view value) noexcept;

    static constexpr std::size_t kMaxUpstreamAttempts = 4;

    bool enabled_ = false;
    mem::BufPool *pool_ = nullptr;
    std::array<char, net::IpAddress::kMaxTextLen> local_ip_text_{};
    std::array<char, net::IpAddress::kMaxTextLen> remote_ip_text_{};
    std::string_view local_ip_;
    std::string_view remote_ip_;
    std::uint16_t local_port_ = 0;
    std::string_view server_protocol_;
    std::string_view request_url_;
    std::string_view args_;
    std::string_view request_line_;
    std::string_view http_host_;
    std::string_view http_cookie_;
    std::string_view http_user_agent_;
    std::string_view http_origin_;
    std::string_view http_upgrade_;
    std::string_view http_referer_;
    std::string_view http_x_forwarded_proto_;
    std::string_view http_authorization_;
    std::string_view client_user_;
    std::string_view x_forwarded_for_;
    std::string_view ssl_protocol_;
    std::string_view ssl_cipher_;
    std::string_view project_;
    std::string_view inbound_span_id_;
    std::string_view hi_trace_id_;
    std::string_view trace_parent_;
    std::size_t request_head_bytes_ = 0;
    std::uint64_t request_body_bytes_ = 0;
    std::uint64_t gzip_raw_bytes_ = 0;
    std::uint64_t gzip_compressed_bytes_ = 0;
    std::array<AccessJsonUpstreamAttempt, kMaxUpstreamAttempts> attempts_{};
    std::array<std::chrono::steady_clock::time_point, kMaxUpstreamAttempts> attempt_started_{};
    std::size_t attempt_count_ = 0;
    std::size_t open_attempt_ = kMaxUpstreamAttempts;
};

} // namespace fiber::access_server

#endif // FIBER_ACCESS_SERVER_ACCESS_JSON_LOG_H
