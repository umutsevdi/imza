#include "common/ts_query.h"

#include <algorithm>

namespace imza {

namespace {

    std::string_view capture_name_view(const TSQuery* query, std::uint32_t id)
    {
        std::uint32_t length = 0;
        const char* name     = ts_query_capture_name_for_id(query, id, &length);
        return std::string_view(name, length);
    }

    std::string_view node_text(std::string_view code, const TSNode& node)
    {
        const std::uint32_t begin = ts_node_start_byte(node);
        const std::uint32_t end   = ts_node_end_byte(node);
        if (begin > end || end > code.size()) {
            return { };
        }
        return code.substr(begin, end - begin);
    }

    std::string_view field_text(
        std::string_view code, const TSNode& node, std::string_view field)
    {
        const std::uint32_t children = ts_node_child_count(node);
        for (std::uint32_t child = 0; child < children; ++child) {
            const char* name = ts_node_field_name_for_child(node, child);
            if (name != nullptr && field == name) {
                const TSNode found = ts_node_child(node, child);
                if (!ts_node_is_null(found)) {
                    return node_text(code, found);
                }
            }
        }
        return { };
    }

    std::string_view predicate_text(const TSQuery* query,
        const TSQueryMatch& match, std::string_view code,
        const TsPredicate& predicate)
    {
        for (std::uint16_t i = 0; i < match.capture_count; ++i) {
            const TSQueryCapture& captured = match.captures[i];
            const bool matched             = predicate.capture_index.has_value()
                ? captured.index == *predicate.capture_index
                : capture_name_view(query, captured.index) == predicate.capture;
            if (!matched) {
                continue;
            }
            return predicate.field.empty()
                ? node_text(code, captured.node)
                : field_text(code, captured.node, predicate.field);
        }
        return { };
    }

    std::optional<std::uint32_t> find_capture_index(
        const TSQuery* query, std::string_view name)
    {
        const std::uint32_t count = ts_query_capture_count(query);
        for (std::uint32_t id = 0; id < count; ++id) {
            if (capture_name_view(query, id) == name) {
                return id;
            }
        }
        return std::nullopt;
    }

} // namespace

std::string ts_string_value(const TSQuery* query, std::uint32_t value_id)
{
    std::uint32_t length = 0;
    const char* value = ts_query_string_value_for_id(query, value_id, &length);
    return std::string(value, length);
}

std::vector<TsPredicateGroup> ts_predicate_groups(
    const TSQuery* query, std::uint32_t pattern_index)
{
    std::uint32_t step_count = 0;
    const TSQueryPredicateStep* steps
        = ts_query_predicates_for_pattern(query, pattern_index, &step_count);
    std::vector<TsPredicateGroup> groups;
    TsPredicateGroup current;
    for (std::uint32_t i = 0; i < step_count; ++i) {
        if (steps[i].type == TSQueryPredicateStepTypeDone) {
            groups.push_back(std::move(current));
            continue;
        }
        current.push_back({ steps[i].type == TSQueryPredicateStepTypeCapture,
            steps[i].value_id });
    }
    if (!current.empty()) {
        groups.push_back(std::move(current));
    }
    return groups;
}

std::string ts_lua_regex(std::string_view pattern)
{
    std::string converted;
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        if (pattern[i] != '%' || i + 1 == pattern.size()) {
            converted.push_back(pattern[i]);
            continue;
        }
        switch (pattern[++i]) {
        case 'u': converted += "A-Z"; break;
        case 'l': converted += "a-z"; break;
        case 'd': converted += "0-9"; break;
        case 'w': converted += "A-Za-z0-9_"; break;
        default: converted.push_back(pattern[i]); break;
        }
    }
    return converted;
}

TsPredicateSet ts_compile_predicates(const TSQuery* query)
{
    TsPredicateSet predicates(ts_query_pattern_count(query));
    for (std::uint32_t pattern = 0; pattern < predicates.size(); ++pattern) {
        for (const TsPredicateGroup& group :
            ts_predicate_groups(query, pattern)) {
            if (group.empty() || group.front().is_capture) {
                continue;
            }
            std::string operation
                = ts_string_value(query, group.front().value_id);
            if (operation.starts_with('#')) {
                operation.erase(0, 1);
            }
            std::optional<TsPredicate::Kind> kind;
            if (operation == "eq?") {
                kind = TsPredicate::Kind::EQUAL;
            } else if (operation == "not-eq?") {
                kind = TsPredicate::Kind::NOT_EQUAL;
            } else if (operation == "any-of?") {
                kind = TsPredicate::Kind::ANY_OF;
            } else if (operation == "not-any-of?") {
                kind = TsPredicate::Kind::NOT_ANY_OF;
            } else if (operation == "match?" || operation == "lua-match?") {
                kind = TsPredicate::Kind::MATCH;
            } else if (operation == "not-match?") {
                kind = TsPredicate::Kind::NOT_MATCH;
            }
            if (!kind.has_value()) {
                continue;
            }

            std::optional<std::uint32_t> capture_id;
            std::vector<std::string> values;
            for (std::size_t at = 1; at < group.size(); ++at) {
                if (group[at].is_capture && !capture_id.has_value()) {
                    capture_id = group[at].value_id;
                } else if (!group[at].is_capture) {
                    values.push_back(
                        ts_string_value(query, group[at].value_id));
                }
            }
            if (!capture_id.has_value() || values.empty()) {
                continue;
            }

            TsPredicate predicate;
            predicate.kind    = *kind;
            predicate.capture = std::string(capture_name_view(query, *capture_id));
            const std::size_t dot = predicate.capture.find('.');
            if (dot != std::string::npos) {
                predicate.field = predicate.capture.substr(dot + 1);
                predicate.capture.erase(dot);
                predicate.capture_index
                    = find_capture_index(query, predicate.capture);
            } else {
                predicate.capture_index = *capture_id;
            }
            predicate.values = std::move(values);
            if (predicate.kind == TsPredicate::Kind::MATCH
                || predicate.kind == TsPredicate::Kind::NOT_MATCH) {
                const std::string pattern_text = operation == "lua-match?"
                    ? ts_lua_regex(predicate.values.front())
                    : predicate.values.front();
                try {
                    predicate.regex.emplace(pattern_text);
                } catch (const std::regex_error&) {
                    continue; // unusable pattern: never filter on it
                }
            }
            predicates[pattern].push_back(std::move(predicate));
        }
    }
    return predicates;
}

bool ts_predicates_hold(const TsPredicateSet& predicates, const TSQuery* query,
    const TSQueryMatch& match, std::string_view code)
{
    if (match.pattern_index >= predicates.size()) {
        return true;
    }
    for (const TsPredicate& predicate : predicates[match.pattern_index]) {
        const std::string_view body
            = predicate_text(query, match, code, predicate);
        bool matched = true;
        switch (predicate.kind) {
        case TsPredicate::Kind::EQUAL:
        case TsPredicate::Kind::NOT_EQUAL:
            matched = body == predicate.values.front();
            break;
        case TsPredicate::Kind::ANY_OF:
        case TsPredicate::Kind::NOT_ANY_OF:
            matched = std::ranges::find(predicate.values, body)
                != predicate.values.end();
            break;
        case TsPredicate::Kind::MATCH:
        case TsPredicate::Kind::NOT_MATCH:
            matched = predicate.regex.has_value()
                && std::regex_search(
                    body.begin(), body.end(), *predicate.regex);
            break;
        }
        if (predicate.kind == TsPredicate::Kind::NOT_EQUAL
            || predicate.kind == TsPredicate::Kind::NOT_ANY_OF
            || predicate.kind == TsPredicate::Kind::NOT_MATCH) {
            matched = !matched;
        }
        if (!matched) {
            return false;
        }
    }
    return true;
}

} // namespace imza
