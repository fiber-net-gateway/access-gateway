// Shared helpers of the JSON access log tests: a strict reader for one access
// line and an in-memory capture that stands in for the log pipeline.
#ifndef FIBER_ACCESS_SERVER_TESTS_JSON_ACCESS_LOG_SUPPORT_H
#define FIBER_ACCESS_SERVER_TESTS_JSON_ACCESS_LOG_SUPPORT_H

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fiber/common/json/JsonParser.h>

#include "observability/AccessLogChannel.h"

namespace fiber::access_server::test {

// (key, value) pairs of one access line, in wire order.
using JsonAccessFields = std::vector<std::pair<std::string, std::string>>;

// Decodes one JSON access line with Fiber's own JSON parser. Returns nullopt
// unless the line is a flat JSON object whose values are all strings.
inline std::optional<JsonAccessFields> parse_json_access_line(std::string_view line) noexcept {
    if (!line.empty() && line.back() == '\n') {
        line.remove_suffix(1);
    }
    fiber::json::JsonParser parser;
    if (!parser.feed(line.data(), line.size())) {
        return std::nullopt;
    }
    parser.finish();
    JsonAccessFields fields;
    std::string key;
    bool expect_key = true;
    bool object_open = false;
    for (;;) {
        const auto status = parser.next();
        if (status == fiber::json::JsonParser::Status::Complete) {
            break;
        }
        if (status != fiber::json::JsonParser::Status::Token) {
            return std::nullopt;
        }
        const fiber::json::Token *const token = parser.current_token();
        if (token == nullptr) {
            return std::nullopt;
        }
        using Kind = fiber::json::TokenKind;
        using Role = fiber::json::TokenRole;
        if (token->kind == Kind::StartObj) {
            if (object_open) {
                return std::nullopt;
            }
            object_open = true;
            continue;
        }
        if (token->kind == Kind::EndObj) {
            continue;
        }
        if (token->kind != Kind::Text) {
            return std::nullopt;
        }
        if (token->role == Role::ObjectKey) {
            if (!expect_key) {
                return std::nullopt;
            }
            key.assign(token->view);
            expect_key = false;
            continue;
        }
        if (expect_key) {
            return std::nullopt;
        }
        fields.emplace_back(std::move(key), std::string(token->view));
        expect_key = true;
    }
    if (!object_open || !expect_key) {
        return std::nullopt;
    }
    return fields;
}

// Value of one field; the test fails when the line does not carry it.
inline std::string json_field(const JsonAccessFields &fields, std::string_view key) {
    for (const auto &[name, value]: fields) {
        if (name == key) {
            return value;
        }
    }
    ADD_FAILURE() << "the JSON access line has no field \"" << key << '"';
    return {};
}

// Installs the JSON access log for the lifetime of the object. Lines go to
// lines() instead of the log pipeline, so no logger manager is needed.
class JsonAccessLogCapture final {
public:
    JsonAccessLogCapture() {
        set_access_json_log_sink(&JsonAccessLogCapture::collect, this);
        install_access_log_channel("access-server-test-entry", /*json_access_log=*/true);
    }

    JsonAccessLogCapture(const JsonAccessLogCapture &) = delete;
    JsonAccessLogCapture &operator=(const JsonAccessLogCapture &) = delete;

    ~JsonAccessLogCapture() {
        uninstall_access_log_channel();
        set_access_json_log_sink(nullptr, nullptr);
    }

    // One entry per request, without the trailing newline.
    [[nodiscard]] const std::vector<std::string> &lines() const noexcept { return lines_; }

private:
    static void collect(void *context, std::string_view line) noexcept {
        if (!line.empty() && line.back() == '\n') {
            line.remove_suffix(1);
        }
        try {
            static_cast<JsonAccessLogCapture *>(context)->lines_.emplace_back(line);
        } catch (...) {
        }
    }

    std::vector<std::string> lines_;
};

} // namespace fiber::access_server::test

#endif // FIBER_ACCESS_SERVER_TESTS_JSON_ACCESS_LOG_SUPPORT_H
