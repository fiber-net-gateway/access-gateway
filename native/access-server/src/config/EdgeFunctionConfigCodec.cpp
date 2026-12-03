#include "AccessConfigCodec.h"

#include "AccessConfigErrorBuilder.h"
#include "AccessConfigJson.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fiber::access_server {
namespace {

using config_detail::decode_array_elements;
using config_detail::decode_struct;
using config_detail::DecodeFailure;
using config_detail::DecodeResult;
using config_detail::DuplicateFieldMode;
using config_detail::index_path;
using config_detail::invalid_field;
using config_detail::JsonDecodeContext;
using config_detail::make_error;
using config_detail::optional_field;
using config_detail::parse_json_object_or_null;
using config_detail::required_field;
using config_detail::StructDecodePolicy;
using config_detail::UnknownFieldMode;

constexpr std::int32_t kMaxPriority = 1'000'000;

std::string child(std::string_view parent, std::string_view key) {
    std::string path(parent);
    path.push_back('.');
    path.append(key);
    return path;
}

DecodeFailure config_error(AccessConfigErrorCode code, std::string field, std::string message) {
    return std::unexpected(make_error(code, std::move(field), std::move(message)));
}

bool is_lower_alnum(char value) noexcept { return (value >= 'a' && value <= 'z') || (value >= '0' && value <= '9'); }

// Function names are slug identities: they travel into Data IDs, metric
// labels, event logs, and evidence. Restrict to [a-z0-9-], 1..64 bytes,
// edges alphanumeric. Display names live in the console DB, not the wire.
bool valid_function_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > 64 || !is_lower_alnum(name.front()) || !is_lower_alnum(name.back())) {
        return false;
    }
    for (const char value: name) {
        if (!is_lower_alnum(value) && value != '-') {
            return false;
        }
    }
    return true;
}

bool valid_sha256_hex(std::string_view value) noexcept {
    if (value.size() != 64) {
        return false;
    }
    for (const char digit: value) {
        const bool ok = (digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f');
        if (!ok) {
            return false;
        }
    }
    return true;
}

// Glob bytes: printable, no ';'. Project names cannot contain ';' (the
// projects-list wire splits on it); high bytes pass through for UTF-8 names.
bool valid_glob(std::string_view glob) noexcept {
    if (glob.empty()) {
        return false;
    }
    for (const unsigned char value: glob) {
        if (value < 0x20U || value == 0x7FU || value == ';') {
            return false;
        }
    }
    return true;
}

bool decode_strict_int32(JsonDecodeContext &ctx, std::int32_t &out) {
    if (!ctx.is_integer()) {
        return ctx.invalid_field("expected an integer");
    }
    const std::int64_t parsed = ctx.current_token()->inum;
    if (parsed < std::numeric_limits<std::int32_t>::min() || parsed > std::numeric_limits<std::int32_t>::max()) {
        return ctx.out_of_range("integer out of range");
    }
    out = static_cast<std::int32_t>(parsed);
    return true;
}

bool decode_glob_list(JsonDecodeContext &ctx, std::vector<std::string> &out, const EdgeFunctionLimits &limits) {
    std::vector<std::string> result;
    const bool ok =
            decode_array_elements(ctx, limits.max_globs_per_selector, "expected an array of project name globs",
                                  "glob count exceeds the configured limit", [&](std::size_t) -> bool {
                                      if (!ctx.is_text()) {
                                          return ctx.invalid_field("expected a project name glob string");
                                      }
                                      const std::string_view glob = ctx.current_token()->view;
                                      if (!valid_glob(glob)) {
                                          return ctx.invalid_field("glob must be non-empty printable text without ';'");
                                      }
                                      if (glob.size() > limits.max_glob_bytes) {
                                          return ctx.limit_exceeded("glob bytes exceed the configured limit");
                                      }
                                      result.emplace_back(glob);
                                      return true;
                                  });
    if (!ok) {
        return false;
    }
    out = std::move(result);
    return true;
}

bool decode_projects_selector(JsonDecodeContext &ctx, EdgeFunctionProjectsSelector &out,
                              const EdgeFunctionLimits &limits) {
    static constexpr StructDecodePolicy kPolicy{
            .unknown = UnknownFieldMode::Reject,
            .duplicate = DuplicateFieldMode::Reject,
            .expected_object_message = "expected a projects selector",
            .unknown_field_message = "unknown field",
            .duplicate_field_message = "duplicate field",
    };
    const auto globs = [&limits](JsonDecodeContext &c, std::vector<std::string> &v) {
        return decode_glob_list(c, v, limits);
    };

    EdgeFunctionProjectsSelector projects;
    if (!decode_struct(ctx, projects, kPolicy, optional_field<&EdgeFunctionProjectsSelector::include, "include">(globs),
                       optional_field<&EdgeFunctionProjectsSelector::exclude, "exclude">(globs))) {
        return false;
    }
    if (projects.include.empty()) {
        return ctx.invalid_field("selector must declare at least one include glob");
    }
    out = std::move(projects);
    return true;
}

bool decode_sha256(JsonDecodeContext &ctx, std::string &out) {
    if (!ctx.is_text() || !valid_sha256_hex(ctx.current_token()->view)) {
        return ctx.invalid_field("expected 64 lowercase hex sha256 characters");
    }
    out.assign(ctx.current_token()->view);
    return true;
}

bool decode_phase(JsonDecodeContext &ctx, EdgeFunctionPhase &out) {
    if (!ctx.is_text()) {
        return ctx.invalid_field("expected a phase string");
    }
    const std::string_view phase = ctx.current_token()->view;
    if (phase == "request_head") {
        out = EdgeFunctionPhase::RequestHead;
        return true;
    }
    if (phase == "request_body") {
        out = EdgeFunctionPhase::RequestBody;
        return true;
    }
    return ctx.invalid_field("phase must be request_head or request_body");
}

bool decode_priority(JsonDecodeContext &ctx, std::int32_t &out) {
    std::int32_t parsed = 0;
    if (!decode_strict_int32(ctx, parsed)) {
        return false;
    }
    if (parsed < 0 || parsed > kMaxPriority) {
        return ctx.out_of_range("priority must be within [0, 1000000]");
    }
    out = parsed;
    return true;
}

bool decode_ratio(JsonDecodeContext &ctx, std::int32_t &out) {
    std::int32_t parsed = 0;
    if (!decode_strict_int32(ctx, parsed)) {
        return false;
    }
    if (parsed < 0 || parsed > kEdgeFunctionFullRatio) {
        return ctx.out_of_range("ratio must be within [0, 10000]");
    }
    out = parsed;
    return true;
}

bool decode_replaces(JsonDecodeContext &ctx, std::string &out) {
    if (!ctx.is_text() || !valid_function_name(ctx.current_token()->view)) {
        return ctx.invalid_field("replaces must name a function slug");
    }
    out.assign(ctx.current_token()->view);
    return true;
}

bool decode_index_entry(JsonDecodeContext &ctx, EdgeFunctionIndexEntry &out, const EdgeFunctionLimits &limits) {
    static constexpr StructDecodePolicy kPolicy{
            .unknown = UnknownFieldMode::Reject,
            .duplicate = DuplicateFieldMode::Reject,
            .expected_object_message = "expected a function object",
            .unknown_field_message = "unknown field",
            .duplicate_field_message = "duplicate field",
    };
    const auto name = [&limits](JsonDecodeContext &c, std::string &v) -> bool {
        if (!c.is_text() || !valid_function_name(c.current_token()->view)) {
            return c.invalid_field("function name must be 1-64 bytes of [a-z0-9-] with alphanumeric edges");
        }
        if (c.current_token()->view.size() > limits.max_function_name_bytes) {
            return c.limit_exceeded("function name bytes exceed the configured limit");
        }
        v.assign(c.current_token()->view);
        return true;
    };
    const auto projects = [&limits](JsonDecodeContext &c, EdgeFunctionProjectsSelector &v) {
        return decode_projects_selector(c, v, limits);
    };

    return decode_struct(
            ctx, out, kPolicy,
            required_field<&EdgeFunctionIndexEntry::name, "name">(name, "function is missing the name field"),
            required_field<&EdgeFunctionIndexEntry::sha256_hex, "sha256">(decode_sha256,
                                                                          "function is missing the sha256 field"),
            optional_field<&EdgeFunctionIndexEntry::phase, "phase">(decode_phase),
            required_field<&EdgeFunctionIndexEntry::projects, "projects">(projects,
                                                                          "function is missing the projects selector"),
            optional_field<&EdgeFunctionIndexEntry::priority, "priority">(decode_priority),
            optional_field<&EdgeFunctionIndexEntry::ratio, "ratio">(decode_ratio),
            optional_field<&EdgeFunctionIndexEntry::replaces, "replaces">(decode_replaces));
}

bool decode_version(JsonDecodeContext &ctx, std::int32_t &out) {
    std::int32_t parsed = 0;
    if (!decode_strict_int32(ctx, parsed)) {
        return false;
    }
    if (parsed < 0) {
        return ctx.out_of_range("version must be non-negative");
    }
    out = parsed;
    return true;
}

bool decode_functions_list(JsonDecodeContext &ctx, std::vector<EdgeFunctionIndexEntry> &out,
                           const EdgeFunctionLimits &limits) {
    std::vector<EdgeFunctionIndexEntry> functions;
    const bool ok = decode_array_elements(ctx, limits.max_functions, "expected an array of functions",
                                          "function count exceeds the configured limit", [&](std::size_t) -> bool {
                                              EdgeFunctionIndexEntry decoded;
                                              if (!decode_index_entry(ctx, decoded, limits)) {
                                                  return false;
                                              }
                                              for (const EdgeFunctionIndexEntry &existing: functions) {
                                                  if (existing.name == decoded.name) {
                                                      return ctx.fail(AccessConfigErrorCode::Conflict,
                                                                      "duplicate function name: " + decoded.name);
                                                  }
                                              }
                                              functions.push_back(std::move(decoded));
                                              return true;
                                          });
    if (!ok) {
        return false;
    }
    out = std::move(functions);
    return true;
}

bool decode_index_config(JsonDecodeContext &ctx, EdgeFunctionIndexConfig &out, const EdgeFunctionLimits &limits) {
    static constexpr StructDecodePolicy kPolicy{
            .unknown = UnknownFieldMode::Reject,
            .duplicate = DuplicateFieldMode::Reject,
            .expected_object_message = "edge-function index must be an object or null",
            .unknown_field_message = "unknown field",
            .duplicate_field_message = "duplicate field",
            .unknown_field_root_prefix = "index",
    };
    const auto functions = [&limits](JsonDecodeContext &c, std::vector<EdgeFunctionIndexEntry> &v) {
        return decode_functions_list(c, v, limits);
    };

    return decode_struct(ctx, out, kPolicy,
                         required_field<&EdgeFunctionIndexConfig::version, "version">(
                                 decode_version, "index is missing the version field"),
                         optional_field<&EdgeFunctionIndexConfig::functions, "functions">(functions));
}

// `replaces` relationships need the whole index, so they run after every entry
// decoded. The rules keep one project's bucket windows disjoint: a chain or a
// second canary of one target would leave two functions claiming a bucket. The
// index is capped at max_functions, so the quadratic scan stays small.
DecodeResult<void> validate_replaces(const EdgeFunctionIndexConfig &config) {
    const auto &functions = config.functions;
    for (std::size_t index = 0; index < functions.size(); ++index) {
        const EdgeFunctionIndexEntry &function = functions[index];
        if (function.replaces.empty()) {
            continue;
        }
        const std::string field = child(index_path("functions", index), "replaces");
        if (function.replaces == function.name) {
            return std::unexpected(invalid_field(field, "function cannot replace itself"));
        }
        const auto target = std::ranges::find(functions, function.replaces, &EdgeFunctionIndexEntry::name);
        if (target == functions.end()) {
            return std::unexpected(invalid_field(field, "replaces target is not in the index"));
        }
        if (target->phase != function.phase) {
            return config_error(AccessConfigErrorCode::Conflict, field, "replaces target runs in a different phase");
        }
        if (!target->replaces.empty()) {
            return config_error(AccessConfigErrorCode::Conflict, field, "replaces target must not replace another");
        }
        for (std::size_t other = 0; other < index; ++other) {
            if (functions[other].replaces == function.replaces) {
                return config_error(AccessConfigErrorCode::Conflict, field,
                                    "replaces target is already replaced by " + functions[other].name);
            }
        }
    }
    return {};
}

} // namespace

EdgeFunctionIndexResult parse_edge_function_index_config(std::string_view content, const AccessConfigLimits &limits) {
    const EdgeFunctionLimits &edge_limits = limits.edge_functions;
    if (content.empty()) {
        return std::optional<EdgeFunctionIndexConfig>{};
    }
    if (content.size() > edge_limits.max_payload_bytes) {
        return config_error(AccessConfigErrorCode::LimitExceeded, "payload",
                            "edge-function index payload exceeds the configured byte limit");
    }

    EdgeFunctionIndexConfig config;
    auto parsed = parse_json_object_or_null(
            content, "edge-function index must be an object or null",
            [&](JsonDecodeContext &ctx) { return decode_index_config(ctx, config, edge_limits); });
    if (!parsed) {
        return std::unexpected(std::move(parsed.error()));
    }
    if (!*parsed) {
        return std::optional<EdgeFunctionIndexConfig>(EdgeFunctionIndexConfig{});
    }
    if (auto within_limits = validate_edge_function_index_limits(config, limits); !within_limits) {
        return std::unexpected(std::move(within_limits.error()));
    }
    if (auto valid = validate_replaces(config); !valid) {
        return std::unexpected(std::move(valid.error()));
    }
    return std::optional<EdgeFunctionIndexConfig>(std::move(config));
}

} // namespace fiber::access_server
