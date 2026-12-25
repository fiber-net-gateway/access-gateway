#ifndef FIBER_ACCESS_SERVER_ACCESS_SERVER_CONFIG_H
#define FIBER_ACCESS_SERVER_ACCESS_SERVER_CONFIG_H

#include "../execution/ClientMetadata.h"
#include "../execution/UpstreamTlsClientPolicy.h"
#include "AccessActivationEndpoint.h"
#include "AccessConfigWatcher.h"
#include "AccessDnsService.h"
#include "AccessHttpListenerOptions.h"
#include "AccessInstanceRegistration.h"
#include "AccessRuntimeCoordinator.h"
#include "AccessServiceDiscovery.h"
#include "EdgeFunctionsWatcher.h"
#include "GrayConfigWatcher.h"
#include "TempClusterConfigWatcher.h"
#include "TlsCertificateWatcher.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include <fiber/cat/CatClientConfig.h>
#include <fiber/http/HttpExchange.h>
#include <fiber/nacos/NacosClientConfig.h>
#include <fiber/net/SocketAddress.h>

namespace fiber::access_server {

enum class AccessDnsMode : std::uint8_t {
    System,
    Override,
};

enum class AccessConfigProvider : std::uint8_t {
    Nacos,
    File,
};

enum class AccessServerConfigErrorCode : std::uint8_t {
    OpenFailed,
    ReadFailed,
    InvalidSyntax,
    DuplicateKey,
    UnknownKey,
    MissingRequiredKey,
    InvalidValue,
    InvalidNacosConfig,
};

struct AccessServerConfigError {
    AccessServerConfigErrorCode code = AccessServerConfigErrorCode::InvalidSyntax;
    std::size_t line = 0;
    std::string key;
    std::string detail;
};

class AccessServerConfig {
public:
    [[nodiscard]] static std::expected<AccessServerConfig, AccessServerConfigError>
    load_from_file(std::string_view path);
    [[nodiscard]] static std::expected<AccessServerConfig, AccessServerConfigError>
    load_from_string(std::string_view input);

    [[nodiscard]] const net::SocketAddress &tls_listen_address() const noexcept { return tls_listen_address_; }
    [[nodiscard]] const AccessHttpListenerOptions &tls_http_server_options() const noexcept {
        return tls_http_server_options_;
    }
    [[nodiscard]] bool plain_listen_enabled() const noexcept { return plain_listen_enabled_; }
    [[nodiscard]] const net::SocketAddress &plain_listen_address() const noexcept { return plain_listen_address_; }
    [[nodiscard]] const AccessHttpListenerOptions &plain_http_server_options() const noexcept {
        return plain_http_server_options_;
    }
    [[nodiscard]] const net::SocketAddress &metrics_listen_address() const noexcept { return metrics_listen_address_; }
    [[nodiscard]] const AccessActivationEndpointOptions &activation_endpoint_options() const noexcept {
        return activation_endpoint_options_;
    }
    [[nodiscard]] std::chrono::milliseconds initial_config_timeout() const noexcept { return initial_config_timeout_; }
    [[nodiscard]] std::size_t default_max_request_body_size() const noexcept { return default_max_request_body_size_; }
    // Java unified-access's fiber.http.client.maxBodySize (600 MiB in the
    // deployed Startup); caps proxied upstream response bodies when the route
    // does not configure max_proxy_body_size. Zero disables the cap.
    [[nodiscard]] std::size_t default_max_response_body_size() const noexcept {
        return default_max_response_body_size_;
    }
    [[nodiscard]] bool test_mode() const noexcept { return test_mode_; }
    // Explicit edge-function kill switch: false = the index and script
    // subscriptions never start, no function can mount, and the activation
    // evidence stays absent (unknown on the console side). The data-ID
    // settings below are only valid when this is true.
    [[nodiscard]] bool edge_functions_enabled() const noexcept { return edge_functions_enabled_; }
    // Strict edge-function posture (design §6): true = a mounted function that
    // errors before writing a response rejects the request (503) instead of
    // failing open into routing. Default false — a broken filter must not
    // take the gateway down.
    [[nodiscard]] bool edge_function_fail_close() const noexcept { return edge_function_fail_close_; }
    // Maximum request-body prefix bytes lazily buffered when an edge function
    // evaluates $req.body (default 10 KiB; 0 disables body prefetching).
    [[nodiscard]] std::size_t edge_function_body_prefix_bytes() const noexcept {
        return edge_function_body_prefix_bytes_;
    }
    [[nodiscard]] const ClientMetadataResolverOptions &client_metadata_options() const noexcept {
        return client_metadata_options_;
    }
    [[nodiscard]] std::string_view network_entry() const noexcept { return network_entry_; }
    // Directory of the Java-compatible access log (access.log and rotated
    // access.log.<utc-stamp>.<sequence> archives); empty disables file logging.
    [[nodiscard]] std::string_view access_log_directory() const noexcept { return access_log_directory_; }
    // Whether ACCESS_SERVER_JSON_ACCESS_LOG_ENABLED asked for the JSON access log
    // (access-json.log beside access.log, one line per request). Default false.
    [[nodiscard]] bool json_access_log_enabled() const noexcept { return json_access_log_enabled_; }
    [[nodiscard]] const UpstreamTlsClientPolicy &upstream_tls_client_policy() const noexcept {
        return upstream_tls_client_policy_;
    }
    [[nodiscard]] std::chrono::milliseconds upstream_connect_timeout() const noexcept {
        return upstream_connect_timeout_;
    }
    [[nodiscard]] const ProxyHappyEyeballsPolicy &happy_eyeballs_policy() const noexcept {
        return happy_eyeballs_policy_;
    }
    [[nodiscard]] AccessDnsMode dns_mode() const noexcept { return dns_mode_; }
    [[nodiscard]] std::string_view dns_resolver_config_path() const noexcept { return dns_resolver_config_path_; }
    [[nodiscard]] std::expected<AccessDnsServiceOptions, AccessServerConfigError> resolve_dns_options() const;
    [[nodiscard]] const std::optional<cat::CatClientConfig> &cat_config() const noexcept { return cat_config_; }
    [[nodiscard]] AccessConfigProvider config_provider() const noexcept { return config_provider_; }
    [[nodiscard]] std::string_view config_dir() const noexcept { return config_dir_; }
    [[nodiscard]] std::chrono::milliseconds config_poll_interval() const noexcept { return config_poll_interval_; }
    [[nodiscard]] bool has_nacos_config() const noexcept { return nacos_config_.has_value(); }
    [[nodiscard]] const nacos::NacosClientConfig &nacos_config() const noexcept { return *nacos_config_; }
    [[nodiscard]] const AccessConfigWatcherOptions &watcher_options() const noexcept { return watcher_options_; }
    [[nodiscard]] const EdgeFunctionsWatcherOptions &edge_functions_watcher_options() const noexcept {
        return edge_functions_watcher_options_;
    }
    [[nodiscard]] const GrayConfigWatcherOptions &gray_watcher_options() const noexcept {
        return gray_watcher_options_;
    }
    [[nodiscard]] const TempClusterConfigWatcherOptions &temp_cluster_watcher_options() const noexcept {
        return temp_cluster_watcher_options_;
    }
    [[nodiscard]] const TlsCertificateWatcherOptions &tls_certificate_watcher_options() const noexcept {
        return tls_certificate_watcher_options_;
    }
    [[nodiscard]] const AccessServiceDiscoveryOptions &service_discovery_options() const noexcept {
        return service_discovery_options_;
    }
    [[nodiscard]] bool upstream_circuit_breaker_enabled() const noexcept {
        return service_discovery_options_.swrr_options.max_fails != 0;
    }
    [[nodiscard]] const AccessInstanceRegistrationOptions &instance_registration_options() const noexcept {
        return instance_registration_options_;
    }
    [[nodiscard]] AccessRegistrationListener registration_listener() const noexcept { return registration_listener_; }

private:
    AccessServerConfig(net::SocketAddress tls_listen_address, AccessHttpListenerOptions tls_http_server_options,
                       bool plain_listen_enabled, net::SocketAddress plain_listen_address,
                       AccessHttpListenerOptions plain_http_server_options, net::SocketAddress metrics_listen_address,
                       AccessActivationEndpointOptions activation_endpoint_options,
                       std::chrono::milliseconds initial_config_timeout, std::size_t default_max_request_body_size,
                       std::size_t default_max_response_body_size, bool test_mode, bool edge_function_fail_close,
                       std::size_t edge_function_body_prefix_bytes,
                       ClientMetadataResolverOptions client_metadata_options, std::string network_entry,
                       std::string access_log_directory, bool json_access_log_enabled,
                       UpstreamTlsClientPolicy upstream_tls_client_policy,
                       std::chrono::milliseconds upstream_connect_timeout,
                       ProxyHappyEyeballsPolicy happy_eyeballs_policy, AccessDnsMode dns_mode,
                       std::string dns_resolver_config_path, dns::DnsNameserverList dns_override_nameservers,
                       std::optional<cat::CatClientConfig> cat_config, AccessConfigProvider config_provider,
                       std::string config_dir, std::chrono::milliseconds config_poll_interval,
                       std::optional<nacos::NacosClientConfig> nacos_config, AccessConfigWatcherOptions watcher_options,
                       GrayConfigWatcherOptions gray_watcher_options,
                       TempClusterConfigWatcherOptions temp_cluster_watcher_options, bool edge_functions_enabled,
                       EdgeFunctionsWatcherOptions edge_functions_watcher_options,
                       TlsCertificateWatcherOptions tls_certificate_watcher_options,
                       AccessServiceDiscoveryOptions service_discovery_options,
                       AccessInstanceRegistrationOptions instance_registration_options,
                       AccessRegistrationListener registration_listener) noexcept;

    net::SocketAddress tls_listen_address_;
    AccessHttpListenerOptions tls_http_server_options_;
    bool plain_listen_enabled_ = false;
    net::SocketAddress plain_listen_address_;
    AccessHttpListenerOptions plain_http_server_options_;
    net::SocketAddress metrics_listen_address_;
    AccessActivationEndpointOptions activation_endpoint_options_;
    std::chrono::milliseconds initial_config_timeout_{60000};
    std::size_t default_max_request_body_size_ = 400U << 20U;
    std::size_t default_max_response_body_size_ = 600U << 20U;
    bool test_mode_ = false;
    bool edge_function_fail_close_ = false;
    std::size_t edge_function_body_prefix_bytes_ = kDefaultEdgeFunctionBodyPrefixBytes;
    ClientMetadataResolverOptions client_metadata_options_;
    std::string network_entry_;
    std::string access_log_directory_;
    bool json_access_log_enabled_ = false;
    UpstreamTlsClientPolicy upstream_tls_client_policy_;
    std::chrono::milliseconds upstream_connect_timeout_{3000};
    ProxyHappyEyeballsPolicy happy_eyeballs_policy_;
    AccessDnsMode dns_mode_ = AccessDnsMode::System;
    std::string dns_resolver_config_path_ = "/etc/resolv.conf";
    dns::DnsNameserverList dns_override_nameservers_;
    std::optional<cat::CatClientConfig> cat_config_;
    AccessConfigProvider config_provider_ = AccessConfigProvider::Nacos;
    std::string config_dir_;
    std::chrono::milliseconds config_poll_interval_{2000};
    std::optional<nacos::NacosClientConfig> nacos_config_;
    AccessConfigWatcherOptions watcher_options_;
    GrayConfigWatcherOptions gray_watcher_options_;
    TempClusterConfigWatcherOptions temp_cluster_watcher_options_;
    bool edge_functions_enabled_ = true;
    EdgeFunctionsWatcherOptions edge_functions_watcher_options_;
    TlsCertificateWatcherOptions tls_certificate_watcher_options_;
    AccessServiceDiscoveryOptions service_discovery_options_;
    AccessInstanceRegistrationOptions instance_registration_options_;
    AccessRegistrationListener registration_listener_ = AccessRegistrationListener::Plain;
};

} // namespace fiber::access_server

#endif // FIBER_ACCESS_SERVER_ACCESS_SERVER_CONFIG_H
