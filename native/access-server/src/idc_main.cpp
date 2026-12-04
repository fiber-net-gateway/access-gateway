// idc-access-server（idc-domain.md §3.3）：机房内域名数据面专用 main，仅 plain HTTP。
//
// 与 main.cpp 的差异只有两处启动期硬保证（其余骨架——参数解析/日志/信号/boss 通道/
// 上游服务发现/路由编译/访问日志/metrics/边缘函数订阅——全部复用）：
//   1. ACCESS_SERVER_TLS_ENABLED=true 时启动直接报错（本形态语义上不存在 TLS 监听，
//      防误配把机房内流量暴露到 443 形态的证书通道）；
//   2. ACCESS_SERVER_PLAIN_LISTEN_ENABLED=false 时启动直接报错（必须监听 plain）。
// TLS 证书快照无需显式跳过：wait_for_tls_certificate 在 tls_enabled=false 时立即返回
// （AccessControlPlaneSupervisor.cpp），禁用 TLS 即强制走该路径。
// 集群过滤不靠 entry、靠订阅列表（host net=S_CUSTOM → net_mask=0 → entry 检查短路），
// 每集群订阅通道由 env 配置（ACCESS_SERVER_PROJECTS_DATA_ID / ACCESS_SERVER_ROUTE_DATA_ID_PREFIX）。

#include "observability/AccessLogChannel.h"
#include "observability/AccessServerLogCategories.h"
#include "runtime/AccessBossChannel.h"
#include "runtime/AccessProcessArguments.h"
#include "runtime/AccessServerConfig.h"
#include "runtime/AccessServerRuntime.h"

#include <csignal>
#include <cstdint>
#include <cstring>
#include <expected>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <cerrno>
#include <fcntl.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <fiber/async/Signal.h>
#include <fiber/async/Spawn.h>
#include <fiber/async/TaskSelect.h>
#include <fiber/async/Watch.h>
#include <fiber/async/WhenAny.h>
#include <fiber/common/IoError.h>
#include <fiber/common/util/CpuConcurrency.h>
#include <fiber/event/EventLoop.h>
#include <fiber/event/EventLoopGroup.h>
#include <fiber/event/SignalService.h>
#include <fiber/log/Log.h>
#include <fiber/log/LogConfig.h>
#include <fiber/log/LoggerManager.h>
#include <fiber/net/SocketAddress.h>

namespace {

DEFINE_LOGGER(LOG_LIFECYCLE, fiber::access_server::kAccessServerLifecycleLogger);

constexpr std::string_view kUsage = "usage: idc-access-server [config.env] [--boss-fd=3]\n"
                                    "  --boss-fd is passed by access-server-boss; standalone runs omit it.\n";

// Without a boss nothing may keep serving: after the boss channel is lost the
// process drains for at most this long, then SIGALRM's default action ends it.
constexpr unsigned kBossLostStopSeconds = 5;

fiber::common::IoResult<std::uint16_t> bound_port(int fd) noexcept {
    sockaddr_storage storage{};
    socklen_t length = sizeof(storage);
    if (::getsockname(fd, reinterpret_cast<sockaddr *>(&storage), &length) != 0) {
        return std::unexpected(fiber::common::io_err_from_errno(errno));
    }
    fiber::net::SocketAddress address;
    if (!fiber::net::SocketAddress::from_sockaddr(reinterpret_cast<sockaddr *>(&storage), length, address)) {
        return std::unexpected(fiber::common::IoErr::Invalid);
    }
    return address.port();
}

void print_config_error(std::string_view path, const fiber::access_server::AccessServerConfigError &error) {
    std::cerr << "configuration error in " << path;
    if (error.line != 0) {
        std::cerr << ':' << error.line;
    }
    if (!error.key.empty()) {
        std::cerr << " [" << error.key << ']';
    }
    std::cerr << ": " << error.detail << '\n';
}

void print_runtime_error(const fiber::access_server::AccessServerRuntimeError &error) {
    std::cerr << "idc-access-server startup failed at "
              << fiber::access_server::access_server_runtime_stage_name(error.code);
    if (error.io_error != fiber::common::IoErr::None) {
        std::cerr << ": " << fiber::common::io_err_name(error.io_error);
    }
    if (!error.message.empty()) {
        std::cerr << ": " << error.message;
    }
    std::cerr << '\n';
}

// idc-access-server 形态约束（§3.3 行为约定 1）：仅 plain HTTP listener。
// 误配即启动失败，不带任何“静默降级”——配置面写错在 systemd 侧立刻可见。
bool idc_listener_policy_valid(const fiber::access_server::AccessServerConfig &config) {
    if (config.tls_http_server_options().tls.enabled()) {
        std::cerr << "idc-access-server does not serve TLS: ACCESS_SERVER_TLS_ENABLED must be false "
                  << "(plain HTTP only; see idc-domain.md §3.3)\n";
        return false;
    }
    if (!config.plain_listen_enabled()) {
        std::cerr << "idc-access-server requires ACCESS_SERVER_PLAIN_LISTEN_ENABLED=true "
                  << "(no listener would be started; see idc-domain.md §3.3)\n";
        return false;
    }
    return true;
}

struct AccessLoggingConfig {
    fiber::log::LogConfig config;
    fiber::log::AppenderId primary_appender = fiber::log::kInvalidAppenderId;
    fiber::log::AppenderId access_appender = fiber::log::kInvalidAppenderId;
};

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

fiber::log::LogConfigResult<AccessLoggingConfig> make_log_config(std::string_view access_log_directory) {
    fiber::log::LogConfigBuilder builder;
    auto console = builder.add_console_appender({
            .name = "idc_access_server_stderr",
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
            auto file = builder.add_file_appender({
                    .name = "idc_access_server_access_log",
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
                            .name = "idc_access_server.access",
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
    return AccessLoggingConfig{
            .config = std::move(*config),
            .primary_appender = *console,
            .access_appender = access_appender,
    };
}

class LoggingShutdownGuard {
public:
    ~LoggingShutdownGuard() { fiber::log::LoggerManager::global().shutdown(); }
};

// Prints the bound listeners once the runtime serves. False only when a bound
// socket cannot be inspected, which the caller treats as a startup failure.
bool report_listening(const fiber::access_server::AccessServerRuntime &runtime,
                      const fiber::access_server::AccessServerConfig &config, std::size_t http_workers,
                      const fiber::util::CpuConcurrency &cpu) {
    auto metrics_port = bound_port(runtime.metrics_fd());
    if (!metrics_port) {
        std::cerr << "failed to resolve metrics listener port: " << fiber::common::io_err_name(metrics_port.error())
                  << '\n';
        return false;
    }
    const fiber::net::SocketAddress metrics_address(config.metrics_listen_address().ip(), *metrics_port);
    // 形态约束已在校验期保证：仅 plain listener，TLS 分支不可达（保留防御性分支与 main.cpp 同构）
    const bool tls_enabled = config.tls_http_server_options().tls.enabled();
    const bool plain_enabled = config.plain_listen_enabled();

    std::optional<fiber::net::SocketAddress> tls_address;
    if (tls_enabled) {
        auto tls_port = bound_port(runtime.fd());
        if (!tls_port) {
            std::cerr << "failed to resolve bound TLS listener port: " << fiber::common::io_err_name(tls_port.error())
                      << '\n';
            return false;
        }
        tls_address = fiber::net::SocketAddress(config.tls_listen_address().ip(), *tls_port);
    }
    std::optional<fiber::net::SocketAddress> plain_address;
    if (plain_enabled) {
        auto plain_port = bound_port(runtime.plain_fd());
        if (!plain_port) {
            std::cerr << "failed to resolve bound plaintext listener port: "
                      << fiber::common::io_err_name(plain_port.error()) << '\n';
            return false;
        }
        plain_address = fiber::net::SocketAddress(config.plain_listen_address().ip(), *plain_port);
    }

    std::cout << "idc-access-server listening";
    if (tls_address) {
        std::cout << " on https://" << tls_address->to_string() << ", protocols=http/1.1,h2";
    }
    if (plain_address) {
        std::cout << (tls_address ? " and" : " on") << " http://" << plain_address->to_string()
                  << ", protocols=http/1.1";
    }
    std::cout << ", metrics=http://" << metrics_address.to_string() << ", http workers=" << http_workers;
    if (config.config_provider() == fiber::access_server::AccessConfigProvider::File) {
        std::cout << ", config=file:" << config.config_dir() << std::endl;
    } else {
        std::cout << ", nacos servers=" << config.nacos_config().server_hosts().size() << std::endl;
    }
    std::string lifecycle_addresses;
    if (tls_address) {
        lifecycle_addresses += " tls_address=\"" + tls_address->to_string() + "\"";
    }
    if (plain_address) {
        lifecycle_addresses += " plain_address=\"" + plain_address->to_string() + "\"";
    }
    lifecycle_addresses += " metrics_address=\"" + metrics_address.to_string() + "\"";
    const std::size_t nacos_server_count = config.has_nacos_config() ? config.nacos_config().server_hosts().size() : 0U;
    LOG(LOG_LIFECYCLE, INFO) << "server listening" << lifecycle_addresses << " http_workers=" << http_workers
                             << " cpu_affinity=" << cpu.affinity_count << " cpu_quota_workers=" << cpu.quota_count
                             << " cpu_quota_us=" << cpu.quota_us << " cpu_period_us=" << cpu.period_us
                             << " cpu_concurrency_source=" << fiber::util::cpu_concurrency_source_name(cpu.source)
                             << " cgroup_probe_failed=" << cpu.cgroup_probe_failed << " config_provider="
                             << (config.config_provider() == fiber::access_server::AccessConfigProvider::File ? "file"
                                                                                                              : "nacos")
                             << " nacos_servers=" << nacos_server_count
                             << " cat_enabled=" << config.cat_config().has_value() << " tls_enabled=" << tls_enabled
                             << " plain_enabled=" << plain_enabled << " network_entry=\"" << config.network_entry()
                             << "\"";
    return true;
}

// Boss commands drive the same runtime the standalone path starts directly.
struct SupervisedRuntime {
    fiber::access_server::AccessServerRuntime *runtime = nullptr;
    const fiber::access_server::AccessServerConfig *config = nullptr;
    std::size_t http_workers = 0;
    fiber::util::CpuConcurrency cpu{};
};

fiber::common::IoErr runtime_io_error(const fiber::access_server::AccessServerRuntimeError &error) noexcept {
    return error.io_error == fiber::common::IoErr::None ? fiber::common::IoErr::Unknown : error.io_error;
}

fiber::async::Task<fiber::common::IoResult<void>> activate_supervised(void *context,
                                                                      bool background_registration) noexcept {
    auto &self = *static_cast<SupervisedRuntime *>(context);
    auto activated = co_await self.runtime->activate(background_registration);
    if (!activated) {
        print_runtime_error(activated.error());
        co_return std::unexpected(runtime_io_error(activated.error()));
    }
    if (!report_listening(*self.runtime, *self.config, self.http_workers, self.cpu)) {
        co_return std::unexpected(fiber::common::IoErr::Invalid);
    }
    co_return fiber::common::IoResult<void>{};
}

fiber::async::Task<fiber::common::IoResult<void>> release_supervised(void *context) noexcept {
    auto released = co_await static_cast<SupervisedRuntime *>(context)->runtime->release();
    if (!released) {
        co_return std::unexpected(runtime_io_error(released.error()));
    }
    co_return fiber::common::IoResult<void>{};
}

fiber::access_server::AccessBossChildActions supervised_actions(SupervisedRuntime &context) noexcept {
    return {
            .context = &context,
            .state = [](void *p) noexcept { return static_cast<SupervisedRuntime *>(p)->runtime->state(); },
            .ready = [](void *p) noexcept { return static_cast<SupervisedRuntime *>(p)->runtime->upgrade_ready(); },
            .registration =
                    [](void *p) noexcept { return static_cast<SupervisedRuntime *>(p)->runtime->registration_state(); },
            .activate = &activate_supervised,
            .release = &release_supervised,
    };
}

void bound_stop_after_boss_loss() noexcept { (void) ::alarm(kBossLostStopSeconds); }

} // namespace

int main(int argc, char **argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << kUsage;
        return 0;
    }
    std::vector<std::string_view> arguments;
    for (int i = 1; i < argc; ++i) {
        arguments.emplace_back(argv[i]);
    }
    auto parsed_arguments = fiber::access_server::parse_access_process_arguments(arguments);
    if (!parsed_arguments) {
        std::cerr << kUsage;
        return 1;
    }
    const auto launch = std::move(*parsed_arguments);
    const bool supervised = launch.boss_fd >= 0;
    if (supervised) {
        if (auto bound = fiber::access_server::bind_access_boss_lifetime(launch.boss_fd); !bound) {
            std::cerr << "--boss-fd is not a channel to the parent access-server-boss: "
                      << fiber::common::io_err_name(bound.error()) << '\n';
            return 1;
        }
    }
    const std::string_view config_path = launch.config_path;
    auto loaded = fiber::access_server::AccessServerConfig::load_from_file(config_path);
    if (!loaded) {
        print_config_error(config_path, loaded.error());
        return 1;
    }
    fiber::access_server::AccessServerConfig config = std::move(*loaded);
    // idc 形态硬保证（与 main.cpp 的唯一行为差异）：仅 plain HTTP，TLS 误配启动即失败
    if (!idc_listener_policy_valid(config)) {
        return 1;
    }

    (void) ::signal(SIGPIPE, SIG_IGN);
    fiber::async::SignalSet shutdown_signals;
    shutdown_signals.add(SIGINT).add(SIGTERM).add(SIGHUP);
    if (::pthread_sigmask(SIG_BLOCK, &shutdown_signals.native(), nullptr) != 0) {
        std::cerr << "failed to block shutdown signals\n";
        return 1;
    }

    auto log_config = make_log_config(config.access_log_directory());
    if (!log_config) {
        std::cerr << "failed to build idc-access-server logging configuration: " << log_config.error().message << '\n';
        return 1;
    }
    const fiber::log::AppenderId primary_log_appender = log_config->primary_appender;
    const fiber::log::AppenderId access_log_appender = log_config->access_appender;
    auto logging_started = fiber::log::LoggerManager::global().initialize(std::move(log_config->config));
    if (!logging_started) {
        std::cerr << "failed to initialize idc-access-server logging: " << logging_started.error().message << '\n';
        return 1;
    }
    LoggingShutdownGuard logging_guard;
    // Java-compatible access log rides the shared LogWorker pipeline, named
    // after this gateway's entry. An empty directory (or an unwritable one)
    // leaves the channel uninstalled; the executor then skips emission.
    if (access_log_appender != fiber::log::kInvalidAppenderId) {
        fiber::access_server::install_access_log_channel("access-server-" + std::string(config.network_entry()));
    }

    const fiber::util::CpuConcurrency cpu = fiber::util::detect_cpu_concurrency();
    fiber::event::EventLoop accept_loop;
    fiber::event::EventLoopGroup http_workers(cpu.effective_count);
    fiber::event::EventLoopGroup nacos_group(1);
    fiber::event::EventLoopGroup cat_group(1);
    const fiber::access_server::AccessProcessMetricsSources process_metrics{
            .logger = &fiber::log::LoggerManager::global(),
            .log_appender = primary_log_appender,
            .access_log_appender = access_log_appender,
    };
    auto created = fiber::access_server::AccessServerRuntime::create(accept_loop, nacos_group.at(0), cat_group.at(0),
                                                                     http_workers, config, fiber::net::ListenOptions{},
                                                                     process_metrics);
    if (!created) {
        print_runtime_error(created.error());
        return 1;
    }
    std::unique_ptr<fiber::access_server::AccessServerRuntime> runtime = std::move(*created);

    SupervisedRuntime supervised_runtime{
            .runtime = runtime.get(),
            .config = &config,
            .http_workers = http_workers.size(),
            .cpu = cpu,
    };
    std::unique_ptr<fiber::access_server::AccessBossChannel> boss;
    if (supervised) {
        auto options = fiber::access_server::access_boss_channel_options(config);
        options.boss_lost = &bound_stop_after_boss_loss;
        boss = std::make_unique<fiber::access_server::AccessBossChannel>(
                accept_loop, launch.boss_fd, supervised_actions(supervised_runtime), std::move(options));
    }

    http_workers.start(shutdown_signals);
    nacos_group.start(shutdown_signals);
    cat_group.start(shutdown_signals);

    fiber::event::SignalService signal_service(accept_loop);
    fiber::async::Watch<bool> no_boss_exit{false};
    auto wait_boss = [&]() -> fiber::async::Task<void> {
        if (boss) {
            co_await boss->wait_exit();
        } else {
            auto subscriber = no_boss_exit.subscribe();
            auto snapshot = subscriber.current();
            (void) co_await subscriber.next(snapshot.version);
        }
    };
    auto stop_runtime = [&]() -> fiber::async::Task<void> {
        if (boss) {
            co_await boss->quiesce();
        }
        co_await runtime->shutdown();
        if (boss) {
            co_await boss->shutdown();
        }
    };
    using StartResult = std::expected<void, fiber::access_server::AccessServerRuntimeError>;
    // Standalone runs bind and serve right away. Under a boss the runtime only
    // prepares; the boss decides when (and how) it activates.
    auto start_runtime = [&]() -> fiber::async::Task<StartResult> {
        if (boss) {
            co_return co_await runtime->prepare();
        }
        co_return co_await runtime->start();
    };
    int exit_code = 0;
    fiber::async::spawn(accept_loop, [&]() -> fiber::async::DetachedTask {
        if (!signal_service.attach(shutdown_signals)) {
            LOG(LOG_LIFECYCLE, ERROR) << "failed to attach shutdown signal service";
            std::cerr << "failed to attach shutdown signal service\n";
            exit_code = 1;
            co_await stop_runtime();
            accept_loop.stop();
            co_return;
        }

        if (boss) {
            boss->start();
        }
        auto startup = co_await fiber::async::when_any(
                [&]() { return start_runtime().select(); }, []() { return fiber::async::wait_signal(SIGINT); },
                []() { return fiber::async::wait_signal(SIGTERM); }, [&]() { return wait_boss().select(); });
        if (!startup.is<0>()) {
            if (startup.is<1>()) {
                (void) std::move(startup).get<1>();
            } else if (startup.is<2>()) {
                (void) std::move(startup).get<2>();
            } else {
                std::move(startup).get<3>();
                exit_code = boss->boss_lost() ? 1 : 0;
            }
            co_await stop_runtime();
            signal_service.detach();
            accept_loop.stop();
            co_return;
        }

        auto started = std::move(startup).get<0>();
        if (!started) {
            print_runtime_error(started.error());
            exit_code = 1;
            co_await stop_runtime();
            signal_service.detach();
            accept_loop.stop();
            co_return;
        }

        if (boss) {
            std::cout << "idc-access-server prepared pid=" << ::getpid() << std::endl;
        } else if (!report_listening(*runtime, config, http_workers.size(), cpu)) {
            exit_code = 1;
            co_await stop_runtime();
            signal_service.detach();
            accept_loop.stop();
            co_return;
        }

        for (;;) {
            auto signal = co_await fiber::async::when_any([]() { return fiber::async::wait_signal(SIGINT); },
                                                          []() { return fiber::async::wait_signal(SIGTERM); },
                                                          [&]() { return wait_boss().select(); },
                                                          []() { return fiber::async::wait_signal(SIGHUP); });
            if (signal.is<3>()) {
                (void) std::move(signal).get<3>();
                LOG(LOG_LIFECYCLE, INFO) << "received SIGHUP; triggering local configuration reload";
                runtime->trigger_config_reload();
                continue;
            }
            if (signal.is<0>()) {
                (void) std::move(signal).get<0>();
            } else if (signal.is<1>()) {
                (void) std::move(signal).get<1>();
            } else {
                std::move(signal).get<2>();
                exit_code = boss->failed() || boss->boss_lost() ? 1 : 0;
            }
            break;
        }
        co_await stop_runtime();
        signal_service.detach();
        accept_loop.stop();
    });
    accept_loop.run();

    http_workers.stop();
    nacos_group.stop();
    cat_group.stop();
    http_workers.join();
    nacos_group.join();
    cat_group.join();
    // Drops the access-log channel after every request worker has stopped
    // submitting lines; the LoggingShutdownGuard drain flushes the tail.
    fiber::access_server::uninstall_access_log_channel();
    return exit_code;
}
