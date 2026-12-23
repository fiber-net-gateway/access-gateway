#ifndef FIBER_ACCESS_SERVER_ACCESS_LOG_CHANNEL_H
#define FIBER_ACCESS_SERVER_ACCESS_LOG_CHANNEL_H

#include <string>
#include <string_view>

#include <fiber/common/NonCopyable.h>
#include <fiber/common/NonMovable.h>

namespace fiber::access_server {

// Logger that receives the pre-encoded access records. The process logging
// configuration must bind the access file appender to exactly this name: a
// differently named logger leaves access.log empty and sends the traffic
// ledger to the root logger instead.
inline constexpr std::string_view kAccessLogLoggerName = "access_server.access";

// Same contract for the JSON access log: the process logging configuration
// binds its file appender to this name, and only lines of that format go there.
inline constexpr std::string_view kAccessJsonLogLoggerName = "access_server.access_json";

// Process-wide emission point for the Java-compatible access log. Lines go
// through Fiber's shared LogWorker pipeline onto a MessageOnly file appender;
// there is no dedicated writer thread. The channel carries only the per-line
// constants resolved once at startup; submission never blocks (the shared
// queue is DropNewest) and never throws.
class AccessLogChannel final : public common::NonCopyable, public common::NonMovable {
public:
    // json_access_log is set only when the logging configuration carries the
    // JSON appender; request paths then capture the fields of that format.
    explicit AccessLogChannel(std::string gateway_name, bool json_access_log = false);

    // Submits one encoded line. The encoder terminates lines with '\n' while
    // the pipeline appends its own newline, so the trailing '\n' is stripped
    // here to keep the file bytes unchanged.
    void submit(std::string line) noexcept;

    // Submits one pre-encoded JSON access line to the JSON ledger. A no-op
    // unless the channel was installed with the JSON access log enabled.
    void submit_json(std::string line) noexcept;

    [[nodiscard]] std::string_view gateway_name() const noexcept { return gateway_name_; }
    [[nodiscard]] std::string_view server_ip() const noexcept { return server_ip_; }
    [[nodiscard]] int utc_offset_minutes() const noexcept { return utc_offset_minutes_; }
    [[nodiscard]] bool json_enabled() const noexcept { return json_enabled_; }

private:
    const std::string gateway_name_;
    const std::string server_ip_;
    const int utc_offset_minutes_;
    const bool json_enabled_;
};

// Process-wide channel. install_access_log_channel installs it once the Fiber
// logger is initialized with the access appender; until then (or after
// uninstall) access_log_channel() returns null and callers skip logging.
// Installation resolves the server IP once and captures the local UTC offset
// the way the Java gateway does (fixed for the process lifetime).
// json_access_log must reflect whether the logging configuration bound the
// JSON appender: with it set, every request also produces one JSON access
// line.
void install_access_log_channel(std::string gateway_name, bool json_access_log = false) noexcept;
[[nodiscard]] AccessLogChannel *access_log_channel() noexcept;
void uninstall_access_log_channel() noexcept;

// Test seam. With a sink installed, JSON access lines are handed to it
// instead of the log pipeline. Production never installs one; tests that do
// must clear it before the test ends.
using AccessJsonLogSink = void (*)(void *context, std::string_view line) noexcept;
void set_access_json_log_sink(AccessJsonLogSink sink, void *context) noexcept;

// Localhost IPv4 chosen by the Java NetUtil rules: the lowest-index up
// interface's last non-loopback IPv4 address, or 127.0.0.1 when none exists.
[[nodiscard]] std::string resolve_local_server_ip() noexcept;

// Current local UTC offset in minutes (fixed at first call).
[[nodiscard]] int local_utc_offset_minutes() noexcept;

} // namespace fiber::access_server

#endif // FIBER_ACCESS_SERVER_ACCESS_LOG_CHANNEL_H
