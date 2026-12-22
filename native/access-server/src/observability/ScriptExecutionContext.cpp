#include "ScriptExecutionContext.h"

#include <cstring>
#include <string_view>

#include <fiber/http/HttpConnectionInfo.h>
#include <fiber/http/HttpExchange.h>

namespace fiber::access_server {
namespace {

// Same rule as Fiber's two-argument ScriptExchangeCtx constructor: the serving
// transport decides whether the connection is TLS, and the :scheme
// pseudo-header is kept where HTTP/2 and HTTP/3 carry one. HTTP/1.x has no
// :scheme, so reading it alone left $conn.scheme empty and $conn.tls false on
// every HTTP/1.x request, TLS listener or not.
http_script::ScriptConnectionInfo script_connection_info(const http::HttpExchange &exchange) noexcept {
    const bool is_tls = exchange.is_tls() || exchange.scheme() == "https";
    std::string_view scheme = exchange.scheme();
    if (scheme.empty() && exchange.connection_info().transport != http::HttpTransportKind::Unknown) {
        scheme = is_tls ? std::string_view("https") : std::string_view("http");
    }
    return http_script::ScriptConnectionInfo{
            .scheme = scheme,
            .tls = is_tls,
    };
}

} // namespace

ScriptExecutionContext::ScriptExecutionContext(http::HttpExchange &exchange) noexcept :
    script_heap_(exchange.pool()), prefetched_body_(exchange),
    script_context_(exchange, script_heap_, script_connection_info(exchange),
                    http_script::make_script_request_body(prefetched_body_)),
    response_headers_(exchange.pool()) {}

std::string_view ScriptExecutionContext::copy_to_request_pool(std::string_view value) noexcept {
    if (value.empty()) {
        return {};
    }
    char *copy = pool().alloc<char>(value.size());
    if (!copy) {
        return {};
    }
    std::memcpy(copy, value.data(), value.size());
    return {copy, value.size()};
}

} // namespace fiber::access_server
