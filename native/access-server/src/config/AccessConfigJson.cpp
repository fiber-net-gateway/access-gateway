#include "AccessConfigJson.h"

#include <array>
#include <charconv>
#include <utility>

namespace fiber::access_server::config_detail {

JsonDecodeContext::JsonDecodeContext(std::string_view input) noexcept : input_(input) {}

bool JsonDecodeContext::start_document() {
    if (!parser_.feed(input_.data(), input_.size())) {
        return fail_parser();
    }
    parser_.finish();
    return advance("expected a JSON document");
}

bool JsonDecodeContext::finish_document() {
    switch (parser_.next()) {
        case json::JsonParser::Status::Complete:
            return true;
        case json::JsonParser::Status::Token:
            return fail_parser_message("value parser did not consume the complete JSON value");
        case json::JsonParser::Status::NeedMore:
            return fail_parser_message("typed JSON parse requires finished input");
        case json::JsonParser::Status::Error:
            return fail_parser();
    }
    return fail_parser_message("invalid parser state");
}

bool JsonDecodeContext::current_number_text(std::string_view &out) {
    const json::Token *token = parser_.current_token();
    if (!token || token->role != json::TokenRole::Value) {
        return fail_parser_message("expected JSON number");
    }
    if (token->kind == json::TokenKind::BigNumber) {
        out = token->view;
        return true;
    }
    if (token->kind == json::TokenKind::Double) {
        const std::size_t offset = parser_.current_offset();
        const std::size_t end = parser_.current_end_offset();
        if (offset > end || end > input_.size()) {
            return fail_parser_message("invalid JSON number range");
        }
        out = input_.substr(offset, end - offset);
        return true;
    }
    return fail_parser_message("expected JSON number");
}

bool JsonDecodeContext::advance(const char *eof_message) {
    switch (parser_.next()) {
        case json::JsonParser::Status::Token:
            return true;
        case json::JsonParser::Status::NeedMore:
            return fail_parser_message("typed JSON parse requires finished input");
        case json::JsonParser::Status::Complete:
            return fail_parser_message(eof_message);
        case json::JsonParser::Status::Error:
            return fail_parser();
    }
    return fail_parser_message("invalid parser state");
}

bool JsonDecodeContext::skip_value() {
    const json::Token *token = parser_.current_token();
    if (!token || token->role != json::TokenRole::Value) {
        return fail_parser_message("expected JSON value");
    }
    switch (token->kind) {
        case json::TokenKind::Null:
        case json::TokenKind::Bool:
        case json::TokenKind::Integer:
        case json::TokenKind::BigNumber:
        case json::TokenKind::Double:
        case json::TokenKind::Text:
            return true;
        case json::TokenKind::StartObj:
        case json::TokenKind::StartArr:
            break;
        case json::TokenKind::EndObj:
        case json::TokenKind::EndArr:
            return fail_parser_message("expected JSON value");
    }

    std::size_t depth = 1;
    while (depth > 0) {
        if (!advance("unexpected end of JSON value")) {
            return false;
        }
        token = parser_.current_token();
        if (token->kind == json::TokenKind::StartObj || token->kind == json::TokenKind::StartArr) {
            ++depth;
        } else if (token->kind == json::TokenKind::EndObj || token->kind == json::TokenKind::EndArr) {
            --depth;
        }
    }
    return true;
}

std::string JsonDecodeContext::current_path() const {
    std::string path;
    for (std::size_t i = 0; i < depth_; ++i) {
        const PathSegment &segment = segment_at(i);
        if (segment.is_index) {
            std::array<char, 32> digits{};
            const auto conversion = std::to_chars(digits.data(), digits.data() + digits.size(), segment.index);
            path.push_back('[');
            path.append(digits.data(), conversion.ptr);
            path.push_back(']');
        } else {
            if (!path.empty()) {
                path.push_back('.');
            }
            path.append(segment.key);
        }
    }
    return path;
}

std::string JsonDecodeContext::child_field_path(std::string_view child) const {
    const std::string parent = current_path();
    return child_path(parent, child);
}

bool JsonDecodeContext::fail(AccessConfigErrorCode code, std::string message) {
    return fail_at(code, current_path(), std::move(message));
}

bool JsonDecodeContext::fail_at(AccessConfigErrorCode code, std::string field, std::string message,
                                std::size_t offset) {
    if (!error_) {
        error_ = make_error(code, std::move(field), std::move(message), offset);
    }
    return false;
}

bool JsonDecodeContext::fail_child(AccessConfigErrorCode code, std::string_view child, std::string message) {
    return fail_at(code, child_field_path(child), std::move(message));
}

bool JsonDecodeContext::invalid_field(std::string message) {
    return fail(AccessConfigErrorCode::InvalidField, std::move(message));
}

bool JsonDecodeContext::out_of_range(std::string message) {
    return fail(AccessConfigErrorCode::OutOfRange, std::move(message));
}

bool JsonDecodeContext::limit_exceeded(std::string message) {
    return fail(AccessConfigErrorCode::LimitExceeded, std::move(message));
}

bool JsonDecodeContext::fail_parser() {
    const json::ParseError &error = parser_.error();
    return fail_at(AccessConfigErrorCode::InvalidJson, {}, error.message ? error.message : "invalid JSON",
                   error.offset);
}

bool JsonDecodeContext::fail_parser_message(const char *message) {
    (void) parser_.fail(message);
    return fail_parser();
}

AccessConfigError JsonDecodeContext::take_error() {
    if (error_) {
        AccessConfigError result = std::move(*error_);
        error_.reset();
        return result;
    }
    const json::ParseError &error = parser_.error();
    return make_error(AccessConfigErrorCode::InvalidJson, {}, error.message ? error.message : "invalid JSON",
                      error.offset);
}

void JsonDecodeContext::push_key(std::string_view key) {
    const PathSegment segment{.is_index = false, .key = key, .index = 0};
    if (depth_ < kInlinePathDepth) {
        inline_path_[depth_] = segment;
    } else {
        overflow_path_.push_back(segment);
    }
    ++depth_;
}

void JsonDecodeContext::push_index(std::size_t index) {
    const PathSegment segment{.is_index = true, .key = {}, .index = index};
    if (depth_ < kInlinePathDepth) {
        inline_path_[depth_] = segment;
    } else {
        overflow_path_.push_back(segment);
    }
    ++depth_;
}

void JsonDecodeContext::pop_path() noexcept {
    if (depth_ == 0) {
        return;
    }
    --depth_;
    if (depth_ >= kInlinePathDepth && !overflow_path_.empty()) {
        overflow_path_.pop_back();
    }
}

const JsonDecodeContext::PathSegment &JsonDecodeContext::segment_at(std::size_t pos) const noexcept {
    if (pos < kInlinePathDepth) {
        return inline_path_[pos];
    }
    return overflow_path_[pos - kInlinePathDepth];
}

} // namespace fiber::access_server::config_detail
