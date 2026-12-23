#ifndef FIBER_ACCESS_SERVER_ACCESS_PROCESS_LOGGING_H
#define FIBER_ACCESS_SERVER_ACCESS_PROCESS_LOGGING_H

#include "AccessLogChannel.h"

#include <string_view>

#include <fiber/log/LogConfig.h>

namespace fiber::access_server {

// Process logging shared by every access-server entry point (access-server and
// idc-access-server): one console appender for diagnostics on the root logger
// and, when an access-log directory is usable, one MessageOnly file appender
// per access log format.
struct AccessProcessLoggingConfig {
    fiber::log::LogConfig config;
    fiber::log::AppenderId primary_appender = fiber::log::kInvalidAppenderId;
    // Invalid when the directory is empty or unusable; the caller then leaves
    // the access log channel uninstalled.
    fiber::log::AppenderId access_appender = fiber::log::kInvalidAppenderId;
    // Invalid unless the JSON access log was requested and access-json.log is
    // writable; the caller then installs the channel without it.
    fiber::log::AppenderId json_access_appender = fiber::log::kInvalidAppenderId;
};

struct AccessProcessLoggingNames {
    // Appender names identify appenders inside this process only; each entry
    // point keeps its own so diagnostics name the running binary.
    std::string_view console_appender;
    std::string_view access_appender;
    std::string_view json_access_appender;
};

// Builds the logging configuration for one access-server process. The access
// file appenders are always bound to kAccessLogLoggerName and
// kAccessJsonLogLoggerName, the loggers AccessLogChannel submits to. The JSON
// ledger needs the access-log directory and is skipped without it. Building
// never initializes the logger manager.
[[nodiscard]] fiber::log::LogConfigResult<AccessProcessLoggingConfig>
make_access_process_logging_config(AccessProcessLoggingNames names, std::string_view access_log_directory,
                                   bool json_access_log = false);

} // namespace fiber::access_server

#endif // FIBER_ACCESS_SERVER_ACCESS_PROCESS_LOGGING_H
