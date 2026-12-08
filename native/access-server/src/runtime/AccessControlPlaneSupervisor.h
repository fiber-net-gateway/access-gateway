#ifndef FIBER_ACCESS_SERVER_ACCESS_CONTROL_PLANE_SUPERVISOR_H
#define FIBER_ACCESS_SERVER_ACCESS_CONTROL_PLANE_SUPERVISOR_H

#include "../observability/AccessActivationEvidence.h"
#include "../observability/AccessRuntimeMetrics.h"
#include "AccessActivationEndpoint.h"
#include "AccessConfigCompiler.h"
#include "AccessConfigWatcher.h"
#include "AccessInstanceRegistration.h"
#include "AccessRuntimeCoordinator.h"
#include "AccessServiceDiscovery.h"
#include "EdgeFunctionsWatcher.h"
#include "GrayConfigWatcher.h"
#include "GrayMatchStore.h"
#include "NacosStatusMonitor.h"
#include "RouteConfigStore.h"
#include "TempClusterConfigWatcher.h"
#include "TempClusterStore.h"
#include "TlsCertificateStore.h"
#include "TlsCertificateWatcher.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

#include <fiber/async/Task.h>
#include <fiber/async/WaitGroup.h>
#include <fiber/async/Watch.h>
#include <fiber/cat/CatClient.h>
#include <fiber/common/IoError.h>
#include <fiber/common/NonCopyable.h>
#include <fiber/common/NonMovable.h>
#include <fiber/event/EventLoop.h>
#include <fiber/event/EventLoopGroup.h>
#include <fiber/nacos/ConfigService.h>
#include <fiber/nacos/NacosClient.h>
#include <fiber/nacos/NamingService.h>

namespace fiber::access_server {

// Borrowed, cold-path adapter for an owned resource whose concrete Fiber type
// does not expose a virtual lifecycle. Production binds CatClient/NacosClient;
// deterministic tests may bind an equivalent owner-loop lifecycle.
struct AccessControlResourceLifecycle {
    using StartFunction = common::IoResult<void> (*)(void *context) noexcept;
    using ShutdownFunction = async::Task<void> (*)(void *context) noexcept;

    void *context = nullptr;
    StartFunction start = nullptr;
    ShutdownFunction shutdown = nullptr;

    [[nodiscard]] explicit operator bool() const noexcept { return start != nullptr; }
};

struct AccessControlPlaneDependencies {
    using ReloadFunction = void (*)(void *context) noexcept;

    std::unique_ptr<cat::CatClient> cat_client;
    std::unique_ptr<nacos::NacosClient> nacos_client;
    std::unique_ptr<nacos::ConfigService> config_service;
    std::unique_ptr<nacos::NamingService> naming_service;
    AccessControlResourceLifecycle cat_lifecycle;
    AccessControlResourceLifecycle nacos_lifecycle;
    void *config_reload_context = nullptr;
    ReloadFunction config_reload = nullptr;
};

struct AccessControlPlaneOptions {
    std::chrono::milliseconds initial_config_timeout{0};
    std::chrono::milliseconds registration_retry_initial_delay{100};
    std::chrono::milliseconds registration_retry_max_delay{5000};
    AccessActivationEndpointOptions activation_endpoint;
    AccessConfigWatcherOptions config_watcher;
    GrayConfigWatcherOptions gray_watcher;
    EdgeFunctionsWatcherOptions edge_functions_watcher;
    TempClusterConfigWatcherOptions temp_cluster_watcher;
    TlsCertificateWatcherOptions tls_certificate_watcher;
    AccessServiceDiscoveryOptions service_discovery;
    AccessInstanceRegistrationOptions instance_registration;
    AccessProcessMetricsSources process_metrics;
    bool tls_enabled = false;
    bool quic_enabled = false;
    // Test environments subscribe the temp-cluster whitelist and use the Java
    // test decider fallback; production uses the unconditional fallback.
    bool test_mode = false;
    // Explicit edge-function kill switch: false = the watcher never starts,
    // no function can mount, and the activation evidence stays absent.
    bool edge_functions_enabled = true;
};

class AccessControlPlaneSupervisor final : public common::NonCopyable, public common::NonMovable {
public:
    AccessControlPlaneSupervisor(event::EventLoop &coordinator_loop, event::EventLoop &nacos_loop,
                                 event::EventLoop &cat_loop, event::EventLoopGroup &http_workers,
                                 AccessControlPlaneOptions options,
                                 AccessControlPlaneDependencies dependencies) noexcept;
    ~AccessControlPlaneSupervisor() noexcept;

    [[nodiscard]] AccessControlPlaneLifecycle lifecycle() noexcept;
    [[nodiscard]] async::Task<std::expected<AccessControlPlaneReady, AccessServerRuntimeError>> start() noexcept;
    [[nodiscard]] async::Task<std::expected<void, AccessServerRuntimeError>>
    register_instance(AccessBoundEndpoint endpoint) noexcept;
    void register_background(AccessBoundEndpoint endpoint) noexcept;
    [[nodiscard]] std::string_view registration_state() noexcept;
    [[nodiscard]] bool upgrade_ready() noexcept;
    void trigger_config_reload() noexcept;
    [[nodiscard]] async::Task<void> deregister_instance() noexcept;
    [[nodiscard]] async::Task<void> shutdown() noexcept;

    [[nodiscard]] RouteConfigStore &route_store() noexcept { return route_store_; }
    [[nodiscard]] ProxyClusterMatcher gray_matcher() noexcept { return gray_store_.adapter(); }
    // Java decider selection for the request-specified cluster: test mode
    // keeps circuit-open failures and honors the temp-cluster whitelist,
    // production falls back on every selection failure.
    [[nodiscard]] ProxyClusterFallback cluster_fallback() noexcept {
        return test_mode_ ? temp_cluster_store_.adapter() : make_unconditional_cluster_fallback();
    }
    [[nodiscard]] AccessRuntimeMetrics &runtime_metrics() noexcept { return runtime_metrics_; }
    [[nodiscard]] AccessActivationEvidenceStore &activation_evidence() noexcept { return activation_evidence_; }
    [[nodiscard]] cat::CatClient *cat_client() const noexcept { return cat_client_.get(); }

private:
    enum class State : std::uint8_t {
        Created,
        Starting,
        Running,
        Stopping,
        Stopped,
    };

    struct NacosStartStatus {
        bool success = false;
        AccessServerRuntimeError error;
    };

    struct CatStartStatus {
        bool success = false;
        AccessServerRuntimeError error;
    };

    struct InstanceRegistrationStatus {
        bool success = false;
        bool retrying = false;
        bool stopped = false;
        AccessServerRuntimeError error;
    };

    [[nodiscard]] static async::Task<std::expected<AccessControlPlaneReady, AccessServerRuntimeError>>
    start_lifecycle(void *context) noexcept;
    [[nodiscard]] static async::Task<void> shutdown_lifecycle(void *context) noexcept;
    [[nodiscard]] static async::Task<std::expected<void, AccessServerRuntimeError>>
    register_instance_lifecycle(void *context, AccessBoundEndpoint endpoint) noexcept;
    [[nodiscard]] static async::Task<void> deregister_instance_lifecycle(void *context) noexcept;
    static void register_background_lifecycle(void *context, AccessBoundEndpoint endpoint) noexcept;
    [[nodiscard]] async::DetachedTask background_registration_on_owner(AccessBoundEndpoint endpoint) noexcept;
    [[nodiscard]] async::Task<void> maintain_registration(AccessBoundEndpoint endpoint) noexcept;

    [[nodiscard]] async::DetachedTask start_nacos_on_owner() noexcept;
    [[nodiscard]] async::DetachedTask start_cat_on_owner() noexcept;
    [[nodiscard]] async::DetachedTask shutdown_nacos_on_owner() noexcept;
    [[nodiscard]] async::DetachedTask shutdown_cat_on_owner() noexcept;
    [[nodiscard]] async::DetachedTask register_instance_on_owner(AccessBoundEndpoint endpoint) noexcept;
    [[nodiscard]] async::DetachedTask deregister_instance_on_owner() noexcept;
    [[nodiscard]] async::Task<void> stop_nacos() noexcept;
    [[nodiscard]] async::Task<void> stop_cat() noexcept;
    [[nodiscard]] async::Task<std::expected<void, AccessServerRuntimeError>>
    wait_for_access_config(std::chrono::steady_clock::time_point deadline) noexcept;
    [[nodiscard]] async::Task<std::expected<AccessControlPlaneReady, AccessServerRuntimeError>>
    wait_for_tls_certificate(std::chrono::steady_clock::time_point deadline) noexcept;
    [[nodiscard]] async::Task<std::expected<void, AccessServerRuntimeError>>
    wait_for_edge_functions(std::chrono::steady_clock::time_point deadline) noexcept;

    event::EventLoop *coordinator_loop_ = nullptr;
    event::EventLoop *nacos_loop_ = nullptr;
    event::EventLoop *cat_loop_ = nullptr;
    std::chrono::milliseconds initial_config_timeout_{0};
    std::chrono::milliseconds registration_retry_initial_delay_;
    std::chrono::milliseconds registration_retry_max_delay_;
    std::unique_ptr<cat::CatClient> cat_client_;
    std::unique_ptr<nacos::NacosClient> nacos_client_;
    std::unique_ptr<nacos::ConfigService> config_service_;
    std::unique_ptr<nacos::NamingService> naming_service_;
    AccessInstanceRegistration instance_registration_;
    AccessControlResourceLifecycle cat_lifecycle_;
    AccessControlResourceLifecycle nacos_lifecycle_;
    void *config_reload_context_ = nullptr;
    AccessControlPlaneDependencies::ReloadFunction config_reload_ = nullptr;
    AccessConfigCompiler config_compiler_;
    AccessRuntimeMetrics runtime_metrics_;
    NacosStatusMonitor nacos_status_monitor_;
    AccessActivationEvidenceStore activation_evidence_;
    GrayMatchStore gray_store_;
    TempClusterStore temp_cluster_store_;
    AccessServiceDiscovery service_discovery_;
    RouteConfigStore route_store_;
    AccessConfigWatcher config_watcher_;
    GrayConfigWatcher gray_watcher_;
    EdgeFunctionsWatcher edge_functions_watcher_;
    TempClusterConfigWatcher temp_cluster_watcher_;
    TlsCertificateStore tls_certificate_store_;
    TlsCertificateWatcher tls_certificate_watcher_;
    async::WaitGroup nacos_start_tasks_;
    async::WaitGroup cat_start_tasks_;
    async::WaitGroup instance_registration_tasks_;
    async::Watch<NacosStartStatus> nacos_start_status_;
    std::optional<async::Watch<NacosStartStatus>::Publisher> nacos_start_publisher_;
    async::Watch<CatStartStatus> cat_start_status_;
    std::optional<async::Watch<CatStartStatus>::Publisher> cat_start_publisher_;
    async::Watch<InstanceRegistrationStatus> instance_registration_status_;
    std::optional<async::Watch<InstanceRegistrationStatus>::Publisher> instance_registration_publisher_;
    async::Watch<bool> registration_stop_{false};
    std::optional<async::Watch<bool>::Publisher> registration_stop_publisher_;
    async::Watch<bool> instance_deregistered_{false};
    std::optional<async::Watch<bool>::Publisher> instance_deregistered_publisher_;
    async::Watch<bool> nacos_stopped_{false};
    std::optional<async::Watch<bool>::Publisher> nacos_stopped_publisher_;
    async::Watch<bool> cat_stopped_{false};
    std::optional<async::Watch<bool>::Publisher> cat_stopped_publisher_;
    State state_ = State::Created;
    bool tls_enabled_ = false;
    bool test_mode_ = false;
    bool edge_functions_enabled_ = true;
    bool cat_start_attempted_ = false;
    bool nacos_client_start_attempted_ = false;
    bool config_service_start_attempted_ = false;
    bool naming_service_start_attempted_ = false;
    bool gray_watcher_started_ = false;
    bool edge_functions_watcher_started_ = false;
    bool temp_cluster_watcher_started_ = false;
    bool tls_certificate_watcher_started_ = false;
    bool config_watcher_started_ = false;
    bool nacos_shutdown_spawned_ = false;
    bool cat_shutdown_spawned_ = false;
    bool instance_registration_started_ = false;
    bool instance_deregistration_spawned_ = false;
};

} // namespace fiber::access_server

#endif // FIBER_ACCESS_SERVER_ACCESS_CONTROL_PLANE_SUPERVISOR_H
