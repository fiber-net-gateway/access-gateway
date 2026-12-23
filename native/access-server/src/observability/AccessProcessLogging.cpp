#include "AccessProcessLogging.h"

#include <cerrno>
#include <chrono>
#include <iostream>
#include <string>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

#include <fiber/log/LoggerManager.h>

namespace fiber::access_server {
namespace {

// A FileAppender open failure aborts LoggerManager::initialize (fatal), but the
// gateway must tolerate an unusable access-log directory: probe the path with
// the appender's own open flags first and simply disable that access log.
bool log_path_writable(const std::string &path, const char *ledger) {
    const int descriptor = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (descriptor < 0) {
        std::cerr << ledger << " disabled; cannot open " << path << ": errno=" << errno << '\n';
        return false;
    }
    (void) ::close(descriptor);
    return true;
}

// One access ledger: pre-encoded lines, MessageOnly layout, a raw (non-escaping)
// submission, and a dedicated non-additive logger that keeps the traffic
// records out of the console and independent of diagnostic level changes.
fiber::log::LogConfigResult<fiber::log::AppenderId> add_access_ledger(fiber::log::LogConfigBuilder &builder,
                                                                      std::string appender_name, std::string path,
                                                                      std::string logger_name) {
    auto file = builder.add_file_appender({
            .name = std::move(appender_name),
            .path = std::move(path),
            .buffer_size = 63 << 10,
            .flush_interval = std::chrono::milliseconds(1000),
            .rotation =
                    fiber::log::FileRotationOptions{
                            .max_file_size = 100ULL << 20,
                            .archive_name = "{base}.{utc}.{seq}",
                            .max_archives = 300,
                    },
            .layout = fiber::log::FileAppenderLayout::MessageOnly,
    });
    if (!file) {
        return std::unexpected(std::move(file.error()));
    }
    auto logger = builder.add_logger(
            {
                    .name = std::move(logger_name),
                    .level = fiber::log::LogLevel::Info,
                    .additive = false,
            },
            {*file});
    if (!logger) {
        return std::unexpected(std::move(logger.error()));
    }
    return *file;
}

} // namespace

fiber::log::LogConfigResult<AccessProcessLoggingConfig>
make_access_process_logging_config(AccessProcessLoggingNames names, std::string_view access_log_directory,
                                   bool json_access_log) {
    fiber::log::LogConfigBuilder builder;
    auto console = builder.add_console_appender({
            .name = std::string{names.console_appender},
            .stream = fiber::log::ConsoleStream::Stderr,
    });
    if (!console) {
        return std::unexpected(std::move(console.error()));
    }
    auto queue = builder.set_async_options({
            .backlog_capacity = fiber::log::kDefaultLogBacklogCapacity,
            .full_policy = fiber::log::LogQueueFullPolicy::DropNewest,
    });
    if (!queue) {
        return std::unexpected(std::move(queue.error()));
    }
    auto root = builder.set_root_logger(
            {
                    .level = fiber::log::LogLevel::Info,
            },
            {*console});
    if (!root) {
        return std::unexpected(std::move(root.error()));
    }
    fiber::log::AppenderId access_appender = fiber::log::kInvalidAppenderId;
    fiber::log::AppenderId json_access_appender = fiber::log::kInvalidAppenderId;
    if (!access_log_directory.empty()) {
        std::string directory{access_log_directory};
        if (!directory.ends_with('/')) {
            directory.push_back('/');
        }
        const std::string access_path = directory + "access.log";
        if (log_path_writable(access_path, "access log")) {
            // The Java-compatible tab-separated lines must reach the file
            // byte-identical, and the logger name is the one AccessLogChannel
            // resolves: the two cannot drift apart.
            auto file = add_access_ledger(builder, std::string{names.access_appender}, access_path,
                                          std::string{kAccessLogLoggerName});
            if (!file) {
                return std::unexpected(std::move(file.error()));
            }
            access_appender = *file;
            if (json_access_log) {
                // The JSON ledger shares the directory; an unwritable target
                // costs only the JSON lines, never the process.
                const std::string json_path = directory + "access-json.log";
                if (log_path_writable(json_path, "JSON access log")) {
                    auto json = add_access_ledger(builder, std::string{names.json_access_appender}, json_path,
                                                  std::string{kAccessJsonLogLoggerName});
                    if (!json) {
                        return std::unexpected(std::move(json.error()));
                    }
                    json_access_appender = *json;
                }
            }
        }
    }
    auto config = builder.finish();
    if (!config) {
        return std::unexpected(std::move(config.error()));
    }
    return AccessProcessLoggingConfig{
            .config = std::move(*config),
            .primary_appender = *console,
            .access_appender = access_appender,
            .json_access_appender = json_access_appender,
    };
}

} // namespace fiber::access_server
