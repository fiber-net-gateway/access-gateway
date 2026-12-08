#ifndef FIBER_ACCESS_SERVER_ACCESS_PROCESS_LOGGING_H
#define FIBER_ACCESS_SERVER_ACCESS_PROCESS_LOGGING_H

#include "AccessLogChannel.h"

#include <string_view>

#include <fiber/log/LogConfig.h>

namespace fiber::access_server {

// Process logging shared by every access-server entry point (access-server and
// idc-access-server): one console appender for diagnostics on the root logger
// and, when an access-log directory is usable, one MessageOnly file appender
// for the Java-compatible access ledger.
struct AccessProcessLoggingConfig {
    fiber::log::LogConfig config;
    fiber::log::AppenderId primary_appender = fiber::log::kInvalidAppenderId;
    // Invalid when the directory is empty or unusable; the caller then leaves
    // the access log channel uninstalled.
    fiber::log::AppenderId access_appender = fiber::log::kInvalidAppenderId;
};

struct AccessProcessLoggingNames {
    // Appender names identify appenders inside this process only; each entry
    // point keeps its own so diagnostics name the running binary.
    std::string_view console_appender;
    std::string_view access_appender;
};

// Builds the logging configuration for one access-server process. The access
// file appender is always bound to kAccessLogLoggerName, the logger
// AccessLogChannel submits to. Building never initializes the logger manager.
[[nodiscard]] fiber::log::LogConfigResult<AccessProcessLoggingConfig>
make_access_process_logging_config(AccessProcessLoggingNames names, std::string_view access_log_directory);

} // namespace fiber::access_server

#endif // FIBER_ACCESS_SERVER_ACCESS_PROCESS_LOGGING_H
