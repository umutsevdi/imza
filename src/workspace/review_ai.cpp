#include "workspace/review_subsystem.h"

#include "common/json.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>

namespace imza {

namespace {

    std::string normalized_comment_body(std::string_view body)
    {
        if (body.size() >= 5 && body[0] == '[' && body[1] == 'P'
            && body[2] >= '0' && body[2] <= '3' && body[3] == ']'
            && body[4] == ' ') {
            body.remove_prefix(5);
        }
        std::string normalized;
        bool pending_space = false;
        for (const unsigned char ch : body) {
            if (std::isspace(ch)) {
                pending_space = !normalized.empty();
                continue;
            }
            if (pending_space) {
                normalized += ' ';
            }
            normalized += static_cast<char>(std::tolower(ch));
            pending_space = false;
        }
        return normalized;
    }

    bool duplicate_draft(
        const ReviewCommentDraft& lhs, const ReviewCommentDraft& rhs)
    {
        return lhs.anchor == rhs.anchor
            && normalized_comment_body(lhs.body)
            == normalized_comment_body(rhs.body);
    }

    const std::string& review_path(const ReviewFile& file)
    {
        return file.new_path.empty() ? file.old_path : file.new_path;
    }

    std::optional<ReviewLineAnchor> resolve_finding_anchor(
        const RepositoryReview& review, std::string_view requested_path,
        std::string_view side, std::size_t line_number)
    {
        for (const ReviewFile& file : review.files) {
            if (requested_path != file.old_path
                && requested_path != file.new_path) {
                continue;
            }
            for (const ReviewHunk& hunk : file.hunks) {
                for (const ReviewLine& line : hunk.lines) {
                    const bool matches = side == "new"
                        ? line.kind == ReviewLine::Kind::ADDITION
                            && line.new_line == line_number
                        : line.kind == ReviewLine::Kind::DELETION
                            && line.old_line == line_number;
                    if (matches) {
                        return ReviewLineAnchor { review_path(file),
                            line.old_line, line.new_line, line.content };
                    }
                }
            }
        }
        return std::nullopt;
    }

    std::optional<ReviewCommentDraft> parse_finding(
        const JsonValue& finding, const RepositoryReview& review)
    {
        const JsonValue* file_value     = find_member(finding, "file");
        const JsonValue* side_value     = find_member(finding, "side");
        const JsonValue* line_value     = find_member(finding, "line");
        const JsonValue* severity_value = find_member(finding, "severity");
        const JsonValue* body_value     = find_member(finding, "body");
        if (!finding.is_object() || file_value == nullptr
            || !file_value->is_string() || side_value == nullptr
            || !side_value->is_string() || line_value == nullptr
            || !line_value->is_number() || severity_value == nullptr
            || !severity_value->is_string() || body_value == nullptr
            || !body_value->is_string()) {
            return std::nullopt;
        }
        const std::string file     = file_value->as<std::string>();
        const std::string side     = side_value->as<std::string>();
        const std::string severity = severity_value->as<std::string>();
        const std::string body     = body_value->as<std::string>();
        const std::uint64_t line
            = static_cast<std::uint64_t>(line_value->as<double>());
        if ((side != "old" && side != "new")
            || (severity != "P0" && severity != "P1" && severity != "P2"
                && severity != "P3")
            || line == 0 || body.empty()) {
            return std::nullopt;
        }
        const auto anchor = resolve_finding_anchor(
            review, file, side, static_cast<std::size_t>(line));
        if (!anchor) {
            return std::nullopt;
        }
        return ReviewCommentDraft { *anchor, "[" + severity + "] " + body };
    }

} // namespace

std::string format_review_plan_prompt(
    std::string_view instructions, const std::vector<ReviewComment>& comments)
{
    if (comments.empty()) {
        return { };
    }
    std::string prompt(instructions);
    for (const ReviewComment& comment : comments) {
        const std::string line = comment.anchor.new_line
            ? std::to_string(*comment.anchor.new_line)
            : comment.anchor.old_line ? std::to_string(*comment.anchor.old_line)
                                      : "?";
        prompt += "\n\n- `" + comment.anchor.file + ":" + line + "`";
        if (comment.stale) {
            prompt += " (stale)";
        }
        prompt += "\n  ";
        for (const char c : comment.body) {
            prompt += c;
            if (c == '\n') {
                prompt += "  ";
            }
        }
    }
    return prompt;
}

std::string format_ai_review_prompt(std::string_view instructions,
    const RepositoryReview& review, const std::vector<ReviewComment>& comments)
{
    JsonValue input      = JsonValue::object_t { };
    auto& object         = input.get<JsonValue::object_t>();
    object["diff"]       = JsonValue(format_review_patch(review));
    JsonValue existing   = JsonValue::array_t { };
    auto& existing_array = existing.get<JsonValue::array_t>();
    for (const ReviewComment& comment : comments) {
        JsonValue value = JsonValue::object_t { };
        auto& entry     = value.get<JsonValue::object_t>();
        entry["file"]   = JsonValue(comment.anchor.file);
        if (comment.anchor.new_line) {
            entry["side"] = JsonValue("new");
            entry["line"]
                = JsonValue(static_cast<double>(*comment.anchor.new_line));
        } else if (comment.anchor.old_line) {
            entry["side"] = JsonValue("old");
            entry["line"]
                = JsonValue(static_cast<double>(*comment.anchor.old_line));
        }
        entry["body"] = JsonValue(comment.body);
        existing_array.push_back(std::move(value));
    }
    object["existing_comments"] = std::move(existing);
    return std::string(instructions) + "\n\nInput JSON:\n" + json_dump(input);
}

AiReviewParseResult parse_ai_review_response(
    std::string_view response, const RepositoryReview& review)
{
    const std::size_t begin = response.find('{');
    const std::size_t end   = response.rfind('}');
    if (begin == std::string_view::npos || end == std::string_view::npos
        || begin > end) {
        return "AI review returned invalid JSON.";
    }
    const std::string json(response.substr(begin, end - begin + 1));
    JsonValue root;
    if (!json_parse(json, root) || !root.is_object()) {
        return "AI review returned an invalid findings document.";
    }
    const JsonValue* findings = find_member(root, "findings");
    if (findings == nullptr || !findings->is_array()) {
        return "AI review returned an invalid findings document.";
    }

    std::vector<ReviewCommentDraft> comments;
    bool rejected = false;
    for (const JsonValue& finding : findings->get<JsonValue::array_t>()) {
        auto parsed = parse_finding(finding, review);
        if (!parsed) {
            rejected = true;
            continue;
        }
        const bool duplicate = std::ranges::any_of(
            comments, [&parsed](const ReviewCommentDraft& candidate) {
                return duplicate_draft(candidate, *parsed);
            });
        if (!duplicate) {
            comments.push_back(std::move(*parsed));
        }
    }
    if (comments.empty() && rejected
        && !findings->get<JsonValue::array_t>().empty()) {
        return "AI review did not reference any valid changed lines.";
    }
    return comments;
}

} // namespace imza
