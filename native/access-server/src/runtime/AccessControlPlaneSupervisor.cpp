#include "AccessControlPlaneSupervisor.h"

#include <chrono>
#include <string>
#include <utility>

#include <algorithm>
#include <fiber/async/Sleep.h>
#include <fiber/async/Spawn.h>
#include <fiber/async/TaskSelect.h>
#include <fiber/async/Timeout.h>
#include <fiber/async/WhenAny.h>
#include <fiber/async/Yield.h>
#include <fiber/common/Assert.h>
#include <fiber/log/Log.h>
#include "../observability/AccessServerLogCategories.h"

namespace fiber::access_server {
namespace {

DEFINE_LOGGER(LOG_REGISTRATION, kAccessServerLifecycleLogger);

#ifndef FIBER_ACCESS_SERVER_BUILD_VERSION
#define FIBER_ACCESS_SERVER_BUILD_VERSION "unknown"
#endif

#ifndef FIBER_ACCESS_SERVER_BUILD_REVISION
#define FIBER_ACCESS_SERVER_BUILD_REVISION "unknown"
#endif

AccessActivationEvidenceIdentity activation_identity(const AccessActivationEndpointOptions &options) {
    return AccessActivationEvidenceIdentity{
            .instance_id = options.instance_id,
            .build_version = FIBER_ACCESS_SERVER_BUILD_VERSION,
            .build_revision = FIBER_ACCESS_SERVER_BUILD_REVISION,
            .started_at_unix_millis = std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::system_clock::now().time_since_epoch())
                                              .count(),
    };
}

common::IoResult<void> start_cat_client(void *context) noexcept {
    return static_cast<cat::CatClient *>(context)->start();
}

async::Task<void> shutdown_cat_client(void *context) noexcept {
    return static_cast<cat::CatClient *>(context)->shutdown();
}

common::IoResult<void> start_nacos_client(void *context) noexcept {
    return static_cast<nacos::NacosClient *>(context)->start();
}

async::Task<void> shutdown_nacos_client(void *context) noexcept {
    return static_cast<nacos::NacosClient *>(context)->shutdown();
}

void retry_missing_tls_identities(void *context) noexcept {
    static_cast<AccessConfigWatcher *>(context)->retry_missing_tls_identities();
}

} // namespace

AccessControlPlaneSupervisor::AccessControlPlaneSupervisor(event::EventLoop &coordinator_loop,
                                                           event::EventLoop &nacos_loop, event::EventLoop &cat_loop,
                                                           event::EventLoopGroup &http_workers,
                                                           AccessControlPlaneOptions options,
                                                           AccessControlPlaneDependencies dependencies) noexcept :
    coordinator_loop_(&coordinator_loop), nacos_loop_(&nacos_loop), cat_loop_(&cat_loop),
    initial_config_timeout_(options.initial_config_timeout),
    registration_retry_initial_delay_(options.registration_retry_initial_delay),
    registration_retry_max_delay_(options.registration_retry_max_delay),
    cat_client_(std::move(dependencies.cat_client)), nacos_client_(std::move(dependencies.nacos_client)),
    config_service_(std::move(dependencies.config_service)), naming_service_(std::move(dependencies.naming_service)),
    instance_registration_(nacos_loop, *naming_service_, std::move(options.instance_registration)),
    cat_lifecycle_(dependencies.cat_lifecycle), nacos_lifecycle_(dependencies.nacos_lifecycle),
    config_reload_context_(dependencies.config_reload_context), config_reload_(dependencies.config_reload),
    config_compiler_(nacos_loop, options.service_discovery.swrr_options),
    runtime_metrics_(nacos_loop, options.process_metrics),
    nacos_status_monitor_(nacos_loop, *config_service_, *naming_service_, runtime_metrics_.discovery().observer()),
    activation_evidence_(nacos_loop, activation_identity(options.activation_endpoint)), gray_store_(http_workers),
    temp_cluster_store_(),
    service_discovery_(nacos_loop, *naming_service_,
                       AccessServiceOps{.swrr_options = options.service_discovery.swrr_options,
                                        .zone = options.service_discovery.zone,
                                        .metrics_observer = runtime_metrics_.discovery().observer(),
                                        .workers = &http_workers}),
    route_store_(http_workers, {}, service_discovery_, std::move(options.service_discovery),
                 runtime_metrics_.discovery().observer()),
    config_watcher_(nacos_loop, config_compiler_, *config_service_, route_store_, std::move(options.config_watcher), {},
                    runtime_metrics_.config().observer(),
                    options.activation_endpoint.enabled ? activation_evidence_.route_observer()
                                                        : AccessRouteActivationEvidenceObserver{}),
    gray_watcher_(nacos_loop, *config_service_, gray_store_, std::move(options.gray_watcher),
                  options.activation_endpoint.enabled ? activation_evidence_.gray_observer()
                                                      : AccessGrayActivationEvidenceObserver{}),
    edge_functions_watcher_(nacos_loop, *config_service_, route_store_, std::move(options.edge_functions_watcher),
                            runtime_metrics_.config().observer(),
                            options.activation_endpoint.enabled ? activation_evidence_.edge_functions_observer()
                                                                : AccessEdgeFunctionsActivationEvidenceObserver{}),
    temp_cluster_watcher_(nacos_loop, *config_service_, temp_cluster_store_, std::move(options.temp_cluster_watcher)),
    tls_certificate_store_(nacos_loop, http_workers, options.quic_enabled, runtime_metrics_.tls().observer(),
                           TlsCertificateIdentityObserver{
                                   .context = &config_watcher_,
                                   .on_update = &retry_missing_tls_identities,
                           }),
    tls_certificate_watcher_(nacos_loop, config_compiler_, *config_service_, tls_certificate_store_,
                             std::move(options.tls_certificate_watcher),
                             options.activation_endpoint.enabled ? activation_evidence_.tls_observer()
                                                                 : AccessTlsActivationEvidenceObserver{}),
    tls_enabled_(options.tls_enabled), test_mode_(options.test_mode),
    edge_functions_enabled_(options.edge_functions_enabled) {
    FIBER_ASSERT(registration_retry_initial_delay_ >= std::chrono::milliseconds::zero());
    FIBER_ASSERT(registration_retry_max_delay_ >= registration_retry_initial_delay_);
    FIBER_ASSERT(config_service_);
    FIBER_ASSERT(naming_service_);
    route_store_.set_tls_client_identity_resolver(tls_certificate_store_.client_identity_resolver());
    FIBER_ASSERT((cat_lifecycle_.start == nullptr) == (cat_lifecycle_.shutdown == nullptr));
    FIBER_ASSERT((nacos_lifecycle_.start == nullptr) == (nacos_lifecycle_.shutdown == nullptr));
    if (!cat_lifecycle_ && cat_client_) {
        cat_lifecycle_ = AccessControlResourceLifecycle{
                .context = cat_client_.get(),
                .start = &start_cat_client,
                .shutdown = &shutdown_cat_client,
        };
    }
    if (!nacos_lifecycle_ && nacos_client_) {
        nacos_lifecycle_ = AccessControlResourceLifecycle{
                .context = nacos_client_.get(),
                .start = &start_nacos_client,
                .shutdown = &shutdown_nacos_client,
        };
    }
    FIBER_ASSERT(coordinator_loop_ != nacos_loop_);
    FIBER_ASSERT(coordinator_loop_ != cat_loop_);
    FIBER_ASSERT(nacos_loop_ != cat_loop_);
    for (std::size_t i = 0; i < http_workers.size(); ++i) {
        FIBER_ASSERT(&http_workers.at(i) != nacos_loop_);
        FIBER_ASSERT(&http_workers.at(i) != coordinator_loop_);
        FIBER_ASSERT(&http_workers.at(i) != cat_loop_);
    }
    nacos_start_publisher_ = nacos_start_status_.acquire_publisher();
    FIBER_ASSERT(nacos_start_publisher_.has_value());
    nacos_stopped_publisher_ = nacos_stopped_.acquire_publisher();
    FIBER_ASSERT(nacos_stopped_publisher_.has_value());
    cat_start_publisher_ = cat_start_status_.acquire_publisher();
    FIBER_ASSERT(cat_start_publisher_.has_value());
    cat_stopped_publisher_ = cat_stopped_.acquire_publisher();
    FIBER_ASSERT(cat_stopped_publisher_.has_value());
    instance_registration_publisher_ = instance_registration_status_.acquire_publisher();
    FIBER_ASSERT(instance_registration_publisher_.has_value());
    registration_stop_publisher_ = registration_stop_.acquire_publisher();
    FIBER_ASSERT(registration_stop_publisher_);
    instance_deregistered_publisher_ = instance_deregistered_.acquire_publisher();
    FIBER_ASSERT(instance_deregistered_publisher_.has_value());
}

AccessControlPlaneSupervisor::~AccessControlPlaneSupervisor() noexcept {
    FIBER_ASSERT(state_ == State::Created || state_ == State::Stopped);
    FIBER_ASSERT(nacos_start_tasks_.empty());
    FIBER_ASSERT(cat_start_tasks_.empty());
    FIBER_ASSERT(instance_registration_tasks_.empty());
}

AccessControlPlaneLifecycle AccessControlPlaneSupervisor::lifecycle() noexcept {
    return AccessControlPlaneLifecycle{
            .context = this,
            .start = &start_lifecycle,
            .register_instance = &register_instance_lifecycle,
            .register_background = &register_background_lifecycle,
            .deregister_instance = &deregister_instance_lifecycle,
            .shutdown = &shutdown_lifecycle,
    };
}

async::Task<std::expected<AccessControlPlaneReady, AccessServerRuntimeError>>
AccessControlPlaneSupervisor::start_lifecycle(void *context) noexcept {
    return static_cast<AccessControlPlaneSupervisor *>(context)->start();
}

async::Task<void> AccessControlPlaneSupervisor::shutdown_lifecycle(void *context) noexcept {
    return static_cast<AccessControlPlaneSupervisor *>(context)->shutdown();
}

async::Task<std::expected<void, AccessServerRuntimeError>>
AccessControlPlaneSupervisor::register_instance_lifecycle(void *context, AccessBoundEndpoint endpoint) noexcept {
    return static_cast<AccessControlPlaneSupervisor *>(context)->register_instance(std::move(endpoint));
}

async::Task<void> AccessControlPlaneSupervisor::deregister_instance_lifecycle(void *context) noexcept {
    return static_cast<AccessControlPlaneSupervisor *>(context)->deregister_instance();
}

async::DetachedTask AccessControlPlaneSupervisor::register_instance_on_owner(AccessBoundEndpoint endpoint) noexcept {
    FIBER_ASSERT(nacos_loop_->in_loop());
    auto registered = co_await instance_registration_.start(endpoint.address.ip(), endpoint.address.port());
    if (!registered) {
        instance_registration_publisher_->publish(InstanceRegistrationStatus{
                .error = std::move(registered.error()),
        });
    } else {
        instance_registration_publisher_->publish(InstanceRegistrationStatus{.success = true});
    }
    instance_registration_tasks_.done();
}

void AccessControlPlaneSupervisor::register_background_lifecycle(void *context, AccessBoundEndpoint endpoint) noexcept {
    static_cast<AccessControlPlaneSupervisor *>(context)->register_background(endpoint);
}

void AccessControlPlaneSupervisor::register_background(AccessBoundEndpoint endpoint) noexcept {
    FIBER_ASSERT(coordinator_loop_->in_loop());
    FIBER_ASSERT(!instance_registration_started_);
    instance_registration_started_ = true;
    instance_registration_tasks_.add();
    async::spawn(*nacos_loop_, [this, endpoint]() { return background_registration_on_owner(endpoint); });
}

std::string_view AccessControlPlaneSupervisor::registration_state() noexcept {
    auto snapshot = instance_registration_status_.subscribe().current();
    if (!snapshot.value) {
        return "pending";
    }
    return snapshot.value->stopped    ? "stopped"
           : snapshot.value->success  ? "registered"
           : snapshot.value->retrying ? "retrying"
                                      : "failed";
}

async::Task<void> AccessControlPlaneSupervisor::maintain_registration(AccessBoundEndpoint endpoint) noexcept {
    auto delay = registration_retry_initial_delay_;
    for (;;) {
        auto registered = co_await instance_registration_.start(endpoint.address.ip(), endpoint.address.port());
        instance_registration_publisher_->publish(
                InstanceRegistrationStatus{.success = registered.has_value(), .retrying = !registered.has_value()});
        if (registered) {
            delay = registration_retry_initial_delay_;
            auto status = instance_registration_.subscribe_status();
            auto snapshot = status.current();
            for (;;) {
                if (!snapshot.value || snapshot.value->state == nacos::RegistrationState::Failed ||
                    snapshot.value->state == nacos::RegistrationState::Closed) {
                    break;
                }
                instance_registration_publisher_->publish(InstanceRegistrationStatus{
                        .success = snapshot.value->state == nacos::RegistrationState::Registered,
                        .retrying = snapshot.value->state != nacos::RegistrationState::Registered});
                snapshot = co_await status.next(snapshot.version);
            }
            instance_registration_publisher_->publish(InstanceRegistrationStatus{.retrying = true});
        }
        instance_registration_.close();
        LOG(LOG_REGISTRATION, WARN) << "background registration retry";
        co_await async::yield();
        co_await async::sleep(delay);
        delay = std::min(delay * 2, registration_retry_max_delay_);
    }
}

async::DetachedTask
AccessControlPlaneSupervisor::background_registration_on_owner(AccessBoundEndpoint endpoint) noexcept {
    auto stopped = registration_stop_.subscribe();
    auto snapshot = stopped.current();
    if (!snapshot.value || !*snapshot.value) {
        auto result =
                co_await async::when_any([this, endpoint]() { return maintain_registration(endpoint).select(); },
                                         [&stopped, version = snapshot.version]() { return stopped.next(version); });
        if (result.is<0>()) {
            std::move(result).get<0>();
        } else {
            (void) std::move(result).get<1>();
        }
    }
    instance_registration_.close();
    instance_registration_tasks_.done();
}

bool AccessControlPlaneSupervisor::upgrade_ready() noexcept {
    const auto routes = config_watcher_.subscribe_readiness().current();
    const auto gray = gray_watcher_.subscribe_readiness().current();
    const auto temp = temp_cluster_watcher_.subscribe_readiness().current();
    const auto tls = tls_certificate_watcher_.subscribe_readiness().current();
    const auto edge = edge_functions_watcher_.subscribe_readiness().current();
    return routes.value && routes.value->state == AccessConfigReadinessState::Ready && gray.value && *gray.value &&
           (!test_mode_ || (temp.value && *temp.value)) &&
           (!tls_enabled_ || (tls.value && *tls.value == TlsCertificateReadiness::Ready)) &&
           (!edge_functions_enabled_ || (edge.value && edge.value->state == EdgeFunctionsReadinessState::Ready));
}

void AccessControlPlaneSupervisor::trigger_config_reload() noexcept {
    FIBER_ASSERT(coordinator_loop_->in_loop());
    if (state_ == State::Running && config_reload_) {
        config_reload_(config_reload_context_);
    }
}

async::DetachedTask AccessControlPlaneSupervisor::deregister_instance_on_owner() noexcept {
    FIBER_ASSERT(nacos_loop_->in_loop());
    registration_stop_publisher_->publish(true);
    instance_registration_.close();
    co_await instance_registration_tasks_.join();
    instance_registration_publisher_->publish(InstanceRegistrationStatus{.stopped = true});
    instance_deregistered_publisher_->publish(true);
}

async::DetachedTask AccessControlPlaneSupervisor::start_cat_on_owner() noexcept {
    FIBER_ASSERT(cat_loop_->in_loop());
    FIBER_ASSERT(cat_lifecycle_);
    cat_start_attempted_ = true;
    const auto started = cat_lifecycle_.start(cat_lifecycle_.context);
    if (!started) {
        cat_start_publisher_->publish(CatStartStatus{
                .error = make_access_server_runtime_io_error(AccessServerRuntimeErrorCode::StartCatClient,
                                                             started.error()),
        });
    } else {
        cat_start_publisher_->publish(CatStartStatus{.success = true});
    }
    cat_start_tasks_.done();
    co_return;
}

async::DetachedTask AccessControlPlaneSupervisor::start_nacos_on_owner() noexcept {
    FIBER_ASSERT(nacos_loop_->in_loop());
    const AccessDiscoveryMetricsObserver metrics = runtime_metrics_.discovery().observer();
    nacos_status_monitor_.start();
    if (nacos_lifecycle_) {
        metrics.set_lifecycle(AccessNacosComponent::Client, AccessNacosLifecycleState::Starting);
        nacos_client_start_attempted_ = true;
        auto client_started = nacos_lifecycle_.start(nacos_lifecycle_.context);
        if (!client_started) {
            metrics.set_lifecycle(AccessNacosComponent::Client, AccessNacosLifecycleState::Failed);
            nacos_start_publisher_->publish(NacosStartStatus{
                    .error = make_access_server_runtime_io_error(AccessServerRuntimeErrorCode::StartNacosClient,
                                                                 client_started.error()),
            });
            nacos_start_tasks_.done();
            co_return;
        }
        metrics.set_lifecycle(AccessNacosComponent::Client, AccessNacosLifecycleState::Running);
    }
    metrics.set_lifecycle(AccessNacosComponent::ConfigService, AccessNacosLifecycleState::Starting);
    config_service_start_attempted_ = true;
    auto config_started = config_service_->start();
    if (!config_started) {
        metrics.set_lifecycle(AccessNacosComponent::ConfigService, AccessNacosLifecycleState::Failed);
        nacos_start_publisher_->publish(NacosStartStatus{
                .error = make_access_server_runtime_io_error(AccessServerRuntimeErrorCode::StartConfigService,
                                                             config_started.error()),
        });
        nacos_start_tasks_.done();
        co_return;
    }
    metrics.set_lifecycle(AccessNacosComponent::ConfigService, AccessNacosLifecycleState::Running);
    metrics.set_lifecycle(AccessNacosComponent::NamingService, AccessNacosLifecycleState::Starting);
    naming_service_start_attempted_ = true;
    auto naming_started = naming_service_->start();
    if (!naming_started) {
        metrics.set_lifecycle(AccessNacosComponent::NamingService, AccessNacosLifecycleState::Failed);
        nacos_start_publisher_->publish(NacosStartStatus{
                .error = make_access_server_runtime_io_error(AccessServerRuntimeErrorCode::StartNamingService,
                                                             naming_started.error()),
        });
        nacos_start_tasks_.done();
        co_return;
    }
    metrics.set_lifecycle(AccessNacosComponent::NamingService, AccessNacosLifecycleState::Running);
    auto gray_started = gray_watcher_.start();
    if (!gray_started) {
        nacos_start_publisher_->publish(NacosStartStatus{
                .error = make_access_server_runtime_io_error(AccessServerRuntimeErrorCode::StartGrayWatcher,
                                                             gray_started.error().io_error,
                                                             std::move(gray_started.error().message)),
        });
        nacos_start_tasks_.done();
        co_return;
    }
    gray_watcher_started_ = true;
    if (test_mode_) {
        auto temp_cluster_started = temp_cluster_watcher_.start();
        if (!temp_cluster_started) {
            nacos_start_publisher_->publish(NacosStartStatus{
                    .error = make_access_server_runtime_io_error(AccessServerRuntimeErrorCode::StartTempClusterWatcher,
                                                                 temp_cluster_started.error().io_error,
                                                                 std::move(temp_cluster_started.error().message)),
            });
            nacos_start_tasks_.done();
            co_return;
        }
        temp_cluster_watcher_started_ = true;
    }
    auto tls_started = tls_certificate_watcher_.start();
    if (!tls_started) {
        nacos_start_publisher_->publish(NacosStartStatus{
                .error = make_access_server_runtime_io_error(AccessServerRuntimeErrorCode::StartTlsCertificateWatcher,
                                                             tls_started.error().io_error,
                                                             std::move(tls_started.error().message)),
        });
        nacos_start_tasks_.done();
        co_return;
    }
    tls_certificate_watcher_started_ = true;
    // Explicitly disabled edge functions never subscribe: no index, no
    // scripts, no mount, and the activation evidence stays absent (the
    // console-side view is unknown, not success). Mirrors the temp-cluster
    // test-mode gate.
    if (edge_functions_enabled_) {
        auto edge_functions_started = edge_functions_watcher_.start();
        if (!edge_functions_started) {
            nacos_start_publisher_->publish(NacosStartStatus{
                    .error = make_access_server_runtime_io_error(
                            AccessServerRuntimeErrorCode::StartEdgeFunctionsWatcher,
                            edge_functions_started.error().io_error, std::move(edge_functions_started.error().message)),
            });
            nacos_start_tasks_.done();
            co_return;
        }
        edge_functions_watcher_started_ = true;
    }
    auto watcher_started = config_watcher_.start();
    if (!watcher_started) {
        nacos_start_publisher_->publish(NacosStartStatus{
                .error = make_access_server_runtime_io_error(AccessServerRuntimeErrorCode::StartAccessWatcher,
                                                             watcher_started.error().io_error,
                                                             std::move(watcher_started.error().message)),
        });
        nacos_start_tasks_.done();
        co_return;
    }
    config_watcher_started_ = true;
    nacos_start_publisher_->publish(NacosStartStatus{.success = true});
    nacos_start_tasks_.done();
}

async::DetachedTask AccessControlPlaneSupervisor::shutdown_nacos_on_owner() noexcept {
    FIBER_ASSERT(nacos_loop_->in_loop());
    const AccessDiscoveryMetricsObserver metrics = runtime_metrics_.discovery().observer();
    co_await nacos_start_tasks_.join();
    registration_stop_publisher_->publish(true);
    instance_registration_.close();
    co_await instance_registration_tasks_.join();
    if (config_watcher_started_) {
        co_await config_watcher_.shutdown();
        config_watcher_started_ = false;
    }
    if (tls_certificate_watcher_started_) {
        co_await tls_certificate_watcher_.shutdown();
        tls_certificate_watcher_started_ = false;
    }
    if (edge_functions_watcher_started_) {
        co_await edge_functions_watcher_.shutdown();
        edge_functions_watcher_started_ = false;
    }
    if (temp_cluster_watcher_started_) {
        co_await temp_cluster_watcher_.shutdown();
        temp_cluster_watcher_started_ = false;
    }
    if (gray_watcher_started_) {
        co_await gray_watcher_.shutdown();
        gray_watcher_started_ = false;
    }
    route_store_.clear();
    co_await tls_certificate_store_.shutdown();
    co_await service_discovery_.shutdown();
    if (naming_service_start_attempted_) {
        metrics.set_lifecycle(AccessNacosComponent::NamingService, AccessNacosLifecycleState::Stopping);
        co_await naming_service_->shutdown();
        metrics.set_lifecycle(AccessNacosComponent::NamingService, AccessNacosLifecycleState::Stopped);
        naming_service_start_attempted_ = false;
    }
    if (config_service_start_attempted_) {
        metrics.set_lifecycle(AccessNacosComponent::ConfigService, AccessNacosLifecycleState::Stopping);
        co_await config_service_->shutdown();
        metrics.set_lifecycle(AccessNacosComponent::ConfigService, AccessNacosLifecycleState::Stopped);
        config_service_start_attempted_ = false;
    }
    co_await nacos_status_monitor_.shutdown();
    if (nacos_client_start_attempted_) {
        metrics.set_lifecycle(AccessNacosComponent::Client, AccessNacosLifecycleState::Stopping);
        co_await nacos_lifecycle_.shutdown(nacos_lifecycle_.context);
        metrics.set_lifecycle(AccessNacosComponent::Client, AccessNacosLifecycleState::Stopped);
        nacos_client_start_attempted_ = false;
    }
    nacos_stopped_publisher_->publish(true);
}

async::Task<std::expected<void, AccessServerRuntimeError>>
AccessControlPlaneSupervisor::register_instance(AccessBoundEndpoint endpoint) noexcept {
    FIBER_ASSERT(coordinator_loop_->in_loop());
    FIBER_ASSERT(state_ == State::Running);
    FIBER_ASSERT(!instance_registration_started_);
    instance_registration_started_ = true;
    auto status = instance_registration_status_.subscribe();
    auto snapshot = status.current();
    instance_registration_tasks_.add();
    async::spawn(*nacos_loop_, [this, endpoint = std::move(endpoint)]() mutable {
        return register_instance_on_owner(std::move(endpoint));
    });
    while (!snapshot.value) {
        snapshot = co_await status.next(snapshot.version);
    }
    if (!snapshot.value->success) {
        co_return std::unexpected(snapshot.value->error);
    }
    co_return std::expected<void, AccessServerRuntimeError>{};
}

async::Task<void> AccessControlPlaneSupervisor::deregister_instance() noexcept {
    FIBER_ASSERT(coordinator_loop_->in_loop());
    if (!instance_registration_started_) {
        co_return;
    }
    auto deregistered = instance_deregistered_.subscribe();
    auto snapshot = deregistered.current();
    if (!instance_deregistration_spawned_) {
        instance_deregistration_spawned_ = true;
        async::spawn(*nacos_loop_, [this]() { return deregister_instance_on_owner(); });
    }
    while (!snapshot.value || !*snapshot.value) {
        snapshot = co_await deregistered.next(snapshot.version);
    }
    instance_registration_started_ = false;
}

async::DetachedTask AccessControlPlaneSupervisor::shutdown_cat_on_owner() noexcept {
    FIBER_ASSERT(cat_loop_->in_loop());
    co_await cat_start_tasks_.join();
    if (cat_start_attempted_) {
        co_await cat_lifecycle_.shutdown(cat_lifecycle_.context);
        cat_start_attempted_ = false;
    }
    cat_stopped_publisher_->publish(true);
}

async::Task<void> AccessControlPlaneSupervisor::stop_nacos() noexcept {
    FIBER_ASSERT(coordinator_loop_->in_loop());
    auto stopped = nacos_stopped_.subscribe();
    auto snapshot = stopped.current();
    if (!nacos_shutdown_spawned_) {
        nacos_shutdown_spawned_ = true;
        async::spawn(*nacos_loop_, [this]() { return shutdown_nacos_on_owner(); });
    }
    while (!snapshot.value || !*snapshot.value) {
        snapshot = co_await stopped.next(snapshot.version);
    }
}

async::Task<void> AccessControlPlaneSupervisor::stop_cat() noexcept {
    FIBER_ASSERT(coordinator_loop_->in_loop());
    if (!cat_lifecycle_) {
        co_return;
    }
    auto stopped = cat_stopped_.subscribe();
    auto snapshot = stopped.current();
    if (!cat_shutdown_spawned_) {
        cat_shutdown_spawned_ = true;
        async::spawn(*cat_loop_, [this]() { return shutdown_cat_on_owner(); });
    }
    while (!snapshot.value || !*snapshot.value) {
        snapshot = co_await stopped.next(snapshot.version);
    }
}

async::Task<std::expected<void, AccessServerRuntimeError>>
AccessControlPlaneSupervisor::wait_for_access_config(std::chrono::steady_clock::time_point deadline) noexcept {
    auto readiness = config_watcher_.subscribe_readiness();
    auto readiness_snapshot = readiness.current();
    const auto readiness_pending = [](const std::shared_ptr<const AccessConfigReadiness> &value) noexcept {
        return !value || value->state == AccessConfigReadinessState::WaitingForProjectList ||
               value->state == AccessConfigReadinessState::SynchronizingProjects;
    };
    const auto maximum_deadline = std::chrono::steady_clock::time_point::max();
    while (readiness_pending(readiness_snapshot.value)) {
        if (deadline == maximum_deadline) {
            readiness_snapshot = co_await readiness.next(readiness_snapshot.version);
            continue;
        }
        const auto current_time = event::EventLoop::current().now();
        const auto remaining =
                deadline > current_time ? deadline - current_time : std::chrono::steady_clock::duration::zero();
        auto next = co_await async::timeout_for(
                [&readiness, version = readiness_snapshot.version]() { return readiness.next(version); }, remaining);
        if (!next) {
            const AccessConfigReadiness *current = readiness_snapshot.value.get();
            std::string message = "initial access configuration synchronization timed out";
            if (current) {
                message.append(" (desired=");
                message.append(std::to_string(current->desired_projects));
                message.append(", subscribed=");
                message.append(std::to_string(current->subscribed_projects));
                message.append(", synchronized=");
                message.append(std::to_string(current->synchronized_projects));
                message.append(", retrying=");
                message.append(std::to_string(current->retrying_projects));
                message.append(", processing=");
                message.append(std::to_string(current->processing_projects));
                message.append(", ready_to_publish=");
                message.append(std::to_string(current->ready_to_publish_projects));
                message.append(", rejected=");
                message.append(std::to_string(current->rejected_projects));
                message.push_back(')');
            }
            co_return std::unexpected(make_access_server_runtime_io_error(
                    AccessServerRuntimeErrorCode::InitialConfigTimeout, common::IoErr::TimedOut, std::move(message)));
        }
        readiness_snapshot = std::move(*next);
    }
    if (!readiness_snapshot.value || readiness_snapshot.value->state != AccessConfigReadinessState::Ready) {
        const common::IoErr io_error =
                readiness_snapshot.value && readiness_snapshot.value->io_error != common::IoErr::None
                        ? readiness_snapshot.value->io_error
                        : common::IoErr::Canceled;
        std::string message = readiness_snapshot.value ? readiness_snapshot.value->message : std::string{};
        if (message.empty()) {
            message = "access configuration synchronization stopped before readiness";
        }
        co_return std::unexpected(make_access_server_runtime_io_error(
                AccessServerRuntimeErrorCode::InitialConfigUnavailable, io_error, std::move(message)));
    }
    co_return std::expected<void, AccessServerRuntimeError>{};
}

async::Task<std::expected<AccessControlPlaneReady, AccessServerRuntimeError>>
AccessControlPlaneSupervisor::wait_for_tls_certificate(std::chrono::steady_clock::time_point deadline) noexcept {
    AccessControlPlaneReady ready;
    if (!tls_enabled_) {
        co_return ready;
    }

    auto tls_readiness = tls_certificate_watcher_.subscribe_readiness();
    auto tls_snapshot = tls_readiness.current();
    const auto maximum_deadline = std::chrono::steady_clock::time_point::max();
    if ((!tls_snapshot.value || *tls_snapshot.value == TlsCertificateReadiness::Awaiting) &&
        deadline != maximum_deadline) {
        const auto now = event::EventLoop::current().now();
        const auto remaining = deadline > now ? deadline - now : std::chrono::steady_clock::duration::zero();
        auto next = co_await async::timeout_for(
                [&tls_readiness, version = tls_snapshot.version]() { return tls_readiness.next(version); }, remaining);
        if (!next) {
            co_return std::unexpected(make_access_server_runtime_io_error(
                    AccessServerRuntimeErrorCode::InitialTlsCertificateTimeout, common::IoErr::TimedOut,
                    "initial TLS certificate synchronization timed out"));
        }
        tls_snapshot = std::move(*next);
    } else if (!tls_snapshot.value || *tls_snapshot.value == TlsCertificateReadiness::Awaiting) {
        while (!tls_snapshot.value || *tls_snapshot.value == TlsCertificateReadiness::Awaiting) {
            tls_snapshot = co_await tls_readiness.next(tls_snapshot.version);
        }
    }
    if (!tls_snapshot.value || *tls_snapshot.value == TlsCertificateReadiness::Failed) {
        co_return std::unexpected(make_access_server_runtime_io_error(
                AccessServerRuntimeErrorCode::InitialTlsCertificateUnavailable, common::IoErr::Canceled,
                "TLS certificate subscription closed before synchronization"));
    }
    FIBER_ASSERT(*tls_snapshot.value == TlsCertificateReadiness::Ready);
    ready.tls_bootstrap = tls_certificate_store_.bootstrap_identity();
    FIBER_ASSERT(ready.tls_bootstrap);
    net::TlsServerParam tls_param = tls_certificate_store_.tls_server_param();
    ready.tls_configure_callback = tls_param.configure_callback;
    ready.tls_configure_context = tls_param.configure_ctx;
    co_return ready;
}

async::Task<std::expected<void, AccessServerRuntimeError>>
AccessControlPlaneSupervisor::wait_for_edge_functions(std::chrono::steady_clock::time_point deadline) noexcept {
    if (!edge_functions_enabled_) {
        co_return std::expected<void, AccessServerRuntimeError>{};
    }

    auto edge_readiness = edge_functions_watcher_.subscribe_readiness();
    auto edge_snapshot = edge_readiness.current();
    const auto maximum_deadline = std::chrono::steady_clock::time_point::max();
    while (!edge_snapshot.value || edge_snapshot.value->state == EdgeFunctionsReadinessState::Awaiting) {
        if (deadline == maximum_deadline) {
            edge_snapshot = co_await edge_readiness.next(edge_snapshot.version);
            continue;
        }
        const auto now = event::EventLoop::current().now();
        const auto remaining = deadline > now ? deadline - now : std::chrono::steady_clock::duration::zero();
        auto next = co_await async::timeout_for(
                [&edge_readiness, version = edge_snapshot.version]() { return edge_readiness.next(version); },
                remaining);
        if (!next) {
            co_return std::unexpected(make_access_server_runtime_io_error(
                    AccessServerRuntimeErrorCode::InitialEdgeFunctionsTimeout, common::IoErr::TimedOut,
                    "initial edge-function synchronization timed out"));
        }
        edge_snapshot = std::move(*next);
    }
    if (edge_snapshot.value->state != EdgeFunctionsReadinessState::Ready) {
        std::string message = "initial edge-function synchronization failed";
        if (!edge_snapshot.value->stage.empty() || !edge_snapshot.value->code.empty() ||
            !edge_snapshot.value->detail.empty()) {
            message.append(" (");
            if (!edge_snapshot.value->stage.empty()) {
                message.append(edge_snapshot.value->stage);
            }
            if (!edge_snapshot.value->code.empty()) {
                if (!edge_snapshot.value->stage.empty()) {
                    message.push_back('/');
                }
                message.append(edge_snapshot.value->code);
            }
            if (!edge_snapshot.value->detail.empty()) {
                if (!edge_snapshot.value->stage.empty() || !edge_snapshot.value->code.empty()) {
                    message.append(": ");
                }
                message.append(edge_snapshot.value->detail);
            }
            message.push_back(')');
        }
        const common::IoErr io_error =
                edge_snapshot.value->stage == "subscription" ? common::IoErr::Canceled : common::IoErr::Invalid;
        co_return std::unexpected(make_access_server_runtime_io_error(
                AccessServerRuntimeErrorCode::InitialEdgeFunctionsUnavailable, io_error, std::move(message)));
    }
    co_return std::expected<void, AccessServerRuntimeError>{};
}

async::Task<std::expected<AccessControlPlaneReady, AccessServerRuntimeError>>
AccessControlPlaneSupervisor::start() noexcept {
    FIBER_ASSERT(coordinator_loop_->in_loop());
    FIBER_ASSERT(state_ == State::Created);
    state_ = State::Starting;

    if (cat_lifecycle_) {
        auto cat_status = cat_start_status_.subscribe();
        auto cat_snapshot = cat_status.current();
        cat_start_tasks_.add();
        async::spawn(*cat_loop_, [this]() { return start_cat_on_owner(); });
        while (!cat_snapshot.value) {
            cat_snapshot = co_await cat_status.next(cat_snapshot.version);
        }
        if (!cat_snapshot.value->success) {
            co_return std::unexpected(cat_snapshot.value->error);
        }
    }

    auto nacos_status = nacos_start_status_.subscribe();
    auto nacos_snapshot = nacos_status.current();
    nacos_start_tasks_.add();
    async::spawn(*nacos_loop_, [this]() { return start_nacos_on_owner(); });
    while (!nacos_snapshot.value) {
        nacos_snapshot = co_await nacos_status.next(nacos_snapshot.version);
    }
    if (!nacos_snapshot.value->success) {
        co_return std::unexpected(nacos_snapshot.value->error);
    }

    const auto now = event::EventLoop::current().now();
    const auto maximum_deadline = std::chrono::steady_clock::time_point::max();
    const auto timeout = std::chrono::duration_cast<std::chrono::steady_clock::duration>(initial_config_timeout_);
    const auto initial_config_deadline = timeout <= std::chrono::steady_clock::duration::zero() ? maximum_deadline
                                         : timeout >= maximum_deadline - now                    ? maximum_deadline
                                                                                                : now + timeout;

    auto tls_ready = co_await wait_for_tls_certificate(initial_config_deadline);
    if (!tls_ready) {
        co_return std::unexpected(std::move(tls_ready.error()));
    }
    auto config_ready = co_await wait_for_access_config(initial_config_deadline);
    if (!config_ready) {
        co_return std::unexpected(std::move(config_ready.error()));
    }
    auto edge_functions_ready = co_await wait_for_edge_functions(initial_config_deadline);
    if (!edge_functions_ready) {
        co_return std::unexpected(std::move(edge_functions_ready.error()));
    }
    state_ = State::Running;
    co_return std::move(*tls_ready);
}

async::Task<void> AccessControlPlaneSupervisor::shutdown() noexcept {
    FIBER_ASSERT(coordinator_loop_->in_loop());
    if (state_ == State::Stopped) {
        co_return;
    }
    state_ = State::Stopping;
    co_await stop_nacos();
    co_await stop_cat();
    state_ = State::Stopped;
}

} // namespace fiber::access_server
