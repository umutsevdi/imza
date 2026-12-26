#pragma once

#include <tree_sitter/api.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

namespace imza {

// RAII ownership for tree-sitter objects and the query-predicate engine
// shared by syntax highlighting and the ts_query Lua binding.

struct TsQueryDeleter {
    void operator()(TSQuery* query) const { ts_query_delete(query); }
};

struct TsParserDeleter {
    void operator()(TSParser* parser) const { ts_parser_delete(parser); }
};

struct TsTreeDeleter {
    void operator()(TSTree* tree) const { ts_tree_delete(tree); }
};

struct TsQueryCursorDeleter {
    void operator()(TSQueryCursor* cursor) const
    {
        ts_query_cursor_delete(cursor);
    }
};

using TsQueryPtr       = std::unique_ptr<TSQuery, TsQueryDeleter>;
using TsParserPtr      = std::unique_ptr<TSParser, TsParserDeleter>;
using TsTreePtr        = std::unique_ptr<TSTree, TsTreeDeleter>;
using TsQueryCursorPtr = std::unique_ptr<TSQueryCursor, TsQueryCursorDeleter>;

// One predicate argument: a capture reference or a string literal.
struct TsPredicateStep {
    bool is_capture        = false;
    std::uint32_t value_id = 0;
};

using TsPredicateGroup = std::vector<TsPredicateStep>;

std::string ts_string_value(const TSQuery* query, std::uint32_t value_id);

std::vector<TsPredicateGroup> ts_predicate_groups(
    const TSQuery* query, std::uint32_t pattern_index);

// Translates the Lua-pattern subset used by `#lua-match?` (%u, %l, %d, %w)
// into the equivalent ECMAScript character classes.
std::string ts_lua_regex(std::string_view pattern);

// One compiled predicate of a query pattern. `capture_index` is pre-resolved
// when the capture name has no ".field" suffix (or matches a base capture),
// avoiding per-match capture-name allocations.
struct TsPredicate {
    enum class Kind {
        EQUAL,
        NOT_EQUAL,
        ANY_OF,
        NOT_ANY_OF,
        MATCH,
        NOT_MATCH,
    };

    Kind kind = Kind::EQUAL;
    std::optional<std::uint32_t> capture_index;
    std::string capture;
    std::string field;
    std::vector<std::string> values;
    std::optional<std::regex> regex;
};

// Predicates per pattern index; patterns without predicates stay empty.
using TsPredicateSet = std::vector<std::vector<TsPredicate>>;

// Compiles every pattern's predicates once, so match-time evaluation is a
// table lookup instead of re-decoding the query.
TsPredicateSet ts_compile_predicates(const TSQuery* query);

// True when every predicate of the match's pattern holds.
bool ts_predicates_hold(const TsPredicateSet& predicates, const TSQuery* query,
    const TSQueryMatch& match, std::string_view code);

} // namespace imza
