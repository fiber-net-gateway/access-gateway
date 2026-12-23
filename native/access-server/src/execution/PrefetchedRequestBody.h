#ifndef FIBER_ACCESS_SERVER_PREFETCHED_REQUEST_BODY_H
#define FIBER_ACCESS_SERVER_PREFETCHED_REQUEST_BODY_H

#include <chrono>
#include <cstddef>
#include <string_view>

#include <fiber/async/Task.h>
#include <fiber/common/IoError.h>
#include <fiber/common/mem/IoBuf.h>
#include <fiber/common/mem/IoBufChain.h>

namespace fiber::http {
class HttpExchange;
}

namespace fiber::access_server {

// Request-scoped prefix cache for the downstream HTTP request body.
//
// Edge functions evaluate $req.body lazily via an AsyncConstant before route
// matching. Because the underlying HttpExchange body stream is single-use, any
// bytes read for edge functions are retained here in an IoBufChain (bounded by
// the configured prefix cap) and replayed first to whichever downstream route
// consumer runs next: PROXY (ProxyRequestBodyReader), SCRIPT (ScriptExchangeCtx
// via ScriptRequestBody), or RESPONSE (ResponseExecutor body discard).
//
// Requests whose edge functions never evaluate $req.body pay zero I/O and zero
// buffer allocations.
class PrefetchedRequestBody final {
public:
    explicit PrefetchedRequestBody(http::HttpExchange &exchange) noexcept : exchange_(&exchange) {}

    PrefetchedRequestBody(const PrefetchedRequestBody &) = delete;
    PrefetchedRequestBody &operator=(const PrefetchedRequestBody &) = delete;
    PrefetchedRequestBody(PrefetchedRequestBody &&) = delete;
    PrefetchedRequestBody &operator=(PrefetchedRequestBody &&) = delete;

    // Reads at most max_prefix_bytes from the exchange into the replay buffer,
    // caches a contiguous view for $req.body, and memoizes the result for the
    // remainder of the request. Safe to call repeatedly across multiple edge
    // functions or multiple references within one script.
    //
    // When the request carries Expect: 100-continue (HTTP/1.1+, H2, H3) and a
    // non-empty body:
    //   - if default_max_request_body_size > 0 and declared Content-Length
    //     exceeds it, does NOT send 100 Continue and returns an empty view so
    //     route policy can reject (or admit under a higher route override);
    //   - otherwise sends 100 Continue once before reading the prefix.
    [[nodiscard]] async::Task<common::IoResult<std::string_view>>
    prefetch_prefix(std::size_t max_prefix_bytes, std::chrono::milliseconds timeout,
                    std::size_t default_max_request_body_size = 0,
                    std::chrono::milliseconds write_timeout = std::chrono::milliseconds{30000}) noexcept;

    // Sends HTTP 100 Continue once when the request expects 100-continue, has
    // a non-empty body, and neither 100 Continue nor a final header has been
    // sent yet. No-op otherwise.
    [[nodiscard]] async::Task<common::IoResult<void>> ensure_continue_sent(std::chrono::milliseconds timeout) noexcept;

    // HttpBodyPipeReader / ScriptRequestBody interface: drains the cached
    // prefix (and its completion marker, if the entire body fit inside the
    // cap) before falling through to exchange.read_body().
    [[nodiscard]] async::Task<common::IoResult<mem::IoBufChain>>
    read_body(std::size_t max_bytes, std::chrono::milliseconds timeout = std::chrono::milliseconds::max()) noexcept;

    [[nodiscard]] async::Task<common::IoResult<void>>
    discard_body(std::chrono::milliseconds timeout = std::chrono::milliseconds::max()) noexcept;

    [[nodiscard]] common::IoResult<void> abort(common::IoErr reason) noexcept;

    [[nodiscard]] bool prefetched() const noexcept { return prefetched_; }
    [[nodiscard]] bool has_buffered_data() const noexcept { return has_buffered_data_; }
    [[nodiscard]] std::size_t prefetched_bytes() const noexcept { return prefetched_bytes_; }
    [[nodiscard]] bool truncated() const noexcept { return truncated_; }
    [[nodiscard]] bool continue_sent() const noexcept { return continue_sent_; }
    // Body bytes this cache read from the exchange itself: the $req.body prefix and every
    // read that fell through to exchange.read_body(). Replayed prefix bytes are not counted
    // again, so a consumer that reads through this object reports each byte once.
    [[nodiscard]] std::size_t exchange_read_bytes() const noexcept { return exchange_read_bytes_; }
    [[nodiscard]] std::string_view prefix_view() const noexcept {
        return prefix_buf_.readable() > 0
                       ? std::string_view{reinterpret_cast<const char *>(prefix_buf_.readable_data()),
                                          prefix_buf_.readable()}
                       : std::string_view{};
    }
    [[nodiscard]] const mem::IoBuf &prefix_buf() const noexcept { return prefix_buf_; }
    [[nodiscard]] const mem::IoBufChain &replay_buffer() const noexcept { return buffer_; }
    // Releases the $req.body prefix handle once edge function execution has
    // finished so long-lived downstream responses do not retain the underlying
    // IoBuf storage after the replay buffer has been consumed.
    void release_prefix_view() noexcept { prefix_buf_ = {}; }
    // True when the request expects 100-continue for a non-empty body and
    // 100 Continue has not been emitted. Final responses sent in this state
    // should close the HTTP/1.1 connection so Http1Connection does not stall
    // waiting to drain a body the client will never send (RFC 9110 §10.1.1).
    [[nodiscard]] bool should_close_without_continue() const noexcept;

private:
    http::HttpExchange *exchange_ = nullptr;
    mem::IoBufChain buffer_;
    mem::IoBuf prefix_buf_;
    std::size_t prefetched_bytes_ = 0;
    std::size_t exchange_read_bytes_ = 0;
    bool prefetched_ = false;
    bool has_buffered_data_ = false;
    bool truncated_ = false;
    bool continue_sent_ = false;
    common::IoErr prefetch_error_ = common::IoErr::None;
};

} // namespace fiber::access_server

#endif // FIBER_ACCESS_SERVER_PREFETCHED_REQUEST_BODY_H
