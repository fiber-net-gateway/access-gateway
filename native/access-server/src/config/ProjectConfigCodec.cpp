#include "AccessConfigCodec.h"

#include "AccessConfigCoercion.h"
#include "AccessConfigErrorBuilder.h"
#include "AccessConfigJson.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fiber::access_server {
namespace {

using config_detail::decode_array_elements;
using config_detail::decode_data_size;
using config_detail::decode_duration_millis;
using config_detail::decode_java_enum;
using config_detail::decode_java_int32;
using config_detail::decode_java_string;
using config_detail::decode_nullable_java_bool;
using config_detail::decode_nullable_java_string;
using config_detail::decode_object_entries;
using config_detail::decode_optional_response_gzip;
using config_detail::decode_string_map;
using config_detail::decode_string_set;
using config_detail::decode_struct;
using config_detail::DuplicateFieldMode;
using config_detail::JsonDecodeContext;
using config_detail::optional_field;
using config_detail::parse_json_object_or_null;
using config_detail::required_field;
using config_detail::StructDecodePolicy;
using config_detail::UnknownFieldMode;

bool decode_body_type(JsonDecodeContext &ctx, std::optional<BodyType> &out) {
    return decode_java_enum<BodyType>(
            ctx, out, {{"TEXT", BodyType::Text}, {"BASE64", BodyType::Base64}, {"TEMPLATE", BodyType::Template}});
}

bool decode_optional_route_body(JsonDecodeContext &ctx, std::optional<RouteBodyConfig> &out) {
    if (ctx.is_null()) {
        out.reset();
        return true;
    }

    static constexpr StructDecodePolicy kPolicy{
            .unknown = UnknownFieldMode::Ignore,
            .duplicate = DuplicateFieldMode::LastWins,
            .expected_object_message = "expected body object or null",
    };
    RouteBodyConfig body;
    if (!decode_struct(ctx, body, kPolicy, optional_field<&RouteBodyConfig::type, "type">(decode_body_type),
                       optional_field<&RouteBodyConfig::content, "content">(decode_nullable_java_string))) {
        return false;
    }
    out = std::move(body);
    return true;
}

bool decode_positive_uint64(JsonDecodeContext &ctx, std::uint64_t &out) {
    if (!ctx.is_integer() || ctx.current_token()->inum <= 0) {
        return ctx.invalid_field("generation must be a positive integer");
    }
    out = static_cast<std::uint64_t>(ctx.current_token()->inum);
    return true;
}

bool decode_upstream_tls_verification(JsonDecodeContext &ctx, UpstreamTlsVerificationMode &out) {
    if (!ctx.is_text()) {
        return ctx.invalid_field("verification must be an enum name");
    }
    const std::string_view mode = ctx.current_token()->view;
    if (mode == "INHERIT") {
        out = UpstreamTlsVerificationMode::Inherit;
        return true;
    }
    if (mode == "LEGACY_INSECURE") {
        out = UpstreamTlsVerificationMode::LegacyInsecure;
        return true;
    }
    if (mode == "SYSTEM_CA") {
        out = UpstreamTlsVerificationMode::SystemCa;
        return true;
    }
    if (mode == "CUSTOM_CA") {
        out = UpstreamTlsVerificationMode::CustomCa;
        return true;
    }
    return ctx.invalid_field("unknown upstream TLS verification mode");
}

bool decode_upstream_tls_string(JsonDecodeContext &ctx, std::optional<std::string> &out) {
    if (ctx.is_null()) {
        out.reset();
        return true;
    }
    if (ctx.is_text()) {
        out.emplace(ctx.current_token()->view);
        return true;
    }
    return ctx.invalid_field("upstream TLS string field must be a string or null");
}

bool decode_optional_route_upstream_tls(JsonDecodeContext &ctx, std::optional<RouteUpstreamTlsConfig> &out) {
    if (ctx.is_null()) {
        out.reset();
        return true;
    }

    static constexpr StructDecodePolicy kPolicy{
            .unknown = UnknownFieldMode::Reject,
            .duplicate = DuplicateFieldMode::Reject,
            .expected_object_message = "expected upstream_tls object or null",
            .unknown_field_message = "unknown upstream_tls field",
            .duplicate_field_message = "duplicate upstream_tls field",
    };
    RouteUpstreamTlsConfig tls;
    if (!decode_struct(
                ctx, tls, kPolicy,
                required_field<&RouteUpstreamTlsConfig::generation, "generation">(decode_positive_uint64,
                                                                                  "generation is required"),
                optional_field<&RouteUpstreamTlsConfig::verification, "verification">(decode_upstream_tls_verification),
                optional_field<&RouteUpstreamTlsConfig::ca_pem, "ca_pem">(decode_upstream_tls_string),
                optional_field<&RouteUpstreamTlsConfig::server_name, "server_name">(decode_upstream_tls_string),
                optional_field<&RouteUpstreamTlsConfig::verify_name, "verify_name">(decode_upstream_tls_string),
                optional_field<&RouteUpstreamTlsConfig::client_identity_ref, "client_identity_ref">(
                        decode_upstream_tls_string))) {
        return false;
    }
    out = std::move(tls);
    return true;
}

bool decode_route_type(JsonDecodeContext &ctx, std::optional<RouteType> &out) {
    return decode_java_enum<RouteType>(
            ctx, out, {{"PROXY", RouteType::Proxy}, {"RESPONSE", RouteType::Response}, {"SCRIPT", RouteType::Script}});
}

bool decode_route_config(JsonDecodeContext &ctx, RouteConfig &out, const ProjectRouteLimits &limits) {
    static constexpr StructDecodePolicy kPolicy{
            .unknown = UnknownFieldMode::Ignore,
            .duplicate = DuplicateFieldMode::LastWins,
            .expected_object_message = "expected route object",
    };
    const auto headers = [&limits](JsonDecodeContext &c, StringConfigMap &v) {
        return decode_string_map(c, v, limits);
    };
    const auto addresses = [&limits](JsonDecodeContext &c, NullableStringSet &v) {
        return decode_string_set(c, v, limits.max_addresses_per_route);
    };
    const auto allows = [&limits](JsonDecodeContext &c, NullableStringSet &v) {
        return decode_string_set(c, v, limits.max_cidrs_per_route);
    };

    return decode_struct(
            ctx, out, kPolicy, optional_field<&RouteConfig::path, "path">(decode_nullable_java_string),
            optional_field<&RouteConfig::method, "method">(decode_nullable_java_string),
            optional_field<&RouteConfig::type, "type">(decode_route_type),
            optional_field<&RouteConfig::service, "service">(decode_nullable_java_string),
            optional_field<&RouteConfig::cluster, "cluster">(decode_nullable_java_string),
            optional_field<&RouteConfig::addresses, "addresses">(addresses),
            optional_field<&RouteConfig::condition, "condition">(decode_nullable_java_string),
            optional_field<&RouteConfig::proxy_headers, "proxy_headers">(headers),
            optional_field<&RouteConfig::response_headers, "response_headers">(headers),
            optional_field<&RouteConfig::context, "context">(headers),
            optional_field<&RouteConfig::rewrite, "rewrite">(decode_nullable_java_string),
            optional_field<&RouteConfig::status, "status">(decode_java_int32),
            optional_field<&RouteConfig::body, "body">(decode_optional_route_body),
            optional_field<&RouteConfig::gzip, "gzip">(decode_optional_response_gzip),
            optional_field<&RouteConfig::timeout_millis, "timeout">(decode_duration_millis),
            optional_field<&RouteConfig::max_client_body_size, "max_client_body_size">(decode_data_size),
            optional_field<&RouteConfig::max_proxy_body_size, "max_proxy_body_size">(decode_data_size),
            optional_field<&RouteConfig::websocket_timeout_millis, "websocket_timeout">(decode_duration_millis),
            optional_field<&RouteConfig::edge_function_body, "edge_function_body">(decode_nullable_java_bool),
            optional_field<&RouteConfig::flush, "flush">(decode_nullable_java_bool),
            optional_field<&RouteConfig::allows, "allows">(allows),
            optional_field<&RouteConfig::script, "script">(decode_nullable_java_string),
            optional_field<&RouteConfig::upstream_tls, "upstream_tls">(decode_optional_route_upstream_tls));
}

bool decode_route_list(JsonDecodeContext &ctx, std::optional<std::vector<std::optional<RouteConfig>>> &out,
                       const ProjectRouteLimits &limits) {
    if (ctx.is_null()) {
        out.reset();
        return true;
    }

    std::vector<std::optional<RouteConfig>> routes;
    const bool ok = decode_array_elements(ctx, limits.max_routes, "expected array or null",
                                          "route count exceeds the configured limit", [&](std::size_t) -> bool {
                                              if (ctx.is_null()) {
                                                  routes.emplace_back();
                                                  return true;
                                              }
                                              RouteConfig route;
                                              if (!decode_route_config(ctx, route, limits)) {
                                                  return false;
                                              }
                                              routes.emplace_back(std::move(route));
                                              return true;
                                          });
    if (!ok) {
        return false;
    }
    out = std::move(routes);
    return true;
}

bool decode_https_strategy(JsonDecodeContext &ctx, std::optional<HttpsStrategy> &out) {
    return decode_java_enum<HttpsStrategy>(ctx, out,
                                           {{"S_NOT_MUST", HttpsStrategy::NotRequired},
                                            {"S_301", HttpsStrategy::Redirect301},
                                            {"S_302", HttpsStrategy::Redirect302},
                                            {"S_307", HttpsStrategy::Redirect307},
                                            {"S_308", HttpsStrategy::Redirect308}});
}

bool decode_net_mask(JsonDecodeContext &ctx, std::uint8_t &out) {
    if (ctx.is_null()) {
        return ctx.invalid_field("Java HostStrategy.setNet rejects null");
    }
    std::string decoded;
    if (!decode_java_string(ctx, decoded)) {
        return false;
    }

    std::uint8_t result = 0;
    const std::string_view text = decoded;
    std::size_t offset = 0;
    while (true) {
        const std::size_t separator = text.find(',', offset);
        const std::string_view item =
                separator == std::string_view::npos ? text.substr(offset) : text.substr(offset, separator - offset);
        if (item == "S_VDI") {
            result |= kNetVdi;
        } else if (item == "S_OFFICE") {
            result |= kNetOffice;
        } else if (item == "S_INTERNET") {
            result |= kNetInternet;
        } else if (item == "S_CUSTOM") {
            result |= kNetCustom;
        } else {
            return ctx.invalid_field("unknown HostStrategy net enum");
        }
        if (separator == std::string_view::npos) {
            out = result;
            return true;
        }
        offset = separator + 1;
    }
}

bool decode_host_strategy(JsonDecodeContext &ctx, HostStrategyConfig &out) {
    static constexpr StructDecodePolicy kPolicy{
            .unknown = UnknownFieldMode::Ignore,
            .duplicate = DuplicateFieldMode::LastWins,
            .expected_object_message = "expected HostStrategy object",
    };
    return decode_struct(ctx, out, kPolicy, optional_field<&HostStrategyConfig::https, "https">(decode_https_strategy),
                         optional_field<&HostStrategyConfig::net_mask, "net">(decode_net_mask));
}

void set_host_entry(std::vector<HostConfigEntry> &entries, std::string pattern,
                    std::optional<HostStrategyConfig> strategy) {
    for (HostConfigEntry &entry: entries) {
        if (entry.pattern == pattern) {
            entry.strategy = std::move(strategy);
            return;
        }
    }
    entries.push_back(HostConfigEntry{.pattern = std::move(pattern), .strategy = std::move(strategy)});
}

bool decode_host_map(JsonDecodeContext &ctx, std::optional<std::vector<HostConfigEntry>> &out,
                     const ProjectRouteLimits &limits) {
    if (ctx.is_null()) {
        out.reset();
        return true;
    }

    std::vector<HostConfigEntry> hosts;
    std::size_t entry_count = 0;
    const bool ok = decode_object_entries(ctx, "expected object or null", [&](std::string_view key) -> bool {
        if (entry_count >= limits.max_hosts) {
            return ctx.limit_exceeded("host count exceeds the configured limit");
        }
        ++entry_count;
        JsonDecodeContext::FieldScope scope(ctx, key);
        std::optional<HostStrategyConfig> strategy;
        if (!ctx.is_null()) {
            HostStrategyConfig decoded;
            if (!decode_host_strategy(ctx, decoded)) {
                return false;
            }
            strategy.emplace(std::move(decoded));
        }
        set_host_entry(hosts, std::string(key), std::move(strategy));
        return true;
    });
    if (!ok) {
        return false;
    }
    out = std::move(hosts);
    return true;
}

bool decode_project_config(JsonDecodeContext &ctx, ProjectConfig &out, const ProjectRouteLimits &limits) {
    static constexpr StructDecodePolicy kPolicy{
            .unknown = UnknownFieldMode::Ignore,
            .duplicate = DuplicateFieldMode::LastWins,
            .expected_object_message = "project configuration must be an object or null",
    };
    const auto hosts = [&limits](JsonDecodeContext &c, std::optional<std::vector<HostConfigEntry>> &v) {
        return decode_host_map(c, v, limits);
    };
    const auto routes = [&limits](JsonDecodeContext &c, std::optional<std::vector<std::optional<RouteConfig>>> &v) {
        return decode_route_list(c, v, limits);
    };

    return decode_struct(ctx, out, kPolicy, optional_field<&ProjectConfig::version, "version">(decode_java_int32),
                         optional_field<&ProjectConfig::hosts, "host">(hosts),
                         optional_field<&ProjectConfig::routes, "routes">(routes));
}

} // namespace

ProjectConfigResult parse_project_config(std::string_view content, const AccessConfigLimits &limits) {
    if (content.empty()) {
        return std::optional<ProjectConfig>{};
    }
    if (content.size() > limits.project_route.max_payload_bytes) {
        return std::unexpected(config_detail::make_error(AccessConfigErrorCode::LimitExceeded, "payload",
                                                         "project route payload exceeds the configured byte limit"));
    }

    ProjectConfig config;
    auto parsed = parse_json_object_or_null(
            content, "project configuration must be an object or null",
            [&](JsonDecodeContext &ctx) { return decode_project_config(ctx, config, limits.project_route); });
    if (!parsed) {
        return std::unexpected(std::move(parsed.error()));
    }
    if (!*parsed) {
        return std::optional<ProjectConfig>{};
    }
    if (auto within_limits = validate_project_config_limits(config, limits); !within_limits) {
        return std::unexpected(std::move(within_limits.error()));
    }
    return std::optional<ProjectConfig>(std::move(config));
}

} // namespace fiber::access_server
