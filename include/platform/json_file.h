#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include "common/json.h"
#include "common/types.h"
#include "platform/file_lock.h"

namespace imza {

enum class JsonFormat { COMPACT, PRETTY };

Status write_json_file(
    const std::filesystem::path& path, std::string_view serialized);

std::optional<std::string> read_text_file(const std::filesystem::path& path);

std::optional<JsonValue> read_json_file(const std::filesystem::path& path);

Status mutate_json_file(const std::filesystem::path& path,
    const std::function<bool(JsonValue&)>& mutate);

template <typename Wire>
Status read_json_doc(const std::filesystem::path& path, Wire& out)
{
    const std::optional<std::string> text = read_text_file(path);
    if (!text) {
        return Status::NOT_FOUND;
    }
    return json_parse_checked(*text, out) ? Status::JSON_ERROR : Status::OK;
}

template <typename Wire>
Status write_json_doc(const std::filesystem::path& path, const Wire& value,
    JsonFormat format = JsonFormat::COMPACT)
{
    const auto serialized = format == JsonFormat::PRETTY
        ? json_dump_pretty_checked(value)
        : json_dump_checked(value);
    if (!serialized) {
        return Status::JSON_ERROR;
    }
    return write_json_file(path, *serialized);
}

// Sidecar-locked read-modify-write over a Glaze-reflected wire struct.
template <typename Wire>
Status mutate_json_doc(const std::filesystem::path& path,
    const std::function<bool(Wire&)>& mutate,
    JsonFormat format = JsonFormat::COMPACT)
{
    const auto lock = acquire_file_lock(
        path, FileLockRequest { FileLockMode::EXCLUSIVE, true });
    if (!std::holds_alternative<FileLock>(lock)) {
        return Status::CONFIG_ERROR;
    }
    Wire doc { };
    if (const auto text = read_text_file(path)) {
        Wire parsed { };
        if (!json_parse_checked(*text, parsed)) {
            doc = std::move(parsed);
        }
    }
    if (!mutate(doc)) {
        return Status::OK;
    }
    return write_json_doc(path, doc, format);
}

} // namespace imza
