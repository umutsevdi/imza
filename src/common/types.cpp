#include "common/types.h"

#include "common/util.h"

namespace imza {

std::string Attachment::encoded_or_compute() const
{
    if (type == Type::TEXT) {
        return { };
    }
    return encoded.empty() ? base64_encode(content) : encoded;
}

const char* Attachment::type_name() const
{
    switch (type) {
    case Type::TEXT: return "text";
    case Type::IMAGE: return "image";
    case Type::PDF: return "pdf";
    }
    return "text";
}

std::optional<Attachment::Type> Attachment::parse_type(std::string_view name)
{
    if (name == "text") {
        return Type::TEXT;
    }
    if (name == "image") {
        return Type::IMAGE;
    }
    if (name == "pdf") {
        return Type::PDF;
    }
    return std::nullopt;
}

std::string to_config_effort(std::string_view effort)
{
    return effort == "medium" ? "default" : std::string(effort);
}

std::string to_wire_effort(std::string_view effort)
{
    return effort == "default" ? "medium" : std::string(effort);
}

std::string error_text(Status st)
{
    switch (st) {
    case Status::OK: return "";
    case Status::NETWORK_ERROR: return "Network error.";
    case Status::INVALID_URL: return "Invalid API URL.";
    case Status::JSON_ERROR: return "Malformed response from provider.";
    case Status::API_ERROR: return "API error.";
    case Status::RATE_LIMITED: return "Rate limited by provider.";
    case Status::BUDGET_EXCEEDED:
        return "Out of budget / insufficient credits.";
    case Status::SERVER_ERROR: return "Provider server error.";
    case Status::CANCELLED: return "Cancelled.";
    case Status::TIMEOUT: return "Timed out.";
    case Status::CONFIG_ERROR: return "Configuration error.";
    case Status::TRUNCATED: return "Response truncated before completion.";
    case Status::NOT_FOUND: return "Not found.";
    }
    return "Unknown error.";
}

} // namespace imza
