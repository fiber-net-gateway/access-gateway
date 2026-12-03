#ifndef FIBER_ACCESS_SERVER_ACCESS_CONFIG_JSON_H
#define FIBER_ACCESS_SERVER_ACCESS_CONFIG_JSON_H

#include "AccessConfigErrorBuilder.h"

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <fiber/common/json/JsonParser.h>

namespace fiber::access_server::config_detail {

class JsonDecodeContext {
public:
    class FieldScope {
    public:
        FieldScope(JsonDecodeContext &ctx, std::string_view key) : ctx_(ctx) { ctx_.push_key(key); }
        ~FieldScope() noexcept { ctx_.pop_path(); }

        FieldScope(const FieldScope &) = delete;
        FieldScope &operator=(const FieldScope &) = delete;

    private:
        JsonDecodeContext &ctx_;
    };

    class IndexScope {
    public:
        IndexScope(JsonDecodeContext &ctx, std::size_t index) : ctx_(ctx) { ctx_.push_index(index); }
        ~IndexScope() noexcept { ctx_.pop_path(); }

        IndexScope(const IndexScope &) = delete;
        IndexScope &operator=(const IndexScope &) = delete;

    private:
        JsonDecodeContext &ctx_;
    };

    explicit JsonDecodeContext(std::string_view input) noexcept;

    JsonDecodeContext(const JsonDecodeContext &) = delete;
    JsonDecodeContext &operator=(const JsonDecodeContext &) = delete;

    [[nodiscard]] bool start_document();
    [[nodiscard]] bool finish_document();

    [[nodiscard]] const json::Token *current_token() const noexcept { return parser_.current_token(); }
    [[nodiscard]] bool is_null() const noexcept { return current_value_kind(json::TokenKind::Null); }
    [[nodiscard]] bool is_bool() const noexcept { return current_value_kind(json::TokenKind::Bool); }
    [[nodiscard]] bool is_integer() const noexcept { return current_value_kind(json::TokenKind::Integer); }
    [[nodiscard]] bool is_double() const noexcept { return current_value_kind(json::TokenKind::Double); }
    [[nodiscard]] bool is_big_number() const noexcept { return current_value_kind(json::TokenKind::BigNumber); }
    [[nodiscard]] bool is_text() const noexcept { return current_value_kind(json::TokenKind::Text); }
    [[nodiscard]] bool is_array() const noexcept { return current_value_kind(json::TokenKind::StartArr); }
    [[nodiscard]] bool is_object() const noexcept { return current_value_kind(json::TokenKind::StartObj); }

    [[nodiscard]] bool current_number_text(std::string_view &out);

    [[nodiscard]] bool advance(const char *eof_message);
    [[nodiscard]] bool skip_value();

    [[nodiscard]] bool at_root() const noexcept { return depth_ == 0; }
    [[nodiscard]] std::string current_path() const;
    [[nodiscard]] std::string child_field_path(std::string_view child) const;

    bool fail(AccessConfigErrorCode code, std::string message);
    bool fail_at(AccessConfigErrorCode code, std::string field, std::string message, std::size_t offset = 0);
    bool fail_child(AccessConfigErrorCode code, std::string_view child, std::string message);
    bool invalid_field(std::string message);
    bool out_of_range(std::string message);
    bool limit_exceeded(std::string message);
    bool fail_parser();
    bool fail_parser_message(const char *message);

    [[nodiscard]] bool has_error() const noexcept { return error_.has_value(); }
    [[nodiscard]] AccessConfigError take_error();

private:
    struct PathSegment {
        bool is_index = false;
        std::string_view key;
        std::size_t index = 0;
    };

    static constexpr std::size_t kInlinePathDepth = 16;

    [[nodiscard]] bool current_value_kind(json::TokenKind kind) const noexcept {
        const json::Token *token = parser_.current_token();
        return token != nullptr && token->role == json::TokenRole::Value && token->kind == kind;
    }

    void push_key(std::string_view key);
    void push_index(std::size_t index);
    void pop_path() noexcept;
    [[nodiscard]] const PathSegment &segment_at(std::size_t pos) const noexcept;

    json::JsonParser parser_;
    std::string_view input_;
    std::optional<AccessConfigError> error_;
    std::array<PathSegment, kInlinePathDepth> inline_path_{};
    std::vector<PathSegment> overflow_path_;
    std::size_t depth_ = 0;
};

template<typename DecodeObjectFn>
[[nodiscard]] DecodeResult<bool> parse_json_object_or_null(std::string_view content, const char *invalid_root_message,
                                                           DecodeObjectFn &&decode_object) {
    JsonDecodeContext ctx(content);
    if (!ctx.start_document()) {
        return std::unexpected(ctx.take_error());
    }
    if (ctx.is_null()) {
        if (!ctx.finish_document()) {
            return std::unexpected(ctx.take_error());
        }
        return false;
    }
    if (!ctx.is_object()) {
        return std::unexpected(make_error(AccessConfigErrorCode::InvalidRoot, {}, invalid_root_message));
    }
    if (!decode_object(ctx)) {
        return std::unexpected(ctx.take_error());
    }
    if (!ctx.finish_document()) {
        return std::unexpected(ctx.take_error());
    }
    return true;
}

template<typename EntryFn>
[[nodiscard]] bool decode_object_entries(JsonDecodeContext &ctx, const char *expected_message, EntryFn &&on_entry) {
    if (!ctx.is_object()) {
        return ctx.invalid_field(expected_message);
    }
    if (!ctx.advance("unexpected end of JSON object")) {
        return false;
    }
    const json::Token *token = ctx.current_token();
    if (token && token->kind == json::TokenKind::EndObj) {
        return true;
    }

    while (true) {
        token = ctx.current_token();
        if (!token || token->role != json::TokenRole::ObjectKey || token->kind != json::TokenKind::Text) {
            return ctx.fail_parser_message("expected object key");
        }

        constexpr std::size_t kInlineKeyBytes = 128;
        char inline_key[kInlineKeyBytes];
        std::string overflow_key;
        std::string_view key;
        if (token->view.size() <= kInlineKeyBytes) {
            if (!token->view.empty()) {
                std::memcpy(inline_key, token->view.data(), token->view.size());
            }
            key = std::string_view(inline_key, token->view.size());
        } else {
            overflow_key.assign(token->view);
            key = overflow_key;
        }

        if (!ctx.advance("object key without value")) {
            return false;
        }
        if (!on_entry(key)) {
            return false;
        }
        if (!ctx.advance("unexpected end of JSON object")) {
            return false;
        }
        token = ctx.current_token();
        if (token && token->kind == json::TokenKind::EndObj) {
            return true;
        }
    }
}

template<typename ElementFn>
[[nodiscard]] bool decode_array_elements(JsonDecodeContext &ctx, std::size_t max_items, const char *expected_message,
                                         const char *limit_message, ElementFn &&on_element) {
    if (!ctx.is_array()) {
        return ctx.invalid_field(expected_message);
    }
    if (!ctx.advance("unexpected end of JSON array")) {
        return false;
    }
    const json::Token *token = ctx.current_token();
    if (token && token->kind == json::TokenKind::EndArr) {
        return true;
    }

    std::size_t index = 0;
    while (true) {
        if (index >= max_items) {
            return ctx.limit_exceeded(limit_message);
        }
        {
            JsonDecodeContext::IndexScope scope(ctx, index);
            if (!on_element(index)) {
                return false;
            }
        }
        if (!ctx.advance("unexpected end of JSON array")) {
            return false;
        }
        token = ctx.current_token();
        if (token && token->kind == json::TokenKind::EndArr) {
            return true;
        }
        ++index;
    }
}

template<std::size_t N>
struct FixedFieldName {
    char data[N]{};

    consteval FixedFieldName(const char (&str)[N]) noexcept {
        for (std::size_t i = 0; i < N; ++i) {
            data[i] = str[i];
        }
    }

    [[nodiscard]] constexpr std::string_view view() const noexcept { return {data, N - 1}; }
};

template<typename T>
struct MemberPointerTraits;

template<typename Owner, typename Value>
struct MemberPointerTraits<Value Owner::*> {
    using owner_type = Owner;
    using value_type = Value;
};

enum class UnknownFieldMode : std::uint8_t {
    Ignore,
    Reject,
};

enum class DuplicateFieldMode : std::uint8_t {
    LastWins,
    Reject,
};

enum class FieldPresence : std::uint8_t {
    Optional,
    Required,
};

struct StructDecodePolicy {
    UnknownFieldMode unknown = UnknownFieldMode::Ignore;
    DuplicateFieldMode duplicate = DuplicateFieldMode::LastWins;
    const char *expected_object_message = "expected object";
    const char *unknown_field_message = "unknown field";
    const char *duplicate_field_message = "duplicate field";
    std::string_view unknown_field_root_prefix = {};
};

template<auto Member, FixedFieldName Name, typename Decoder>
struct StructField {
    using traits = MemberPointerTraits<decltype(Member)>;
    using owner_type = typename traits::owner_type;
    using value_type = typename traits::value_type;

    static constexpr std::string_view kName = Name.view();

    Decoder decoder;
    FieldPresence presence = FieldPresence::Optional;
    const char *missing_message = "field is required";

    template<typename Struct>
    [[nodiscard]] bool parse(JsonDecodeContext &ctx, Struct &target) const {
        return decoder(ctx, target.*Member);
    }
};

template<auto Member, FixedFieldName Name, typename Decoder>
[[nodiscard]] constexpr StructField<Member, Name, std::decay_t<Decoder>> optional_field(Decoder &&decoder) {
    return StructField<Member, Name, std::decay_t<Decoder>>{
            .decoder = std::forward<Decoder>(decoder),
            .presence = FieldPresence::Optional,
    };
}

template<auto Member, FixedFieldName Name, typename Decoder>
[[nodiscard]] constexpr StructField<Member, Name, std::decay_t<Decoder>>
required_field(Decoder &&decoder, const char *missing_message = "field is required") {
    return StructField<Member, Name, std::decay_t<Decoder>>{
            .decoder = std::forward<Decoder>(decoder),
            .presence = FieldPresence::Required,
            .missing_message = missing_message,
    };
}

template<typename... Fields>
[[nodiscard]] consteval bool unique_struct_field_names() noexcept {
    constexpr std::array<std::string_view, sizeof...(Fields)> kNames{Fields::kName...};
    for (std::size_t left = 0; left < kNames.size(); ++left) {
        for (std::size_t right = left + 1; right < kNames.size(); ++right) {
            if (kNames[left] == kNames[right]) {
                return false;
            }
        }
    }
    return true;
}

template<typename Struct, typename... Fields>
[[nodiscard]] bool decode_struct(JsonDecodeContext &ctx, Struct &out, const StructDecodePolicy &policy,
                                 const Fields &...fields) {
    static_assert((std::is_base_of_v<typename Fields::owner_type, Struct> && ...),
                  "StructField member does not belong to target struct");
    static_assert(unique_struct_field_names<Fields...>(), "duplicate JSON field name in struct schema");

    constexpr std::size_t kFieldCount = sizeof...(Fields);
    std::bitset<kFieldCount> seen;
    const auto field_tuple = std::tie(fields...);

    const bool ok = decode_object_entries(ctx, policy.expected_object_message, [&](std::string_view key) -> bool {
        bool matched = false;
        bool field_ok = true;
        auto try_match = [&]<std::size_t I>() {
            if (matched) {
                return;
            }
            const auto &spec = std::get<I>(field_tuple);
            if (spec.kName != key) {
                return;
            }
            matched = true;
            JsonDecodeContext::FieldScope scope(ctx, key);
            if (seen[I] && policy.duplicate == DuplicateFieldMode::Reject) {
                field_ok = ctx.invalid_field(policy.duplicate_field_message);
                return;
            }
            seen[I] = true;
            field_ok = spec.parse(ctx, out);
        };
        [&]<std::size_t... I>(std::index_sequence<I...>) {
            (try_match.template operator()<I>(), ...);
        }(std::make_index_sequence<kFieldCount>{});

        if (!matched) {
            if (policy.unknown == UnknownFieldMode::Reject) {
                if (ctx.at_root() && !policy.unknown_field_root_prefix.empty()) {
                    return ctx.fail_at(AccessConfigErrorCode::InvalidField,
                                       child_path(policy.unknown_field_root_prefix, key), policy.unknown_field_message);
                }
                JsonDecodeContext::FieldScope scope(ctx, key);
                return ctx.invalid_field(policy.unknown_field_message);
            }
            return ctx.skip_value();
        }
        return field_ok;
    });
    if (!ok) {
        return false;
    }

    bool missing_ok = true;
    auto check_required = [&]<std::size_t I>() {
        if (!missing_ok) {
            return;
        }
        const auto &spec = std::get<I>(field_tuple);
        if (spec.presence == FieldPresence::Required && !seen[I]) {
            missing_ok = ctx.fail_child(AccessConfigErrorCode::InvalidField, spec.kName, spec.missing_message);
        }
    };
    [&]<std::size_t... I>(std::index_sequence<I...>) {
        (check_required.template operator()<I>(), ...);
    }(std::make_index_sequence<kFieldCount>{});
    return missing_ok;
}

} // namespace fiber::access_server::config_detail

#endif // FIBER_ACCESS_SERVER_ACCESS_CONFIG_JSON_H
