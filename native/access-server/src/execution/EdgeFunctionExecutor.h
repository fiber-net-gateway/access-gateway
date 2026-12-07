#ifndef FIBER_ACCESS_SERVER_EDGE_FUNCTION_EXECUTOR_H
#define FIBER_ACCESS_SERVER_EDGE_FUNCTION_EXECUTOR_H

#include "../routing/EdgeFunctionsSnapshot.h"

#include <chrono>
#include <cstddef>
#include <span>
#include <string_view>

#include <fiber/async/Task.h>

namespace fiber::http_script {
class ScriptExchangeCtx;
}

namespace fiber::access_server {

class AccessRequestTelemetry;

// Outcome of the mounted-function chain for one request.
enum class EdgeFunctionOutcome : std::uint8_t {
    // No function wrote a response; routing proceeds.
    Continue,
    // A function wrote a response; the request is complete.
    Responded,
    // Strict mode: a function errored before any response was written, so the
    // handler must answer with an error instead of routing (fail-close).
    Rejected,
};

// Executes the edge functions mounted for one request's project
// (docs/edge-functions-and-waf-design.md §3.2): after host policy, before
// route matching, in the snapshot's priority order. The first function that
// writes a response short-circuits the request; a function that fails
// (exception or abort) fails open and the chain continues into routing —
// unless fail_close is set, in which case the first error before any response
// was written rejects the request. A response already committed by the script
// always wins: the executor cannot un-send headers.
//
// The executor swaps a per-request EdgeFunctionRequestContext into the script
// context around each execution (restoring the previous services afterwards —
// production installs the HTTP upstream services there), so route-script
// execution later in the request is unaffected. When any function evaluates
// $req.body, the context lazily prefetches at most body_prefix_bytes into
// telemetry.prefetched_body() so downstream route consumers replay the cached
// prefix seamlessly.
class EdgeFunctionExecutor final {
public:
    [[nodiscard]] static fiber::async::Task<EdgeFunctionOutcome>
    run(std::span<const EdgeFunctionMounted> mounted, http_script::ScriptExchangeCtx &script_context,
        AccessRequestTelemetry &telemetry, std::string_view project, std::string_view host, bool fail_close,
        std::size_t body_prefix_bytes = kDefaultEdgeFunctionBodyPrefixBytes,
        std::chrono::milliseconds body_read_timeout = std::chrono::milliseconds{60000},
        std::size_t default_max_request_body_size = 0,
        std::chrono::milliseconds continue_write_timeout = std::chrono::milliseconds{30000}) noexcept;
};

} // namespace fiber::access_server

#endif // FIBER_ACCESS_SERVER_EDGE_FUNCTION_EXECUTOR_H
