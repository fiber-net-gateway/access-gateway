#include "AccessConfigCoercion.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <utility>

namespace fiber::access_server::config_detail {
namespace {

bool equals_ascii_case(std::string_view lhs, std::string_view rhs) noexcept {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        unsigned char left = static_cast<unsigned char>(lhs[i]);
        unsigned char right = static_cast<unsigned char>(rhs[i]);
        if (left >= 'A' && left <= 'Z') {
            left = static_cast<unsigned char>(left + ('a' - 'A'));
        }
        if (right >= 'A' && right <= 'Z') {
            right = static_cast<unsigned char>(right + ('a' - 'A'));
        }
        if (left != right) {
            return false;
        }
    }
    return true;
}

template<typename T>
bool parse_signed_decimal(std::string_view value, T &out) noexcept {
    static_assert(std::is_signed_v<T>);
    if (value.empty()) {
        return false;
    }
    const char *begin = value.data();
    const char *end = begin + value.size();
    bool positive_sign = false;
    if (*begin == '+') {
        positive_sign = true;
        ++begin;
        if (begin == end) {
            return false;
        }
    }
    T result = 0;
    const auto conversion = std::from_chars(begin, end, result);
    if (conversion.ec != std::errc() || conversion.ptr != end) {
        return false;
    }
    if (positive_sign && result < 0) {
        return false;
    }
    out = result;
    return true;
}

template<typename T>
bool parse_unsigned_decimal(std::string_view value, T &out) noexcept {
    static_assert(std::is_unsigned_v<T>);
    if (value.empty()) {
        return false;
    }
    const auto conversion = std::from_chars(value.data(), value.data() + value.size(), out);
    return conversion.ec == std::errc() && conversion.ptr == value.data() + value.size();
}

void set_string_entry(StringConfigMap &entries, std::string name, std::optional<std::string> value) {
    for (StringConfigEntry &entry: entries) {
        if (entry.name == name) {
            entry.value = std::move(value);
            return;
        }
    }
    entries.push_back(StringConfigEntry{.name = std::move(name), .value = std::move(value)});
}

} // namespace

std::string_view trim_java(std::string_view value) noexcept {
    while (!value.empty() && static_cast<unsigned char>(value.front()) <= 0x20U) {
        value.remove_prefix(1);
    }
    while (!value.empty() && static_cast<unsigned char>(value.back()) <= 0x20U) {
        value.remove_suffix(1);
    }
    return value;
}

bool decode_java_string(JsonDecodeContext &ctx, std::string &out) {
    if (ctx.is_text()) {
        out.assign(ctx.current_token()->view);
        return true;
    }
    if (ctx.is_integer()) {
        std::array<char, 32> buffer{};
        const auto conversion = std::to_chars(buffer.data(), buffer.data() + buffer.size(), ctx.current_token()->inum);
        out.assign(buffer.data(), conversion.ptr);
        return true;
    }
    if (ctx.is_bool()) {
        out.assign(ctx.current_token()->bval ? "true" : "false");
        return true;
    }
    if (ctx.is_double() || ctx.is_big_number()) {
        // Jackson returns the original numeric token when coercing a floating
        // point or big-number value to String, including exponent spelling and
        // trailing .0.
        std::string_view raw;
        if (!ctx.current_number_text(raw)) {
            return false;
        }
        out.assign(raw);
        return true;
    }
    return ctx.invalid_field("expected a scalar string value or null");
}

bool decode_nullable_java_string(JsonDecodeContext &ctx, std::optional<std::string> &out) {
    if (ctx.is_null()) {
        out.reset();
        return true;
    }
    std::string decoded;
    if (!decode_java_string(ctx, decoded)) {
        return false;
    }
    out = std::move(decoded);
    return true;
}

bool decode_java_int32(JsonDecodeContext &ctx, std::int32_t &out) {
    if (ctx.is_null()) {
        out = 0;
        return true;
    }
    if (ctx.is_integer()) {
        const std::int64_t integer = ctx.current_token()->inum;
        if (integer < std::numeric_limits<std::int32_t>::min() || integer > std::numeric_limits<std::int32_t>::max()) {
            return ctx.out_of_range("integer exceeds Java int range");
        }
        out = static_cast<std::int32_t>(integer);
        return true;
    }
    if (ctx.is_text()) {
        std::int32_t integer = 0;
        if (!parse_signed_decimal(trim_java(ctx.current_token()->view), integer)) {
            return ctx.invalid_field("expected Java int");
        }
        out = integer;
        return true;
    }
    if (ctx.is_double()) {
        const double number = ctx.current_token()->fnum;
        if (number < static_cast<double>(std::numeric_limits<std::int32_t>::min()) ||
            number > static_cast<double>(std::numeric_limits<std::int32_t>::max())) {
            return ctx.out_of_range("number exceeds Java int range");
        }
        out = static_cast<std::int32_t>(number);
        return true;
    }
    return ctx.invalid_field("expected Java int");
}

bool decode_nullable_java_bool(JsonDecodeContext &ctx, std::optional<bool> &out) {
    if (ctx.is_null()) {
        out.reset();
        return true;
    }
    if (ctx.is_bool()) {
        out = ctx.current_token()->bval;
        return true;
    }
    if (ctx.is_integer()) {
        out = (ctx.current_token()->inum != 0);
        return true;
    }
    if (ctx.is_text()) {
        const std::string_view text = trim_java(ctx.current_token()->view);
        if (text.empty()) {
            out.reset();
            return true;
        }
        if (equals_ascii_case(text, "true")) {
            out = true;
            return true;
        }
        if (equals_ascii_case(text, "false")) {
            out = false;
            return true;
        }
    }
    return ctx.invalid_field("expected Java Boolean");
}

bool decode_response_gzip(JsonDecodeContext &ctx, ResponseGzipConfig &out) {
    if (ctx.is_bool()) {
        out = ResponseGzipConfig{
                .enabled = ctx.current_token()->bval,
                .level = kDefaultGzipLevel,
        };
        return true;
    }
    if (ctx.is_integer()) {
        const std::int64_t level = ctx.current_token()->inum;
        if (level < 1 || level > 9) {
            return ctx.out_of_range("gzip level must be between 1 and 9");
        }
        out = ResponseGzipConfig{
                .enabled = true,
                .level = static_cast<std::uint8_t>(level),
        };
        return true;
    }
    return ctx.invalid_field("gzip must be a boolean or an integer level between 1 and 9");
}

bool decode_optional_response_gzip(JsonDecodeContext &ctx, std::optional<ResponseGzipConfig> &out) {
    ResponseGzipConfig decoded;
    if (!decode_response_gzip(ctx, decoded)) {
        return false;
    }
    out = decoded;
    return true;
}

bool decode_duration_millis(JsonDecodeContext &ctx, std::optional<std::int64_t> &out) {
    if (ctx.is_null()) {
        out.reset();
        return true;
    }
    if (ctx.is_integer()) {
        out = ctx.current_token()->inum;
        return true;
    }
    if (!ctx.is_text()) {
        return ctx.invalid_field("unsupported duration token");
    }

    const std::string_view text = trim_java(ctx.current_token()->view);
    if (text.empty()) {
        out.reset();
        return true;
    }

    std::size_t digit_end = 0;
    while (digit_end < text.size() && text[digit_end] >= '0' && text[digit_end] <= '9') {
        ++digit_end;
    }
    if (digit_end == 0) {
        return ctx.invalid_field("unsupported duration");
    }

    const std::string_view suffix = text.substr(digit_end);
    if (!suffix.empty() && !equals_ascii_case(suffix, "ms") && !equals_ascii_case(suffix, "s")) {
        return ctx.invalid_field("unsupported duration");
    }

    std::uint32_t raw = 0;
    if (!parse_unsigned_decimal(text.substr(0, digit_end), raw) ||
        raw > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())) {
        return ctx.out_of_range("duration number exceeds Java int range");
    }

    std::uint32_t millis_bits = raw;
    if (equals_ascii_case(suffix, "s")) {
        // DurationDeserializer multiplies Java ints before widening, so the
        // two's-complement overflow is part of the accepted wire behavior.
        millis_bits *= 1000U;
    }
    const auto millis = std::bit_cast<std::int32_t>(millis_bits);
    out = millis;
    return true;
}

bool decode_data_size(JsonDecodeContext &ctx, std::optional<std::int64_t> &out) {
    if (ctx.is_null()) {
        out.reset();
        return true;
    }
    if (ctx.is_integer()) {
        out = ctx.current_token()->inum;
        return true;
    }
    if (!ctx.is_text()) {
        return ctx.invalid_field("unsupported data size token");
    }

    const std::string_view text = trim_java(ctx.current_token()->view);
    std::size_t digit_end = 0;
    while (digit_end < text.size() && text[digit_end] >= '0' && text[digit_end] <= '9') {
        ++digit_end;
    }
    if (digit_end == 0 || text.size() - digit_end > 1) {
        return ctx.invalid_field("unsupported data size");
    }

    unsigned int shift = 0;
    if (digit_end != text.size()) {
        switch (text[digit_end]) {
            case 'k':
            case 'K':
                shift = 10;
                break;
            case 'm':
            case 'M':
                shift = 20;
                break;
            case 'g':
            case 'G':
                shift = 30;
                break;
            default:
                return ctx.invalid_field("unsupported data size");
        }
    }

    std::uint64_t raw = 0;
    if (!parse_unsigned_decimal(text.substr(0, digit_end), raw) ||
        raw > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return ctx.out_of_range("data size number exceeds Java long range");
    }
    const std::uint64_t shifted = raw << shift;
    const std::int64_t result = std::bit_cast<std::int64_t>(shifted);
    if (result <= 0) {
        return ctx.invalid_field("data size string must produce a positive value");
    }
    out = result;
    return true;
}

bool decode_string_map(JsonDecodeContext &ctx, StringConfigMap &out, const ProjectRouteLimits &limits) {
    if (ctx.is_null()) {
        out.clear();
        return true;
    }
    StringConfigMap result;
    std::size_t entry_count = 0;
    const bool ok = decode_object_entries(ctx, "expected object or null", [&](std::string_view key) -> bool {
        if (entry_count >= limits.max_header_entries) {
            return ctx.limit_exceeded("entry count exceeds the configured limit");
        }
        ++entry_count;
        JsonDecodeContext::FieldScope scope(ctx, key);
        std::optional<std::string> decoded;
        if (!decode_nullable_java_string(ctx, decoded)) {
            return false;
        }
        set_string_entry(result, std::string(key), std::move(decoded));
        return true;
    });
    if (!ok) {
        return false;
    }
    out = std::move(result);
    return true;
}

bool decode_string_set(JsonDecodeContext &ctx, NullableStringSet &out, std::size_t max_items) {
    if (ctx.is_null()) {
        out.clear();
        return true;
    }
    NullableStringSet result;
    const bool ok = decode_array_elements(ctx, max_items, "expected array or null",
                                          "entry count exceeds the configured limit", [&](std::size_t) -> bool {
                                              std::optional<std::string> decoded;
                                              if (!decode_nullable_java_string(ctx, decoded)) {
                                                  return false;
                                              }
                                              if (std::find(result.begin(), result.end(), decoded) == result.end()) {
                                                  result.push_back(std::move(decoded));
                                              }
                                              return true;
                                          });
    if (!ok) {
        return false;
    }
    out = std::move(result);
    return true;
}

} // namespace fiber::access_server::config_detail
