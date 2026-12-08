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
// the appender's own open flags first and simply disable the access log.
bool access_log_path_writable(const std::string &path) {
    const int descriptor = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (descriptor < 0) {
        std::cerr << "access log disabled; cannot open " << path << ": errno=" << errno << '\n';
        return false;
    }
    (void) ::close(descriptor);
    return true;
}

} // namespace

fiber::log::LogConfigResult<AccessProcessLoggingConfig>
make_access_process_logging_config(AccessProcessLoggingNames names, std::string_view access_log_directory) {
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
    if (!access_log_directory.empty()) {
        std::string path{access_log_directory};
        if (!path.ends_with('/')) {
            path.push_back('/');
        }
        path.append("access.log");
        if (access_log_path_writable(path)) {
            // Access lines are pre-encoded TSV records: MessageOnly layout
            // plus a raw (non-escaping) submission keeps the file bytes
            // identical to the Java format. The dedicated non-additive logger
            // keeps the traffic ledger out of the console and independent of
            // diagnostic level changes, and its name is the one
            // AccessLogChannel resolves: the two cannot drift apart.
            auto file = builder.add_file_appender({
                    .name = std::string{names.access_appender},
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
            auto access_logger = builder.add_logger(
                    {
                            .name = std::string{kAccessLogLoggerName},
                            .level = fiber::log::LogLevel::Info,
                            .additive = false,
                    },
                    {*file});
            if (!access_logger) {
                return std::unexpected(std::move(access_logger.error()));
            }
            access_appender = *file;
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
    };
}

} // namespace fiber::access_server
