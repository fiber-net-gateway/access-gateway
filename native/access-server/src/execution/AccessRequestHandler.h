#ifndef FIBER_ACCESS_SERVER_ACCESS_REQUEST_HANDLER_H
#define FIBER_ACCESS_SERVER_ACCESS_REQUEST_HANDLER_H

#include <fiber/async/Task.h>
#include "../config/AccessConfigLimits.h"
#include "../routing/AccessRouteSnapshot.h"
#include "../routing/ProxyAddressSelector.h"
#include "AccessResult.h"
#include "ErrorResponder.h"
#include "ResponseExecutor.h"
#include "RoutePolicyEvaluator.h"
#include "TemplateEvaluator.h"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

namespace fiber::http {
class HttpExchange;
}

namespace fiber::http_script {
class ScriptExchangeCtx;
}

namespace fiber::access_server {

class AccessRequestTelemetry;
class PrefetchedRequestBody;
struct AccessRequestScriptAdapter {
    using ConditionFunction = bool (*)(void *context, http_script::ScriptExchangeCtx &script_context,
                                       const script::Script &program) noexcept;
    // Template callbacks append to output and must preserve bytes already
    // emitted by earlier literal/expression segments.
    using TemplateFunction = Result<void> (*)(void *context, http_script::ScriptExchangeCtx &script_context,
                                              const script::Script &program, std::string_view expression,
                                              std::string &output) noexcept;
    using RouteFunction = async::Task<Result<void>> (*)(void *context, http_script::ScriptExchangeCtx &script_context,
                                                        script::Script &program) noexcept;

    void *context = nullptr;
    ConditionFunction evaluate_condition = nullptr;
    TemplateFunction evaluate_template = nullptr;
    RouteFunction execute_route_script = nullptr;
};

struct AccessRequestHandlerOptions {
    // Matches fiber-net-gateway ServerConfig.DEF_MAX_BODY_SIZE.
    std::size_t default_max_request_body_size = 4U << 20U;
    ResponseExecutorOptions response{};
    // Internal-IP gray matcher (Java InternalIpGrayInterceptor). Production only: Java
    // installs HeaderToCtxInterceptor in test mode and the gray interceptor in production,
    // never both. A match only writes HI-TRACE-CLUSTER=gray into the trace context — route
    // conditions read it, route context templates may override it, and cluster selection
    // and the compat access log read the final value back from there.
    ProxyClusterMatcher gray_matcher{};
    bool test_mode = false;
    // Strict edge-function posture (design §6): when true, a function that
    // errors before writing any response rejects the request (503) instead of
    // failing open into routing. Default stays fail-open — a broken WAF must
    // not take the gateway down.
    bool edge_function_fail_close = false;
    // Maximum request-body prefix bytes read lazily on demand when an edge
    // function evaluates $req.body. Zero disables body prefetching ($req.body
    // yields an empty string without touching the exchange).
    std::size_t edge_function_body_prefix_bytes = kDefaultEdgeFunctionBodyPrefixBytes;
};

struct ProxyExecutionInput {
    std::string_view call_source;
    // Original Host header, non-empty only when the test-mode "_<cluster>" rewrite happened.
    std::string_view origin_host;
    TemplateEvaluator template_evaluator;
    std::size_t max_request_body_size = 0;
    // Request-scoped prefix cache populated lazily when an edge function
    // evaluated $req.body (null when no edge function touched $req.body). The
    // proxy's request-body reader drains cached prefix bytes before falling
    // through to exchange.read_body(), so the full body reaches upstream
    // untouched. Owned by telemetry and kept alive across execution.
    PrefetchedRequestBody *prefetched_body = nullptr;
};

struct AccessProxyAdapter {
    using ExecuteFunction = async::Task<Result<void>> (*)(void *context, http::HttpExchange &exchange,
                                                          const CompiledProxyRoute &proxy, ProxyExecutionInput input,
                                                          AccessRequestTelemetry &telemetry) noexcept;

    void *context = nullptr;
    ExecuteFunction execute = nullptr;
};

class AccessRequestHandler {
public:
    AccessRequestHandler(AccessRouteSnapshotProvider snapshot_provider, AccessRequestScriptAdapter script_adapter = {},
                         AccessRequestHandlerOptions options = {}, AccessProxyAdapter proxy_adapter = {}) noexcept;

    [[nodiscard]] async::Task<void> handle(http::HttpExchange &exchange,
                                           AccessRequestTelemetry &telemetry) const noexcept;

private:
    [[nodiscard]] async::Task<common::IoResult<void>>
    handle_and_finalize(http::HttpExchange &exchange, AccessRequestTelemetry &telemetry) const noexcept;
    [[nodiscard]] async::Task<Result<void>> handle_impl(http::HttpExchange &exchange,
                                                        AccessRequestTelemetry &telemetry) const noexcept;

    AccessRouteSnapshotProvider snapshot_provider_;
    AccessRequestScriptAdapter script_adapter_;
    AccessRequestHandlerOptions options_;
    AccessProxyAdapter proxy_adapter_;
    RoutePolicyEvaluator policy_evaluator_;
    ResponseExecutor response_executor_;
    ErrorResponder error_responder_;
};

} // namespace fiber::access_server

#endif // FIBER_ACCESS_SERVER_ACCESS_REQUEST_HANDLER_H
