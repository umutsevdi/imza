#include "frontends/tui/ui.h"
#include "workspace/git.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace imza {
namespace {

    using namespace ftxui;

    enum class HighlightSide { OLD, NEW };

    void cache_document(ReviewHighlights& cache,
        const std::vector<std::pair<const ReviewLine*, std::string_view>>&
            lines,
        std::string_view syntax, HighlightSide side, int content_width)
    {
        if (lines.empty()) {
            return;
        }
        std::size_t size = lines.size() - 1;
        for (const auto& [line, content] : lines) {
            static_cast<void>(line);
            size += content.size();
        }
        std::string code;
        code.reserve(size);
        for (std::size_t i = 0; i < lines.size(); ++i) {
            if (i != 0) {
                code.push_back('\n');
            }
            code += lines[i].second;
        }
        const std::vector<std::vector<Element>> highlighted
            = highlight_code_wrapped(code, syntax, content_width);
        const std::size_t count = std::min(lines.size(), highlighted.size());
        for (std::size_t i = 0; i < count; ++i) {
            ReviewLineHighlights& target = cache[lines[i].first];
            if (side == HighlightSide::OLD) {
                target.old_side = std::move(highlighted[i]);
            } else {
                target.new_side = std::move(highlighted[i]);
            }
        }
    }

} // namespace

void append_review_hunk_highlights(ReviewHighlights& cache,
    const ReviewHunk& hunk, std::string_view path, int review_width,
    bool side_by_side)
{
    const bool cached
        = std::ranges::all_of(hunk.lines, [&cache](const auto& line) {
              if (line.kind == ReviewLine::Kind::META) {
                  return true;
              }
              const auto found = cache.find(&line);
              if (found == cache.end()) {
                  return false;
              }
              return line.kind == ReviewLine::Kind::ADDITION
                  ? !found->second.new_side.empty()
                  : line.kind == ReviewLine::Kind::DELETION
                  ? !found->second.old_side.empty()
                  : !found->second.old_side.empty()
                      && !found->second.new_side.empty();
          });
    if (cached) {
        return;
    }
    const int content_width  = side_by_side
        ? review_side_content_width(diff_side_width(review_width))
        : diff_content_width(review_width);
    const std::string syntax = syntax_type_for_path(path);
    std::vector<std::pair<const ReviewLine*, std::string_view>> old;
    std::vector<std::pair<const ReviewLine*, std::string_view>> next;
    old.reserve(hunk.lines.size());
    next.reserve(hunk.lines.size());
    for (const ReviewLine& line : hunk.lines) {
        if (line.kind == ReviewLine::Kind::META) {
            continue;
        }
        if (line.kind != ReviewLine::Kind::ADDITION) {
            old.emplace_back(&line, line.content);
        }
        if (line.kind != ReviewLine::Kind::DELETION) {
            next.emplace_back(&line, line.content);
        }
    }
    cache_document(cache, old, syntax, HighlightSide::OLD, content_width);
    cache_document(cache, next, syntax, HighlightSide::NEW, content_width);
}

} // namespace imza
