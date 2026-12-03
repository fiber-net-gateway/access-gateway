#include "AccessConfigCodec.h"

#include "AccessConfigCoercion.h"
#include "AccessConfigErrorBuilder.h"
#include "AccessConfigJson.h"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace fiber::access_server {
namespace {

using config_detail::decode_java_int32;
using config_detail::decode_object_entries;
using config_detail::decode_string_set;
using config_detail::decode_struct;
using config_detail::DuplicateFieldMode;
using config_detail::JsonDecodeContext;
using config_detail::optional_field;
using config_detail::parse_json_object_or_null;
using config_detail::StructDecodePolicy;
using config_detail::UnknownFieldMode;

bool decode_gray_match_entry(JsonDecodeContext &ctx, GrayMatchConfigEntry &out, const GrayRuleLimits &limits) {
    static constexpr StructDecodePolicy kPolicy{
            .unknown = UnknownFieldMode::Ignore,
            .duplicate = DuplicateFieldMode::LastWins,
            .expected_object_message = "expected gray-match object",
    };
    const auto cidrs = [&limits](JsonDecodeContext &c, NullableStringSet &v) {
        return decode_string_set(c, v, limits.max_cidrs_per_rule);
    };

    return decode_struct(ctx, out, kPolicy, optional_field<&GrayMatchConfigEntry::ratio, "ratio">(decode_java_int32),
                         optional_field<&GrayMatchConfigEntry::cidrs, "cidrs">(cidrs));
}

bool decode_gray_match_config(JsonDecodeContext &ctx, GrayMatchConfig &out, const GrayRuleLimits &limits) {
    std::size_t entry_count = 0;
    return decode_object_entries(
            ctx, "gray-match configuration must be an object or null", [&](std::string_view key) -> bool {
                if (entry_count >= limits.max_rules) {
                    return ctx.fail_at(AccessConfigErrorCode::LimitExceeded, "rules",
                                       "gray rule count exceeds the configured limit");
                }
                ++entry_count;

                JsonDecodeContext::FieldScope scope(ctx, key);
                GrayMatchConfigEntry decoded_entry{
                        .entry = std::string(key),
                };
                if (!decode_gray_match_entry(ctx, decoded_entry, limits)) {
                    return false;
                }

                const auto existing = std::find_if(out.begin(), out.end(), [&](const GrayMatchConfigEntry &current) {
                    return current.entry == decoded_entry.entry;
                });
                if (existing == out.end()) {
                    out.push_back(std::move(decoded_entry));
                } else {
                    *existing = std::move(decoded_entry);
                }
                return true;
            });
}

} // namespace

GrayMatchConfigResult parse_gray_match_config(std::string_view content, const AccessConfigLimits &limits) {
    if (content.empty()) {
        return std::optional<GrayMatchConfig>{};
    }
    if (content.size() > limits.gray_rules.max_payload_bytes) {
        return std::unexpected(config_detail::make_error(AccessConfigErrorCode::LimitExceeded, "payload",
                                                         "gray rules payload exceeds the configured byte limit"));
    }

    GrayMatchConfig config;
    auto parsed = parse_json_object_or_null(
            content, "gray-match configuration must be an object or null",
            [&](JsonDecodeContext &ctx) { return decode_gray_match_config(ctx, config, limits.gray_rules); });
    if (!parsed) {
        return std::unexpected(std::move(parsed.error()));
    }
    if (!*parsed) {
        return std::optional<GrayMatchConfig>(GrayMatchConfig{});
    }
    if (auto within_limits = validate_gray_match_config_limits(config, limits); !within_limits) {
        return std::unexpected(std::move(within_limits.error()));
    }
    return std::optional<GrayMatchConfig>(std::move(config));
}

} // namespace fiber::access_server
