#include "AccessConfigCodec.h"

#include "AccessConfigCoercion.h"
#include "AccessConfigErrorBuilder.h"
#include "AccessConfigJson.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace fiber::access_server {
namespace {

using config_detail::decode_object_entries;
using config_detail::decode_string_set;
using config_detail::JsonDecodeContext;
using config_detail::parse_json_object_or_null;

// The whitelist is an ops-managed test-environment document, not a
// console-published resource, so it carries fixed defensive caps instead of an
// AccessConfigLimits section.
constexpr std::size_t kMaxPayloadBytes = 64U << 10U;
constexpr std::size_t kMaxServices = 256;
constexpr std::size_t kMaxClustersPerService = 64;

bool decode_temp_cluster_config(JsonDecodeContext &ctx, TempClusterConfig &out) {
    std::size_t entry_count = 0;
    return decode_object_entries(ctx, "temp-cluster configuration must be an object or null",
                                 [&](std::string_view key) -> bool {
                                     if (entry_count >= kMaxServices) {
                                         return ctx.fail_at(AccessConfigErrorCode::LimitExceeded, "services",
                                                            "temp-cluster service count exceeds the accepted limit");
                                     }
                                     ++entry_count;

                                     JsonDecodeContext::FieldScope scope(ctx, key);
                                     NullableStringSet decoded;
                                     if (!decode_string_set(ctx, decoded, kMaxClustersPerService)) {
                                         return false;
                                     }

                                     TempClusterConfigEntry decoded_entry{
                                             .service = std::string(key),
                                     };
                                     decoded_entry.clusters.reserve(decoded.size());
                                     for (std::optional<std::string> &cluster: decoded) {
                                         if (!cluster) {
                                             return ctx.invalid_field("temp-cluster entries must be non-null strings");
                                         }
                                         decoded_entry.clusters.push_back(std::move(*cluster));
                                     }
                                     out.push_back(std::move(decoded_entry));
                                     return true;
                                 });
}

} // namespace

TempClusterConfigResult parse_temp_cluster_config(std::string_view content) {
    // Java updateNameClusterMap maps empty or null content to an empty map, so
    // unlike the gray config an empty payload clears the whitelist.
    if (content.empty()) {
        return std::optional<TempClusterConfig>(TempClusterConfig{});
    }
    if (content.size() > kMaxPayloadBytes) {
        return std::unexpected(config_detail::make_error(AccessConfigErrorCode::LimitExceeded, "payload",
                                                         "temp-cluster payload exceeds the accepted byte limit"));
    }

    TempClusterConfig config;
    auto parsed =
            parse_json_object_or_null(content, "temp-cluster configuration must be an object or null",
                                      [&](JsonDecodeContext &ctx) { return decode_temp_cluster_config(ctx, config); });
    if (!parsed) {
        return std::unexpected(std::move(parsed.error()));
    }
    if (!*parsed) {
        return std::optional<TempClusterConfig>(TempClusterConfig{});
    }
    return std::optional<TempClusterConfig>(std::move(config));
}

} // namespace fiber::access_server
