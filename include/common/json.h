#pragma once

#include <glaze/glaze.hpp>
#include <glaze/json/json_t.hpp>

#include <optional>
#include <string>
#include <string_view>

#include "common/util.h"

namespace imza {

inline constexpr glz::opts JSON_READ {
    .error_on_unknown_keys = false,
    .skip_null_members     = true,
};

inline constexpr glz::opts JSON_WRITE {
    .skip_null_members = true,
};

inline constexpr glz::opts JSON_WRITE_PRETTY {
    .skip_null_members = true,
    .prettify          = true,
    .indentation_width = 2,
};

// Glaze emits raw NULs for unescaped control bytes and byte-sliced tool
// output can end mid-UTF-8 sequence; strip both inside JSON strings.
inline std::optional<std::string> repair_json_string_bytes(
    std::string_view json)
{
    std::optional<std::string> repaired;
    std::size_t copied = 0;
    bool in_string     = false;
    bool escaped       = false;
    const auto drop    = [&](std::size_t i) {
        if (!repaired) {
            repaired.emplace(json.substr(0, i));
            copied = i;
        }
        repaired->append(json.substr(copied, i - copied));
        copied = i + 1;
    };
    for (std::size_t i = 0; i < json.size();) {
        const unsigned char c = static_cast<unsigned char>(json[i]);
        if (escaped) {
            escaped = false;
            ++i;
        } else if (in_string && c == '\\') {
            escaped = true;
            ++i;
        } else if (c == '"') {
            in_string = !in_string;
            ++i;
        } else if (in_string && c < 0x20) {
            drop(i);
            ++i;
        } else if (in_string && c >= 0x80) {
            const std::size_t length = utf8_valid_sequence_length(json, i);
            if (length == 0) {
                drop(i);
            }
            i += length == 0 ? 1 : length;
        } else {
            ++i;
        }
    }
    if (repaired) {
        repaired->append(json.substr(copied));
    }
    return repaired;
}

// Fast gate: Glaze skips UTF-8 validation on read, so any control or non-ASCII
// byte triggers repair before parsing.
inline bool json_needs_byte_repair(std::string_view text)
{
    for (const char c : text) {
        const unsigned char b = static_cast<unsigned char>(c);
        if (b < 0x20 || b >= 0x80) {
            return true;
        }
    }
    return false;
}

template <typename T>
[[nodiscard]] glz::error_ctx json_parse_checked(std::string_view text, T& out)
{
    if (!json_needs_byte_repair(text)) {
        return glz::read<JSON_READ>(out, text);
    }
    if (auto repaired = repair_json_string_bytes(text)) {
        return glz::read<JSON_READ>(out, *repaired);
    }
    return glz::read<JSON_READ>(out, text);
}

[[nodiscard]] inline std::string json_parse_error(
    std::string_view text, const glz::error_ctx& error)
{
    return glz::format_error(error, text);
}

template <typename T> bool json_parse(std::string_view text, T& out)
{
    return !json_parse_checked(text, out);
}

template <typename T> std::string json_dump(const T& value)
{
    std::string out = glz::write<JSON_WRITE>(value).value_or(std::string { });
    if (auto repaired = repair_json_string_bytes(out)) {
        return std::move(*repaired);
    }
    return out;
}

template <typename T> std::string json_dump_pretty(const T& value)
{
    std::string out
        = glz::write<JSON_WRITE_PRETTY>(value).value_or(std::string { });
    if (auto repaired = repair_json_string_bytes(out)) {
        return std::move(*repaired);
    }
    return out;
}

template <typename T>
[[nodiscard]] std::optional<std::string> json_dump_checked(const T& value)
{
    auto out = glz::write<JSON_WRITE>(value);
    if (!out) {
        return std::nullopt;
    }
    if (auto repaired = repair_json_string_bytes(*out)) {
        return std::move(*repaired);
    }
    return std::move(out.value());
}

template <typename T>
[[nodiscard]] std::optional<std::string> json_dump_pretty_checked(
    const T& value)
{
    auto out = glz::write<JSON_WRITE_PRETTY>(value);
    if (!out) {
        return std::nullopt;
    }
    if (auto repaired = repair_json_string_bytes(*out)) {
        return std::move(*repaired);
    }
    return std::move(out.value());
}

template <typename Range> std::string json_dump_array(const Range& items)
{
    std::string out;
    if (glz::write<JSON_WRITE>(items, out)) {
        std::string degraded = "[";
        bool first           = true;
        for (const auto& item : items) {
            if (!first) {
                degraded += ',';
            }
            first = false;
            degraded += json_dump(item);
        }
        degraded += ']';
        return degraded;
    }
    if (auto repaired = repair_json_string_bytes(out)) {
        return std::move(*repaired);
    }
    return out;
}

using JsonValue = glz::json_t;

inline const JsonValue* find_member(
    const JsonValue& value, std::string_view key)
{
    if (!value.is_object()) {
        return nullptr;
    }
    const auto& object = value.get<JsonValue::object_t>();
    const auto found   = object.find(key);
    return found == object.end() ? nullptr : &found->second;
}

// Explicit empty object: default JsonValue is null, which strict JSON-RPC
// peers reject where an object is required.
inline JsonValue json_object() { return JsonValue(JsonValue::object_t { }); }

inline std::string json_string_member(const JsonValue& object,
    std::string_view key, std::string_view fallback = { })
{
    const JsonValue* found = find_member(object, key);
    return found != nullptr && found->is_string() ? found->get<std::string>()
                                                  : std::string(fallback);
}

} // namespace imza
