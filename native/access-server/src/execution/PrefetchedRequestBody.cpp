#include "PrefetchedRequestBody.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include <fiber/http/HttpBodySpec.h>
#include <fiber/http/HttpExchange.h>
#include <fiber/http/HttpHeaderHash.h>

namespace fiber::access_server {
namespace {

bool has_request_body(const http::HttpBodySpec &body_spec) noexcept {
    return !body_spec.is_none() && !body_spec.is_raw() &&
           !(body_spec.is_content_length() && body_spec.content_length() == 0);
}

bool expects_100_continue(const http::HttpExchange &exchange) noexcept {
    if (exchange.version() == http::HttpVersion::HTTP_1_0) {
        return false;
    }
    const http::HttpHeaders::HeaderField *expect = exchange.expect_header();
    if (expect == nullptr) {
        return false;
    }
    std::string_view value = expect->value_view();
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
        value.remove_prefix(1);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
        value.remove_suffix(1);
    }
    return http::http_header_name_equals_ci(value, "100-continue");
}

bool materialize_prefix(mem::IoBufChain &buffer, std::size_t prefix_len, mem::IoBuf &out) noexcept {
    if (prefix_len == 0) {
        out = {};
        return true;
    }
    // Fast path: when the first readable IoBuf already holds the entire
    // requested prefix contiguously, retain a zero-copy slice of it.
    const mem::IoBuf *first = buffer.first_readable();
    if (first != nullptr && first->readable() >= prefix_len) {
        out = first->retain_slice(0, prefix_len);
        return static_cast<bool>(out);
    }

    // Slow path: the prefix spans multiple IoBuf nodes; copy into one
    // contiguous IoBuf and coalesce the replay chain when it matches the
    // prefix length so fragmented backing buffers can be released immediately.
    mem::IoBuf flat = mem::IoBuf::allocate(prefix_len);
    if (!flat) {
        return false;
    }
    std::uint8_t *dst = flat.writable_data();
    std::size_t copied = 0;
    for (const mem::IoBufNode *node = buffer.front_node(); node != nullptr && copied < prefix_len; node = node->next) {
        const mem::IoBuf &buf = node->buf;
        const std::size_t take = std::min(buf.readable(), prefix_len - copied);
        if (take != 0) {
            std::memcpy(dst + copied, buf.readable_data(), take);
            copied += take;
        }
    }
    flat.commit(copied);

    if (buffer.readable_bytes() == copied) {
        const bool complete = buffer.complete();
        if (mem::IoBufNode *reused = buffer.pop_front_node(); reused != nullptr) {
            buffer.clear();
            reused->buf = flat.retain_slice(0, copied);
            (void) buffer.append_node(reused);
            if (complete) {
                buffer.mark_complete();
            }
        }
    }

    out = std::move(flat);
    return true;
}

} // namespace

bool PrefetchedRequestBody::should_close_without_continue() const noexcept {
    return !continue_sent_ && expects_100_continue(*exchange_) && has_request_body(exchange_->request_body_spec());
}

async::Task<common::IoResult<void>>
PrefetchedRequestBody::ensure_continue_sent(std::chrono::milliseconds timeout) noexcept {
    if (continue_sent_ || exchange_->response_stats().header_sent || !expects_100_continue(*exchange_) ||
        !has_request_body(exchange_->request_body_spec())) {
        co_return common::IoResult<void>{};
    }
    auto sent = co_await exchange_->send_continue_header(timeout);
    if (!sent) {
        co_return std::unexpected(sent.error());
    }
    continue_sent_ = true;
    co_return common::IoResult<void>{};
}

async::Task<common::IoResult<std::string_view>>
PrefetchedRequestBody::prefetch_prefix(std::size_t max_prefix_bytes, std::chrono::milliseconds timeout,
                                       std::size_t default_max_request_body_size,
                                       std::chrono::milliseconds write_timeout) noexcept {
    if (prefetched_) {
        if (prefetch_error_ != common::IoErr::None) {
            co_return std::unexpected(prefetch_error_);
        }
        co_return prefix_view();
    }
    prefetched_ = true;

    const http::HttpBodySpec body_spec = exchange_->request_body_spec();
    if (!has_request_body(body_spec)) {
        co_return std::string_view{};
    }
    if (max_prefix_bytes == 0) {
        truncated_ = true;
        co_return std::string_view{};
    }

    if (expects_100_continue(*exchange_)) {
        if (default_max_request_body_size != 0 && body_spec.is_content_length() &&
            body_spec.content_length() > default_max_request_body_size) {
            // Declared body exceeds server default max body: withhold
            // 100 Continue and return empty string here so route policy can
            // decide whether to reject with 413 or admit via a route override.
            truncated_ = true;
            co_return std::string_view{};
        }
        auto continued = co_await ensure_continue_sent(write_timeout);
        if (!continued) {
            prefetch_error_ = continued.error();
            co_return std::unexpected(prefetch_error_);
        }
    }

    std::size_t buffered = 0;
    while (buffered < max_prefix_bytes) {
        const std::size_t remaining = max_prefix_bytes - buffered;
        auto chunk = co_await exchange_->read_body(remaining, timeout);
        if (!chunk) {
            prefetch_error_ = chunk.error();
            co_return std::unexpected(prefetch_error_);
        }
        const std::size_t chunk_bytes = chunk->readable_bytes();
        const bool complete = chunk->complete();
        if (!buffer_.append_chain(std::move(*chunk))) {
            prefetch_error_ = common::IoErr::NoMem;
            co_return std::unexpected(common::IoErr::NoMem);
        }
        has_buffered_data_ = true;
        buffered += chunk_bytes;
        exchange_read_bytes_ += chunk_bytes;
        if (complete) {
            break;
        }
    }

    prefetched_bytes_ = buffered;
    const std::size_t prefix_len = std::min(buffered, max_prefix_bytes);
    truncated_ = !buffer_.complete() || buffered > max_prefix_bytes;
    if (!materialize_prefix(buffer_, prefix_len, prefix_buf_)) {
        prefetch_error_ = common::IoErr::NoMem;
        co_return std::unexpected(common::IoErr::NoMem);
    }
    co_return prefix_view();
}

async::Task<common::IoResult<mem::IoBufChain>>
PrefetchedRequestBody::read_body(std::size_t max_bytes, std::chrono::milliseconds timeout) noexcept {
    if (has_buffered_data_) {
        if (buffer_.readable_bytes() == 0 && buffer_.complete()) {
            mem::IoBufChain empty;
            empty.mark_complete();
            has_buffered_data_ = false;
            co_return std::move(empty);
        }
        if (max_bytes == 0) {
            co_return mem::IoBufChain{};
        }
        if (buffer_.readable_bytes() > 0) {
            const std::size_t take = std::min(max_bytes, buffer_.readable_bytes());
            mem::IoBufChain prefix;
            if (!buffer_.take_prefix(take, prefix)) {
                co_return std::unexpected(common::IoErr::NoMem);
            }
            if (buffer_.readable_bytes() == 0) {
                if (buffer_.complete()) {
                    prefix.mark_complete();
                }
                has_buffered_data_ = false;
            }
            co_return std::move(prefix);
        }
        has_buffered_data_ = false;
    }
    if (prefetch_error_ != common::IoErr::None) {
        co_return std::unexpected(prefetch_error_);
    }
    auto body = co_await exchange_->read_body(max_bytes, timeout);
    if (body) {
        exchange_read_bytes_ += body->readable_bytes();
    }
    co_return body;
}

async::Task<common::IoResult<void>> PrefetchedRequestBody::discard_body(std::chrono::milliseconds timeout) noexcept {
    if (has_buffered_data_) {
        const bool complete = buffer_.complete();
        buffer_.clear();
        has_buffered_data_ = false;
        if (complete) {
            co_return common::IoResult<void>{};
        }
    }
    if (prefetch_error_ != common::IoErr::None) {
        co_return std::unexpected(prefetch_error_);
    }
    co_return co_await exchange_->discard_body(timeout);
}

common::IoResult<void> PrefetchedRequestBody::abort(common::IoErr reason) noexcept { return exchange_->abort(reason); }

} // namespace fiber::access_server
