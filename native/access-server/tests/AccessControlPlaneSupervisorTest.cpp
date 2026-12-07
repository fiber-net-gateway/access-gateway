#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <fiber/async/Spawn.h>
#include <fiber/async/Yield.h>
#include <fiber/event/EventLoop.h>
#include <fiber/event/EventLoopGroup.h>
#include <fiber/nacos/ConfigService.h>
#include <fiber/nacos/NamingService.h>
#include <fiber/nacos/Subscription.h>

#include "NacosSnapshotTestBuilder.h"
#include "runtime/AccessControlPlaneSupervisor.h"

namespace {

using fiber::access_server::AccessControlPlaneDependencies;
using fiber::access_server::AccessControlPlaneOptions;
using fiber::access_server::AccessControlPlaneSupervisor;
using fiber::access_server::AccessControlResourceLifecycle;
using fiber::access_server::AccessServerRuntimeErrorCode;

class LifecycleEvents final {
public:
    void add(std::string event) {
        std::lock_guard guard(mutex_);
        events_.push_back(std::move(event));
    }

    [[nodiscard]] std::vector<std::string> snapshot() const {
        std::lock_guard guard(mutex_);
        return events_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::string> events_;
};

struct FakeResourceLifecycle {
    LifecycleEvents *events = nullptr;
    std::string name;
    bool fail_start = false;

    [[nodiscard]] AccessControlResourceLifecycle adapter() noexcept {
        return AccessControlResourceLifecycle{
                .context = this,
                .start = &start,
                .shutdown = &shutdown,
        };
    }

    static fiber::common::IoResult<void> start(void *context) noexcept {
        auto &self = *static_cast<FakeResourceLifecycle *>(context);
        self.events->add(self.name + ".start");
        if (self.fail_start) {
            return std::unexpected(fiber::common::IoErr::NotConnected);
        }
        return {};
    }

    static fiber::async::Task<void> shutdown(void *context) noexcept {
        auto &self = *static_cast<FakeResourceLifecycle *>(context);
        self.events->add(self.name + ".stop");
        co_return;
    }
};

enum class ProjectListReplay : std::uint8_t {
    Valid,
    NotFound,
    Closed,
};

class FakeConfigService final : public fiber::nacos::ConfigService {
public:
    FakeConfigService(LifecycleEvents &events, bool fail_start, std::string failed_subscription,
                      ProjectListReplay project_list_replay, bool tls_closed_replay) :
        events_(&events), fail_start_(fail_start), failed_subscription_(std::move(failed_subscription)),
        project_list_replay_(project_list_replay), tls_closed_replay_(tls_closed_replay) {
        status_publisher_ = status_.acquire_publisher();
        FIBER_ASSERT(status_publisher_);
    }

    fiber::common::IoResult<void> start() noexcept override {
        events_->add("config.start");
        status_publisher_->publish(fiber::nacos::ConfigServiceStatus{
                .connection =
                        {
                                .phase = fiber::nacos::NacosServicePhase::Connecting,
                        },
        });
        if (fail_start_) {
            status_publisher_->publish(fiber::nacos::ConfigServiceStatus{
                    .connection =
                            {
                                    .phase = fiber::nacos::NacosServicePhase::ReconnectBackoff,
                                    .failure = fiber::nacos::NacosServiceFailureCategory::Transport,
                                    .reconnect_attempt_count = 1,
                            },
            });
            return std::unexpected(fiber::common::IoErr::NotConnected);
        }
        status_publisher_->publish(fiber::nacos::ConfigServiceStatus{
                .connection =
                        {
                                .phase = fiber::nacos::NacosServicePhase::Ready,
                                .rpc_available = true,
                                .connection_ready_count = 1,
                        },
        });
        return {};
    }

    fiber::async::Task<void> shutdown() noexcept override {
        events_->add("config.stop");
        status_publisher_->publish(fiber::nacos::ConfigServiceStatus{
                .connection =
                        {
                                .phase = fiber::nacos::NacosServicePhase::Stopping,
                                .failure = fiber::nacos::NacosServiceFailureCategory::Shutdown,
                        },
        });
        status_publisher_->publish(fiber::nacos::ConfigServiceStatus{
                .connection =
                        {
                                .phase = fiber::nacos::NacosServicePhase::Stopped,
                                .failure = fiber::nacos::NacosServiceFailureCategory::Shutdown,
                        },
        });
        co_return;
    }

    StatusSubscriber subscribe_status() override { return status_.subscribe(); }

    fiber::async::Task<std::expected<std::shared_ptr<const fiber::nacos::ConfigData>, fiber::nacos::ConfigServiceError>>
    get_config(std::string, std::string) noexcept override {
        co_return fiber::tests::make_config_data(fiber::nacos::ConfigState::NotFound);
    }

    fiber::async::Task<std::expected<void, fiber::nacos::ConfigServiceError>>
    publish(std::string, std::string, std::string, fiber::nacos::ConfigType,
            std::optional<std::string>) noexcept override {
        co_return std::expected<void, fiber::nacos::ConfigServiceError>{};
    }

    fiber::async::Task<std::expected<void, fiber::nacos::ConfigServiceError>>
    remove_config(std::string, std::string) noexcept override {
        co_return std::expected<void, fiber::nacos::ConfigServiceError>{};
    }

    std::expected<fiber::nacos::Subscription<fiber::nacos::ConfigData>, fiber::nacos::ConfigServiceError>
    subscribe(std::string_view data_id, std::string_view,
              fiber::nacos::Subscription<fiber::nacos::ConfigData>::NotifyCallback on_notify, void *context) override {
        events_->add(std::string(data_id) + ".start");
        if (data_id == failed_subscription_) {
            return std::unexpected(fiber::nacos::ConfigServiceError{
                    .code = fiber::nacos::ConfigServiceErrorCode::Transport,
                    .io_error = fiber::common::IoErr::NotConnected,
                    .message = "injected subscription failure",
            });
        }

        auto *node = new SubscriptionNode{
                .events = events_,
                .stop_event = std::string(data_id) + ".stop",
        };
        if (data_id == "tls" && tls_closed_replay_) {
            on_notify(context, fiber::nacos::SubscriptionResult<fiber::nacos::ConfigData>{
                                       .kind = fiber::nacos::ResultKind::Closed,
                               });
        } else if (data_id == "projects") {
            if (project_list_replay_ == ProjectListReplay::Closed) {
                on_notify(context, fiber::nacos::SubscriptionResult<fiber::nacos::ConfigData>{
                                           .kind = fiber::nacos::ResultKind::Closed,
                                   });
            } else if (project_list_replay_ == ProjectListReplay::NotFound) {
                on_notify(context, fiber::nacos::SubscriptionResult<fiber::nacos::ConfigData>{
                                           .kind = fiber::nacos::ResultKind::Success,
                                           .data = fiber::tests::make_config_data(fiber::nacos::ConfigState::NotFound),
                                   });
            } else {
                on_notify(context, fiber::nacos::SubscriptionResult<fiber::nacos::ConfigData>{
                                           .kind = fiber::nacos::ResultKind::Success,
                                           .data = fiber::tests::make_config_data(fiber::nacos::ConfigState::Present,
                                                                                  "projects-md5", "demo"),
                                   });
            }
        } else if (data_id == "routes.demo") {
            on_notify(
                    context,
                    fiber::nacos::SubscriptionResult<fiber::nacos::ConfigData>{
                            .kind = fiber::nacos::ResultKind::Success,
                            .data = fiber::tests::make_config_data(
                                    fiber::nacos::ConfigState::Present, "route-md5",
                                    R"({"version":1,"host":{"demo.example.com":{}},"routes":[{"path":"/","type":"RESPONSE","status":200,"body":{"type":"TEXT","content":"ok"}}]})"),
                    });
        }
        return fiber::nacos::Subscription<fiber::nacos::ConfigData>(node, &close_subscription, &subscription_closed);
    }

private:
    struct SubscriptionNode {
        LifecycleEvents *events = nullptr;
        std::string stop_event;
        bool closed = false;
    };

    static void close_subscription(void *context) noexcept {
        std::unique_ptr<SubscriptionNode> node(static_cast<SubscriptionNode *>(context));
        node->closed = true;
        node->events->add(std::move(node->stop_event));
    }

    static bool subscription_closed(const void *context) noexcept {
        return static_cast<const SubscriptionNode *>(context)->closed;
    }

    LifecycleEvents *events_ = nullptr;
    bool fail_start_ = false;
    std::string failed_subscription_;
    ProjectListReplay project_list_replay_ = ProjectListReplay::Valid;
    bool tls_closed_replay_ = false;
    fiber::async::Watch<fiber::nacos::ConfigServiceStatus> status_{fiber::nacos::ConfigServiceStatus{}};
    std::optional<fiber::async::Watch<fiber::nacos::ConfigServiceStatus>::Publisher> status_publisher_;
};

class FakeNamingService final : public fiber::nacos::NamingService {
public:
    FakeNamingService(LifecycleEvents &events, bool fail_start) : events_(&events), fail_start_(fail_start) {
        status_publisher_ = status_.acquire_publisher();
        FIBER_ASSERT(status_publisher_);
        registration_publisher = registration_calls.acquire_publisher();
        FIBER_ASSERT(registration_publisher);
    }

    fiber::common::IoResult<void> start() noexcept override {
        events_->add("naming.start");
        status_publisher_->publish(fiber::nacos::NamingServiceStatus{
                .connection =
                        {
                                .phase = fiber::nacos::NacosServicePhase::Connecting,
                        },
        });
        if (fail_start_) {
            status_publisher_->publish(fiber::nacos::NamingServiceStatus{
                    .connection =
                            {
                                    .phase = fiber::nacos::NacosServicePhase::ReconnectBackoff,
                                    .failure = fiber::nacos::NacosServiceFailureCategory::Transport,
                                    .reconnect_attempt_count = 1,
                            },
            });
            return std::unexpected(fiber::common::IoErr::NotConnected);
        }
        status_publisher_->publish(fiber::nacos::NamingServiceStatus{
                .connection =
                        {
                                .phase = fiber::nacos::NacosServicePhase::Ready,
                                .rpc_available = true,
                                .connection_ready_count = 1,
                        },
        });
        return {};
    }

    fiber::async::Task<void> shutdown() noexcept override {
        events_->add("naming.stop");
        status_publisher_->publish(fiber::nacos::NamingServiceStatus{
                .connection =
                        {
                                .phase = fiber::nacos::NacosServicePhase::Stopping,
                                .failure = fiber::nacos::NacosServiceFailureCategory::Shutdown,
                        },
        });
        status_publisher_->publish(fiber::nacos::NamingServiceStatus{
                .connection =
                        {
                                .phase = fiber::nacos::NacosServicePhase::Stopped,
                                .failure = fiber::nacos::NacosServiceFailureCategory::Shutdown,
                        },
        });
        co_return;
    }

    StatusSubscriber subscribe_status() override { return status_.subscribe(); }

    fiber::async::Task<
            std::expected<std::shared_ptr<const fiber::nacos::ServiceInfo>, fiber::nacos::NamingServiceError>>
    get(std::string, std::string) noexcept override {
        co_return std::unexpected(fiber::nacos::NamingServiceError{
                .code = fiber::nacos::NamingServiceErrorCode::Shutdown,
                .io_error = fiber::common::IoErr::Canceled,
        });
    }

    std::expected<fiber::nacos::Subscription<fiber::nacos::ServiceInfo>, fiber::nacos::NamingServiceError>
    subscribe(std::string_view, std::string_view, fiber::nacos::Subscription<fiber::nacos::ServiceInfo>::NotifyCallback,
              void *) override {
        return std::unexpected(fiber::nacos::NamingServiceError{
                .code = fiber::nacos::NamingServiceErrorCode::Shutdown,
                .io_error = fiber::common::IoErr::Canceled,
        });
    }

    std::expected<fiber::nacos::InstanceRegistration, fiber::nacos::NamingServiceError>
    registry(std::string_view, std::string_view, fiber::nacos::Instance) override {
        ++attempts;
        registration_publisher->publish(attempts);
        if (attempts > reject_attempts) {
            registration = std::make_shared<Registration>();
            registration->publisher->publish(fiber::nacos::RegistrationStatus{
                    .state = pending_registration ? fiber::nacos::RegistrationState::Pending
                                                  : fiber::nacos::RegistrationState::Registered});
            return fiber::nacos::InstanceRegistration(registration, registration.get(), &update_registration,
                                                      &subscribe_registration, &close_registration);
        }
        return std::unexpected(fiber::nacos::NamingServiceError{
                .code = fiber::nacos::NamingServiceErrorCode::Shutdown,
                .io_error = fiber::common::IoErr::Canceled,
        });
    }

    struct Registration {
        fiber::async::Watch<fiber::nacos::RegistrationStatus> status;
        std::optional<fiber::async::Watch<fiber::nacos::RegistrationStatus>::Publisher> publisher =
                status.acquire_publisher();
        bool closed = false;
    };
    static std::expected<void, fiber::nacos::NamingServiceError> update_registration(void *,
                                                                                     fiber::nacos::Instance) noexcept {
        return {};
    }
    static fiber::nacos::InstanceRegistration::StatusSubscriber subscribe_registration(void *p) {
        return static_cast<Registration *>(p)->status.subscribe();
    }
    static void close_registration(void *p) noexcept {
        auto &instance = *static_cast<Registration *>(p);
        instance.closed = true;
        instance.publisher->publish(fiber::nacos::RegistrationStatus{.state = fiber::nacos::RegistrationState::Closed});
    }
    fiber::async::Watch<unsigned> registration_calls{0};
    std::optional<fiber::async::Watch<unsigned>::Publisher> registration_publisher;
    unsigned attempts = 0;
    unsigned reject_attempts = 1000000;
    bool pending_registration = true;
    std::shared_ptr<Registration> registration;

private:
    LifecycleEvents *events_ = nullptr;
    bool fail_start_ = false;
    fiber::async::Watch<fiber::nacos::NamingServiceStatus> status_{fiber::nacos::NamingServiceStatus{}};
    std::optional<fiber::async::Watch<fiber::nacos::NamingServiceStatus>::Publisher> status_publisher_;
};

enum class FailurePoint : std::uint8_t {
    None,
    CatClient,
    NacosClient,
    ConfigService,
    NamingService,
    GrayWatcher,
    TlsWatcher,
    EdgeWatcher,
    AccessWatcher,
    InitialReadiness,
    SynchronousTlsClosedReplay,
};

struct FailureCase {
    FailurePoint point = FailurePoint::None;
    std::optional<AccessServerRuntimeErrorCode> error;
    std::vector<std::string> expected_events;
};

struct TestModeProbeResult {
    bool started = false;
    bool circuit_open_falls_back = false;
    bool no_hosts_falls_back = false;
    std::vector<std::string> events;
};

TestModeProbeResult run_supervisor_probe(bool test_mode, bool edge_functions_enabled = true) {
    TestModeProbeResult result;
    LifecycleEvents events;
    FakeResourceLifecycle cat{.events = &events, .name = "cat"};
    FakeResourceLifecycle nacos{.events = &events, .name = "nacos"};
    auto config_service = std::make_unique<FakeConfigService>(events, false, "", ProjectListReplay::Valid, false);
    auto naming_service = std::make_unique<FakeNamingService>(events, false);

    fiber::event::EventLoop coordinator_loop;
    fiber::event::EventLoopGroup nacos_group(1);
    fiber::event::EventLoopGroup cat_group(1);
    fiber::event::EventLoopGroup http_workers(1);
    nacos_group.start();
    cat_group.start();
    http_workers.start();

    AccessControlPlaneOptions options;
    options.config_watcher.project_list_data_id = "projects";
    options.config_watcher.project_route_data_id_prefix = "routes.";
    options.config_watcher.project_route_group = "routes-group";
    options.gray_watcher.data_id = "gray";
    options.gray_watcher.group = "gray-group";
    options.edge_functions_watcher.index_data_id = "edge";
    options.tls_certificate_watcher.data_id = "tls";
    options.tls_certificate_watcher.group = "tls-group";
    // tls_enabled=false keeps start() from waiting for the first certificate
    // snapshot, matching the success rollout case this probe mirrors.
    options.tls_enabled = false;
    options.test_mode = test_mode;
    options.edge_functions_enabled = edge_functions_enabled;

    {
        AccessControlPlaneSupervisor supervisor(coordinator_loop, nacos_group.at(0), cat_group.at(0), http_workers,
                                                std::move(options),
                                                AccessControlPlaneDependencies{
                                                        .config_service = std::move(config_service),
                                                        .naming_service = std::move(naming_service),
                                                        .cat_lifecycle = cat.adapter(),
                                                        .nacos_lifecycle = nacos.adapter(),
                                                });

        fiber::async::spawn(coordinator_loop, [&]() -> fiber::async::DetachedTask {
            auto started = co_await supervisor.start();
            result.started = started.has_value();
            if (started) {
                const fiber::access_server::ProxyClusterFallback fallback = supervisor.cluster_fallback();
                result.circuit_open_falls_back =
                        fallback.should_fallback != nullptr &&
                        fallback.should_fallback(fallback.context, "orders", "stable", "gray",
                                                 fiber::access_server::ProxyAddressSelectErrorCode::CircuitOpen);
                result.no_hosts_falls_back =
                        fallback.should_fallback != nullptr &&
                        fallback.should_fallback(fallback.context, "orders", "stable", "temp-1",
                                                 fiber::access_server::ProxyAddressSelectErrorCode::NoHosts);
            }
            co_await supervisor.shutdown();
            coordinator_loop.stop();
        });

        coordinator_loop.run();
    }

    http_workers.stop();
    http_workers.join();
    cat_group.stop();
    cat_group.join();
    nacos_group.stop();
    nacos_group.join();

    result.events = events.snapshot();
    return result;
}

TEST(AccessControlPlaneSupervisorTest, BackgroundRegistrationRetriesAndPendingAttemptCancelsLocally) {
    LifecycleEvents events;
    FakeResourceLifecycle cat{.events = &events, .name = "cat"};
    FakeResourceLifecycle nacos{.events = &events, .name = "nacos"};
    auto config = std::make_unique<FakeConfigService>(events, false, "", ProjectListReplay::Valid, false);
    auto naming = std::make_unique<FakeNamingService>(events, false);
    auto *observed = naming.get();
    observed->reject_attempts = 1;
    auto calls = observed->registration_calls.subscribe();
    fiber::event::EventLoop coordinator;
    fiber::event::EventLoopGroup nacos_group(1), cat_group(1), workers(1);
    nacos_group.start();
    cat_group.start();
    workers.start();
    AccessControlPlaneOptions options;
    options.config_watcher.project_list_data_id = "projects";
    options.config_watcher.project_route_data_id_prefix = "routes.";
    options.config_watcher.project_route_group = "routes-group";
    options.gray_watcher.data_id = "gray";
    options.gray_watcher.group = "gray-group";
    options.edge_functions_watcher.index_data_id = "edge";
    options.tls_certificate_watcher.data_id = "tls";
    options.tls_certificate_watcher.group = "tls-group";
    options.registration_retry_initial_delay = std::chrono::milliseconds(0);
    options.registration_retry_max_delay = std::chrono::milliseconds(0);
    bool completed = false;
    {
        AccessControlPlaneSupervisor supervisor(coordinator, nacos_group.at(0), cat_group.at(0), workers,
                                                std::move(options),
                                                AccessControlPlaneDependencies{.config_service = std::move(config),
                                                                               .naming_service = std::move(naming),
                                                                               .cat_lifecycle = cat.adapter(),
                                                                               .nacos_lifecycle = nacos.adapter()});
        fiber::async::spawn(coordinator, [&]() -> fiber::async::DetachedTask {
            auto started = co_await supervisor.start();
            EXPECT_TRUE(started);
            if (started) {
                supervisor.register_background(
                        {.address = fiber::net::SocketAddress(fiber::net::IpAddress::loopback_v4(), 19000)});
                auto snapshot = calls.current();
                while (!snapshot.value || *snapshot.value < 2) {
                    snapshot = co_await calls.next(snapshot.version);
                }
                // Second attempt is Pending forever. Local cancellation must
                // finish without its registration deadline or any remote ACK.
                co_await supervisor.deregister_instance();
                EXPECT_EQ(supervisor.registration_state(), "stopped");
                EXPECT_EQ(observed->attempts, 2U);
                EXPECT_TRUE(observed->registration);
                if (observed->registration) {
                    EXPECT_TRUE(observed->registration->closed);
                }
                for (unsigned i = 0; i < 32; ++i) {
                    co_await fiber::async::yield();
                }
                EXPECT_EQ(observed->attempts, 2U);
            }
            co_await supervisor.shutdown();
            completed = true;
            coordinator.stop();
        });
        coordinator.run();
    }
    workers.stop();
    workers.join();
    cat_group.stop();
    cat_group.join();
    nacos_group.stop();
    nacos_group.join();
    EXPECT_TRUE(completed);
}

bool contains_event(const std::vector<std::string> &events, std::string_view name) {
    return std::find(events.begin(), events.end(), name) != events.end();
}

TEST(AccessControlPlaneSupervisorTest, GatesTempClusterWatcherAndFallbackPolicyOnTestMode) {
    // Production keeps the unconditional Java GrayTagClusterDecider fallback
    // and never subscribes to the test-mode whitelist.
    const TestModeProbeResult production = run_supervisor_probe(false);
    ASSERT_TRUE(production.started);
    EXPECT_FALSE(contains_event(production.events, "ploto.test.temp-cluster-apps.start"));
    EXPECT_TRUE(production.circuit_open_falls_back);
    EXPECT_TRUE(production.no_hosts_falls_back);

    // Test mode starts the whitelist watcher and restricts fallback to
    // no-host selections of unlisted clusters (empty whitelist here).
    const TestModeProbeResult test_env = run_supervisor_probe(true);
    ASSERT_TRUE(test_env.started);
    EXPECT_TRUE(contains_event(test_env.events, "ploto.test.temp-cluster-apps.start"));
    EXPECT_FALSE(test_env.circuit_open_falls_back);
    EXPECT_TRUE(test_env.no_hosts_falls_back);
}

class AccessControlPlaneSupervisorFailureTest : public testing::TestWithParam<FailureCase> {};

TEST(AccessControlPlaneSupervisorTest, GatesEdgeFunctionsWatcherOnEnabledFlag) {
    // Default-on keeps the index subscription (FakeConfigService logs
    // <data_id>.start on subscribe; the probe sets the index Data ID to
    // "edge").
    const TestModeProbeResult enabled = run_supervisor_probe(false, true);
    ASSERT_TRUE(enabled.started);
    EXPECT_TRUE(contains_event(enabled.events, "edge.start"));

    // Explicitly disabled: the index and script subscriptions never start
    // and startup readiness is unaffected — it never waited on edge
    // functions anyway.
    const TestModeProbeResult disabled = run_supervisor_probe(false, false);
    ASSERT_TRUE(disabled.started);
    EXPECT_FALSE(contains_event(disabled.events, "edge.start"));
}

TEST(AccessControlPlaneSupervisorTest, KeepsResourceLifecycleAsSmallNonPolymorphicValue) {
    EXPECT_TRUE(std::is_trivially_copyable_v<AccessControlResourceLifecycle>);
    EXPECT_LE(sizeof(AccessControlResourceLifecycle), sizeof(void *) * 3U);
}

TEST_P(AccessControlPlaneSupervisorFailureTest, RollsBackOnlyAttemptedResourcesInStrictReverseOrder) {
    const FailureCase &test = GetParam();
    LifecycleEvents events;
    FakeResourceLifecycle cat{
            .events = &events,
            .name = "cat",
            .fail_start = test.point == FailurePoint::CatClient,
    };
    FakeResourceLifecycle nacos{
            .events = &events,
            .name = "nacos",
            .fail_start = test.point == FailurePoint::NacosClient,
    };
    auto config_service = std::make_unique<FakeConfigService>(
            events, test.point == FailurePoint::ConfigService,
            test.point == FailurePoint::GrayWatcher     ? "gray"
            : test.point == FailurePoint::TlsWatcher    ? "tls"
            : test.point == FailurePoint::EdgeWatcher   ? "edge"
            : test.point == FailurePoint::AccessWatcher ? "projects"
                                                        : "",
            test.point == FailurePoint::InitialReadiness ? ProjectListReplay::Closed : ProjectListReplay::Valid,
            test.point == FailurePoint::SynchronousTlsClosedReplay);
    auto naming_service = std::make_unique<FakeNamingService>(events, test.point == FailurePoint::NamingService);

    fiber::event::EventLoop coordinator_loop;
    fiber::event::EventLoopGroup nacos_group(1);
    fiber::event::EventLoopGroup cat_group(1);
    fiber::event::EventLoopGroup http_workers(1);
    nacos_group.start();
    cat_group.start();
    http_workers.start();

    bool completed = false;
    {
        AccessControlPlaneOptions options;
        options.config_watcher.project_list_data_id = "projects";
        options.config_watcher.project_route_data_id_prefix = "routes.";
        options.config_watcher.project_route_group = "routes-group";
        options.gray_watcher.data_id = "gray";
        options.gray_watcher.group = "gray-group";
        options.edge_functions_watcher.index_data_id = "edge";
        options.tls_certificate_watcher.data_id = "tls";
        options.tls_certificate_watcher.group = "tls-group";
        options.tls_enabled = test.point == FailurePoint::TlsWatcher || test.point == FailurePoint::AccessWatcher ||
                              test.point == FailurePoint::SynchronousTlsClosedReplay;

        AccessControlPlaneSupervisor supervisor(coordinator_loop, nacos_group.at(0), cat_group.at(0), http_workers,
                                                std::move(options),
                                                AccessControlPlaneDependencies{
                                                        .config_service = std::move(config_service),
                                                        .naming_service = std::move(naming_service),
                                                        .cat_lifecycle = cat.adapter(),
                                                        .nacos_lifecycle = nacos.adapter(),
                                                });

        fiber::async::spawn(coordinator_loop, [&]() -> fiber::async::DetachedTask {
            auto started = co_await supervisor.start();
            EXPECT_EQ(started.has_value(), !test.error.has_value())
                    << (started ? std::string{}
                                : std::string(fiber::access_server::access_server_runtime_stage_name(
                                          started.error().code)) +
                                          ": " + started.error().message);
            if (!started && test.error) {
                EXPECT_EQ(started.error().code, *test.error);
            }
            co_await supervisor.shutdown();
            const std::vector<std::string> after_first_shutdown = events.snapshot();
            co_await supervisor.shutdown();
            EXPECT_EQ(events.snapshot(), after_first_shutdown);
            completed = true;
            coordinator_loop.stop();
        });

        coordinator_loop.run();
    }

    http_workers.stop();
    http_workers.join();
    cat_group.stop();
    cat_group.join();
    nacos_group.stop();
    nacos_group.join();

    EXPECT_TRUE(completed);
    EXPECT_EQ(events.snapshot(), test.expected_events);
}

std::string failure_case_name(const testing::TestParamInfo<FailureCase> &info) {
    switch (info.param.point) {
        case FailurePoint::None:
            return "Success";
        case FailurePoint::CatClient:
            return "CatClient";
        case FailurePoint::NacosClient:
            return "NacosClient";
        case FailurePoint::ConfigService:
            return "ConfigService";
        case FailurePoint::NamingService:
            return "NamingService";
        case FailurePoint::GrayWatcher:
            return "GrayWatcher";
        case FailurePoint::TlsWatcher:
            return "TlsWatcher";
        case FailurePoint::EdgeWatcher:
            return "EdgeWatcher";
        case FailurePoint::AccessWatcher:
            return "AccessWatcher";
        case FailurePoint::InitialReadiness:
            return "InitialReadiness";
        case FailurePoint::SynchronousTlsClosedReplay:
            return "SynchronousTlsClosedReplay";
    }
    return "Unknown";
}

INSTANTIATE_TEST_SUITE_P(
        StartupStages, AccessControlPlaneSupervisorFailureTest,
        testing::Values(
                FailureCase{
                        .expected_events = {"cat.start", "nacos.start", "config.start", "naming.start", "gray.start",
                                            "tls.start", "edge.start", "projects.start", "routes.demo.start",
                                            "projects.stop", "routes.demo.stop", "tls.stop", "edge.stop", "gray.stop",
                                            "naming.stop", "config.stop", "nacos.stop", "cat.stop"},
                },
                FailureCase{
                        .point = FailurePoint::CatClient,
                        .error = AccessServerRuntimeErrorCode::StartCatClient,
                        .expected_events = {"cat.start", "cat.stop"},
                },
                FailureCase{
                        .point = FailurePoint::NacosClient,
                        .error = AccessServerRuntimeErrorCode::StartNacosClient,
                        .expected_events = {"cat.start", "nacos.start", "nacos.stop", "cat.stop"},
                },
                FailureCase{
                        .point = FailurePoint::ConfigService,
                        .error = AccessServerRuntimeErrorCode::StartConfigService,
                        .expected_events = {"cat.start", "nacos.start", "config.start", "config.stop", "nacos.stop",
                                            "cat.stop"},
                },
                FailureCase{
                        .point = FailurePoint::NamingService,
                        .error = AccessServerRuntimeErrorCode::StartNamingService,
                        .expected_events = {"cat.start", "nacos.start", "config.start", "naming.start", "naming.stop",
                                            "config.stop", "nacos.stop", "cat.stop"},
                },
                FailureCase{
                        .point = FailurePoint::GrayWatcher,
                        .error = AccessServerRuntimeErrorCode::StartGrayWatcher,
                        .expected_events = {"cat.start", "nacos.start", "config.start", "naming.start", "gray.start",
                                            "naming.stop", "config.stop", "nacos.stop", "cat.stop"},
                },
                FailureCase{
                        .point = FailurePoint::TlsWatcher,
                        .error = AccessServerRuntimeErrorCode::StartTlsCertificateWatcher,
                        .expected_events = {"cat.start", "nacos.start", "config.start", "naming.start", "gray.start",
                                            "tls.start", "gray.stop", "naming.stop", "config.stop", "nacos.stop",
                                            "cat.stop"},
                },
                FailureCase{
                        .point = FailurePoint::EdgeWatcher,
                        .error = AccessServerRuntimeErrorCode::StartEdgeFunctionsWatcher,
                        .expected_events = {"cat.start", "nacos.start", "config.start", "naming.start", "gray.start",
                                            "tls.start", "edge.start", "tls.stop", "gray.stop", "naming.stop",
                                            "config.stop", "nacos.stop", "cat.stop"},
                },
                FailureCase{
                        .point = FailurePoint::AccessWatcher,
                        .error = AccessServerRuntimeErrorCode::StartAccessWatcher,
                        .expected_events = {"cat.start", "nacos.start", "config.start", "naming.start", "gray.start",
                                            "tls.start", "edge.start", "projects.start", "tls.stop", "edge.stop",
                                            "gray.stop", "naming.stop", "config.stop", "nacos.stop", "cat.stop"},
                },
                FailureCase{
                        .point = FailurePoint::InitialReadiness,
                        .error = AccessServerRuntimeErrorCode::InitialConfigUnavailable,
                        .expected_events = {"cat.start", "nacos.start", "config.start", "naming.start", "gray.start",
                                            "tls.start", "edge.start", "projects.start", "projects.stop", "tls.stop",
                                            "edge.stop", "gray.stop", "naming.stop", "config.stop", "nacos.stop",
                                            "cat.stop"},
                },
                FailureCase{
                        .point = FailurePoint::SynchronousTlsClosedReplay,
                        .error = AccessServerRuntimeErrorCode::StartTlsCertificateWatcher,
                        .expected_events = {"cat.start", "nacos.start", "config.start", "naming.start", "gray.start",
                                            "tls.start", "tls.stop", "gray.stop", "naming.stop", "config.stop",
                                            "nacos.stop", "cat.stop"},
                }),
        failure_case_name);

} // namespace
