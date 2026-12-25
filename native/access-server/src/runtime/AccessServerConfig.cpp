#include "AccessServerConfig.h"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <iterator>
#include <set>
#include <utility>
#include <vector>

#include <fiber/net/TlsServerHandshakeConfig.h>

namespace fiber::access_server {
namespace {

common::IoErr pending_tls_configuration(void *, net::TlsServerHandshakeConfig &,
                                        const tls::TlsClientHelloView &) noexcept {
    return common::IoErr::Invalid;
}

constexpr std::string_view kLegacyListenAddress = "ACCESS_SERVER_LISTEN_ADDRESS";
constexpr std::string_view kLegacyListenPort = "ACCESS_SERVER_LISTEN_PORT";
constexpr std::string_view kTlsListenAddress = "ACCESS_SERVER_TLS_LISTEN_ADDRESS";
constexpr std::string_view kTlsListenPort = "ACCESS_SERVER_TLS_LISTEN_PORT";
constexpr std::string_view kPlainListenEnabled = "ACCESS_SERVER_PLAIN_LISTEN_ENABLED";
constexpr std::string_view kPlainListenAddress = "ACCESS_SERVER_PLAIN_LISTEN_ADDRESS";
constexpr std::string_view kPlainListenPort = "ACCESS_SERVER_PLAIN_LISTEN_PORT";
constexpr std::string_view kTlsEnabled = "ACCESS_SERVER_TLS_ENABLED";
constexpr std::string_view kTlsCertificatesDataIdSetting = "ACCESS_SERVER_TLS_CERTIFICATES_DATA_ID";
constexpr std::string_view kTlsCertificatesGroupSetting = "ACCESS_SERVER_TLS_CERTIFICATES_GROUP";
constexpr std::string_view kHttp3Enabled = "ACCESS_SERVER_HTTP3_ENABLED";
constexpr std::string_view kMetricsListenAddress = "ACCESS_SERVER_METRICS_LISTEN_ADDRESS";
constexpr std::string_view kMetricsListenPort = "ACCESS_SERVER_METRICS_LISTEN_PORT";
constexpr std::string_view kActivationEvidenceEnabled = "ACCESS_SERVER_ACTIVATION_EVIDENCE_ENABLED";
constexpr std::string_view kActivationInstanceId = "ACCESS_SERVER_INSTANCE_ID";
constexpr std::string_view kActivationToken = "ACCESS_SERVER_ACTIVATION_TOKEN";
constexpr std::string_view kInitialConfigTimeout = "ACCESS_SERVER_INITIAL_CONFIG_TIMEOUT_MILLIS";
constexpr std::string_view kMaxRequestBody = "ACCESS_SERVER_MAX_REQUEST_BODY_SIZE";
constexpr std::string_view kMaxResponseBody = "ACCESS_SERVER_MAX_RESPONSE_BODY_SIZE";
constexpr std::string_view kTestMode = "ACCESS_SERVER_TEST_MODE";
constexpr std::string_view kEdgeFunctionFailClose = "ACCESS_SERVER_EDGE_FUNCTION_FAIL_CLOSE";
constexpr std::string_view kEdgeFunctionBodyPrefixBytes = "ACCESS_SERVER_EDGE_FUNCTION_BODY_PREFIX_BYTES";
constexpr std::string_view kEdgeFunctionsEnabled = "ACCESS_SERVER_EDGE_FUNCTIONS_ENABLED";
constexpr std::string_view kEdgeFunctionsDataId = "ACCESS_SERVER_EDGE_FUNCTIONS_DATA_ID";
constexpr std::string_view kEdgeFunctionScriptDataIdPrefix = "ACCESS_SERVER_EDGE_FUNCTION_SCRIPT_DATA_ID_PREFIX";
constexpr std::string_view kClientMetadataMode = "ACCESS_SERVER_CLIENT_METADATA_MODE";
constexpr std::string_view kTrustedProxyCidrs = "ACCESS_SERVER_TRUSTED_PROXY_CIDRS";
constexpr std::string_view kNetworkEntry = "ACCESS_SERVER_NETWORK_ENTRY";
// Matches the gray-match entry byte limit the value feeds into.
constexpr std::size_t kMaxNetworkEntryBytes = 64;
// Java AsyncAccessLogWriter's log-directory default.
constexpr std::string_view kDefaultAccessLogDirectory = "/data/logs/ploto-server";
constexpr std::string_view kAccessLogDirectory = "ACCESS_SERVER_ACCESS_LOG_DIR";
constexpr std::string_view kJsonAccessLogEnabled = "ACCESS_SERVER_JSON_ACCESS_LOG_ENABLED";
constexpr std::string_view kUpstreamTlsMode = "ACCESS_SERVER_UPSTREAM_TLS_MODE";
constexpr std::string_view kUpstreamTlsCaFile = "ACCESS_SERVER_UPSTREAM_TLS_CA_FILE";
constexpr std::string_view kUpstreamConnectTimeout = "ACCESS_SERVER_UPSTREAM_CONNECT_TIMEOUT_MILLIS";
constexpr std::string_view kUpstreamCircuitBreakerEnabled = "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_ENABLED";
constexpr std::string_view kUpstreamCircuitBreakerMaxFails = "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_MAX_FAILS";
constexpr std::string_view kUpstreamCircuitBreakerFailTimeout =
        "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_FAIL_TIMEOUT_MILLIS";
constexpr std::string_view kHappyEyeballsEnabled = "ACCESS_SERVER_HAPPY_EYEBALLS_ENABLED";
constexpr std::string_view kHappyEyeballsDelay = "ACCESS_SERVER_HAPPY_EYEBALLS_DELAY_MILLIS";
constexpr std::string_view kHappyEyeballsMaxConcurrent = "ACCESS_SERVER_HAPPY_EYEBALLS_MAX_CONCURRENT_ATTEMPTS";
constexpr std::string_view kHappyEyeballsFirstFamily = "ACCESS_SERVER_HAPPY_EYEBALLS_FIRST_ADDRESS_FAMILY_COUNT";
constexpr std::string_view kHappyEyeballsAddressPolicy = "ACCESS_SERVER_HAPPY_EYEBALLS_ADDRESS_POLICY";
constexpr std::string_view kDnsMode = "ACCESS_SERVER_DNS_MODE";
constexpr std::string_view kDnsServers = "ACCESS_SERVER_DNS_SERVERS";
constexpr std::string_view kDnsResolverConfig = "ACCESS_SERVER_DNS_RESOLV_CONF";
constexpr std::string_view kProjectsDataId = "ACCESS_SERVER_PROJECTS_DATA_ID";
constexpr std::string_view kRouteDataIdPrefix = "ACCESS_SERVER_ROUTE_DATA_ID_PREFIX";
constexpr std::string_view kRouteGroup = "ACCESS_SERVER_ROUTE_GROUP";
constexpr std::string_view kGrayDataId = "ACCESS_SERVER_GRAY_DATA_ID";
constexpr std::string_view kTempClusterDataId = "ACCESS_SERVER_TEMP_CLUSTER_DATA_ID";
constexpr std::string_view kNamingGroup = "ACCESS_SERVER_NAMING_GROUP";
constexpr std::string_view kZone = "ACCESS_SERVER_ZONE";
constexpr std::string_view kCluster = "ACCESS_SERVER_CLUSTER";
constexpr std::string_view kServiceName = "ACCESS_SERVER_SERVICE_NAME";
constexpr std::string_view kAdvertiseAddress = "ACCESS_SERVER_ADVERTISE_ADDRESS";
constexpr std::string_view kRegistrationListener = "ACCESS_SERVER_REGISTRATION_LISTENER";
constexpr std::string_view kRegistrationTimeout = "ACCESS_SERVER_REGISTRATION_TIMEOUT_MILLIS";
constexpr std::string_view kConfigProvider = "ACCESS_SERVER_CONFIG_PROVIDER";
constexpr std::string_view kConfigDir = "ACCESS_SERVER_CONFIG_DIR";
constexpr std::string_view kConfigPollInterval = "ACCESS_SERVER_CONFIG_POLL_INTERVAL_MILLIS";
constexpr std::string_view kNacosServers = "NACOS_SERVER_ADDRESSES";
constexpr std::string_view kNacosHttpPort = "NACOS_HTTP_PORT";
constexpr std::string_view kNacosGrpcPort = "NACOS_GRPC_PORT";
constexpr std::string_view kNacosNamespace = "NACOS_NAMESPACE";
constexpr std::string_view kNacosTenant = "NACOS_TENANT";
constexpr std::string_view kNacosUsername = "NACOS_USERNAME";
constexpr std::string_view kNacosPassword = "NACOS_PASSWORD";
constexpr std::string_view kNacosClientVersion = "NACOS_CLIENT_VERSION";
constexpr std::string_view kCatAppKey = "CAT_APP_KEY";
constexpr std::string_view kCatHostname = "CAT_HOSTNAME";
constexpr std::string_view kCatIp = "CAT_IP";
constexpr std::string_view kCatRouters = "CAT_ROUTER_ADDRESSES";
constexpr std::string_view kCatCollectors = "CAT_COLLECTOR_ADDRESSES";
constexpr std::size_t kMaxUpstreamTlsCaFileBytes = 4096;
constexpr std::size_t kMaxDnsResolverConfigPathBytes = 4096;
constexpr std::size_t kMaxConfigDirPathBytes = 4096;
constexpr std::uint64_t kMinConfigPollIntervalMillis = 100;
constexpr std::uint64_t kMaxConfigPollIntervalMillis = 3600000;
constexpr std::uint64_t kMinUpstreamConnectTimeoutMillis = 10;
constexpr std::uint64_t kMaxUpstreamConnectTimeoutMillis = 60000;
constexpr std::size_t kMinUpstreamCircuitBreakerMaxFails = 1;
constexpr std::size_t kMaxUpstreamCircuitBreakerMaxFails = 100000;
constexpr std::uint64_t kMinUpstreamCircuitBreakerFailTimeoutMillis = 100;
constexpr std::uint64_t kMaxUpstreamCircuitBreakerFailTimeoutMillis = 3600000;
constexpr std::uint64_t kMaxHappyEyeballsDelayMillis = 2000;
constexpr std::size_t kMinActivationTokenBytes = 32;
constexpr std::size_t kMaxActivationTokenBytes = 512;
constexpr std::size_t kMaxRegistrationClusterBytes = 255;

struct Entry {
    std::string key;
    std::string value;
    std::size_t line = 0;
};

AccessServerConfigError error(AccessServerConfigErrorCode code, std::size_t line, std::string_view key,
                              std::string detail) {
    return AccessServerConfigError{
            .code = code,
            .line = line,
            .key = std::string(key),
            .detail = std::move(detail),
    };
}

// Two listeners conflict when they share a port and either bind the same
// address or one of them binds the wildcard address (which covers the other).
bool conflicting_endpoints(const net::SocketAddress &a, const net::SocketAddress &b) noexcept {
    return a.port() == b.port() && (a.ip() == b.ip() || a.ip().is_unspecified() || b.ip().is_unspecified());
}

std::string_view trim(std::string_view value) noexcept {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t' || value.front() == '\r')) {
        value.remove_prefix(1);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r')) {
        value.remove_suffix(1);
    }
    return value;
}

bool is_header_token(std::string_view value) noexcept {
    return !value.empty() && std::all_of(value.begin(), value.end(), [](const unsigned char character) {
        return (character >= '0' && character <= '9') || (character >= 'A' && character <= 'Z') ||
               (character >= 'a' && character <= 'z') || character == '!' || character == '#' || character == '$' ||
               character == '%' || character == '&' || character == '\'' || character == '*' || character == '+' ||
               character == '-' || character == '.' || character == '^' || character == '_' || character == '`' ||
               character == '|' || character == '~';
    });
}

bool valid_registration_cluster_name(std::string_view value) noexcept {
    return !value.empty() && value.size() <= kMaxRegistrationClusterBytes &&
           std::all_of(value.begin(), value.end(), [](const unsigned char character) {
               return (character >= '0' && character <= '9') || (character >= 'A' && character <= 'Z') ||
                      (character >= 'a' && character <= 'z') || character == '-' || character == '_';
           });
}

std::expected<std::vector<Entry>, AccessServerConfigError> parse_entries(std::string_view input) {
    std::vector<Entry> entries;
    std::set<std::string, std::less<>> keys;
    std::size_t line_number = 0;
    while (!input.empty()) {
        ++line_number;
        const std::size_t newline = input.find('\n');
        std::string_view line = newline == std::string_view::npos ? input : input.substr(0, newline);
        input = newline == std::string_view::npos ? std::string_view{} : input.substr(newline + 1);
        line = trim(line);
        if (line.empty() || line.front() == '#') {
            continue;
        }
        const std::size_t equals = line.find('=');
        if (equals == std::string_view::npos) {
            return std::unexpected(
                    error(AccessServerConfigErrorCode::InvalidSyntax, line_number, {}, "expected KEY=VALUE"));
        }
        const std::string_view key = trim(line.substr(0, equals));
        const std::string_view value = trim(line.substr(equals + 1));
        if (key.empty()) {
            return std::unexpected(
                    error(AccessServerConfigErrorCode::InvalidSyntax, line_number, {}, "setting name is empty"));
        }
        if (!keys.emplace(key).second) {
            return std::unexpected(error(AccessServerConfigErrorCode::DuplicateKey, line_number, key,
                                         "setting is defined more than once"));
        }
        entries.push_back(Entry{
                .key = std::string(key),
                .value = std::string(value),
                .line = line_number,
        });
    }
    return entries;
}

template<typename T>
bool parse_unsigned(std::string_view input, T &output) noexcept {
    if (input.empty()) {
        return false;
    }
    T value = 0;
    const auto parsed = std::from_chars(input.data(), input.data() + input.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != input.data() + input.size()) {
        return false;
    }
    output = value;
    return true;
}

bool parse_boolean(std::string_view input, bool &output) noexcept {
    if (input == "true") {
        output = true;
        return true;
    }
    if (input == "false") {
        output = false;
        return true;
    }
    return false;
}

bool valid_instance_id(std::string_view value) noexcept {
    return !value.empty() && value.size() <= 255 &&
           std::all_of(value.begin(), value.end(), [](unsigned char character) {
               return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
                      (character >= '0' && character <= '9') || character == '-' || character == '_' ||
                      character == '.' || character == ':';
           });
}

bool valid_activation_token(std::string_view value) noexcept {
    return value.size() >= kMinActivationTokenBytes && value.size() <= kMaxActivationTokenBytes &&
           std::all_of(value.begin(), value.end(),
                       [](unsigned char character) { return character >= 0x21U && character <= 0x7eU; });
}

std::expected<std::vector<Cidr>, AccessServerConfigError> parse_trusted_proxy_cidrs(std::string_view input,
                                                                                    std::size_t line) {
    std::vector<Cidr> output;
    if (input.empty()) {
        return output;
    }
    while (true) {
        const std::size_t comma = input.find(',');
        const std::string_view item = trim(comma == std::string_view::npos ? input : input.substr(0, comma));
        auto cidr = Cidr::parse_strict(item, kTrustedProxyCidrs);
        if (!cidr) {
            return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, line, kTrustedProxyCidrs,
                                         "expected comma-separated strict IPv4 or IPv6 CIDRs"));
        }
        output.push_back(*cidr);
        if (output.size() > kMaxTrustedProxyCidrs) {
            return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, line, kTrustedProxyCidrs,
                                         "trusted proxy CIDR list exceeds 64 entries"));
        }
        if (comma == std::string_view::npos) {
            break;
        }
        input.remove_prefix(comma + 1);
        if (input.empty()) {
            return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, line, kTrustedProxyCidrs,
                                         "trusted proxy CIDR list contains an empty entry"));
        }
    }
    return output;
}

std::expected<std::pair<net::IpAddress, std::uint16_t>, AccessServerConfigError>
parse_cat_endpoint(std::string_view text, std::size_t line, std::string_view key) {
    text = trim(text);
    std::string_view host;
    std::string_view port_text;
    if (text.starts_with('[')) {
        const std::size_t bracket = text.find(']');
        if (bracket == std::string_view::npos || bracket + 1 >= text.size() || text[bracket + 1] != ':') {
            return std::unexpected(
                    error(AccessServerConfigErrorCode::InvalidValue, line, key, "expected IP:port or [IPv6]:port"));
        }
        host = text.substr(1, bracket - 1);
        port_text = text.substr(bracket + 2);
    } else {
        const std::size_t colon = text.rfind(':');
        if (colon == std::string_view::npos || text.substr(0, colon).find(':') != std::string_view::npos) {
            return std::unexpected(
                    error(AccessServerConfigErrorCode::InvalidValue, line, key, "expected IP:port or [IPv6]:port"));
        }
        host = text.substr(0, colon);
        port_text = text.substr(colon + 1);
    }

    net::IpAddress address;
    std::uint16_t port = 0;
    if (!net::IpAddress::parse(host, address) || address.is_unspecified() || address.is_multicast() ||
        !parse_unsigned(port_text, port) || port == 0) {
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, line, key,
                                     "expected a specified unicast IP and non-zero port"));
    }
    return std::pair(address, port);
}

std::expected<void, AccessServerConfigError> parse_cat_endpoints(std::string_view value, std::size_t line,
                                                                 std::string_view key, bool routers,
                                                                 cat::CatClientConfigParams &params) {
    if (value.empty()) {
        return {};
    }
    while (true) {
        const std::size_t separator = value.find(',');
        const std::string_view item = separator == std::string_view::npos ? value : value.substr(0, separator);
        auto endpoint = parse_cat_endpoint(item, line, key);
        if (!endpoint) {
            return std::unexpected(std::move(endpoint.error()));
        }
        if (routers) {
            params.routers.push_back(cat::CatRouterEndpoint{
                    .host = endpoint->first.to_string(),
                    .port = endpoint->second,
            });
        } else {
            params.bootstrap_collectors.emplace_back(endpoint->first, endpoint->second);
        }
        if (separator == std::string_view::npos) {
            break;
        }
        value.remove_prefix(separator + 1);
        if (value.empty()) {
            return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, line, key,
                                         "empty endpoint in comma-separated list"));
        }
    }
    return {};
}

std::expected<std::vector<std::string>, AccessServerConfigError> parse_nacos_servers(std::string_view input,
                                                                                     std::size_t line) {
    std::vector<std::string> servers;
    while (!input.empty()) {
        const std::size_t comma = input.find(',');
        const std::string_view token = trim(comma == std::string_view::npos ? input : input.substr(0, comma));
        net::IpAddress address;
        if (token.empty() || !net::IpAddress::parse(token, address)) {
            return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, line, kNacosServers,
                                         "expected a comma-separated list of IP literals"));
        }
        servers.push_back(address.to_string());
        input = comma == std::string_view::npos ? std::string_view{} : input.substr(comma + 1);
    }
    return servers;
}

std::expected<dns::DnsNameserverList, AccessServerConfigError> parse_dns_nameservers(std::string_view input,
                                                                                     std::size_t line) {
    dns::DnsNameserverList nameservers;
    if (input.empty()) {
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, line, kDnsServers,
                                     "DNS override requires at least one nameserver IP literal"));
    }
    while (true) {
        const std::size_t comma = input.find(',');
        const std::string_view token = trim(comma == std::string_view::npos ? input : input.substr(0, comma));
        net::IpAddress address;
        if (token.empty() || !net::IpAddress::parse(token, address) || address.is_unspecified() ||
            address.is_multicast()) {
            return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, line, kDnsServers,
                                         "expected up to three specified unicast IP literals"));
        }
        if (!nameservers.add(net::SocketAddress(address, 53))) {
            return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, line, kDnsServers,
                                         "DNS nameserver list exceeds three entries"));
        }
        if (comma == std::string_view::npos) {
            break;
        }
        input.remove_prefix(comma + 1);
        if (input.empty()) {
            return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, line, kDnsServers,
                                         "DNS nameserver list contains an empty entry"));
        }
    }
    return nameservers;
}

AccessServerConfigError nacos_error(const nacos::NacosConfigError &source) {
    std::string detail = "invalid Nacos client configuration";
    if (source.code == nacos::NacosConfigErrorCode::EmptyServerList) {
        return error(AccessServerConfigErrorCode::MissingRequiredKey, 0, kNacosServers, "required setting is missing");
    }
    if (source.code == nacos::NacosConfigErrorCode::EmptyUsername ||
        source.code == nacos::NacosConfigErrorCode::EmptyPassword) {
        detail = "NACOS_USERNAME and NACOS_PASSWORD must both be empty or both be set";
    }
    return error(AccessServerConfigErrorCode::InvalidNacosConfig, 0, kNacosServers, std::move(detail));
}

} // namespace

AccessServerConfig::AccessServerConfig(
        net::SocketAddress tls_listen_address, AccessHttpListenerOptions tls_http_server_options,
        bool plain_listen_enabled, net::SocketAddress plain_listen_address,
        AccessHttpListenerOptions plain_http_server_options, net::SocketAddress metrics_listen_address,
        AccessActivationEndpointOptions activation_endpoint_options, std::chrono::milliseconds initial_config_timeout,
        std::size_t default_max_request_body_size, std::size_t default_max_response_body_size, bool test_mode,
        bool edge_function_fail_close, std::size_t edge_function_body_prefix_bytes,
        ClientMetadataResolverOptions client_metadata_options, std::string network_entry,
        std::string access_log_directory, bool json_access_log_enabled,
        UpstreamTlsClientPolicy upstream_tls_client_policy, std::chrono::milliseconds upstream_connect_timeout,
        ProxyHappyEyeballsPolicy happy_eyeballs_policy, AccessDnsMode dns_mode, std::string dns_resolver_config_path,
        dns::DnsNameserverList dns_override_nameservers, std::optional<cat::CatClientConfig> cat_config,
        AccessConfigProvider config_provider, std::string config_dir, std::chrono::milliseconds config_poll_interval,
        std::optional<nacos::NacosClientConfig> nacos_config, AccessConfigWatcherOptions watcher_options,
        GrayConfigWatcherOptions gray_watcher_options, TempClusterConfigWatcherOptions temp_cluster_watcher_options,
        bool edge_functions_enabled, EdgeFunctionsWatcherOptions edge_functions_watcher_options,
        TlsCertificateWatcherOptions tls_certificate_watcher_options,
        AccessServiceDiscoveryOptions service_discovery_options,
        AccessInstanceRegistrationOptions instance_registration_options,
        AccessRegistrationListener registration_listener) noexcept :
    tls_listen_address_(std::move(tls_listen_address)), tls_http_server_options_(std::move(tls_http_server_options)),
    plain_listen_enabled_(plain_listen_enabled), plain_listen_address_(std::move(plain_listen_address)),
    plain_http_server_options_(std::move(plain_http_server_options)),
    metrics_listen_address_(std::move(metrics_listen_address)),
    activation_endpoint_options_(std::move(activation_endpoint_options)),
    initial_config_timeout_(initial_config_timeout), default_max_request_body_size_(default_max_request_body_size),
    default_max_response_body_size_(default_max_response_body_size), test_mode_(test_mode),
    edge_function_fail_close_(edge_function_fail_close),
    edge_function_body_prefix_bytes_(edge_function_body_prefix_bytes),
    client_metadata_options_(std::move(client_metadata_options)), network_entry_(std::move(network_entry)),
    access_log_directory_(std::move(access_log_directory)), json_access_log_enabled_(json_access_log_enabled),
    upstream_tls_client_policy_(std::move(upstream_tls_client_policy)),
    upstream_connect_timeout_(upstream_connect_timeout), happy_eyeballs_policy_(happy_eyeballs_policy),
    dns_mode_(dns_mode), dns_resolver_config_path_(std::move(dns_resolver_config_path)),
    dns_override_nameservers_(std::move(dns_override_nameservers)), cat_config_(std::move(cat_config)),
    config_provider_(config_provider), config_dir_(std::move(config_dir)), config_poll_interval_(config_poll_interval),
    nacos_config_(std::move(nacos_config)), watcher_options_(std::move(watcher_options)),
    gray_watcher_options_(std::move(gray_watcher_options)),
    temp_cluster_watcher_options_(std::move(temp_cluster_watcher_options)),
    edge_functions_enabled_(edge_functions_enabled),
    edge_functions_watcher_options_(std::move(edge_functions_watcher_options)),
    tls_certificate_watcher_options_(std::move(tls_certificate_watcher_options)),
    service_discovery_options_(std::move(service_discovery_options)),
    instance_registration_options_(std::move(instance_registration_options)),
    registration_listener_(registration_listener) {}

std::expected<AccessServerConfig, AccessServerConfigError> AccessServerConfig::load_from_file(std::string_view path) {
    std::ifstream input(std::string(path), std::ios::binary);
    if (!input) {
        return std::unexpected(
                error(AccessServerConfigErrorCode::OpenFailed, 0, {}, "failed to open configuration file"));
    }
    std::string contents{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    if (input.bad()) {
        return std::unexpected(
                error(AccessServerConfigErrorCode::ReadFailed, 0, {}, "failed to read configuration file"));
    }
    return load_from_string(contents);
}

std::expected<AccessServerConfig, AccessServerConfigError>
AccessServerConfig::load_from_string(std::string_view input) {
    auto entries = parse_entries(input);
    if (!entries) {
        return std::unexpected(std::move(entries.error()));
    }

    net::IpAddress tls_listen_ip = net::IpAddress::any_v4();
    std::uint16_t tls_listen_port = 8443;
    bool tls_enabled = true;
    bool http3_enabled = true;
    bool http3_setting_present = false;
    bool plain_listen_enabled = true;
    net::IpAddress plain_listen_ip = net::IpAddress::any_v4();
    std::uint16_t plain_listen_port = 8000;
    std::optional<net::IpAddress> metrics_ip;
    std::optional<std::uint16_t> metrics_port;
    AccessActivationEndpointOptions activation_endpoint_options;
    std::uint64_t timeout_millis = 60000;
    std::size_t max_request_body = 400U << 20U;
    std::size_t max_response_body = 600U << 20U;
    bool test_mode = false;
    bool edge_function_fail_close = false;
    std::size_t edge_function_body_prefix_bytes = kDefaultEdgeFunctionBodyPrefixBytes;
    bool edge_functions_enabled = true;
    EdgeFunctionsWatcherOptions edge_functions_options;
    bool edge_function_data_id_settings_present = false;
    ClientMetadataResolverOptions client_metadata_options;
    std::string network_entry;
    std::string access_log_directory{kDefaultAccessLogDirectory};
    bool json_access_log_enabled = false;
    UpstreamTlsClientPolicy upstream_tls_client_policy;
    std::uint64_t upstream_connect_timeout_millis = 3000;
    bool upstream_circuit_breaker_enabled = false;
    std::size_t upstream_circuit_breaker_max_fails = kDefaultUpstreamCircuitMaxFails;
    std::uint64_t upstream_circuit_breaker_fail_timeout_millis =
            static_cast<std::uint64_t>(kDefaultUpstreamCircuitFailTimeout.count());
    bool upstream_circuit_breaker_max_fails_present = false;
    bool upstream_circuit_breaker_fail_timeout_present = false;
    std::uint64_t happy_eyeballs_delay_millis = 250;
    ProxyHappyEyeballsPolicy happy_eyeballs_policy;
    AccessDnsMode dns_mode = AccessDnsMode::System;
    std::string dns_resolver_config_path = "/etc/resolv.conf";
    dns::DnsNameserverList dns_override_nameservers;
    bool dns_servers_present = false;
    bool dns_resolver_config_present = false;
    cat::CatClientConfigParams cat_params{
            .thread_group_name = "access-server-cat",
            .thread_id = "0",
            .thread_name = "cat-sender",
    };
    bool cat_setting_present = false;
    AccessConfigProvider config_provider = AccessConfigProvider::Nacos;
    std::string config_dir;
    std::uint64_t config_poll_interval_millis = 2000;
    bool config_poll_interval_present = false;
    nacos::NacosClientConfigParams nacos_params;
    nacos_params.namespace_id = "public";
    AccessConfigWatcherOptions watcher_options;
    GrayConfigWatcherOptions gray_options;
    TempClusterConfigWatcherOptions temp_cluster_options;
    TlsCertificateWatcherOptions tls_certificate_options;
    AccessServiceDiscoveryOptions service_discovery_options;
    AccessInstanceRegistrationOptions instance_registration_options;
    std::string registration_cluster_component;
    std::optional<AccessRegistrationListener> registration_listener;
    std::uint64_t registration_timeout_millis = 10000;

    for (const Entry &entry: *entries) {
        const std::string_view value = entry.value;
        if (entry.key == kLegacyListenAddress || entry.key == kLegacyListenPort) {
            return std::unexpected(error(AccessServerConfigErrorCode::UnknownKey, entry.line, entry.key,
                                         "ACCESS_SERVER_LISTEN_* was replaced by ACCESS_SERVER_TLS_LISTEN_* and "
                                         "ACCESS_SERVER_PLAIN_LISTEN_*"));
        } else if (entry.key == kTlsListenAddress) {
            if (!net::IpAddress::parse(value, tls_listen_ip) || tls_listen_ip.is_multicast()) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected a non-multicast IP literal"));
            }
        } else if (entry.key == kTlsListenPort) {
            if (!parse_unsigned(value, tls_listen_port) || tls_listen_port == 0) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected a port in range 1..65535"));
            }
        } else if (entry.key == kTlsEnabled) {
            if (!parse_boolean(value, tls_enabled)) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected true or false"));
            }
        } else if (entry.key == kTlsCertificatesDataIdSetting) {
            tls_certificate_options.data_id = entry.value;
        } else if (entry.key == kTlsCertificatesGroupSetting) {
            tls_certificate_options.group = entry.value;
        } else if (entry.key == kHttp3Enabled) {
            if (!parse_boolean(value, http3_enabled)) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected true or false"));
            }
            http3_setting_present = true;
        } else if (entry.key == kPlainListenEnabled) {
            if (!parse_boolean(value, plain_listen_enabled)) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected true or false"));
            }
        } else if (entry.key == kPlainListenAddress) {
            if (!net::IpAddress::parse(value, plain_listen_ip) || plain_listen_ip.is_multicast()) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected a non-multicast IP literal"));
            }
        } else if (entry.key == kPlainListenPort) {
            if (!parse_unsigned(value, plain_listen_port) || plain_listen_port == 0) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected a port in range 1..65535"));
            }
        } else if (entry.key == kMetricsListenAddress) {
            net::IpAddress address;
            if (!net::IpAddress::parse(value, address) || address.is_multicast()) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected a non-multicast IP literal"));
            }
            metrics_ip = address;
        } else if (entry.key == kMetricsListenPort) {
            std::uint16_t port = 0;
            if (!parse_unsigned(value, port) || port == 0) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected a port in range 1..65535"));
            }
            metrics_port = port;
        } else if (entry.key == kActivationEvidenceEnabled) {
            if (!parse_boolean(value, activation_endpoint_options.enabled)) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected true or false"));
            }
        } else if (entry.key == kActivationInstanceId) {
            activation_endpoint_options.instance_id = entry.value;
        } else if (entry.key == kActivationToken) {
            activation_endpoint_options.bearer_token = entry.value;
        } else if (entry.key == kInitialConfigTimeout) {
            if (!parse_unsigned(value, timeout_millis) ||
                timeout_millis > static_cast<std::uint64_t>(std::chrono::milliseconds::max().count())) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected a non-negative millisecond duration"));
            }
        } else if (entry.key == kMaxRequestBody) {
            if (!parse_unsigned(value, max_request_body)) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected a non-negative byte count"));
            }
        } else if (entry.key == kMaxResponseBody) {
            if (!parse_unsigned(value, max_response_body)) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected a non-negative byte count"));
            }
        } else if (entry.key == kTestMode) {
            if (!parse_boolean(value, test_mode)) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected true or false"));
            }
        } else if (entry.key == kEdgeFunctionFailClose) {
            if (!parse_boolean(value, edge_function_fail_close)) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected true or false"));
            }
        } else if (entry.key == kEdgeFunctionBodyPrefixBytes) {
            if (!parse_unsigned(value, edge_function_body_prefix_bytes)) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected a non-negative byte count"));
            }
        } else if (entry.key == kEdgeFunctionsEnabled) {
            if (!parse_boolean(value, edge_functions_enabled)) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected true or false"));
            }
        } else if (entry.key == kEdgeFunctionsDataId) {
            edge_functions_options.index_data_id = entry.value;
            edge_function_data_id_settings_present = true;
        } else if (entry.key == kEdgeFunctionScriptDataIdPrefix) {
            edge_functions_options.script_data_id_prefix = entry.value;
            edge_function_data_id_settings_present = true;
        } else if (entry.key == kClientMetadataMode) {
            if (value == "direct") {
                client_metadata_options.mode = ClientMetadataMode::Direct;
            } else if (value == "trusted_proxy") {
                client_metadata_options.mode = ClientMetadataMode::TrustedProxy;
            } else if (value == "legacy_headers") {
                client_metadata_options.mode = ClientMetadataMode::LegacyHeaders;
            } else {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected direct, trusted_proxy, or legacy_headers"));
            }
        } else if (entry.key == kTrustedProxyCidrs) {
            auto parsed = parse_trusted_proxy_cidrs(value, entry.line);
            if (!parsed) {
                return std::unexpected(std::move(parsed.error()));
            }
            client_metadata_options.trusted_proxy_cidrs = std::move(*parsed);
        } else if (entry.key == kNetworkEntry) {
            // The value becomes an X-Entry header value, so it must be a
            // token and stay within the gray-match entry byte limit.
            if (value.empty() || value.size() > kMaxNetworkEntryBytes || !is_header_token(value)) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected a header token of at most 64 bytes (e.g. internet, vdi, "
                                             "desktop)"));
            }
            network_entry = entry.value;
        } else if (entry.key == kAccessLogDirectory) {
            if (value.find('\0') != std::string_view::npos) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected a directory path"));
            }
            access_log_directory = entry.value;
        } else if (entry.key == kJsonAccessLogEnabled) {
            if (!parse_boolean(value, json_access_log_enabled)) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected true or false"));
            }
        } else if (entry.key == kUpstreamTlsMode) {
            if (value == "legacy_insecure") {
                upstream_tls_client_policy.verification = UpstreamTlsVerificationMode::LegacyInsecure;
            } else if (value == "system_ca") {
                upstream_tls_client_policy.verification = UpstreamTlsVerificationMode::SystemCa;
            } else if (value == "custom_ca") {
                upstream_tls_client_policy.verification = UpstreamTlsVerificationMode::CustomCa;
            } else {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected legacy_insecure, system_ca, or custom_ca"));
            }
        } else if (entry.key == kUpstreamTlsCaFile) {
            if (value.size() > kMaxUpstreamTlsCaFileBytes || value.find('\0') != std::string_view::npos) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected a path no longer than 4096 bytes"));
            }
            upstream_tls_client_policy.ca_file = entry.value;
        } else if (entry.key == kUpstreamConnectTimeout) {
            if (!parse_unsigned(value, upstream_connect_timeout_millis) ||
                upstream_connect_timeout_millis < kMinUpstreamConnectTimeoutMillis ||
                upstream_connect_timeout_millis > kMaxUpstreamConnectTimeoutMillis) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected milliseconds in range 10..60000"));
            }
        } else if (entry.key == kUpstreamCircuitBreakerEnabled) {
            if (!parse_boolean(value, upstream_circuit_breaker_enabled)) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected true or false"));
            }
        } else if (entry.key == kUpstreamCircuitBreakerMaxFails) {
            if (!parse_unsigned(value, upstream_circuit_breaker_max_fails) ||
                upstream_circuit_breaker_max_fails < kMinUpstreamCircuitBreakerMaxFails ||
                upstream_circuit_breaker_max_fails > kMaxUpstreamCircuitBreakerMaxFails) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected a failure count in range 1..100000"));
            }
            upstream_circuit_breaker_max_fails_present = true;
        } else if (entry.key == kUpstreamCircuitBreakerFailTimeout) {
            if (!parse_unsigned(value, upstream_circuit_breaker_fail_timeout_millis) ||
                upstream_circuit_breaker_fail_timeout_millis < kMinUpstreamCircuitBreakerFailTimeoutMillis ||
                upstream_circuit_breaker_fail_timeout_millis > kMaxUpstreamCircuitBreakerFailTimeoutMillis) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected milliseconds in range 100..3600000"));
            }
            upstream_circuit_breaker_fail_timeout_present = true;
        } else if (entry.key == kHappyEyeballsEnabled) {
            if (!parse_boolean(value, happy_eyeballs_policy.enabled)) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected true or false"));
            }
        } else if (entry.key == kHappyEyeballsDelay) {
            if (!parse_unsigned(value, happy_eyeballs_delay_millis) ||
                happy_eyeballs_delay_millis <
                        static_cast<std::uint64_t>(net::kHappyEyeballsMinimumConnectionAttemptDelay.count()) ||
                happy_eyeballs_delay_millis > kMaxHappyEyeballsDelayMillis) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected milliseconds in range 10..2000"));
            }
        } else if (entry.key == kHappyEyeballsMaxConcurrent) {
            if (!parse_unsigned(value, happy_eyeballs_policy.max_concurrent_attempts) ||
                happy_eyeballs_policy.max_concurrent_attempts == 0 ||
                happy_eyeballs_policy.max_concurrent_attempts > net::kHappyEyeballsMaxConcurrentAttempts) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected an attempt count in range 1..4"));
            }
        } else if (entry.key == kHappyEyeballsFirstFamily) {
            if (!parse_unsigned(value, happy_eyeballs_policy.first_address_family_count) ||
                happy_eyeballs_policy.first_address_family_count == 0 ||
                happy_eyeballs_policy.first_address_family_count > net::kHappyEyeballsMaxAddresses) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected an address count in range 1..16"));
            }
        } else if (entry.key == kHappyEyeballsAddressPolicy) {
            if (value == "v6_first") {
                happy_eyeballs_policy.address_policy = net::HappyEyeballsAddressPolicy::V6First;
            } else if (value == "v4_first") {
                happy_eyeballs_policy.address_policy = net::HappyEyeballsAddressPolicy::V4First;
            } else {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected v6_first or v4_first"));
            }
        } else if (entry.key == kDnsMode) {
            if (value == "system") {
                dns_mode = AccessDnsMode::System;
            } else if (value == "override") {
                dns_mode = AccessDnsMode::Override;
            } else {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected system or override"));
            }
        } else if (entry.key == kDnsServers) {
            auto parsed = parse_dns_nameservers(value, entry.line);
            if (!parsed) {
                return std::unexpected(std::move(parsed.error()));
            }
            dns_override_nameservers = *parsed;
            dns_servers_present = true;
        } else if (entry.key == kDnsResolverConfig) {
            if (value.empty() || value.size() > kMaxDnsResolverConfigPathBytes ||
                value.find('\0') != std::string_view::npos) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected a non-empty path no longer than 4096 bytes"));
            }
            dns_resolver_config_path = entry.value;
            dns_resolver_config_present = true;
        } else if (entry.key == kProjectsDataId) {
            watcher_options.project_list_data_id = entry.value;
        } else if (entry.key == kRouteDataIdPrefix) {
            watcher_options.project_route_data_id_prefix = entry.value;
        } else if (entry.key == kRouteGroup) {
            watcher_options.project_route_group = entry.value;
        } else if (entry.key == kGrayDataId) {
            gray_options.data_id = entry.value;
        } else if (entry.key == kTempClusterDataId) {
            temp_cluster_options.data_id = entry.value;
        } else if (entry.key == kNamingGroup) {
            service_discovery_options.group = entry.value;
            gray_options.group = entry.value;
            temp_cluster_options.group = entry.value;
            instance_registration_options.group = entry.value;
        } else if (entry.key == kZone) {
            service_discovery_options.zone = entry.value;
        } else if (entry.key == kCluster) {
            registration_cluster_component = entry.value;
        } else if (entry.key == kServiceName) {
            instance_registration_options.service_name = entry.value;
        } else if (entry.key == kAdvertiseAddress) {
            net::IpAddress address;
            if (!net::IpAddress::parse(value, address) || address.is_unspecified() || address.is_multicast()) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected a concrete non-multicast IP literal"));
            }
            instance_registration_options.advertise_address = address;
        } else if (entry.key == kRegistrationListener) {
            if (value == "plain") {
                registration_listener = AccessRegistrationListener::Plain;
            } else if (value == "tls") {
                registration_listener = AccessRegistrationListener::Tls;
            } else {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected plain or tls"));
            }
        } else if (entry.key == kRegistrationTimeout) {
            if (!parse_unsigned(value, registration_timeout_millis) || registration_timeout_millis == 0 ||
                registration_timeout_millis > 60000) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected milliseconds in range 1..60000"));
            }
        } else if (entry.key == kConfigProvider) {
            if (value == "nacos") {
                config_provider = AccessConfigProvider::Nacos;
            } else if (value == "file") {
                config_provider = AccessConfigProvider::File;
            } else {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected nacos or file"));
            }
        } else if (entry.key == kConfigDir) {
            if (value.empty() || value.size() > kMaxConfigDirPathBytes || value.find('\0') != std::string_view::npos) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected a non-empty directory path no longer than 4096 bytes"));
            }
            config_dir = entry.value;
        } else if (entry.key == kConfigPollInterval) {
            if (!parse_unsigned(value, config_poll_interval_millis) ||
                (config_poll_interval_millis != 0 && (config_poll_interval_millis < kMinConfigPollIntervalMillis ||
                                                      config_poll_interval_millis > kMaxConfigPollIntervalMillis))) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected 0 or milliseconds in range 100..3600000"));
            }
            config_poll_interval_present = true;
        } else if (entry.key == kNacosServers) {
            auto parsed = parse_nacos_servers(value, entry.line);
            if (!parsed) {
                return std::unexpected(std::move(parsed.error()));
            }
            nacos_params.server_hosts = std::move(*parsed);
        } else if (entry.key == kNacosHttpPort) {
            if (!parse_unsigned(value, nacos_params.http_port) || nacos_params.http_port == 0) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected a port in range 1..65535"));
            }
        } else if (entry.key == kNacosGrpcPort) {
            if (!parse_unsigned(value, nacos_params.grpc_port) || nacos_params.grpc_port == 0) {
                return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, entry.line, entry.key,
                                             "expected a port in range 1..65535"));
            }
        } else if (entry.key == kNacosNamespace) {
            nacos_params.namespace_id = entry.value;
        } else if (entry.key == kNacosTenant) {
            nacos_params.tenant = entry.value;
        } else if (entry.key == kNacosUsername) {
            nacos_params.username = entry.value;
        } else if (entry.key == kNacosPassword) {
            nacos_params.password = entry.value;
        } else if (entry.key == kNacosClientVersion) {
            nacos_params.client_version = entry.value;
        } else if (entry.key == kCatAppKey) {
            cat_params.app_key = entry.value;
            cat_setting_present = cat_setting_present || !entry.value.empty();
        } else if (entry.key == kCatHostname) {
            cat_params.hostname = entry.value;
            cat_setting_present = cat_setting_present || !entry.value.empty();
        } else if (entry.key == kCatIp) {
            cat_params.ip = entry.value;
            cat_setting_present = cat_setting_present || !entry.value.empty();
        } else if (entry.key == kCatRouters || entry.key == kCatCollectors) {
            auto parsed = parse_cat_endpoints(value, entry.line, entry.key, entry.key == kCatRouters, cat_params);
            if (!parsed) {
                return std::unexpected(std::move(parsed.error()));
            }
            cat_setting_present = cat_setting_present || !entry.value.empty();
        } else {
            return std::unexpected(error(AccessServerConfigErrorCode::UnknownKey, entry.line, entry.key,
                                         "unknown access-server setting"));
        }
    }

    // Edge functions share the project-route group (AccessConfig.h: "same
    // group as project routes"): ACCESS_SERVER_ROUTE_GROUP moves both, and
    // the file-mode layout derives its document keys from the same source so
    // they always match this subscription.
    edge_functions_options.group = watcher_options.project_route_group;
    if (!edge_functions_enabled && edge_function_data_id_settings_present) {
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kEdgeFunctionsEnabled,
                                     "edge-function data ID settings are only valid when edge functions are "
                                     "enabled"));
    }
    if (watcher_options.project_list_data_id.empty() || watcher_options.project_route_data_id_prefix.empty() ||
        watcher_options.project_route_group.empty() || gray_options.data_id.empty() || gray_options.group.empty() ||
        temp_cluster_options.data_id.empty() || temp_cluster_options.group.empty() ||
        edge_functions_options.index_data_id.empty() || edge_functions_options.group.empty() ||
        edge_functions_options.script_data_id_prefix.empty() || tls_certificate_options.data_id.empty() ||
        tls_certificate_options.group.empty() || service_discovery_options.group.empty()) {
        return std::unexpected(
                error(AccessServerConfigErrorCode::InvalidValue, 0, {}, "Nacos data IDs and groups must be non-empty"));
    }
    if (!http3_setting_present) {
        http3_enabled = tls_enabled;
    }
    if (!tls_enabled && http3_enabled) {
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kHttp3Enabled,
                                     "HTTP/3 requires ACCESS_SERVER_TLS_ENABLED=true"));
    }
    const net::SocketAddress tls_address(tls_listen_ip, tls_listen_port);
    const net::SocketAddress plain_address(plain_listen_ip, plain_listen_port);
    if (!tls_enabled && !plain_listen_enabled) {
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kTlsEnabled,
                                     "at least one of the TLS or plaintext HTTP listener must be enabled"));
    }
    const AccessRegistrationListener selected_registration_listener = registration_listener.value_or(
            plain_listen_enabled ? AccessRegistrationListener::Plain : AccessRegistrationListener::Tls);
    if (selected_registration_listener == AccessRegistrationListener::Plain && !plain_listen_enabled) {
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kRegistrationListener,
                                     "plain registration listener requires plaintext HTTP to be enabled"));
    }
    if (selected_registration_listener == AccessRegistrationListener::Tls && !tls_enabled) {
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kRegistrationListener,
                                     "TLS registration listener requires TLS HTTP to be enabled"));
    }
    if (instance_registration_options.service_name.empty() ||
        instance_registration_options.service_name.size() > 1024) {
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kServiceName,
                                     "service name must contain 1..1024 bytes"));
    }
    if (!service_discovery_options.zone.empty() && !valid_registration_cluster_name(service_discovery_options.zone)) {
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kZone,
                                     "zone must contain 1..255 bytes using [A-Za-z0-9_-]"));
    }
    const std::string_view cluster_component = !registration_cluster_component.empty()
                                                       ? std::string_view(registration_cluster_component)
                                                       : std::string_view(network_entry);
    if (cluster_component.empty()) {
        instance_registration_options.cluster_name =
                service_discovery_options.zone.empty() ? "DEFAULT" : service_discovery_options.zone;
    } else if (service_discovery_options.zone.empty()) {
        instance_registration_options.cluster_name = std::string(cluster_component);
    } else {
        instance_registration_options.cluster_name = service_discovery_options.zone;
        instance_registration_options.cluster_name.push_back('-');
        instance_registration_options.cluster_name.append(cluster_component);
    }
    if (!valid_registration_cluster_name(instance_registration_options.cluster_name)) {
        return std::unexpected(
                error(AccessServerConfigErrorCode::InvalidValue, 0, kCluster,
                      "registration cluster must contain 1..255 bytes using [A-Za-z0-9_-] "
                      "(set ACCESS_SERVER_CLUSTER explicitly if ACCESS_SERVER_NETWORK_ENTRY uses other token "
                      "characters)"));
    }
    instance_registration_options.timeout = std::chrono::milliseconds(registration_timeout_millis);
    if (tls_enabled && plain_listen_enabled && conflicting_endpoints(plain_address, tls_address)) {
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kPlainListenPort,
                                     "plaintext and TLS listeners must use distinct address:port"));
    }
    if (client_metadata_options.mode == ClientMetadataMode::TrustedProxy &&
        client_metadata_options.trusted_proxy_cidrs.empty()) {
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kTrustedProxyCidrs,
                                     "trusted_proxy mode requires at least one trusted proxy CIDR"));
    }
    if (client_metadata_options.mode != ClientMetadataMode::TrustedProxy &&
        !client_metadata_options.trusted_proxy_cidrs.empty()) {
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kTrustedProxyCidrs,
                                     "trusted proxy CIDRs are only valid in trusted_proxy mode"));
    }
    if (upstream_tls_client_policy.verification == UpstreamTlsVerificationMode::CustomCa &&
        upstream_tls_client_policy.ca_file.empty()) {
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kUpstreamTlsCaFile,
                                     "custom_ca mode requires a non-empty CA file path"));
    }
    if (upstream_tls_client_policy.verification != UpstreamTlsVerificationMode::CustomCa &&
        !upstream_tls_client_policy.ca_file.empty()) {
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kUpstreamTlsCaFile,
                                     "a CA file path is only valid in custom_ca mode"));
    }
    if (happy_eyeballs_policy.enabled && happy_eyeballs_delay_millis > upstream_connect_timeout_millis) {
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kHappyEyeballsDelay,
                                     "Happy Eyeballs delay must not exceed the total connect timeout"));
    }
    happy_eyeballs_policy.connection_attempt_delay = std::chrono::milliseconds(happy_eyeballs_delay_millis);
    if (upstream_circuit_breaker_enabled) {
        service_discovery_options.swrr_options.max_fails = upstream_circuit_breaker_max_fails;
        service_discovery_options.swrr_options.fail_timeout =
                std::chrono::milliseconds(upstream_circuit_breaker_fail_timeout_millis);
    } else {
        if (upstream_circuit_breaker_max_fails_present) {
            return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kUpstreamCircuitBreakerMaxFails,
                                         "upstream circuit-breaker max fails is only valid when "
                                         "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_ENABLED=true"));
        }
        if (upstream_circuit_breaker_fail_timeout_present) {
            return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0,
                                         kUpstreamCircuitBreakerFailTimeout,
                                         "upstream circuit-breaker fail timeout is only valid when "
                                         "ACCESS_SERVER_UPSTREAM_CIRCUIT_BREAKER_ENABLED=true"));
        }
        service_discovery_options.swrr_options.max_fails = 0;
        service_discovery_options.swrr_options.fail_timeout = kDefaultUpstreamCircuitFailTimeout;
    }
    if (dns_mode == AccessDnsMode::System && dns_servers_present) {
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kDnsServers,
                                     "DNS server overrides require ACCESS_SERVER_DNS_MODE=override"));
    }
    if (dns_mode == AccessDnsMode::Override && !dns_servers_present) {
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kDnsServers,
                                     "override mode requires at least one DNS server"));
    }
    if (dns_mode == AccessDnsMode::Override && dns_resolver_config_present) {
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kDnsResolverConfig,
                                     "a resolver configuration path is only valid in system mode"));
    }
    if (activation_endpoint_options.enabled) {
        if (!valid_instance_id(activation_endpoint_options.instance_id)) {
            return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kActivationInstanceId,
                                         "activation evidence requires a 1-255 byte instance ID using "
                                         "[A-Za-z0-9._:-]"));
        }
        if (!valid_activation_token(activation_endpoint_options.bearer_token)) {
            return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kActivationToken,
                                         "activation evidence requires a 32-512 byte printable ASCII token"));
        }
    } else if (!activation_endpoint_options.instance_id.empty() || !activation_endpoint_options.bearer_token.empty()) {
        const std::string_view setting =
                activation_endpoint_options.instance_id.empty() ? kActivationToken : kActivationInstanceId;
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, setting,
                                     "activation identity and token are only valid "
                                     "when activation evidence is enabled"));
    }
    if (config_provider == AccessConfigProvider::File) {
        if (config_dir.empty()) {
            return std::unexpected(
                    error(AccessServerConfigErrorCode::MissingRequiredKey, 0, kConfigDir,
                          "ACCESS_SERVER_CONFIG_DIR is required when ACCESS_SERVER_CONFIG_PROVIDER=file"));
        }
    } else {
        if (!config_dir.empty()) {
            return std::unexpected(
                    error(AccessServerConfigErrorCode::InvalidValue, 0, kConfigDir,
                          "ACCESS_SERVER_CONFIG_DIR is only valid when ACCESS_SERVER_CONFIG_PROVIDER=file"));
        }
        if (config_poll_interval_present) {
            return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kConfigPollInterval,
                                         "ACCESS_SERVER_CONFIG_POLL_INTERVAL_MILLIS is only valid when "
                                         "ACCESS_SERVER_CONFIG_PROVIDER=file"));
        }
    }
    std::optional<nacos::NacosClientConfig> nacos_config;
    if (config_provider == AccessConfigProvider::Nacos) {
        auto created_nacos = nacos::NacosClientConfig::create(std::move(nacos_params));
        if (!created_nacos) {
            return std::unexpected(nacos_error(created_nacos.error()));
        }
        nacos_config = std::move(*created_nacos);
    }
    std::optional<cat::CatClientConfig> cat_config;
    if (cat_setting_present) {
        auto created = cat::CatClientConfig::create(std::move(cat_params));
        if (!created) {
            return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, {},
                                         "CAT_APP_KEY, CAT_HOSTNAME, CAT_IP and at "
                                         "least one CAT endpoint are required"));
        }
        cat_config = std::move(*created);
    }
    if (!metrics_port) {
        metrics_port = 8001;
    }
    const net::SocketAddress metrics_address(metrics_ip.value_or(tls_listen_ip), *metrics_port);
    if (conflicting_endpoints(metrics_address, tls_address) ||
        (plain_listen_enabled && conflicting_endpoints(metrics_address, plain_address))) {
        return std::unexpected(error(AccessServerConfigErrorCode::InvalidValue, 0, kMetricsListenPort,
                                     "metrics listener must use a distinct address:port from the traffic listeners"));
    }
    AccessHttpListenerOptions http_options;
    if (tls_enabled) {
        http_options.tls.configure_callback = &pending_tls_configuration;
    }
    http_options.http3_enabled = http3_enabled;
    AccessHttpListenerOptions plain_http_options;
    plain_http_options.http3_enabled = false;
    return AccessServerConfig(
            tls_address, std::move(http_options), plain_listen_enabled, plain_address, std::move(plain_http_options),
            metrics_address, std::move(activation_endpoint_options), std::chrono::milliseconds(timeout_millis),
            max_request_body, max_response_body, test_mode, edge_function_fail_close, edge_function_body_prefix_bytes,
            std::move(client_metadata_options), std::move(network_entry), std::move(access_log_directory),
            json_access_log_enabled, std::move(upstream_tls_client_policy),
            std::chrono::milliseconds(upstream_connect_timeout_millis), happy_eyeballs_policy, dns_mode,
            std::move(dns_resolver_config_path), std::move(dns_override_nameservers), std::move(cat_config),
            config_provider, std::move(config_dir), std::chrono::milliseconds(config_poll_interval_millis),
            std::move(nacos_config), std::move(watcher_options), std::move(gray_options),
            std::move(temp_cluster_options), edge_functions_enabled, std::move(edge_functions_options),
            std::move(tls_certificate_options), std::move(service_discovery_options),
            std::move(instance_registration_options), selected_registration_listener);
}

std::expected<AccessDnsServiceOptions, AccessServerConfigError> AccessServerConfig::resolve_dns_options() const {
    AccessDnsServiceOptions options;
    if (dns_mode_ == AccessDnsMode::Override) {
        options.client.nameservers = dns_override_nameservers_;
        options.client.timeout = std::chrono::milliseconds(2000);
        options.client.attempts = 2;
        options.source = AccessDnsConfigSource::Override;
        return options;
    }

    auto loaded = dns::load_system_resolver_config(dns_resolver_config_path_.c_str());
    if (!loaded) {
        const dns::ResolverConfigError &source = loaded.error();
        AccessServerConfigErrorCode code = AccessServerConfigErrorCode::InvalidValue;
        if (source.code == dns::ResolverConfigErrorCode::OpenFailed) {
            code = AccessServerConfigErrorCode::OpenFailed;
        } else if (source.code == dns::ResolverConfigErrorCode::ReadFailed) {
            code = AccessServerConfigErrorCode::ReadFailed;
        }
        std::string detail = "failed to load DNS resolver configuration: ";
        detail.append(dns::resolver_config_error_name(source.code));
        return std::unexpected(error(code, source.line, kDnsResolverConfig, std::move(detail)));
    }
    options.client.nameservers = loaded->nameservers;
    options.client.timeout = loaded->timeout;
    options.client.attempts = loaded->attempts;
    options.client.rotate_nameservers = loaded->rotate;
    options.source = AccessDnsConfigSource::System;
    options.unsupported = loaded->unsupported;
    return options;
}

} // namespace fiber::access_server
