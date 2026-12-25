#include "../src/runtime/AccessServerConfig.h"
#include "../src/runtime/AccessServerRuntime.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

namespace fiber::access_server {
namespace {

TEST(AccessServerConfigTest, LoadsJavaServerDefaultsAndNacosSettings) {
    auto config = AccessServerConfig::load_from_string(R"(
        # TLS identity and route configuration are both received from Nacos.
        NACOS_SERVER_ADDRESSES=127.0.0.1,127.0.0.2
    )");

    ASSERT_TRUE(config) << config.error().detail;
    EXPECT_EQ(config->tls_listen_address().to_string(), "0.0.0.0:8443");
    EXPECT_EQ(config->metrics_listen_address().to_string(), "0.0.0.0:8001");
    EXPECT_TRUE(config->plain_listen_enabled());
    EXPECT_EQ(config->plain_listen_address().to_string(), "0.0.0.0:8000");
    EXPECT_FALSE(config->plain_http_server_options().tls.enabled());
    EXPECT_FALSE(config->plain_http_server_options().http3_enabled);
    EXPECT_FALSE(config->activation_endpoint_options().enabled);
    EXPECT_TRUE(config->activation_endpoint_options().instance_id.empty());
    EXPECT_TRUE(config->activation_endpoint_options().bearer_token.empty());
    EXPECT_EQ(config->initial_config_timeout(), std::chrono::seconds(60));
    EXPECT_EQ(config->default_max_request_body_size(), 400U << 20U);
    EXPECT_EQ(config->default_max_response_body_size(), 600U << 20U);
    EXPECT_FALSE(config->test_mode());
    EXPECT_EQ(config->client_metadata_options().mode, ClientMetadataMode::Direct);
    EXPECT_TRUE(config->client_metadata_options().trusted_proxy_cidrs.empty());
    // Listener security is derived per request from the serving listener; the
    // resolver carries no global connection_secure flag anymore.
    EXPECT_FALSE(config->client_metadata_options().connection_secure);
    EXPECT_EQ(config->access_log_directory(), "/data/logs/ploto-server");
    EXPECT_EQ(config->upstream_tls_client_policy().verification, UpstreamTlsVerificationMode::LegacyInsecure);
    EXPECT_TRUE(config->upstream_tls_client_policy().ca_file.empty());
    EXPECT_EQ(config->upstream_connect_timeout(), std::chrono::seconds(3));
    EXPECT_FALSE(config->upstream_circuit_breaker_enabled());
    EXPECT_EQ(config->service_discovery_options().swrr_options.max_fails, 0U);
    EXPECT_EQ(config->service_discovery_options().swrr_options.fail_timeout, std::chrono::seconds(30));
    EXPECT_TRUE(config->happy_eyeballs_policy().enabled);
    EXPECT_EQ(config->happy_eyeballs_policy().connection_attempt_delay, std::chrono::milliseconds(250));
    EXPECT_EQ(config->happy_eyeballs_policy().max_concurrent_attempts, 2U);
    EXPECT_EQ(config->happy_eyeballs_policy().first_address_family_count, 1U);
    EXPECT_EQ(config->happy_eyeballs_policy().address_policy, net::HappyEyeballsAddressPolicy::V6First);
    EXPECT_EQ(config->dns_mode(), AccessDnsMode::System);
    EXPECT_EQ(config->dns_resolver_config_path(), "/etc/resolv.conf");
    EXPECT_TRUE(config->tls_http_server_options().tls.enabled());
    EXPECT_TRUE(config->tls_http_server_options().http3_enabled);
    ASSERT_EQ(config->nacos_config().server_hosts().size(), 2U);
    EXPECT_TRUE(config->nacos_config().server_hosts()[0].is_ip_literal());
    EXPECT_EQ(config->nacos_config().server_hosts()[0].value(), "127.0.0.1");
    EXPECT_TRUE(config->nacos_config().server_hosts()[1].is_ip_literal());
    EXPECT_EQ(config->nacos_config().server_hosts()[1].value(), "127.0.0.2");
    EXPECT_EQ(config->nacos_config().http_port(), 8848);
    EXPECT_EQ(config->nacos_config().grpc_port(), 9848);
    EXPECT_EQ(config->nacos_config().namespace_id(), "public");
    EXPECT_EQ(config->watcher_options().project_list_data_id, kProjectListDataId);
    EXPECT_EQ(config->watcher_options().project_route_data_id_prefix, kProjectRouteDataIdPrefix);
    EXPECT_EQ(config->watcher_options().project_route_group, kProjectRouteGroup);
    EXPECT_EQ(config->gray_watcher_options().data_id, kGrayConfigDataId);
    EXPECT_EQ(config->temp_cluster_watcher_options().data_id, kTempClusterConfigDataId);
    EXPECT_EQ(config->temp_cluster_watcher_options().group, kDefaultNacosGroup);
    EXPECT_EQ(config->service_discovery_options().group, kDefaultNacosGroup);
    EXPECT_EQ(config->instance_registration_options().service_name, "unified-access-server");
    EXPECT_EQ(config->instance_registration_options().group, kDefaultNacosGroup);
    EXPECT_EQ(config->instance_registration_options().cluster_name, "DEFAULT");
    EXPECT_EQ(config->instance_registration_options().timeout, std::chrono::seconds(10));
    EXPECT_FALSE(config->instance_registration_options().advertise_address);
    EXPECT_EQ(config->registration_listener(), AccessRegistrationListener::Plain);
}

TEST(AccessServerConfigTest, LoadsBoundedNacosInstanceRegistrationSettings) {
    auto config = AccessServerConfig::load_from_string(R"(
        NACOS_SERVER_ADDRESSES=127.0.0.1
        ACCESS_SERVER_NAMING_GROUP=ACCESS-SERVER
        ACCESS_SERVER_ZONE=prod
        ACCESS_SERVER_CLUSTER=blue
        ACCESS_SERVER_SERVICE_NAME=unified-access-server-v2
        ACCESS_SERVER_ADVERTISE_ADDRESS=192.0.2.10
        ACCESS_SERVER_REGISTRATION_LISTENER=tls
        ACCESS_SERVER_REGISTRATION_TIMEOUT_MILLIS=3210
    )");
    ASSERT_TRUE(config) << config.error().detail;
    const AccessInstanceRegistrationOptions &registration = config->instance_registration_options();
    EXPECT_EQ(registration.service_name, "unified-access-server-v2");
    EXPECT_EQ(registration.group, "ACCESS-SERVER");
    EXPECT_EQ(registration.cluster_name, "prod-blue");
    ASSERT_TRUE(registration.advertise_address);
    EXPECT_EQ(registration.advertise_address->to_string(), "192.0.2.10");
    EXPECT_EQ(registration.timeout, std::chrono::milliseconds(3210));
    EXPECT_EQ(config->registration_listener(), AccessRegistrationListener::Tls);
}

TEST(AccessServerConfigTest, DerivesNacosRegistrationClusterFromNetworkEntryAndZone) {
    auto entry_only = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                           "ACCESS_SERVER_NETWORK_ENTRY=internet\n");
    ASSERT_TRUE(entry_only) << entry_only.error().detail;
    EXPECT_EQ(entry_only->instance_registration_options().cluster_name, "internet");

    auto zone_and_entry = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                               "ACCESS_SERVER_ZONE=sh\n"
                                                               "ACCESS_SERVER_NETWORK_ENTRY=vdi\n");
    ASSERT_TRUE(zone_and_entry) << zone_and_entry.error().detail;
    EXPECT_EQ(zone_and_entry->instance_registration_options().cluster_name, "sh-vdi");

    auto empty_cluster_override = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                                       "ACCESS_SERVER_ZONE=sh\n"
                                                                       "ACCESS_SERVER_NETWORK_ENTRY=desktop\n"
                                                                       "ACCESS_SERVER_CLUSTER=\n");
    ASSERT_TRUE(empty_cluster_override) << empty_cluster_override.error().detail;
    EXPECT_EQ(empty_cluster_override->instance_registration_options().cluster_name, "sh-desktop");

    auto explicit_override_with_zone = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                                            "ACCESS_SERVER_ZONE=sh\n"
                                                                            "ACCESS_SERVER_NETWORK_ENTRY=internet\n"
                                                                            "ACCESS_SERVER_CLUSTER=blue\n");
    ASSERT_TRUE(explicit_override_with_zone) << explicit_override_with_zone.error().detail;
    EXPECT_EQ(explicit_override_with_zone->instance_registration_options().cluster_name, "sh-blue");

    auto explicit_override_no_zone = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                                          "ACCESS_SERVER_NETWORK_ENTRY=internet\n"
                                                                          "ACCESS_SERVER_CLUSTER=blue\n");
    ASSERT_TRUE(explicit_override_no_zone) << explicit_override_no_zone.error().detail;
    EXPECT_EQ(explicit_override_no_zone->instance_registration_options().cluster_name, "blue");

    auto zone_without_entry = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                                   "ACCESS_SERVER_ZONE=sh\n");
    ASSERT_TRUE(zone_without_entry) << zone_without_entry.error().detail;
    EXPECT_EQ(zone_without_entry->instance_registration_options().cluster_name, "sh");
}

TEST(AccessServerConfigTest, ValidatesNacosRegistrationZoneAndClusterCharacters) {
    auto bad_zone = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                         "ACCESS_SERVER_ZONE=sh/1\n"
                                                         "ACCESS_SERVER_NETWORK_ENTRY=internet\n");
    ASSERT_FALSE(bad_zone);
    EXPECT_EQ(bad_zone.error().code, AccessServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(bad_zone.error().key, "ACCESS_SERVER_ZONE");

    auto bad_cluster = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                            "ACCESS_SERVER_NETWORK_ENTRY=internet\n"
                                                            "ACCESS_SERVER_CLUSTER=bad/cluster\n");
    ASSERT_FALSE(bad_cluster);
    EXPECT_EQ(bad_cluster.error().code, AccessServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(bad_cluster.error().key, "ACCESS_SERVER_CLUSTER");

    // Dots are valid HTTP header tokens (for X-Entry) but rejected as derived Nacos
    // cluster names unless ACCESS_SERVER_CLUSTER overrides the cluster explicitly.
    auto token_entry_without_override = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                                             "ACCESS_SERVER_NETWORK_ENTRY=edge.v1\n");
    ASSERT_FALSE(token_entry_without_override);
    EXPECT_EQ(token_entry_without_override.error().code, AccessServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(token_entry_without_override.error().key, "ACCESS_SERVER_CLUSTER");

    auto token_entry_with_override = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                                          "ACCESS_SERVER_ZONE=sh\n"
                                                                          "ACCESS_SERVER_NETWORK_ENTRY=edge.v1\n"
                                                                          "ACCESS_SERVER_CLUSTER=edge-v1\n");
    ASSERT_TRUE(token_entry_with_override) << token_entry_with_override.error().detail;
    EXPECT_EQ(token_entry_with_override->network_entry(), "edge.v1");
    EXPECT_EQ(token_entry_with_override->instance_registration_options().cluster_name, "sh-edge-v1");

    std::string oversized_combined = "NACOS_SERVER_ADDRESSES=127.0.0.1\nACCESS_SERVER_ZONE=";
    oversized_combined.append(200, 'z');
    oversized_combined.append("\nACCESS_SERVER_NETWORK_ENTRY=");
    oversized_combined.append(60, 'e');
    oversized_combined.push_back('\n');
    auto too_long = AccessServerConfig::load_from_string(oversized_combined);
    ASSERT_FALSE(too_long);
    EXPECT_EQ(too_long.error().code, AccessServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(too_long.error().key, "ACCESS_SERVER_CLUSTER");
}

TEST(AccessServerConfigTest, LoadsBoundedDnsOverrideWithoutSystemFileIo) {
    auto config = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                       "ACCESS_SERVER_DNS_MODE=override\n"
                                                       "ACCESS_SERVER_DNS_SERVERS=192.0.2.1,2001:db8::53,192.0.2.2\n");
    ASSERT_TRUE(config) << config.error().detail;
    ASSERT_EQ(config->dns_mode(), AccessDnsMode::Override);

    auto options = config->resolve_dns_options();
    ASSERT_TRUE(options) << options.error().detail;
    EXPECT_EQ(options->source, AccessDnsConfigSource::Override);
    ASSERT_EQ(options->client.nameservers.size(), 3U);
    EXPECT_EQ(options->client.nameservers[0].to_string(), "192.0.2.1:53");
    EXPECT_EQ(options->client.nameservers[1].to_string(), "[2001:db8::53]:53");
    EXPECT_EQ(options->client.nameservers[2].to_string(), "192.0.2.2:53");
    EXPECT_EQ(options->client.timeout, std::chrono::seconds(2));
    EXPECT_EQ(options->client.attempts, 2U);
    EXPECT_FALSE(options->client.rotate_nameservers);
}

TEST(AccessServerConfigTest, LoadsSystemDnsOptionsBeforeEventLoopsStart) {
    char path[] = "/tmp/access-server-resolv-XXXXXX";
    const int fd = ::mkstemp(path);
    ASSERT_GE(fd, 0);
    ASSERT_EQ(::close(fd), 0);
    {
        std::ofstream output(path, std::ios::binary);
        ASSERT_TRUE(output);
        output << "search internal.example\n"
                  "nameserver 192.0.2.10\n"
                  "nameserver 2001:db8::10\n"
                  "options timeout:3 attempts:4 rotate ndots:2\n";
    }

    std::string input = "NACOS_SERVER_ADDRESSES=127.0.0.1\nACCESS_SERVER_DNS_RESOLV_CONF=";
    input.append(path);
    input.push_back('\n');
    auto config = AccessServerConfig::load_from_string(input);
    ASSERT_TRUE(config) << config.error().detail;
    auto options = config->resolve_dns_options();
    (void) std::remove(path);

    ASSERT_TRUE(options) << options.error().detail;
    EXPECT_EQ(options->source, AccessDnsConfigSource::System);
    ASSERT_EQ(options->client.nameservers.size(), 2U);
    EXPECT_EQ(options->client.nameservers[0].to_string(), "192.0.2.10:53");
    EXPECT_EQ(options->client.nameservers[1].to_string(), "[2001:db8::10]:53");
    EXPECT_EQ(options->client.timeout, std::chrono::seconds(3));
    EXPECT_EQ(options->client.attempts, 4U);
    EXPECT_TRUE(options->client.rotate_nameservers);
    EXPECT_TRUE(dns::has_unsupported_feature(options->unsupported, dns::ResolverUnsupportedFeature::Search));
    EXPECT_TRUE(dns::has_unsupported_feature(options->unsupported, dns::ResolverUnsupportedFeature::Ndots));
}

TEST(AccessServerConfigTest, RejectsInvalidDnsModeAndCrossModeSettings) {
    const auto expect_invalid = [](std::string_view settings) {
        std::string input = "NACOS_SERVER_ADDRESSES=127.0.0.1\n";
        input.append(settings);
        auto config = AccessServerConfig::load_from_string(input);
        EXPECT_FALSE(config);
        if (!config) {
            EXPECT_EQ(config.error().code, AccessServerConfigErrorCode::InvalidValue);
        }
    };

    expect_invalid("ACCESS_SERVER_DNS_MODE=automatic\n");
    expect_invalid("ACCESS_SERVER_DNS_SERVERS=127.0.0.1\n");
    expect_invalid("ACCESS_SERVER_DNS_MODE=override\n");
    expect_invalid("ACCESS_SERVER_DNS_MODE=override\nACCESS_SERVER_DNS_SERVERS=\n");
    expect_invalid("ACCESS_SERVER_DNS_MODE=override\nACCESS_SERVER_DNS_SERVERS=0.0.0.0\n");
    expect_invalid("ACCESS_SERVER_DNS_MODE=override\nACCESS_SERVER_DNS_SERVERS=224.0.0.1\n");
    expect_invalid("ACCESS_SERVER_DNS_MODE=override\n"
                   "ACCESS_SERVER_DNS_SERVERS=192.0.2.1,192.0.2.2,192.0.2.3,192.0.2.4\n");
    expect_invalid("ACCESS_SERVER_DNS_MODE=override\n"
                   "ACCESS_SERVER_DNS_SERVERS=192.0.2.1\n"
                   "ACCESS_SERVER_DNS_RESOLV_CONF=/tmp/resolv.conf\n");
}

TEST(AccessServerRuntimeTest, RejectsMissingNetworkEntryBeforeEventLoopsStart) {
    auto config = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n");
    ASSERT_TRUE(config) << config.error().detail;
    ASSERT_TRUE(config->network_entry().empty());

    event::EventLoop accept_loop;
    event::EventLoopGroup http_workers(1);
    event::EventLoopGroup nacos_group(1);
    event::EventLoopGroup cat_group(1);
    auto runtime = AccessServerRuntime::create(accept_loop, nacos_group.at(0), cat_group.at(0), http_workers, *config);

    ASSERT_FALSE(runtime);
    EXPECT_EQ(runtime.error().code, AccessServerRuntimeErrorCode::ValidateNetworkEntry);
    EXPECT_EQ(runtime.error().io_error, common::IoErr::Invalid);
    EXPECT_NE(runtime.error().message.find("ACCESS_SERVER_NETWORK_ENTRY"), std::string::npos);
    EXPECT_EQ(access_server_runtime_stage_name(runtime.error().code), "validate network entry");
}

TEST(AccessServerRuntimeTest, RejectsMissingSystemResolverConfigBeforeEventLoopsStart) {
    auto config =
            AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                 "ACCESS_SERVER_NETWORK_ENTRY=vdi\n"
                                                 "ACCESS_SERVER_DNS_RESOLV_CONF=/missing/access-server-resolv.conf\n");
    ASSERT_TRUE(config) << config.error().detail;

    event::EventLoop accept_loop;
    event::EventLoopGroup http_workers(1);
    event::EventLoopGroup nacos_group(1);
    event::EventLoopGroup cat_group(1);
    auto runtime = AccessServerRuntime::create(accept_loop, nacos_group.at(0), cat_group.at(0), http_workers, *config);

    ASSERT_FALSE(runtime);
    EXPECT_EQ(runtime.error().code, AccessServerRuntimeErrorCode::LoadDnsConfiguration);
    EXPECT_EQ(runtime.error().io_error, common::IoErr::Invalid);
    EXPECT_EQ(runtime.error().message.find("/missing"), std::string::npos);
}

TEST(AccessServerConfigTest, LoadsExplicitRuntimeAndCompatibilityKeys) {
    auto config = AccessServerConfig::load_from_string(R"(
        ACCESS_SERVER_TLS_LISTEN_ADDRESS=127.0.0.1
        ACCESS_SERVER_TLS_LISTEN_PORT=18080
        ACCESS_SERVER_TLS_ENABLED=false
        ACCESS_SERVER_HTTP3_ENABLED=false
        ACCESS_SERVER_PLAIN_LISTEN_ADDRESS=127.0.0.3
        ACCESS_SERVER_PLAIN_LISTEN_PORT=18090
        ACCESS_SERVER_METRICS_LISTEN_ADDRESS=127.0.0.2
        ACCESS_SERVER_METRICS_LISTEN_PORT=19090
        ACCESS_SERVER_ACTIVATION_EVIDENCE_ENABLED=true
        ACCESS_SERVER_INSTANCE_ID=access-0
        ACCESS_SERVER_ACTIVATION_TOKEN=0123456789abcdef0123456789abcdef
        ACCESS_SERVER_INITIAL_CONFIG_TIMEOUT_MILLIS=2500
        ACCESS_SERVER_MAX_REQUEST_BODY_SIZE=12345
        ACCESS_SERVER_MAX_RESPONSE_BODY_SIZE=629145600
        ACCESS_SERVER_TEST_MODE=true
        ACCESS_SERVER_EDGE_FUNCTION_FAIL_CLOSE=true
        ACCESS_SERVER_CLIENT_METADATA_MODE=trusted_proxy
        ACCESS_SERVER_TRUSTED_PROXY_CIDRS=10.0.0.0/8,2001:db8::/32
        ACCESS_SERVER_ACCESS_LOG_DIR=/var/log/access
        ACCESS_SERVER_PROJECTS_DATA_ID=custom.projects
        ACCESS_SERVER_ROUTE_DATA_ID_PREFIX=custom.route.
        ACCESS_SERVER_ROUTE_GROUP=CUSTOM-ROUTE
        ACCESS_SERVER_EDGE_FUNCTIONS_DATA_ID=custom.edge-functions
        ACCESS_SERVER_EDGE_FUNCTION_SCRIPT_DATA_ID_PREFIX=custom.edge-function.
        ACCESS_SERVER_GRAY_DATA_ID=custom.gray
        ACCESS_SERVER_TEMP_CLUSTER_DATA_ID=custom.temp
        ACCESS_SERVER_NAMING_GROUP=CUSTOM-GROUP
        ACCESS_SERVER_ZONE=sh
        NACOS_SERVER_ADDRESSES=10.0.0.1
        NACOS_HTTP_PORT=18848
        NACOS_GRPC_PORT=19848
        NACOS_NAMESPACE=ns
        NACOS_TENANT=tenant
        NACOS_USERNAME=user
        NACOS_PASSWORD=pass
        NACOS_CLIENT_VERSION=access-test
    )");

    ASSERT_TRUE(config) << config.error().detail;
    EXPECT_EQ(config->tls_listen_address().to_string(), "127.0.0.1:18080");
    EXPECT_TRUE(config->plain_listen_enabled());
    EXPECT_EQ(config->plain_listen_address().to_string(), "127.0.0.3:18090");
    EXPECT_EQ(config->metrics_listen_address().to_string(), "127.0.0.2:19090");
    EXPECT_TRUE(config->activation_endpoint_options().enabled);
    EXPECT_EQ(config->activation_endpoint_options().instance_id, "access-0");
    EXPECT_EQ(config->activation_endpoint_options().bearer_token, "0123456789abcdef0123456789abcdef");
    EXPECT_EQ(config->initial_config_timeout(), std::chrono::milliseconds(2500));
    EXPECT_EQ(config->default_max_request_body_size(), 12345U);
    EXPECT_EQ(config->default_max_response_body_size(), 629145600U);
    EXPECT_TRUE(config->test_mode());
    EXPECT_TRUE(config->edge_function_fail_close());
    EXPECT_EQ(config->client_metadata_options().mode, ClientMetadataMode::TrustedProxy);
    EXPECT_EQ(config->client_metadata_options().trusted_proxy_cidrs.size(), 2u);
    EXPECT_FALSE(config->client_metadata_options().connection_secure);
    EXPECT_FALSE(config->plain_http_server_options().tls.enabled());
    EXPECT_FALSE(config->plain_http_server_options().http3_enabled);
    EXPECT_EQ(config->access_log_directory(), "/var/log/access");
    EXPECT_FALSE(config->tls_http_server_options().tls.enabled());
    EXPECT_FALSE(config->tls_http_server_options().http3_enabled);
    EXPECT_EQ(config->watcher_options().project_list_data_id, "custom.projects");
    EXPECT_EQ(config->watcher_options().project_route_data_id_prefix, "custom.route.");
    EXPECT_EQ(config->watcher_options().project_route_group, "CUSTOM-ROUTE");
    EXPECT_TRUE(config->edge_functions_enabled());
    EXPECT_EQ(config->edge_functions_watcher_options().index_data_id, "custom.edge-functions");
    EXPECT_EQ(config->edge_functions_watcher_options().script_data_id_prefix, "custom.edge-function.");
    // No group setting of its own: edge functions follow the route group.
    EXPECT_EQ(config->edge_functions_watcher_options().group, "CUSTOM-ROUTE");
    EXPECT_EQ(config->gray_watcher_options().data_id, "custom.gray");
    EXPECT_EQ(config->gray_watcher_options().group, "CUSTOM-GROUP");
    EXPECT_EQ(config->temp_cluster_watcher_options().data_id, "custom.temp");
    EXPECT_EQ(config->temp_cluster_watcher_options().group, "CUSTOM-GROUP");
    EXPECT_EQ(config->service_discovery_options().group, "CUSTOM-GROUP");
    EXPECT_EQ(config->service_discovery_options().zone, "sh");
    EXPECT_EQ(config->nacos_config().username(), "user");
    EXPECT_EQ(config->nacos_config().password(), "pass");
}

TEST(AccessServerConfigTest, LoadsResponseBodyLimitOverrideAndDisable) {
    auto overridden = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                           "ACCESS_SERVER_MAX_RESPONSE_BODY_SIZE=54321\n");
    ASSERT_TRUE(overridden) << overridden.error().detail;
    EXPECT_EQ(overridden->default_max_response_body_size(), 54321U);

    auto disabled = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                         "ACCESS_SERVER_MAX_RESPONSE_BODY_SIZE=0\n");
    ASSERT_TRUE(disabled) << disabled.error().detail;
    EXPECT_EQ(disabled->default_max_response_body_size(), 0U);
}

TEST(AccessServerConfigTest, RejectsInvalidBodySizeSettings) {
    const auto expect_invalid = [](std::string_view settings) {
        std::string input = "NACOS_SERVER_ADDRESSES=127.0.0.1\n";
        input.append(settings);
        auto config = AccessServerConfig::load_from_string(input);
        EXPECT_FALSE(config) << settings;
        if (!config) {
            EXPECT_EQ(config.error().code, AccessServerConfigErrorCode::InvalidValue);
        }
    };

    expect_invalid("ACCESS_SERVER_MAX_REQUEST_BODY_SIZE=-1\n");
    expect_invalid("ACCESS_SERVER_MAX_REQUEST_BODY_SIZE=abc\n");
    expect_invalid("ACCESS_SERVER_MAX_RESPONSE_BODY_SIZE=-1\n");
    expect_invalid("ACCESS_SERVER_MAX_RESPONSE_BODY_SIZE=abc\n");
}

TEST(AccessServerConfigTest, RejectsIncompleteOrUnexpectedActivationCredentials) {
    const auto expect_invalid = [](std::string_view settings) {
        std::string input = "NACOS_SERVER_ADDRESSES=127.0.0.1\n";
        input.append(settings);
        auto config = AccessServerConfig::load_from_string(input);
        EXPECT_FALSE(config);
        if (!config) {
            EXPECT_EQ(config.error().code, AccessServerConfigErrorCode::InvalidValue);
        }
    };

    expect_invalid("ACCESS_SERVER_ACTIVATION_EVIDENCE_ENABLED=true\n"
                   "ACCESS_SERVER_INSTANCE_ID=access-0\n");
    expect_invalid("ACCESS_SERVER_ACTIVATION_EVIDENCE_ENABLED=true\n"
                   "ACCESS_SERVER_INSTANCE_ID=bad instance\n"
                   "ACCESS_SERVER_ACTIVATION_TOKEN=0123456789abcdef0123456789abcdef\n");
    expect_invalid("ACCESS_SERVER_ACTIVATION_EVIDENCE_ENABLED=true\n"
                   "ACCESS_SERVER_INSTANCE_ID=access-0\n"
                   "ACCESS_SERVER_ACTIVATION_TOKEN=short\n");
    expect_invalid("ACCESS_SERVER_ACTIVATION_TOKEN=0123456789abcdef0123456789abcdef\n");
    expect_invalid("ACCESS_SERVER_INSTANCE_ID=access-0\n");
}

TEST(AccessServerConfigTest, LoadsUpstreamTlsVerificationModes) {
    auto system_ca = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                          "ACCESS_SERVER_UPSTREAM_TLS_MODE=system_ca\n");
    ASSERT_TRUE(system_ca) << system_ca.error().detail;
    EXPECT_EQ(system_ca->upstream_tls_client_policy().verification, UpstreamTlsVerificationMode::SystemCa);
    EXPECT_TRUE(system_ca->upstream_tls_client_policy().ca_file.empty());

    auto custom_ca =
            AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                 "ACCESS_SERVER_UPSTREAM_TLS_MODE=custom_ca\n"
                                                 "ACCESS_SERVER_UPSTREAM_TLS_CA_FILE=/run/secrets/upstream-ca.pem\n");
    ASSERT_TRUE(custom_ca) << custom_ca.error().detail;
    EXPECT_EQ(custom_ca->upstream_tls_client_policy().verification, UpstreamTlsVerificationMode::CustomCa);
    EXPECT_EQ(custom_ca->upstream_tls_client_policy().ca_file, "/run/secrets/upstream-ca.pem");
}

TEST(AccessServerConfigTest, LoadsBoundedHappyEyeballsPolicy) {
    auto config = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                       "ACCESS_SERVER_UPSTREAM_CONNECT_TIMEOUT_MILLIS=5000\n"
                                                       "ACCESS_SERVER_HAPPY_EYEBALLS_ENABLED=false\n"
                                                       "ACCESS_SERVER_HAPPY_EYEBALLS_DELAY_MILLIS=40\n"
                                                       "ACCESS_SERVER_HAPPY_EYEBALLS_MAX_CONCURRENT_ATTEMPTS=4\n"
                                                       "ACCESS_SERVER_HAPPY_EYEBALLS_FIRST_ADDRESS_FAMILY_COUNT=3\n"
                                                       "ACCESS_SERVER_HAPPY_EYEBALLS_ADDRESS_POLICY=v4_first\n");

    ASSERT_TRUE(config) << config.error().detail;
    EXPECT_EQ(config->upstream_connect_timeout(), std::chrono::seconds(5));
    EXPECT_FALSE(config->happy_eyeballs_policy().enabled);
    EXPECT_EQ(config->happy_eyeballs_policy().connection_attempt_delay, std::chrono::milliseconds(40));
    EXPECT_EQ(config->happy_eyeballs_policy().max_concurrent_attempts, 4U);
    EXPECT_EQ(config->happy_eyeballs_policy().first_address_family_count, 3U);
    EXPECT_EQ(config->happy_eyeballs_policy().address_policy, net::HappyEyeballsAddressPolicy::V4First);

    auto serial = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                       "ACCESS_SERVER_UPSTREAM_CONNECT_TIMEOUT_MILLIS=100\n"
                                                       "ACCESS_SERVER_HAPPY_EYEBALLS_ENABLED=false\n");
    ASSERT_TRUE(serial) << serial.error().detail;
    EXPECT_EQ(serial->upstream_connect_timeout(), std::chrono::milliseconds(100));
}

TEST(AccessServerConfigTest, RejectsInvalidHappyEyeballsSettings) {
    const auto expect_invalid = [](std::string_view settings) {
        std::string input = "NACOS_SERVER_ADDRESSES=127.0.0.1\n";
        input.append(settings);
        auto config = AccessServerConfig::load_from_string(input);
        EXPECT_FALSE(config) << settings;
        if (!config) {
            EXPECT_EQ(config.error().code, AccessServerConfigErrorCode::InvalidValue);
        }
    };

    expect_invalid("ACCESS_SERVER_UPSTREAM_CONNECT_TIMEOUT_MILLIS=9\n");
    expect_invalid("ACCESS_SERVER_UPSTREAM_CONNECT_TIMEOUT_MILLIS=60001\n");
    expect_invalid("ACCESS_SERVER_HAPPY_EYEBALLS_ENABLED=yes\n");
    expect_invalid("ACCESS_SERVER_HAPPY_EYEBALLS_DELAY_MILLIS=9\n");
    expect_invalid("ACCESS_SERVER_HAPPY_EYEBALLS_DELAY_MILLIS=2001\n");
    expect_invalid("ACCESS_SERVER_HAPPY_EYEBALLS_MAX_CONCURRENT_ATTEMPTS=0\n");
    expect_invalid("ACCESS_SERVER_HAPPY_EYEBALLS_MAX_CONCURRENT_ATTEMPTS=5\n");
    expect_invalid("ACCESS_SERVER_HAPPY_EYEBALLS_FIRST_ADDRESS_FAMILY_COUNT=0\n");
    expect_invalid("ACCESS_SERVER_HAPPY_EYEBALLS_FIRST_ADDRESS_FAMILY_COUNT=17\n");
    expect_invalid("ACCESS_SERVER_HAPPY_EYEBALLS_ADDRESS_POLICY=resolver_order\n");
    expect_invalid("ACCESS_SERVER_UPSTREAM_CONNECT_TIMEOUT_MILLIS=100\n"
                   "ACCESS_SERVER_HAPPY_EYEBALLS_DELAY_MILLIS=101\n");
}

TEST(AccessServerConfigTest, RejectsInvalidUpstreamTlsVerificationSettings) {
    const auto expect_invalid = [](std::string_view settings) {
        std::string input = "NACOS_SERVER_ADDRESSES=127.0.0.1\n";
        input.append(settings);
        auto config = AccessServerConfig::load_from_string(input);
        EXPECT_FALSE(config);
        if (!config) {
            EXPECT_EQ(config.error().code, AccessServerConfigErrorCode::InvalidValue);
        }
    };

    expect_invalid("ACCESS_SERVER_UPSTREAM_TLS_MODE=verify\n");
    expect_invalid("ACCESS_SERVER_UPSTREAM_TLS_MODE=custom_ca\n");
    expect_invalid("ACCESS_SERVER_UPSTREAM_TLS_CA_FILE=/tmp/ca.pem\n");
    expect_invalid("ACCESS_SERVER_UPSTREAM_TLS_MODE=system_ca\n"
                   "ACCESS_SERVER_UPSTREAM_TLS_CA_FILE=/tmp/ca.pem\n");

    std::string oversized = "ACCESS_SERVER_UPSTREAM_TLS_MODE=custom_ca\n"
                            "ACCESS_SERVER_UPSTREAM_TLS_CA_FILE=";
    oversized.append(4097, 'a');
    oversized.push_back('\n');
    expect_invalid(oversized);

    std::string embedded_nul = "ACCESS_SERVER_UPSTREAM_TLS_MODE=custom_ca\n"
                               "ACCESS_SERVER_UPSTREAM_TLS_CA_FILE=/tmp/ca";
    embedded_nul.push_back('\0');
    embedded_nul.append(".pem\n");
    expect_invalid(embedded_nul);
}

TEST(AccessServerRuntimeTest, RejectsInvalidUpstreamTrustStoreBeforeEventLoopsStart) {
    constexpr std::string_view kMissingCaPath = "/missing/runtime-upstream-ca.pem";
    auto config = AccessServerConfig::load_from_string(
            "NACOS_SERVER_ADDRESSES=127.0.0.1\n"
            "ACCESS_SERVER_NETWORK_ENTRY=vdi\n"
            "ACCESS_SERVER_UPSTREAM_TLS_MODE=custom_ca\n"
            "ACCESS_SERVER_UPSTREAM_TLS_CA_FILE=/missing/runtime-upstream-ca.pem\n");
    ASSERT_TRUE(config) << config.error().detail;

    event::EventLoop accept_loop;
    event::EventLoopGroup http_workers(1);
    event::EventLoopGroup nacos_group(1);
    event::EventLoopGroup cat_group(1);
    auto runtime = AccessServerRuntime::create(accept_loop, nacos_group.at(0), cat_group.at(0), http_workers, *config);

    ASSERT_FALSE(runtime);
    EXPECT_EQ(runtime.error().code, AccessServerRuntimeErrorCode::InitializeUpstreamTls);
    EXPECT_EQ(runtime.error().io_error, common::IoErr::Invalid);
    EXPECT_EQ(runtime.error().message.find(kMissingCaPath), std::string::npos);
    EXPECT_EQ(access_server_runtime_stage_name(runtime.error().code), "initialize upstream TLS trust store");
}

TEST(AccessServerConfigTest, LoadsOptionalCatClientSettings) {
    auto config = AccessServerConfig::load_from_string(R"(
        NACOS_SERVER_ADDRESSES=127.0.0.1
        CAT_APP_KEY=unified-access-server
        CAT_HOSTNAME=access-0
        CAT_IP=127.0.0.1
        CAT_ROUTER_ADDRESSES=127.0.0.2:8080
        CAT_COLLECTOR_ADDRESSES=127.0.0.3:2280
    )");

    ASSERT_TRUE(config) << config.error().detail;
    ASSERT_TRUE(config->cat_config());
    EXPECT_EQ(config->cat_config()->app_key(), "unified-access-server");
    EXPECT_EQ(config->cat_config()->hostname(), "access-0");
    EXPECT_EQ(config->cat_config()->ip(), "127.0.0.1");
    ASSERT_EQ(config->cat_config()->routers().size(), 1U);
    EXPECT_EQ(config->cat_config()->routers()[0].port, 8080);
    ASSERT_EQ(config->cat_config()->bootstrap_collectors().size(), 1U);
    EXPECT_EQ(config->cat_config()->bootstrap_collectors()[0].port(), 2280);
}

TEST(AccessServerConfigTest, RejectsPartialCatClientSettings) {
    auto config = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                       "ACCESS_SERVER_TLS_ENABLED=false\n"
                                                       "ACCESS_SERVER_HTTP3_ENABLED=false\n"
                                                       "CAT_APP_KEY=unified-access-server\n");

    ASSERT_FALSE(config);
    EXPECT_EQ(config.error().code, AccessServerConfigErrorCode::InvalidValue);
    EXPECT_NE(config.error().detail.find("CAT_HOSTNAME"), std::string::npos);
}

TEST(AccessServerConfigTest, RejectsMissingNacosServerList) {
    auto config = AccessServerConfig::load_from_string("ACCESS_SERVER_TLS_ENABLED=false\n"
                                                       "ACCESS_SERVER_HTTP3_ENABLED=false\n");

    ASSERT_FALSE(config);
    EXPECT_EQ(config.error().code, AccessServerConfigErrorCode::MissingRequiredKey);
    EXPECT_EQ(config.error().key, "NACOS_SERVER_ADDRESSES");
}

TEST(AccessServerConfigTest, RejectsDuplicateAndUnknownKeys) {
    auto duplicate = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                          "NACOS_SERVER_ADDRESSES=127.0.0.2\n");
    ASSERT_FALSE(duplicate);
    EXPECT_EQ(duplicate.error().code, AccessServerConfigErrorCode::DuplicateKey);
    EXPECT_EQ(duplicate.error().line, 2U);

    auto unknown = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                        "ACCESS_SERVER_MAGIC=true\n");
    ASSERT_FALSE(unknown);
    EXPECT_EQ(unknown.error().code, AccessServerConfigErrorCode::UnknownKey);
    EXPECT_EQ(unknown.error().line, 2U);
}

TEST(AccessServerConfigTest, RejectsRemovedHttpWorkerSetting) {
    auto config = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                       "ACCESS_SERVER_HTTP_WORKERS=4\n");

    ASSERT_FALSE(config);
    EXPECT_EQ(config.error().code, AccessServerConfigErrorCode::UnknownKey);
    EXPECT_EQ(config.error().key, "ACCESS_SERVER_HTTP_WORKERS");
}

TEST(AccessServerConfigTest, RejectsRemovedDefaultUpstreamClusterSetting) {
    auto config = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                       "ACCESS_SERVER_DEFAULT_CLUSTER=stable\n");

    ASSERT_FALSE(config);
    EXPECT_EQ(config.error().code, AccessServerConfigErrorCode::UnknownKey);
    EXPECT_EQ(config.error().key, "ACCESS_SERVER_DEFAULT_CLUSTER");
}

TEST(AccessServerConfigTest, RequiresCompleteNacosCredentials) {
    auto config = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                       "ACCESS_SERVER_TLS_ENABLED=false\n"
                                                       "ACCESS_SERVER_HTTP3_ENABLED=false\n"
                                                       "NACOS_USERNAME=user\n");

    ASSERT_FALSE(config);
    EXPECT_EQ(config.error().code, AccessServerConfigErrorCode::InvalidNacosConfig);
}

TEST(AccessServerConfigTest, RejectsNonBooleanTestMode) {
    auto config = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                       "ACCESS_SERVER_TEST_MODE=TRUE\n");

    ASSERT_FALSE(config);
    EXPECT_EQ(config.error().code, AccessServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(config.error().key, "ACCESS_SERVER_TEST_MODE");
}

TEST(AccessServerConfigTest, FailCloseDefaultsToFalseAndRejectsGarbage) {
    auto baseline = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n");
    ASSERT_TRUE(baseline) << baseline.error().detail;
    EXPECT_FALSE(baseline->edge_function_fail_close());

    auto config = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                       "ACCESS_SERVER_EDGE_FUNCTION_FAIL_CLOSE=yes\n");
    ASSERT_FALSE(config);
    EXPECT_EQ(config.error().code, AccessServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(config.error().key, "ACCESS_SERVER_EDGE_FUNCTION_FAIL_CLOSE");
}

TEST(AccessServerConfigTest, EdgeFunctionBodyPrefixBytesDefaultsAndOverrides) {
    auto baseline = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n");
    ASSERT_TRUE(baseline) << baseline.error().detail;
    EXPECT_EQ(baseline->edge_function_body_prefix_bytes(), 10U << 10U);

    auto custom = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                       "ACCESS_SERVER_EDGE_FUNCTION_BODY_PREFIX_BYTES=65536\n");
    ASSERT_TRUE(custom) << custom.error().detail;
    EXPECT_EQ(custom->edge_function_body_prefix_bytes(), 65536U);

    auto disabled = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                         "ACCESS_SERVER_EDGE_FUNCTION_BODY_PREFIX_BYTES=0\n");
    ASSERT_TRUE(disabled) << disabled.error().detail;
    EXPECT_EQ(disabled->edge_function_body_prefix_bytes(), 0U);

    auto invalid = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                        "ACCESS_SERVER_EDGE_FUNCTION_BODY_PREFIX_BYTES=-1\n");
    ASSERT_FALSE(invalid);
    EXPECT_EQ(invalid.error().code, AccessServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(invalid.error().key, "ACCESS_SERVER_EDGE_FUNCTION_BODY_PREFIX_BYTES");
}

TEST(AccessServerConfigTest, EdgeFunctionsDefaultToEnabledWithWireConstants) {
    auto baseline = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n");
    ASSERT_TRUE(baseline) << baseline.error().detail;
    EXPECT_TRUE(baseline->edge_functions_enabled());
    EXPECT_EQ(baseline->edge_functions_watcher_options().index_data_id, kEdgeFunctionsIndexDataId);
    EXPECT_EQ(baseline->edge_functions_watcher_options().script_data_id_prefix, kEdgeFunctionDataIdPrefix);
    EXPECT_EQ(baseline->edge_functions_watcher_options().group, kProjectRouteGroup);
}

TEST(AccessServerConfigTest, EdgeFunctionsDisabledKeepsDefaults) {
    auto config = AccessServerConfig::load_from_string(
            "NACOS_SERVER_ADDRESSES=127.0.0.1\nACCESS_SERVER_EDGE_FUNCTIONS_ENABLED=false\n");
    ASSERT_TRUE(config) << config.error().detail;
    EXPECT_FALSE(config->edge_functions_enabled());
    // The options still carry the wire defaults: the file-mode layout keeps a
    // stable document-key shape and only the watcher start is suppressed.
    EXPECT_EQ(config->edge_functions_watcher_options().index_data_id, kEdgeFunctionsIndexDataId);
    EXPECT_EQ(config->edge_functions_watcher_options().group, kProjectRouteGroup);
}

TEST(AccessServerConfigTest, EdgeFunctionsGroupFollowsRouteGroup) {
    auto config = AccessServerConfig::load_from_string(
            "NACOS_SERVER_ADDRESSES=127.0.0.1\n"
            "ACCESS_SERVER_ROUTE_DATA_ID_PREFIX=idc.route.\n"
            "ACCESS_SERVER_ROUTE_GROUP=IDC-HOST\n"
            "ACCESS_SERVER_EDGE_FUNCTIONS_DATA_ID=ploto.unified-access.idc.edge-functions\n"
            "ACCESS_SERVER_EDGE_FUNCTION_SCRIPT_DATA_ID_PREFIX=ploto.unified-access.idc.edge-function.\n");
    ASSERT_TRUE(config) << config.error().detail;
    EXPECT_EQ(config->edge_functions_watcher_options().index_data_id, "ploto.unified-access.idc.edge-functions");
    EXPECT_EQ(config->edge_functions_watcher_options().script_data_id_prefix,
              "ploto.unified-access.idc.edge-function.");
    // Same group as project routes: ACCESS_SERVER_ROUTE_GROUP moves both.
    EXPECT_EQ(config->edge_functions_watcher_options().group, "IDC-HOST");
}

TEST(AccessServerConfigTest, RejectsEdgeFunctionsSettingsWhenDisabled) {
    const auto expect_invalid = [](std::string_view setting) {
        std::string input = "NACOS_SERVER_ADDRESSES=127.0.0.1\nACCESS_SERVER_EDGE_FUNCTIONS_ENABLED=false\n";
        input.append(setting);
        auto config = AccessServerConfig::load_from_string(input);
        ASSERT_FALSE(config) << setting;
        EXPECT_EQ(config.error().code, AccessServerConfigErrorCode::InvalidValue);
        EXPECT_EQ(config.error().key, "ACCESS_SERVER_EDGE_FUNCTIONS_ENABLED");
        EXPECT_NE(config.error().detail.find("only valid when edge functions are enabled"), std::string::npos);
    };
    expect_invalid("ACCESS_SERVER_EDGE_FUNCTIONS_DATA_ID=custom.edge-functions\n");
    expect_invalid("ACCESS_SERVER_EDGE_FUNCTION_SCRIPT_DATA_ID_PREFIX=custom.edge-function.\n");
}

TEST(AccessServerConfigTest, RejectsInvalidEdgeFunctionsSettings) {
    auto not_boolean = AccessServerConfig::load_from_string(
            "NACOS_SERVER_ADDRESSES=127.0.0.1\nACCESS_SERVER_EDGE_FUNCTIONS_ENABLED=yes\n");
    ASSERT_FALSE(not_boolean);
    EXPECT_EQ(not_boolean.error().code, AccessServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(not_boolean.error().key, "ACCESS_SERVER_EDGE_FUNCTIONS_ENABLED");

    auto empty_data_id = AccessServerConfig::load_from_string(
            "NACOS_SERVER_ADDRESSES=127.0.0.1\nACCESS_SERVER_EDGE_FUNCTIONS_DATA_ID=\n");
    ASSERT_FALSE(empty_data_id);
    EXPECT_EQ(empty_data_id.error().code, AccessServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(empty_data_id.error().detail, "Nacos data IDs and groups must be non-empty");

    auto empty_prefix = AccessServerConfig::load_from_string(
            "NACOS_SERVER_ADDRESSES=127.0.0.1\nACCESS_SERVER_EDGE_FUNCTION_SCRIPT_DATA_ID_PREFIX=\n");
    ASSERT_FALSE(empty_prefix);
    EXPECT_EQ(empty_prefix.error().code, AccessServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(empty_prefix.error().detail, "Nacos data IDs and groups must be non-empty");
}

TEST(AccessServerConfigTest, RejectsAccessLogDirectoryWithEmbeddedNul) {
    // The literal's embedded NUL must reach the parser, so build the input from
    // an explicit length rather than a NUL-terminated constructor.
    static constexpr char input[] = "NACOS_SERVER_ADDRESSES=127.0.0.1\nACCESS_SERVER_ACCESS_LOG_DIR=/tmp/\0log\n";
    auto config = AccessServerConfig::load_from_string(std::string_view(input, sizeof(input) - 1));
    ASSERT_FALSE(config);
    EXPECT_EQ(config.error().code, AccessServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(config.error().key, "ACCESS_SERVER_ACCESS_LOG_DIR");
}

TEST(AccessServerConfigTest, EmptyAccessLogDirectoryDisablesFileLogging) {
    auto config =
            AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\nACCESS_SERVER_ACCESS_LOG_DIR=\n");
    ASSERT_TRUE(config) << config.error().detail;
    EXPECT_TRUE(config->access_log_directory().empty());
}

TEST(AccessServerConfigTest, JsonAccessLogIsOffUntilTheSwitchAsksForIt) {
    auto defaults = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n");
    ASSERT_TRUE(defaults) << defaults.error().detail;
    EXPECT_FALSE(defaults->json_access_log_enabled());

    auto enabled = AccessServerConfig::load_from_string(
            "NACOS_SERVER_ADDRESSES=127.0.0.1\nACCESS_SERVER_JSON_ACCESS_LOG_ENABLED=true\n");
    ASSERT_TRUE(enabled) << enabled.error().detail;
    EXPECT_TRUE(enabled->json_access_log_enabled());

    auto disabled = AccessServerConfig::load_from_string(
            "NACOS_SERVER_ADDRESSES=127.0.0.1\nACCESS_SERVER_JSON_ACCESS_LOG_ENABLED=false\n");
    ASSERT_TRUE(disabled) << disabled.error().detail;
    EXPECT_FALSE(disabled->json_access_log_enabled());

    auto rejected = AccessServerConfig::load_from_string(
            "NACOS_SERVER_ADDRESSES=127.0.0.1\nACCESS_SERVER_JSON_ACCESS_LOG_ENABLED=yes\n");
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().code, AccessServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(rejected.error().key, "ACCESS_SERVER_JSON_ACCESS_LOG_ENABLED");
}

TEST(AccessServerConfigTest, LoadsLegacyClientMetadataModeAndRejectsUnsafeProxyConfiguration) {
    auto legacy = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                       "ACCESS_SERVER_CLIENT_METADATA_MODE=legacy_headers\n");
    ASSERT_TRUE(legacy);
    EXPECT_EQ(legacy->client_metadata_options().mode, ClientMetadataMode::LegacyHeaders);

    const auto expect_invalid = [](std::string_view settings) {
        std::string input = "NACOS_SERVER_ADDRESSES=127.0.0.1\n";
        input.append(settings);
        auto config = AccessServerConfig::load_from_string(input);
        EXPECT_FALSE(config);
        if (!config) {
            EXPECT_EQ(config.error().code, AccessServerConfigErrorCode::InvalidValue);
        }
    };
    expect_invalid("ACCESS_SERVER_CLIENT_METADATA_MODE=automatic\n");
    expect_invalid("ACCESS_SERVER_CLIENT_METADATA_MODE=trusted_proxy\n");
    expect_invalid("ACCESS_SERVER_TRUSTED_PROXY_CIDRS=10.0.0.0/8\n");
    expect_invalid("ACCESS_SERVER_CLIENT_METADATA_MODE=trusted_proxy\n"
                   "ACCESS_SERVER_TRUSTED_PROXY_CIDRS=.1.2.3/8\n");
    expect_invalid("ACCESS_SERVER_CLIENT_METADATA_MODE=trusted_proxy\n"
                   "ACCESS_SERVER_TRUSTED_PROXY_CIDRS=10.0.0.0/8,\n");
}

TEST(AccessServerConfigTest, LoadsNetworkEntryForEdgeProxyHeaderInjection) {
    auto config = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                       "ACCESS_SERVER_NETWORK_ENTRY=internet\n");
    ASSERT_TRUE(config) << config.error().detail;
    EXPECT_EQ(config->network_entry(), "internet");
}

TEST(AccessServerConfigTest, NetworkEntryDefaultsToEmpty) {
    auto config = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n");
    ASSERT_TRUE(config) << config.error().detail;
    EXPECT_TRUE(config->network_entry().empty());
}

TEST(AccessServerConfigTest, RejectsInvalidNetworkEntryValues) {
    const auto expect_invalid = [](std::string_view setting) {
        std::string input = "NACOS_SERVER_ADDRESSES=127.0.0.1\n";
        input.append(setting);
        auto config = AccessServerConfig::load_from_string(input);
        EXPECT_FALSE(config);
        if (!config) {
            EXPECT_EQ(config.error().code, AccessServerConfigErrorCode::InvalidValue);
            EXPECT_EQ(config.error().key, "ACCESS_SERVER_NETWORK_ENTRY");
        }
    };
    expect_invalid("ACCESS_SERVER_NETWORK_ENTRY=two words\n");
    expect_invalid("ACCESS_SERVER_NETWORK_ENTRY=internet/vdi\n");
    expect_invalid(std::string("ACCESS_SERVER_NETWORK_ENTRY=").append(65, 'a').append("\n"));
}

TEST(AccessServerConfigTest, LoadsTlsIdentityFromNacosAndRejectsRemovedFileSettings) {
    auto nacos_identity = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n");
    ASSERT_TRUE(nacos_identity);
    EXPECT_EQ(nacos_identity->tls_certificate_watcher_options().data_id, "ploto.unified-access.tls-certificates");
    EXPECT_EQ(nacos_identity->tls_certificate_watcher_options().group, "ACCESS-SERVER");

    auto removed_file_setting = AccessServerConfig::load_from_string(
            "NACOS_SERVER_ADDRESSES=127.0.0.1\nACCESS_SERVER_TLS_CERTIFICATE_FILE=/"
            "tmp/cert.pem\n");
    ASSERT_FALSE(removed_file_setting);
    EXPECT_EQ(removed_file_setting.error().code, AccessServerConfigErrorCode::UnknownKey);
    EXPECT_EQ(removed_file_setting.error().key, "ACCESS_SERVER_TLS_CERTIFICATE_FILE");
}

TEST(AccessServerConfigTest, RejectsHttp3WithoutTls) {
    // HTTP/3 defaults to follow the TLS listener, so TLS-off alone is a valid
    // plaintext-only configuration.
    auto plaintext_only =
            AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\nACCESS_SERVER_TLS_ENABLED=false\n");
    ASSERT_TRUE(plaintext_only) << plaintext_only.error().detail;
    EXPECT_TRUE(plaintext_only->plain_listen_enabled());
    EXPECT_FALSE(plaintext_only->tls_http_server_options().tls.enabled());
    EXPECT_FALSE(plaintext_only->tls_http_server_options().http3_enabled);

    // An explicit HTTP/3 request without TLS is still rejected.
    auto config = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                       "ACCESS_SERVER_TLS_ENABLED=false\n"
                                                       "ACCESS_SERVER_HTTP3_ENABLED=true\n");
    ASSERT_FALSE(config);
    EXPECT_EQ(config.error().code, AccessServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(config.error().key, "ACCESS_SERVER_HTTP3_ENABLED");
}

TEST(AccessServerConfigTest, LoadsDualListenerPortsAndDefaults) {
    auto config = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n");
    ASSERT_TRUE(config) << config.error().detail;
    EXPECT_EQ(config->tls_listen_address().to_string(), "0.0.0.0:8443");
    EXPECT_TRUE(config->tls_http_server_options().tls.enabled());
    EXPECT_TRUE(config->tls_http_server_options().http3_enabled);
    EXPECT_TRUE(config->plain_listen_enabled());
    EXPECT_EQ(config->plain_listen_address().to_string(), "0.0.0.0:8000");
    EXPECT_FALSE(config->plain_http_server_options().tls.enabled());
    EXPECT_FALSE(config->plain_http_server_options().http3_enabled);
    EXPECT_EQ(config->metrics_listen_address().to_string(), "0.0.0.0:8001");
}

TEST(AccessServerConfigTest, LoadsExplicitDualListenerAddresses) {
    auto config = AccessServerConfig::load_from_string(R"(
        ACCESS_SERVER_TLS_LISTEN_ADDRESS=127.0.0.1
        ACCESS_SERVER_TLS_LISTEN_PORT=18443
        ACCESS_SERVER_PLAIN_LISTEN_ADDRESS=127.0.0.4
        ACCESS_SERVER_PLAIN_LISTEN_PORT=18000
        ACCESS_SERVER_METRICS_LISTEN_ADDRESS=127.0.0.5
        ACCESS_SERVER_METRICS_LISTEN_PORT=18001
        NACOS_SERVER_ADDRESSES=127.0.0.1
    )");
    ASSERT_TRUE(config) << config.error().detail;
    EXPECT_EQ(config->tls_listen_address().to_string(), "127.0.0.1:18443");
    EXPECT_TRUE(config->plain_listen_enabled());
    EXPECT_EQ(config->plain_listen_address().to_string(), "127.0.0.4:18000");
    EXPECT_EQ(config->metrics_listen_address().to_string(), "127.0.0.5:18001");
}

TEST(AccessServerConfigTest, LoadsPlaintextOnlyAndTlsOnlyConfigurations) {
    auto plaintext = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                          "ACCESS_SERVER_TLS_ENABLED=false\n");
    ASSERT_TRUE(plaintext) << plaintext.error().detail;
    EXPECT_TRUE(plaintext->plain_listen_enabled());
    EXPECT_EQ(plaintext->plain_listen_address().to_string(), "0.0.0.0:8000");
    EXPECT_FALSE(plaintext->tls_http_server_options().tls.enabled());

    auto tls_only = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                         "ACCESS_SERVER_PLAIN_LISTEN_ENABLED=false\n");
    ASSERT_TRUE(tls_only) << tls_only.error().detail;
    EXPECT_FALSE(tls_only->plain_listen_enabled());
    EXPECT_TRUE(tls_only->tls_http_server_options().tls.enabled());
    EXPECT_TRUE(tls_only->tls_http_server_options().http3_enabled);
}

TEST(AccessServerConfigTest, RejectsListenerConfigurationErrors) {
    const auto expect_invalid = [](std::string_view settings, std::string_view key) {
        std::string input = "NACOS_SERVER_ADDRESSES=127.0.0.1\n";
        input.append(settings);
        auto config = AccessServerConfig::load_from_string(input);
        EXPECT_FALSE(config) << settings;
        if (!config) {
            EXPECT_EQ(config.error().code, AccessServerConfigErrorCode::InvalidValue) << settings;
            EXPECT_EQ(config.error().key, key) << settings;
        }
    };

    // Both listeners disabled leaves no traffic path.
    expect_invalid("ACCESS_SERVER_TLS_ENABLED=false\nACCESS_SERVER_PLAIN_LISTEN_ENABLED=false\n",
                   "ACCESS_SERVER_TLS_ENABLED");
    // Plaintext and TLS must not share an address:port.
    expect_invalid("ACCESS_SERVER_TLS_LISTEN_ADDRESS=127.0.0.1\nACCESS_SERVER_TLS_LISTEN_PORT=8000\n",
                   "ACCESS_SERVER_PLAIN_LISTEN_PORT");
    // Metrics must not collide with a traffic listener.
    expect_invalid("ACCESS_SERVER_METRICS_LISTEN_ADDRESS=0.0.0.0\nACCESS_SERVER_METRICS_LISTEN_PORT=8000\n",
                   "ACCESS_SERVER_METRICS_LISTEN_PORT");
    expect_invalid("ACCESS_SERVER_METRICS_LISTEN_ADDRESS=0.0.0.0\nACCESS_SERVER_METRICS_LISTEN_PORT=8443\n",
                   "ACCESS_SERVER_METRICS_LISTEN_PORT");
    expect_invalid("ACCESS_SERVER_TLS_ENABLED=false\nACCESS_SERVER_REGISTRATION_LISTENER=tls\n",
                   "ACCESS_SERVER_REGISTRATION_LISTENER");
    expect_invalid("ACCESS_SERVER_PLAIN_LISTEN_ENABLED=false\nACCESS_SERVER_REGISTRATION_LISTENER=plain\n",
                   "ACCESS_SERVER_REGISTRATION_LISTENER");
    expect_invalid("ACCESS_SERVER_ADVERTISE_ADDRESS=0.0.0.0\n", "ACCESS_SERVER_ADVERTISE_ADDRESS");
    expect_invalid("ACCESS_SERVER_REGISTRATION_TIMEOUT_MILLIS=0\n", "ACCESS_SERVER_REGISTRATION_TIMEOUT_MILLIS");

    auto bad_ip = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                       "ACCESS_SERVER_TLS_LISTEN_ADDRESS=not-an-ip\n");
    ASSERT_FALSE(bad_ip);
    EXPECT_EQ(bad_ip.error().code, AccessServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(bad_ip.error().key, "ACCESS_SERVER_TLS_LISTEN_ADDRESS");

    auto bad_bool = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                         "ACCESS_SERVER_PLAIN_LISTEN_ENABLED=yes\n");
    ASSERT_FALSE(bad_bool);
    EXPECT_EQ(bad_bool.error().code, AccessServerConfigErrorCode::InvalidValue);
    EXPECT_EQ(bad_bool.error().key, "ACCESS_SERVER_PLAIN_LISTEN_ENABLED");
}

TEST(AccessServerConfigTest, LoadsUpstreamCircuitBreakerSettings) {
    auto enabled_defaults =
            AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                 "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_ENABLED=true\n");
    ASSERT_TRUE(enabled_defaults) << enabled_defaults.error().detail;
    EXPECT_TRUE(enabled_defaults->upstream_circuit_breaker_enabled());
    EXPECT_EQ(enabled_defaults->service_discovery_options().swrr_options.max_fails, 25U);
    EXPECT_EQ(enabled_defaults->service_discovery_options().swrr_options.fail_timeout, std::chrono::seconds(30));

    auto enabled_custom =
            AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                 "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_ENABLED=true\n"
                                                 "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_MAX_FAILS=5\n"
                                                 "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_FAIL_TIMEOUT_MILLIS=1500\n");
    ASSERT_TRUE(enabled_custom) << enabled_custom.error().detail;
    EXPECT_TRUE(enabled_custom->upstream_circuit_breaker_enabled());
    EXPECT_EQ(enabled_custom->service_discovery_options().swrr_options.max_fails, 5U);
    EXPECT_EQ(enabled_custom->service_discovery_options().swrr_options.fail_timeout, std::chrono::milliseconds(1500));

    auto explicit_disabled =
            AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                 "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_ENABLED=false\n");
    ASSERT_TRUE(explicit_disabled) << explicit_disabled.error().detail;
    EXPECT_FALSE(explicit_disabled->upstream_circuit_breaker_enabled());
    EXPECT_EQ(explicit_disabled->service_discovery_options().swrr_options.max_fails, 0U);
    EXPECT_EQ(explicit_disabled->service_discovery_options().swrr_options.fail_timeout, std::chrono::seconds(30));
}

TEST(AccessServerConfigTest, RejectsInvalidUpstreamCircuitBreakerSettings) {
    const auto expect_invalid = [](std::string_view settings, std::string_view expected_key) {
        std::string input = "NACOS_SERVER_ADDRESSES=127.0.0.1\n";
        input.append(settings);
        auto config = AccessServerConfig::load_from_string(input);
        ASSERT_FALSE(config) << settings;
        EXPECT_EQ(config.error().code, AccessServerConfigErrorCode::InvalidValue);
        EXPECT_EQ(config.error().key, expected_key);
    };

    expect_invalid("ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_ENABLED=yes\n",
                   "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_ENABLED");
    expect_invalid("ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_MAX_FAILS=5\n",
                   "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_MAX_FAILS");
    expect_invalid("ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_FAIL_TIMEOUT_MILLIS=5000\n",
                   "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_FAIL_TIMEOUT_MILLIS");
    expect_invalid("ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_ENABLED=false\n"
                   "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_MAX_FAILS=5\n",
                   "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_MAX_FAILS");
    expect_invalid("ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_ENABLED=false\n"
                   "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_FAIL_TIMEOUT_MILLIS=5000\n",
                   "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_FAIL_TIMEOUT_MILLIS");
    expect_invalid("ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_ENABLED=true\n"
                   "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_MAX_FAILS=0\n",
                   "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_MAX_FAILS");
    expect_invalid("ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_ENABLED=true\n"
                   "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_MAX_FAILS=100001\n",
                   "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_MAX_FAILS");
    expect_invalid("ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_ENABLED=true\n"
                   "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_FAIL_TIMEOUT_MILLIS=99\n",
                   "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_FAIL_TIMEOUT_MILLIS");
    expect_invalid("ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_ENABLED=true\n"
                   "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_FAIL_TIMEOUT_MILLIS=3600001\n",
                   "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_FAIL_TIMEOUT_MILLIS");
}

TEST(AccessServerConfigTest, RejectsLegacyListenKeysWithMigrationHint) {
    auto address = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                        "ACCESS_SERVER_LISTEN_ADDRESS=127.0.0.1\n");
    ASSERT_FALSE(address);
    EXPECT_EQ(address.error().code, AccessServerConfigErrorCode::UnknownKey);
    EXPECT_EQ(address.error().key, "ACCESS_SERVER_LISTEN_ADDRESS");
    EXPECT_NE(address.error().detail.find("ACCESS_SERVER_TLS_LISTEN_*"), std::string::npos);

    auto port = AccessServerConfig::load_from_string("NACOS_SERVER_ADDRESSES=127.0.0.1\n"
                                                     "ACCESS_SERVER_LISTEN_PORT=8080\n");
    ASSERT_FALSE(port);
    EXPECT_EQ(port.error().code, AccessServerConfigErrorCode::UnknownKey);
    EXPECT_EQ(port.error().key, "ACCESS_SERVER_LISTEN_PORT");
}

} // namespace
} // namespace fiber::access_server
