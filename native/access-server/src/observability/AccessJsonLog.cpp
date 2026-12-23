#include "AccessJsonLog.h"

#include "AccessLogChannel.h"
#include "AccessLogLine.h"

#include <fiber/common/util/Base64.h>
#include <fiber/event/EventLoop.h>
#include <fiber/http/HttpExchange.h>
#include <fiber/http/HttpHeaderHash.h>
#include <fiber/http/HttpHeaders.h>
#include <fiber/http/HttpHost.h>

#include <charconv>
#include <cstring>
#include <limits>

namespace fiber::access_server {
namespace {

constexpr std::string_view kHostLowcase = "host";
constexpr std::uint64_t kHostHash = http::http_header_name_hash(kHostLowcase);
constexpr std::string_view kCookieLowcase = "cookie";
constexpr std::uint64_t kCookieHash = http::http_header_name_hash(kCookieLowcase);
constexpr std::string_view kAuthorizationLowcase = "authorization";
constexpr std::uint64_t kAuthorizationHash = http::http_header_name_hash(kAuthorizationLowcase);
constexpr std::string_view kSpanIdLowcase = "hi-span-id";
constexpr std::uint64_t kSpanIdHash = http::http_header_name_hash(kSpanIdLowcase);
constexpr std::string_view kUserAgentLowcase = "user-agent";
constexpr std::uint64_t kUserAgentHash = http::http_header_name_hash(kUserAgentLowcase);
constexpr std::string_view kOriginLowcase = "origin";
constexpr std::uint64_t kOriginHash = http::http_header_name_hash(kOriginLowcase);
constexpr std::string_view kUpgradeLowcase = "upgrade";
constexpr std::uint64_t kUpgradeHash = http::http_header_name_hash(kUpgradeLowcase);
constexpr std::string_view kRefererLowcase = "referer";
constexpr std::uint64_t kRefererHash = http::http_header_name_hash(kRefererLowcase);
constexpr std::string_view kForwardedForLowcase = "x-forwarded-for";
constexpr std::uint64_t kForwardedForHash = http::http_header_name_hash(kForwardedForLowcase);
constexpr std::string_view kForwardedProtoLowcase = "x-forwarded-proto";
constexpr std::uint64_t kForwardedProtoHash = http::http_header_name_hash(kForwardedProtoLowcase);
constexpr std::string_view kSetCookieLowcase = "set-cookie";
constexpr std::uint64_t kSetCookieHash = http::http_header_name_hash(kSetCookieLowcase);

constexpr char kHexDigits[] = "0123456789ABCDEF";

// Status the client would have seen had the attempt been the last one; nginx reports
// $upstream_status the same way.
int upstream_failure_status(common::IoErr error) noexcept {
    if (error == common::IoErr::TimedOut) {
        return 504;
    }
    if (error == common::IoErr::Canceled) {
        return 499;
    }
    return 502;
}

bool ascii_iequals(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        const char a = left[index];
        const char b = right[index];
        if (a == b || (a >= 'a' && a <= 'z' && b == a - 'a' + 'A') || (b >= 'a' && b <= 'z' && a == b - 'a' + 'A')) {
            continue;
        }
        return false;
    }
    return true;
}

std::string_view copy_to_pool(mem::BufPool &pool, std::string_view value) noexcept {
    if (value.empty()) {
        return {};
    }
    char *copy = pool.alloc<char>(value.size());
    if (copy == nullptr) {
        return {};
    }
    std::memcpy(copy, value.data(), value.size());
    return {copy, value.size()};
}

std::string_view join_to_pool(mem::BufPool &pool, std::initializer_list<std::string_view> parts) noexcept {
    std::size_t size = 0;
    for (const std::string_view part: parts) {
        size += part.size();
    }
    if (size == 0) {
        return {};
    }
    char *out = pool.alloc<char>(size);
    if (out == nullptr) {
        return {};
    }
    std::size_t position = 0;
    for (const std::string_view part: parts) {
        // An empty part may carry a null data pointer, which memcpy must not see.
        if (!part.empty()) {
            std::memcpy(out + position, part.data(), part.size());
            position += part.size();
        }
    }
    return {out, size};
}

std::string_view protocol_text(const http::HttpExchange &exchange) noexcept {
    switch (exchange.version()) {
        case http::HttpVersion::HTTP_1_0:
            return exchange.version_view().empty() ? std::string_view("HTTP/1.0") : exchange.version_view();
        case http::HttpVersion::HTTP_1_1:
            return exchange.version_view().empty() ? std::string_view("HTTP/1.1") : exchange.version_view();
        case http::HttpVersion::HTTP_2_0:
            return "HTTP/2.0";
        case http::HttpVersion::HTTP_3_0:
            return "HTTP/3.0";
        default:
            return exchange.version_view();
    }
}

// Joins every field with this name using ", " — how nginx renders a repeated header line —
// in wire order. Same-name fields come back from the hash table in reverse insertion order,
// so the copy is laid down from the end of the buffer towards its start.
std::string_view joined_header(mem::BufPool &pool, const http::HttpHeaders &headers, std::string_view lowcase,
                               std::uint64_t hash) noexcept {
    std::size_t total = 0;
    std::size_t count = 0;
    for (const http::HttpHeaders::HeaderField &field: headers.get_all(lowcase, hash)) {
        if (field.value_len > std::numeric_limits<std::size_t>::max() - total - 2) {
            return {};
        }
        total += field.value_len + 2;
        ++count;
    }
    if (count == 0) {
        return {};
    }
    char *const out = pool.alloc<char>(total);
    if (out == nullptr) {
        return {};
    }
    std::size_t end = total;
    for (const http::HttpHeaders::HeaderField &field: headers.get_all(lowcase, hash)) {
        end -= field.value_len + 2;
        if (field.value_len != 0) {
            std::memcpy(out + end, field.value, field.value_len);
        }
        out[end + field.value_len] = ',';
        out[end + field.value_len + 1] = ' ';
    }
    return {out + end, total - end - 2};
}

// Size of the request head as the client sent it: request line, every header field in
// "Name: value" form, and the terminating blank line. Repeated fields count once each.
std::size_t request_head_size(const http::HttpExchange &exchange) noexcept {
    // request line (method SP request-target SP version CRLF), fields, blank line.
    std::size_t total =
            exchange.method_view().size() + exchange.uri().unparsed_uri.size() + protocol_text(exchange).size() + 4;
    for (const http::HttpHeaders::HeaderField &field: exchange.request_headers()) {
        total += static_cast<std::size_t>(field.name_len) + field.value_len + 4;
    }
    return total + 2;
}

std::string_view normalized_host(mem::BufPool &pool, std::string_view raw) noexcept {
    std::string_view normalized;
    if (http::http_normalize_host(raw, normalized, &pool) != common::IoErr::None) {
        return {};
    }
    // A lowercase, port-free Host borrows the request head; copy so the value cannot be
    // invalidated by later request-header mutations.
    return copy_to_pool(pool, normalized);
}

// The username of an "Authorization: Basic" credential, decoded ($remote_user).
std::string_view basic_auth_user(mem::BufPool &pool, std::string_view authorization) noexcept {
    constexpr std::string_view kBasic = "Basic ";
    if (!ascii_iequals(authorization.substr(0, kBasic.size()), kBasic)) {
        return {};
    }
    const std::string_view encoded = authorization.substr(kBasic.size());
    bool valid = false;
    const std::size_t size = fiber::util::base64_decoded_size(encoded, valid);
    if (!valid || size == 0) {
        return {};
    }
    char *const decoded = pool.alloc<char>(size);
    if (decoded == nullptr) {
        return {};
    }
    if (!fiber::util::base64_decode_into(encoded, reinterpret_cast<std::uint8_t *>(decoded))) {
        return {};
    }
    const std::size_t colon = std::string_view(decoded, size).find(':');
    return colon == std::string_view::npos ? std::string_view{} : std::string_view(decoded, colon);
}

std::string_view upstream_host_text(mem::BufPool &pool, const http::HttpConnectionGroupKey &key) noexcept {
    net::IpAddress address;
    // A pinned or literal key carries the dialed address; a name resolved by the pool does not,
    // so the name is all the log can show.
    bool literal = false;
    if (key.has_ip()) {
        address = key.ip();
        literal = true;
    } else {
        literal = net::IpAddress::parse(key.host(), address);
    }
    char *const out = pool.alloc<char>(key.host().size() + net::IpAddress::kMaxTextLen + 8);
    if (out == nullptr) {
        return {};
    }
    std::size_t size = 0;
    if (literal) {
        std::array<char, net::IpAddress::kMaxTextLen> text{};
        const std::string_view ip = address.to_string_view(text);
        if (address.is_v6()) {
            out[size++] = '[';
        }
        if (!ip.empty()) {
            std::memcpy(out + size, ip.data(), ip.size());
            size += ip.size();
        }
        if (address.is_v6()) {
            out[size++] = ']';
        }
    } else {
        if (!key.host().empty()) {
            std::memcpy(out, key.host().data(), key.host().size());
            size = key.host().size();
        }
    }
    out[size++] = ':';
    const auto port = std::to_chars(out + size, out + size + 5, key.port());
    size += static_cast<std::size_t>(port.ptr - (out + size));
    return {out, size};
}

std::int64_t elapsed_millis(std::chrono::steady_clock::time_point started) noexcept {
    const auto elapsed = event::EventLoop::current().now() - started;
    return std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
}

// Length of the well-formed UTF-8 sequence at `position`, or 0 when the bytes there are not
// one (truncated, overlong, surrogate, or beyond U+10FFFF).
std::size_t utf8_sequence_length(std::string_view value, std::size_t position) noexcept {
    const auto first = static_cast<unsigned char>(value[position]);
    std::size_t length = 0;
    std::uint32_t code_point = 0;
    std::uint32_t minimum = 0;
    if (first >= 0xC2 && first <= 0xDF) {
        length = 2;
        code_point = first & 0x1FU;
        minimum = 0x80;
    } else if (first >= 0xE0 && first <= 0xEF) {
        length = 3;
        code_point = first & 0x0FU;
        minimum = 0x800;
    } else if (first >= 0xF0 && first <= 0xF4) {
        length = 4;
        code_point = first & 0x07U;
        minimum = 0x10000;
    } else {
        return 0;
    }
    if (position + length > value.size()) {
        return 0;
    }
    for (std::size_t index = 1; index < length; ++index) {
        const auto byte = static_cast<unsigned char>(value[position + index]);
        if ((byte & 0xC0U) != 0x80U) {
            return 0;
        }
        code_point = (code_point << 6U) | (byte & 0x3FU);
    }
    const bool surrogate = code_point >= 0xD800 && code_point <= 0xDFFF;
    return code_point < minimum || surrogate ? 0 : length;
}

// Appends the content of a JSON string (without the quotes), escaping what JSON requires.
void append_escaped(std::string &out, std::string_view value) noexcept {
    std::size_t run = 0;
    const auto flush = [&out, value, &run](std::size_t end) noexcept {
        if (end > run) {
            out.append(value.data() + run, end - run);
        }
    };
    for (std::size_t index = 0; index < value.size();) {
        const auto byte = static_cast<unsigned char>(value[index]);
        if (byte < 0x20 || byte == '"' || byte == '\\') {
            flush(index);
            ++index;
            run = index;
            switch (byte) {
                case '"':
                    out.append("\\\"");
                    break;
                case '\\':
                    out.append("\\\\");
                    break;
                case '\b':
                    out.append("\\b");
                    break;
                case '\f':
                    out.append("\\f");
                    break;
                case '\n':
                    out.append("\\n");
                    break;
                case '\r':
                    out.append("\\r");
                    break;
                case '\t':
                    out.append("\\t");
                    break;
                default:
                    out.append("\\u00");
                    out.push_back(kHexDigits[byte >> 4U]);
                    out.push_back(kHexDigits[byte & 0x0FU]);
                    break;
            }
            continue;
        }
        if (byte < 0x80) {
            // 0x7F included: JSON permits every unescaped U+0020..U+10FFFF character raw.
            ++index;
            continue;
        }
        const std::size_t length = utf8_sequence_length(value, index);
        if (length != 0) {
            index += length;
            continue;
        }
        flush(index);
        ++index;
        run = index;
        // One byte that is not part of a well-formed sequence becomes the character with
        // that code point, so the line stays well-formed without losing information.
        out.append("\\u00");
        out.push_back(kHexDigits[byte >> 4U]);
        out.push_back(kHexDigits[byte & 0x0FU]);
    }
    flush(value.size());
}

// Every value of the line is a quoted string, so a field is its name, an escaped content,
// and a closing quote.
class LineWriter final {
public:
    explicit LineWriter(std::string &out) noexcept : out_(out) {}

    void begin(std::string_view name) noexcept {
        out_.append(",\"");
        out_.append(name);
        out_.append("\":\"");
    }
    void end() noexcept { out_.push_back('"'); }

    void text(std::string_view value) noexcept { append_escaped(out_, value); }

    void number(std::uint64_t value) noexcept {
        std::array<char, 20> buffer{};
        const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
        out_.append(buffer.data(), static_cast<std::size_t>(converted.ptr - buffer.data()));
    }

    // Seconds with three decimals, as nginx renders its durations; nothing while unknown.
    void seconds(std::int64_t millis) noexcept {
        if (millis < 0) {
            return;
        }
        number(static_cast<std::uint64_t>(millis) / 1000);
        out_.push_back('.');
        const unsigned remainder = static_cast<unsigned>(millis % 1000);
        out_.push_back(static_cast<char>('0' + remainder / 100));
        out_.push_back(static_cast<char>('0' + (remainder / 10) % 10));
        out_.push_back(static_cast<char>('0' + remainder % 10));
    }

private:
    std::string &out_;
};

template<typename Render>
void append_list(LineWriter &line, std::span<const AccessJsonUpstreamAttempt> attempts, Render render) noexcept {
    bool first = true;
    for (const AccessJsonUpstreamAttempt &attempt: attempts) {
        if (!first) {
            line.text(", ");
        }
        first = false;
        render(line, attempt);
    }
}

const AccessJsonUpstreamAttempt *last_attempt(std::span<const AccessJsonUpstreamAttempt> attempts,
                                              bool (*matches)(const AccessJsonUpstreamAttempt &)) noexcept {
    for (std::size_t index = attempts.size(); index > 0; --index) {
        if (matches(attempts[index - 1])) {
            return &attempts[index - 1];
        }
    }
    return nullptr;
}

bool attempt_selected(const AccessJsonUpstreamAttempt &attempt) noexcept { return attempt.proxy_port != 0; }
bool attempt_answered(const AccessJsonUpstreamAttempt &attempt) noexcept { return attempt.header_millis >= 0; }

} // namespace

std::size_t format_access_json_timestamp(char *buffer, std::int64_t epoch_ms, int utc_offset_minutes) noexcept {
    std::array<char, 32> local{};
    // "YYYY-MM-DD HH:MM:SS.mmm", fixed width.
    (void) format_access_log_timestamp(local.data(), epoch_ms, utc_offset_minutes);
    std::memcpy(buffer, local.data(), 10);
    buffer[10] = 'T';
    std::memcpy(buffer + 11, local.data() + 11, 8);
    std::size_t position = 19;
    const std::int64_t offset = utc_offset_minutes < 0 ? -static_cast<std::int64_t>(utc_offset_minutes)
                                                       : static_cast<std::int64_t>(utc_offset_minutes);
    buffer[position++] = utc_offset_minutes < 0 ? '-' : '+';
    buffer[position++] = static_cast<char>('0' + offset / 60 / 10);
    buffer[position++] = static_cast<char>('0' + offset / 60 % 10);
    buffer[position++] = ':';
    buffer[position++] = static_cast<char>('0' + offset % 60 / 10);
    buffer[position++] = static_cast<char>('0' + offset % 60 % 10);
    return position;
}

void encode_access_json_log_line(const AccessJsonLogRecord &record, std::string &output) {
    std::size_t reserve = 1200;
    for (const std::string_view value: {record.server_addr,
                                        record.server_name,
                                        record.server_protocol,
                                        record.client_ip,
                                        record.client_user,
                                        record.request_method,
                                        record.request_url,
                                        record.request_line,
                                        record.x_forwarded_for,
                                        record.http_host,
                                        record.http_cookie,
                                        record.http_user_agent,
                                        record.http_origin,
                                        record.http_upgrade,
                                        record.http_referer,
                                        record.http_x_forwarded_proto,
                                        record.args,
                                        record.ssl_protocol,
                                        record.http_authorization,
                                        record.ssl_cipher,
                                        record.hi_trace_id,
                                        record.trace_parent}) {
        reserve += value.size();
    }
    for (const AccessJsonUpstreamAttempt &attempt: record.upstream_attempts) {
        reserve += attempt.host.size() + attempt.proxy_host.size() + attempt.set_cookie.size() + 64;
    }
    output.reserve(output.size() + reserve);

    std::array<char, 32> timestamp{};
    const std::size_t timestamp_length =
            format_access_json_timestamp(timestamp.data(), record.timestamp_ms, record.utc_offset_minutes);
    output.append("{\"@timestamp\":\"");
    output.append(timestamp.data(), timestamp_length);
    output.push_back('"');

    LineWriter line(output);
    line.begin("server_addr");
    line.text(record.server_addr);
    line.end();
    line.begin("server_name");
    line.text(record.server_name);
    line.end();
    line.begin("server_port");
    line.number(record.server_port);
    line.end();
    line.begin("server_protocol");
    line.text(record.server_protocol);
    line.end();
    line.begin("client_ip");
    line.text(record.client_ip);
    line.end();
    line.begin("client_user");
    line.text(record.client_user);
    line.end();
    line.begin("status");
    line.number(record.status > 0 ? static_cast<std::uint64_t>(record.status) : 0);
    line.end();
    line.begin("request_method");
    line.text(record.request_method);
    line.end();
    line.begin("request_length");
    line.number(record.request_length);
    line.end();
    line.begin("request_time");
    line.seconds(record.request_millis);
    line.end();
    line.begin("request_url");
    line.text(record.request_url);
    line.end();
    line.begin("request_line");
    line.text(record.request_line);
    line.end();
    // The response head is not measured, so send_client_size is the body size alone.
    line.begin("send_client_size");
    line.number(record.send_client_body_size);
    line.end();
    line.begin("send_client_body_size");
    line.number(record.send_client_body_size);
    line.end();
    line.begin("proxy_protocol_addr");
    line.end();
    line.begin("proxy_add_x_forward");
    if (record.x_forwarded_for.empty()) {
        line.text(record.client_ip);
    } else {
        line.text(record.x_forwarded_for);
        line.text(", ");
        line.text(record.client_ip);
    }
    line.end();

    const AccessJsonUpstreamAttempt *const proxy = last_attempt(record.upstream_attempts, attempt_selected);
    line.begin("proxy_port");
    if (proxy != nullptr) {
        line.number(proxy->proxy_port);
    }
    line.end();
    line.begin("proxy_host");
    if (proxy != nullptr) {
        line.text(proxy->proxy_host);
    }
    line.end();
    line.begin("upstream_host");
    append_list(line, record.upstream_attempts,
                [](LineWriter &out, const AccessJsonUpstreamAttempt &attempt) noexcept { out.text(attempt.host); });
    line.end();
    line.begin("upstream_status");
    append_list(line, record.upstream_attempts, [](LineWriter &out, const AccessJsonUpstreamAttempt &attempt) noexcept {
        out.number(static_cast<std::uint64_t>(attempt.status));
    });
    line.end();
    line.begin("upstream_cache_status");
    line.end();
    line.begin("upstream_response_time");
    append_list(line, record.upstream_attempts, [](LineWriter &out, const AccessJsonUpstreamAttempt &attempt) noexcept {
        out.seconds(attempt.total_millis);
    });
    line.end();
    line.begin("upstream_header_time");
    append_list(line, record.upstream_attempts, [](LineWriter &out, const AccessJsonUpstreamAttempt &attempt) noexcept {
        out.seconds(attempt.header_millis);
    });
    line.end();
    // Only the response of the last server that answered is saved, as in nginx.
    const AccessJsonUpstreamAttempt *const answered = last_attempt(record.upstream_attempts, attempt_answered);
    line.begin("upstream_cookie_name");
    if (answered != nullptr) {
        line.text(answered->set_cookie);
    }
    line.end();
    line.begin("upstream_response_length");
    append_list(line, record.upstream_attempts, [](LineWriter &out, const AccessJsonUpstreamAttempt &attempt) noexcept {
        out.number(attempt.response_body_bytes);
    });
    line.end();

    line.begin("http_host");
    line.text(record.http_host);
    line.end();
    line.begin("http_cookie");
    line.text(record.http_cookie);
    line.end();
    line.begin("http_user_agent");
    line.text(record.http_user_agent);
    line.end();
    line.begin("http_origin");
    line.text(record.http_origin);
    line.end();
    line.begin("http_upgrade");
    line.text(record.http_upgrade);
    line.end();
    line.begin("http_referer");
    line.text(record.http_referer);
    line.end();
    line.begin("http_x_forward");
    line.text(record.x_forwarded_for);
    line.end();
    line.begin("http_x_forwarded_proto");
    line.text(record.http_x_forwarded_proto);
    line.end();
    line.begin("https");
    line.text(record.https ? "on" : std::string_view{});
    line.end();
    line.begin("http_scheme");
    line.text(record.https ? "https" : "http");
    line.end();
    line.begin("gzip_ratio");
    if (record.gzip_raw_bytes != 0 && record.gzip_compressed_bytes != 0) {
        // Original size divided by compressed size, in hundredths rounded half up:
        // 71 bytes into 34 renders "2.09".
        const std::uint64_t scaled = record.gzip_raw_bytes * 1000 / record.gzip_compressed_bytes;
        const std::uint64_t hundredths = (scaled + 5) / 10;
        line.number(hundredths / 100);
        output.push_back('.');
        const unsigned fraction = static_cast<unsigned>(hundredths % 100);
        output.push_back(static_cast<char>('0' + fraction / 10));
        output.push_back(static_cast<char>('0' + fraction % 10));
    }
    line.end();
    line.begin("realpath_root");
    line.end();
    line.begin("document_root");
    line.end();
    line.begin("is_args");
    line.text(record.args.empty() ? std::string_view{} : std::string_view{"?"});
    line.end();
    line.begin("args");
    line.text(record.args);
    line.end();
    line.begin("connection_requests");
    line.number(record.connection_requests);
    line.end();
    line.begin("connection_number");
    line.number(record.connection_number);
    line.end();
    line.begin("ssl_protocol");
    line.text(record.ssl_protocol);
    line.end();
    line.begin("http_authorization");
    line.text(record.http_authorization);
    line.end();
    line.begin("ssl_cipher");
    line.text(record.ssl_cipher);
    line.end();
    line.begin("hi_trace_id");
    line.text(record.hi_trace_id);
    line.end();
    line.begin("trace_parent");
    line.text(record.trace_parent);
    line.end();

    output.append("}\n");
}

std::optional<AccessJsonLogInbound> capture_access_json_inbound(http::HttpExchange &exchange) noexcept {
    const AccessLogChannel *const channel = access_log_channel();
    if (channel == nullptr || !channel->json_enabled()) {
        return std::nullopt;
    }
    AccessJsonLogInbound inbound;
    mem::BufPool &pool = exchange.pool();
    const http::HttpHeaders &headers = exchange.request_headers();
    inbound.x_forwarded_for = joined_header(pool, headers, kForwardedForLowcase, kForwardedForHash);
    inbound.x_forwarded_proto = joined_header(pool, headers, kForwardedProtoLowcase, kForwardedProtoHash);
    inbound.request_head_bytes = request_head_size(exchange);
    return inbound;
}

std::string_view AccessJsonLogState::copy(std::string_view value) noexcept { return copy_to_pool(*pool_, value); }

void AccessJsonLogState::capture(http::HttpExchange &exchange, const AccessJsonLogInbound *inbound) noexcept {
    const AccessLogChannel *const channel = access_log_channel();
    if (channel == nullptr || !channel->json_enabled()) {
        return;
    }
    enabled_ = true;
    pool_ = &exchange.pool();

    local_ip_ = exchange.local_addr().ip().to_string_view(local_ip_text_);
    local_port_ = exchange.local_addr().port();
    remote_ip_ = exchange.remote_addr().ip().to_string_view(remote_ip_text_);
    server_protocol_ = protocol_text(exchange);
    // Scripts can reseat the request URI later; the line keeps the URI as the client sent it.
    request_url_ = copy(exchange.uri().unparsed_uri);
    args_ = copy(exchange.uri().query);
    request_line_ =
            join_to_pool(*pool_, {exchange.method_view(), " ", exchange.uri().unparsed_uri, " ", server_protocol_});

    const http::HttpHeaders &headers = exchange.request_headers();
    http_host_ = normalized_host(*pool_, headers.get(kHostLowcase, kHostHash));
    http_cookie_ = copy(headers.get(kCookieLowcase, kCookieHash));
    http_user_agent_ = copy(headers.get(kUserAgentLowcase, kUserAgentHash));
    http_origin_ = copy(headers.get(kOriginLowcase, kOriginHash));
    http_upgrade_ = copy(headers.get(kUpgradeLowcase, kUpgradeHash));
    http_referer_ = copy(headers.get(kRefererLowcase, kRefererHash));
    http_authorization_ = copy(headers.get(kAuthorizationLowcase, kAuthorizationHash));
    client_user_ = basic_auth_user(*pool_, http_authorization_);
    inbound_span_id_ = copy(headers.get(kSpanIdLowcase, kSpanIdHash));

    if (inbound != nullptr) {
        x_forwarded_for_ = inbound->x_forwarded_for;
        http_x_forwarded_proto_ = inbound->x_forwarded_proto;
        request_head_bytes_ = inbound->request_head_bytes;
    } else {
        x_forwarded_for_ = joined_header(*pool_, headers, kForwardedForLowcase, kForwardedForHash);
        http_x_forwarded_proto_ = joined_header(*pool_, headers, kForwardedProtoLowcase, kForwardedProtoHash);
        request_head_bytes_ = request_head_size(exchange);
    }

    if (const http::HttpTlsInfo *const tls = exchange.tls_info()) {
        ssl_protocol_ = tls->version_name();
        ssl_cipher_ = tls->cipher_name();
    }
}

void AccessJsonLogState::set_project(std::string_view project) noexcept {
    if (enabled_) {
        project_ = copy(project);
    }
}

void AccessJsonLogState::set_trace_ids(std::string_view minted_trace_id, std::string_view trace_parent) noexcept {
    if (enabled_) {
        hi_trace_id_ = inbound_span_id_.empty() ? copy(minted_trace_id) : inbound_span_id_;
        trace_parent_ = copy(trace_parent);
    }
}

void AccessJsonLogState::begin_upstream_attempt() noexcept {
    if (!enabled_) {
        return;
    }
    finish_upstream_attempt();
    if (attempt_count_ == attempts_.size()) {
        return;
    }
    attempt_started_[attempt_count_] = event::EventLoop::current().now();
    open_attempt_ = attempt_count_++;
}

void AccessJsonLogState::select_upstream(const http::HttpConnectionGroupKey &key, std::string_view authority) noexcept {
    if (!enabled_ || !has_open_attempt()) {
        return;
    }
    AccessJsonUpstreamAttempt &attempt = attempts_[open_attempt_];
    attempt.host = upstream_host_text(*pool_, key);
    attempt.proxy_host = copy(authority);
    attempt.proxy_port = key.port();
}

void AccessJsonLogState::record_upstream_response(int status, const http::HttpHeaders &upstream_headers) noexcept {
    if (!enabled_ || !has_open_attempt()) {
        return;
    }
    AccessJsonUpstreamAttempt &attempt = attempts_[open_attempt_];
    attempt.status = status;
    attempt.header_millis = elapsed_millis(attempt_started_[open_attempt_]);
    attempt.set_cookie = joined_header(*pool_, upstream_headers, kSetCookieLowcase, kSetCookieHash);
}

void AccessJsonLogState::record_upstream_failure(common::IoErr error) noexcept {
    if (!enabled_ || !has_open_attempt()) {
        return;
    }
    AccessJsonUpstreamAttempt &attempt = attempts_[open_attempt_];
    if (attempt.status == 0) {
        attempt.status = upstream_failure_status(error);
    }
    if (attempt.header_millis < 0) {
        attempt.header_millis = elapsed_millis(attempt_started_[open_attempt_]);
    }
}

void AccessJsonLogState::finish_upstream_attempt() noexcept {
    if (!enabled_ || !has_open_attempt()) {
        return;
    }
    AccessJsonUpstreamAttempt &attempt = attempts_[open_attempt_];
    // An attempt that neither reached an upstream nor recorded a failure could not select a
    // server; nginx reports that as 502 too.
    if (attempt.status == 0) {
        attempt.status = 502;
    }
    if (attempt.header_millis < 0) {
        attempt.header_millis = elapsed_millis(attempt_started_[open_attempt_]);
    }
    attempt.total_millis = elapsed_millis(attempt_started_[open_attempt_]);
    open_attempt_ = attempts_.size();
}

void AccessJsonLogState::add_upstream_response_body_bytes(std::uint64_t bytes) noexcept {
    if (enabled_ && has_open_attempt()) {
        attempts_[open_attempt_].response_body_bytes += bytes;
    }
}

void AccessJsonLogState::add_request_body_bytes(std::uint64_t bytes) noexcept {
    if (enabled_) {
        request_body_bytes_ += bytes;
    }
}

void AccessJsonLogState::record_compression(std::uint64_t raw_bytes, std::uint64_t compressed_bytes) noexcept {
    if (enabled_) {
        gzip_raw_bytes_ = raw_bytes;
        gzip_compressed_bytes_ = compressed_bytes;
    }
}

AccessJsonLogRecord AccessJsonLogState::build_record(const http::HttpExchange &exchange,
                                                     std::int64_t request_millis) noexcept {
    AccessJsonLogRecord record{};
    record.timestamp_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
                    .count();
    record.server_addr = local_ip_;
    record.server_port = local_port_;
    record.server_name = project_;
    record.server_protocol = server_protocol_;
    record.client_ip = remote_ip_;
    record.client_user = client_user_;
    record.status = exchange.response_stats().status_code;
    record.request_method = exchange.method_view();
    record.request_length = request_head_bytes_ + request_body_bytes_;
    record.request_millis = request_millis;
    record.request_url = request_url_;
    record.request_line = request_line_;
    record.send_client_body_size = exchange.response_stats().body_bytes_sent;
    record.x_forwarded_for = x_forwarded_for_;
    record.upstream_attempts = std::span<const AccessJsonUpstreamAttempt>(attempts_.data(), attempt_count_);
    record.http_host = http_host_;
    record.http_cookie = http_cookie_;
    record.http_user_agent = http_user_agent_;
    record.http_origin = http_origin_;
    record.http_upgrade = http_upgrade_;
    record.http_referer = http_referer_;
    record.http_x_forwarded_proto = http_x_forwarded_proto_;
    record.https = exchange.is_tls();
    record.gzip_raw_bytes = gzip_raw_bytes_;
    record.gzip_compressed_bytes = gzip_compressed_bytes_;
    record.args = args_;
    record.connection_requests = exchange.connection_requests();
    record.connection_number = exchange.connection_id();
    record.ssl_protocol = ssl_protocol_;
    record.http_authorization = http_authorization_;
    record.ssl_cipher = ssl_cipher_;
    record.hi_trace_id = hi_trace_id_;
    record.trace_parent = trace_parent_;
    return record;
}

} // namespace fiber::access_server
