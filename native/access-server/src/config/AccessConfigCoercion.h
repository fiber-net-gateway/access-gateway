#ifndef FIBER_ACCESS_SERVER_ACCESS_CONFIG_COERCION_H
#define FIBER_ACCESS_SERVER_ACCESS_CONFIG_COERCION_H

#include "AccessConfig.h"
#include "AccessConfigJson.h"
#include "AccessConfigLimits.h"

#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace fiber::access_server::config_detail {

[[nodiscard]] std::string_view trim_java(std::string_view value) noexcept;

[[nodiscard]] bool decode_java_string(JsonDecodeContext &ctx, std::string &out);
[[nodiscard]] bool decode_nullable_java_string(JsonDecodeContext &ctx, std::optional<std::string> &out);
[[nodiscard]] bool decode_java_int32(JsonDecodeContext &ctx, std::int32_t &out);
[[nodiscard]] bool decode_nullable_java_bool(JsonDecodeContext &ctx, std::optional<bool> &out);
[[nodiscard]] bool decode_response_gzip(JsonDecodeContext &ctx, ResponseGzipConfig &out);
[[nodiscard]] bool decode_optional_response_gzip(JsonDecodeContext &ctx, std::optional<ResponseGzipConfig> &out);

template<typename Enum>
using EnumLookup = std::initializer_list<std::pair<std::string_view, Enum>>;

template<typename Enum>
[[nodiscard]] bool decode_java_enum(JsonDecodeContext &ctx, std::optional<Enum> &out, EnumLookup<Enum> values) {
    if (ctx.is_null()) {
        out.reset();
        return true;
    }
    if (ctx.is_text()) {
        const std::string_view text = ctx.current_token()->view;
        for (const auto &[name, candidate]: values) {
            if (text == name) {
                out = candidate;
                return true;
            }
        }
        // READ_UNKNOWN_ENUM_VALUES_AS_NULL is enabled in the Java mapper.
        out.reset();
        return true;
    }
    if (ctx.is_integer()) {
        const std::int64_t ordinal = ctx.current_token()->inum;
        if (ordinal < 0 || ordinal >= static_cast<std::int64_t>(values.size())) {
            out.reset();
            return true;
        }
        auto iterator = values.begin();
        std::advance(iterator, ordinal);
        out = iterator->second;
        return true;
    }
    return ctx.invalid_field("expected enum name, ordinal, or null");
}

[[nodiscard]] bool decode_duration_millis(JsonDecodeContext &ctx, std::optional<std::int64_t> &out);
[[nodiscard]] bool decode_data_size(JsonDecodeContext &ctx, std::optional<std::int64_t> &out);
[[nodiscard]] bool decode_string_map(JsonDecodeContext &ctx, StringConfigMap &out, const ProjectRouteLimits &limits);
[[nodiscard]] bool decode_string_set(JsonDecodeContext &ctx, NullableStringSet &out, std::size_t max_items);

} // namespace fiber::access_server::config_detail

#endif // FIBER_ACCESS_SERVER_ACCESS_CONFIG_COERCION_H
