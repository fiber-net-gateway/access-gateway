#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "config/AccessConfigCodec.h"

namespace {

using fiber::access_server::AccessConfigErrorCode;
using fiber::access_server::BodyType;
using fiber::access_server::HostConfigEntry;
using fiber::access_server::HttpsStrategy;
using fiber::access_server::kDefaultGzipLevel;
using fiber::access_server::kNetOffice;
using fiber::access_server::kNetVdi;
using fiber::access_server::parse_project_config;
using fiber::access_server::parse_project_list;
using fiber::access_server::ProjectConfig;
using fiber::access_server::RouteConfig;
using fiber::access_server::RouteType;
using fiber::access_server::StringConfigEntry;
using fiber::access_server::UpstreamTlsVerificationMode;

std::string read_fixture(std::string_view name) {
    std::string path = FIBER_ACCESS_SERVER_TEST_FIXTURE_DIR;
    path.push_back('/');
    path.append(name);
    std::ifstream stream(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

const HostConfigEntry *find_host(const ProjectConfig &config, std::string_view pattern) {
    if (!config.hosts) {
        return nullptr;
    }
    for (const HostConfigEntry &host: *config.hosts) {
        if (host.pattern == pattern) {
            return &host;
        }
    }
    return nullptr;
}

const StringConfigEntry *find_string_entry(const std::vector<StringConfigEntry> &entries, std::string_view name) {
    for (const StringConfigEntry &entry: entries) {
        if (entry.name == name) {
            return &entry;
        }
    }
    return nullptr;
}

bool contains_nullable_string(const std::vector<std::optional<std::string>> &values,
                              const std::optional<std::string> &expected) {
    return std::find(values.begin(), values.end(), expected) != values.end();
}

const RouteConfig &require_route(const ProjectConfig &config, std::size_t index) {
    EXPECT_TRUE(config.routes);
    EXPECT_LT(index, config.routes ? config.routes->size() : 0);
    EXPECT_TRUE(config.routes && index < config.routes->size() && (*config.routes)[index]);
    return *(*config.routes)[index];
}

TEST(AccessConfigCodecTest, ParsesFullJavaProjectConfiguration) {
    const std::string input = read_fixture("project-conf-full.json");
    ASSERT_FALSE(input.empty());

    auto result = parse_project_config(input);

    ASSERT_TRUE(result) << result.error().message;
    ASSERT_TRUE(*result);
    const ProjectConfig &config = **result;
    EXPECT_EQ(config.version, 12);
    ASSERT_TRUE(config.hosts);
    EXPECT_EQ(config.hosts->size(), 2U);

    const HostConfigEntry *api_host = find_host(config, "api.example.com");
    ASSERT_NE(api_host, nullptr);
    ASSERT_TRUE(api_host->strategy);
    ASSERT_TRUE(api_host->strategy->https);
    EXPECT_EQ(*api_host->strategy->https, HttpsStrategy::Redirect301);
    EXPECT_EQ(api_host->strategy->net_mask, kNetVdi | kNetOffice);

    ASSERT_TRUE(config.routes);
    ASSERT_EQ(config.routes->size(), 2U);
    const RouteConfig &proxy = require_route(config, 0);
    ASSERT_TRUE(proxy.path);
    EXPECT_EQ(*proxy.path, "/v1/items/:id");
    ASSERT_TRUE(proxy.type);
    EXPECT_EQ(*proxy.type, RouteType::Proxy);
    ASSERT_TRUE(proxy.service);
    EXPECT_EQ(*proxy.service, "item-service/gray");
    ASSERT_TRUE(proxy.cluster);
    EXPECT_EQ(*proxy.cluster, "stable");
    ASSERT_EQ(proxy.addresses.size(), 1U);
    ASSERT_TRUE(proxy.addresses[0]);
    EXPECT_EQ(*proxy.addresses[0], "127.0.0.1:8080");
    ASSERT_TRUE(proxy.condition);
    EXPECT_EQ(*proxy.condition, "$req.method === 'GET'");
    ASSERT_TRUE(proxy.timeout_millis);
    EXPECT_EQ(*proxy.timeout_millis, 300000);
    ASSERT_TRUE(proxy.max_client_body_size);
    EXPECT_EQ(*proxy.max_client_body_size, 100 * 1024);
    ASSERT_TRUE(proxy.max_proxy_body_size);
    EXPECT_EQ(*proxy.max_proxy_body_size, 10 * 1024 * 1024);
    ASSERT_TRUE(proxy.websocket_timeout_millis);
    EXPECT_EQ(*proxy.websocket_timeout_millis, 300);
    ASSERT_TRUE(proxy.flush);
    EXPECT_TRUE(*proxy.flush);
    ASSERT_EQ(proxy.allows.size(), 2U);

    const StringConfigEntry *optional_header = find_string_entry(proxy.proxy_headers, "X-Optional");
    ASSERT_NE(optional_header, nullptr);
    EXPECT_FALSE(optional_header->value);

    const RouteConfig &response = require_route(config, 1);
    ASSERT_TRUE(response.type);
    EXPECT_EQ(*response.type, RouteType::Response);
    EXPECT_EQ(response.status, 201);
    ASSERT_TRUE(response.body);
    ASSERT_TRUE(response.body->type);
    EXPECT_EQ(*response.body->type, BodyType::Text);
    ASSERT_TRUE(response.body->content);
    EXPECT_EQ(*response.body->content, "ok");
}

TEST(AccessConfigCodecTest, ParsesMultipleExactHostsInOneProjectRoutePayload) {
    const auto result = parse_project_config(
            R"({"version":7,"host":{"api.example.com":{"https":"S_NOT_MUST"},"www.example.com":{"https":"S_NOT_MUST"}},"routes":[]})");

    ASSERT_TRUE(result) << result.error().message;
    ASSERT_TRUE(*result);
    ASSERT_TRUE((*result)->hosts);
    ASSERT_EQ((*result)->hosts->size(), 2U);
    ASSERT_NE(find_host(**result, "api.example.com"), nullptr);
    ASSERT_NE(find_host(**result, "www.example.com"), nullptr);
}

TEST(AccessConfigCodecTest, ParsesEveryHttpsHostStrategyPublishedByConsole) {
    const std::vector<std::pair<std::string_view, HttpsStrategy>> cases = {
            {"S_NOT_MUST", HttpsStrategy::NotRequired}, {"S_301", HttpsStrategy::Redirect301},
            {"S_302", HttpsStrategy::Redirect302},      {"S_307", HttpsStrategy::Redirect307},
            {"S_308", HttpsStrategy::Redirect308},
    };

    for (const auto &[wire_value, expected]: cases) {
        SCOPED_TRACE(wire_value);
        std::string input = R"({"host":{"api.example.com":{"https":")";
        input.append(wire_value);
        input.append(R"("}},"routes":[]})");

        auto result = parse_project_config(input);

        ASSERT_TRUE(result) << result.error().message;
        ASSERT_TRUE(*result);
        const HostConfigEntry *host = find_host(**result, "api.example.com");
        ASSERT_NE(host, nullptr);
        ASSERT_TRUE(host->strategy);
        ASSERT_TRUE(host->strategy->https);
        EXPECT_EQ(*host->strategy->https, expected);
    }
}

TEST(AccessConfigCodecTest, PreservesObservedJacksonCoercionsAndLastWinsFields) {
    const std::string input = read_fixture("project-conf-jackson-coercions.json");
    ASSERT_FALSE(input.empty());

    auto result = parse_project_config(input);

    ASSERT_TRUE(result) << result.error().message;
    ASSERT_TRUE(*result);
    const ProjectConfig &config = **result;
    EXPECT_EQ(config.version, 3);

    const RouteConfig &route = require_route(config, 0);
    ASSERT_TRUE(route.path);
    EXPECT_EQ(*route.path, "7");
    EXPECT_EQ(route.status, 201);
    ASSERT_TRUE(route.flush);
    EXPECT_TRUE(*route.flush);
    ASSERT_TRUE(route.timeout_millis);
    EXPECT_EQ(*route.timeout_millis, 300000);
    ASSERT_TRUE(route.websocket_timeout_millis);
    EXPECT_EQ(*route.websocket_timeout_millis, 250);
    ASSERT_TRUE(route.max_client_body_size);
    EXPECT_EQ(*route.max_client_body_size, -1);
    ASSERT_TRUE(route.max_proxy_body_size);
    EXPECT_EQ(*route.max_proxy_body_size, 10 * 1024 * 1024);
    ASSERT_EQ(route.addresses.size(), 2U);
    EXPECT_TRUE(contains_nullable_string(route.addresses, std::optional<std::string>("127.0.0.1:8080")));
    EXPECT_TRUE(contains_nullable_string(route.addresses, std::nullopt));

    const StringConfigEntry *numeric = find_string_entry(route.response_headers, "X-Numeric");
    ASSERT_NE(numeric, nullptr);
    ASSERT_TRUE(numeric->value);
    EXPECT_EQ(*numeric->value, "6");
    const StringConfigEntry *null_value = find_string_entry(route.response_headers, "X-Null");
    ASSERT_NE(null_value, nullptr);
    EXPECT_FALSE(null_value->value);
}

TEST(AccessConfigCodecTest, KeepsJavaDefaultsAndUnknownEnumAsNull) {
    auto defaults = parse_project_config(R"({"host":{},"routes":[{"path":"/","service":"svc"}]})");
    ASSERT_TRUE(defaults);
    ASSERT_TRUE(*defaults);
    EXPECT_EQ((**defaults).version, 0);
    const RouteConfig &default_route = require_route(**defaults, 0);
    ASSERT_TRUE(default_route.type);
    EXPECT_EQ(*default_route.type, RouteType::Proxy);
    EXPECT_EQ(default_route.status, 0);

    auto unknown = parse_project_config(R"({"host":{},"routes":[{"path":"/","type":"FUTURE","service":"svc"}]})");
    ASSERT_TRUE(unknown);
    ASSERT_TRUE(*unknown);
    EXPECT_FALSE(require_route(**unknown, 0).type);
}

TEST(AccessConfigCodecTest, ParsesMethodAndScriptRoutes) {
    auto result = parse_project_config(
            R"({"routes":[{"path":"/run/:id","method":"POST","type":"SCRIPT","script":"return $path.id;"}]})");

    ASSERT_TRUE(result) << result.error().message;
    ASSERT_TRUE(*result);
    const RouteConfig &route = require_route(**result, 0);
    ASSERT_TRUE(route.path);
    EXPECT_EQ(*route.path, "/run/:id");
    ASSERT_TRUE(route.method);
    EXPECT_EQ(*route.method, "POST");
    ASSERT_TRUE(route.type);
    EXPECT_EQ(*route.type, RouteType::Script);
    ASSERT_TRUE(route.script);
    EXPECT_EQ(*route.script, "return $path.id;");
}

TEST(AccessConfigCodecTest, ParsesResponseGzipBooleanAndCompressionLevels) {
    auto result = parse_project_config(R"({"routes":[{}, {"gzip":true}, {"gzip":false}, {"gzip":1}, {"gzip":9}]})");

    ASSERT_TRUE(result) << result.error().message;
    ASSERT_TRUE(*result);
    const ProjectConfig &config = **result;
    EXPECT_FALSE(require_route(config, 0).gzip);
    ASSERT_TRUE(require_route(config, 1).gzip);
    EXPECT_TRUE(require_route(config, 1).gzip->enabled);
    EXPECT_EQ(require_route(config, 1).gzip->level, kDefaultGzipLevel);
    ASSERT_TRUE(require_route(config, 2).gzip);
    EXPECT_FALSE(require_route(config, 2).gzip->enabled);
    EXPECT_EQ(require_route(config, 2).gzip->level, kDefaultGzipLevel);
    ASSERT_TRUE(require_route(config, 3).gzip);
    EXPECT_TRUE(require_route(config, 3).gzip->enabled);
    EXPECT_EQ(require_route(config, 3).gzip->level, 1);
    ASSERT_TRUE(require_route(config, 4).gzip);
    EXPECT_TRUE(require_route(config, 4).gzip->enabled);
    EXPECT_EQ(require_route(config, 4).gzip->level, 9);
}

TEST(AccessConfigCodecTest, ParsesStrictRouteUpstreamTlsProfile) {
    auto result = parse_project_config(
            R"({"routes":[{"path":"/","type":"PROXY","service":"orders","upstream_tls":{"generation":7,"verification":"CUSTOM_CA","ca_pem":"test-ca","server_name":"sni.example.com","verify_name":"identity.example.com","client_identity_ref":"123e4567-e89b-42d3-a456-426614174000"}}]})");

    ASSERT_TRUE(result) << result.error().message;
    ASSERT_TRUE(*result);
    const RouteConfig &route = require_route(**result, 0);
    ASSERT_TRUE(route.upstream_tls);
    EXPECT_EQ(route.upstream_tls->generation, 7U);
    EXPECT_EQ(route.upstream_tls->verification, UpstreamTlsVerificationMode::CustomCa);
    ASSERT_TRUE(route.upstream_tls->ca_pem);
    EXPECT_EQ(*route.upstream_tls->ca_pem, "test-ca");
    ASSERT_TRUE(route.upstream_tls->server_name);
    EXPECT_EQ(*route.upstream_tls->server_name, "sni.example.com");
    ASSERT_TRUE(route.upstream_tls->verify_name);
    EXPECT_EQ(*route.upstream_tls->verify_name, "identity.example.com");
    ASSERT_TRUE(route.upstream_tls->client_identity_ref);
    EXPECT_EQ(*route.upstream_tls->client_identity_ref, "123e4567-e89b-42d3-a456-426614174000");

    auto inherited =
            parse_project_config(R"({"routes":[{"path":"/","service":"orders","upstream_tls":{"generation":1}}]})");
    ASSERT_TRUE(inherited);
    ASSERT_TRUE(*inherited);
    ASSERT_TRUE(require_route(**inherited, 0).upstream_tls);
    EXPECT_EQ(require_route(**inherited, 0).upstream_tls->verification, UpstreamTlsVerificationMode::Inherit);

    auto null_profile = parse_project_config(R"({"routes":[{"upstream_tls":null}]})");
    ASSERT_TRUE(null_profile);
    ASSERT_TRUE(*null_profile);
    EXPECT_FALSE(require_route(**null_profile, 0).upstream_tls);
}

TEST(AccessConfigCodecTest, PreservesNativeUpstreamTlsCompatibilityFixture) {
    const std::string input = read_fixture("project-conf-upstream-tls.json");
    ASSERT_FALSE(input.empty());

    auto result = parse_project_config(input);

    ASSERT_TRUE(result) << result.error().message;
    ASSERT_TRUE(*result);
    const RouteConfig &route = require_route(**result, 0);
    ASSERT_TRUE(route.upstream_tls);
    EXPECT_EQ(route.upstream_tls->generation, 42U);
    EXPECT_EQ(route.upstream_tls->verification, UpstreamTlsVerificationMode::Inherit);
    ASSERT_TRUE(route.upstream_tls->server_name);
    EXPECT_EQ(*route.upstream_tls->server_name, "orders.internal.example");
    ASSERT_TRUE(route.upstream_tls->verify_name);
    EXPECT_EQ(*route.upstream_tls->verify_name, "orders.identity.example");
    ASSERT_TRUE(route.upstream_tls->client_identity_ref);
    EXPECT_EQ(*route.upstream_tls->client_identity_ref, "123e4567-e89b-42d3-a456-426614174000");
}

TEST(AccessConfigCodecTest, RejectsMalformedRouteUpstreamTlsProfileBeforeJavaCoercion) {
    for (const std::string_view profile: {
                 R"({})",
                 R"({"generation":0})",
                 R"({"generation":"1"})",
                 R"({"generation":1,"verification":"FUTURE"})",
                 R"({"generation":1,"ca_pem":7})",
                 R"({"generation":1,"client_identity_ref":7})",
                 R"({"generation":1,"unknown":true})",
                 R"({"generation":1,"generation":2})",
         }) {
        SCOPED_TRACE(profile);
        std::string input = R"({"routes":[{"upstream_tls":)";
        input.append(profile);
        input.append("}]}");

        auto result = parse_project_config(input);

        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code, AccessConfigErrorCode::InvalidField);
        EXPECT_TRUE(result.error().field.starts_with("routes[0].upstream_tls"));
    }
}

TEST(AccessConfigCodecTest, RejectsInvalidResponseGzipScalars) {
    for (const std::string_view value: {"0", "10", "null", R"("1")", "1.0"}) {
        SCOPED_TRACE(value);
        std::string input = R"({"routes":[{"gzip":)";
        input.append(value);
        input.append("}]}");

        auto result = parse_project_config(input);

        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().field, "routes[0].gzip");
    }
}

TEST(AccessConfigCodecTest, ParsesJavaDurationAndDataSizeBoundaries) {
    auto result = parse_project_config(R"({"routes":[{"timeout":-1,"websocket_timeout":"2147484s",)"
                                       R"("max_client_body_size":0,"max_proxy_body_size":"1G"}]})");

    ASSERT_TRUE(result) << result.error().message;
    ASSERT_TRUE(*result);
    const RouteConfig &route = require_route(**result, 0);
    ASSERT_TRUE(route.timeout_millis);
    EXPECT_EQ(*route.timeout_millis, -1);
    ASSERT_TRUE(route.websocket_timeout_millis);
    EXPECT_EQ(*route.websocket_timeout_millis, -2147483296LL);
    ASSERT_TRUE(route.max_client_body_size);
    EXPECT_EQ(*route.max_client_body_size, 0);
    ASSERT_TRUE(route.max_proxy_body_size);
    EXPECT_EQ(*route.max_proxy_body_size, 1LL << 30);

    auto string_zero = parse_project_config(R"({"routes":[{"max_client_body_size":"0"}]})");
    ASSERT_FALSE(string_zero);
    EXPECT_EQ(string_zero.error().code, AccessConfigErrorCode::InvalidField);
    EXPECT_EQ(string_zero.error().field, "routes[0].max_client_body_size");
}

TEST(AccessConfigCodecTest, ProcessesDuplicateKnownFieldsInInputOrder) {
    auto valid = parse_project_config(R"({"version":1,"version":"2"})");
    ASSERT_TRUE(valid);
    ASSERT_TRUE(*valid);
    EXPECT_EQ((**valid).version, 2);

    auto invalid = parse_project_config(R"({"version":"not-an-int","version":2})");
    ASSERT_FALSE(invalid);
    EXPECT_EQ(invalid.error().field, "version");

    auto container_overwrite = parse_project_config(
            R"({"routes":[{"proxy_headers":{"A":"1"},"proxy_headers":{"B":"2"},"addresses":["10.0.0.1:80"],"addresses":["10.0.0.2:80"],"body":{"type":"TEXT","content":"old"},"body":{"type":"BASE64"}}]})");
    ASSERT_TRUE(container_overwrite) << container_overwrite.error().message;
    ASSERT_TRUE(*container_overwrite);
    const RouteConfig &route = require_route(**container_overwrite, 0);
    ASSERT_EQ(route.proxy_headers.size(), 1U);
    EXPECT_EQ(route.proxy_headers[0].name, "B");
    ASSERT_TRUE(route.proxy_headers[0].value);
    EXPECT_EQ(*route.proxy_headers[0].value, "2");
    ASSERT_EQ(route.addresses.size(), 1U);
    ASSERT_TRUE(route.addresses[0]);
    EXPECT_EQ(*route.addresses[0], "10.0.0.2:80");
    ASSERT_TRUE(route.body);
    ASSERT_TRUE(route.body->type);
    EXPECT_EQ(*route.body->type, BodyType::Base64);
    EXPECT_FALSE(route.body->content);
}

TEST(AccessConfigCodecTest, SkipsNestedUnknownFieldsHandlesBigNumbersAndLongKeys) {
    auto skipped = parse_project_config(
            R"({"unknown_nested":{"a":[1,{"b":[true,null,"text"]}]},"version":5,"routes":[{"unknown_arr":[[1,2],{"k":"v"}],"path":99999999999999999999999999999}]})");
    ASSERT_TRUE(skipped) << skipped.error().message;
    ASSERT_TRUE(*skipped);
    EXPECT_EQ((**skipped).version, 5);
    ASSERT_TRUE(require_route(**skipped, 0).path);
    EXPECT_EQ(*require_route(**skipped, 0).path, "99999999999999999999999999999");

    const std::string long_header(160, 'x');
    const std::string invalid_long_key = R"({"routes":[{"proxy_headers":{")" + long_header + R"(":[1]}}]})";
    auto long_key_error = parse_project_config(invalid_long_key);
    ASSERT_FALSE(long_key_error);
    EXPECT_EQ(long_key_error.error().code, AccessConfigErrorCode::InvalidField);
    EXPECT_EQ(long_key_error.error().field, "routes[0].proxy_headers." + long_header);
}

TEST(AccessConfigCodecTest, PreservesJacksonScalarCoercionSpelling) {
    auto result =
            parse_project_config(R"({"routes":[{"path":1.0},{"path":1e3},{"path":1E+3},{"path":-0.0},{"path":true},)"
                                 R"({"status":201.9,"flush":1},{"type":0},{"type":9}]})");

    ASSERT_TRUE(result) << result.error().message;
    ASSERT_TRUE(*result);
    const ProjectConfig &config = **result;
    EXPECT_EQ(*require_route(config, 0).path, "1.0");
    EXPECT_EQ(*require_route(config, 1).path, "1e3");
    EXPECT_EQ(*require_route(config, 2).path, "1E+3");
    EXPECT_EQ(*require_route(config, 3).path, "-0.0");
    EXPECT_EQ(*require_route(config, 4).path, "true");
    EXPECT_EQ(require_route(config, 5).status, 201);
    ASSERT_TRUE(require_route(config, 5).flush);
    EXPECT_TRUE(*require_route(config, 5).flush);
    ASSERT_TRUE(require_route(config, 6).type);
    EXPECT_EQ(*require_route(config, 6).type, RouteType::Proxy);
    EXPECT_FALSE(require_route(config, 7).type);
}

TEST(AccessConfigCodecTest, DistinguishesEmptyContentNullAndInvalidRoot) {
    auto empty = parse_project_config("");
    ASSERT_TRUE(empty);
    EXPECT_FALSE(*empty);

    auto null = parse_project_config("null");
    ASSERT_TRUE(null);
    EXPECT_FALSE(*null);

    auto whitespace = parse_project_config(" ");
    EXPECT_FALSE(whitespace);
    EXPECT_EQ(whitespace.error().code, AccessConfigErrorCode::InvalidJson);

    auto array = parse_project_config("[]");
    EXPECT_FALSE(array);
    EXPECT_EQ(array.error().code, AccessConfigErrorCode::InvalidRoot);

    auto trailing_after_null = parse_project_config("null 1");
    ASSERT_FALSE(trailing_after_null);
    EXPECT_EQ(trailing_after_null.error().code, AccessConfigErrorCode::InvalidJson);

    auto trailing_after_object = parse_project_config("{} []");
    ASSERT_FALSE(trailing_after_object);
    EXPECT_EQ(trailing_after_object.error().code, AccessConfigErrorCode::InvalidJson);
}

TEST(AccessConfigCodecTest, PreservesMalformedJsonOffsetAndNestedFieldPath) {
    auto malformed = parse_project_config(R"({"routes":[})");
    ASSERT_FALSE(malformed);
    EXPECT_EQ(malformed.error().code, AccessConfigErrorCode::InvalidJson);
    EXPECT_EQ(malformed.error().offset, 11U);
    EXPECT_TRUE(malformed.error().field.empty());

    auto nested = parse_project_config(R"({"routes":[{"proxy_headers":{"X":[1]}}]})");
    ASSERT_FALSE(nested);
    EXPECT_EQ(nested.error().code, AccessConfigErrorCode::InvalidField);
    EXPECT_EQ(nested.error().field, "routes[0].proxy_headers.X");
}

TEST(AccessConfigCodecTest, MatchesJavaProjectListSplitSemantics) {
    const auto expect_projects = [](std::string_view input, std::vector<std::string> expected) {
        auto parsed = parse_project_list(input);
        ASSERT_TRUE(parsed) << parsed.error().message;
        EXPECT_EQ(*parsed, expected);
    };
    expect_projects("", {});
    expect_projects(" a;b ", {"a", "b"});
    expect_projects("a; b", {"a", " b"});
    expect_projects("a;;b;", {"a", "", "b"});
    expect_projects(";", {});
    expect_projects(" ", {""});
}

} // namespace
