#include "conversation/input_history.h"

#include "platform/json_file.h"

#include <utility>

namespace imza {

// Glaze-reflected: external linkage required on Clang/MSVC.
struct StoredInputHistory {
    int version = 1;
    std::vector<std::string> entries;
};

namespace {

    void trim_to_limit(std::vector<std::string>& entries, std::size_t limit)
    {
        if (entries.size() > limit) {
            entries.erase(entries.begin(),
                entries.end() - static_cast<std::ptrdiff_t>(limit));
        }
    }

} // namespace

InputHistoryStore::InputHistoryStore(
    std::filesystem::path path, std::size_t limit)
    : _path(std::move(path))
    , _limit(limit)
{
    StoredInputHistory stored;
    if (read_json_doc(_path, stored) == Status::OK && stored.version == 1) {
        _entries = std::move(stored.entries);
    }
    trim_to_limit(_entries, _limit);
}

std::vector<std::string> InputHistoryStore::entries() const
{
    std::lock_guard lock(_mutex);
    return _entries;
}

Status InputHistoryStore::record(std::string text)
{
    std::lock_guard lock(_mutex);
    std::vector<std::string> updated;
    const Status status
        = mutate_json_doc<StoredInputHistory>(_path, [&](StoredInputHistory& doc) {
              if (doc.version != 1) {
                  doc.version = 1;
                  doc.entries.clear();
              }
              if (doc.entries.empty() || doc.entries.back() != text) {
                  doc.entries.push_back(std::move(text));
              }
              trim_to_limit(doc.entries, _limit);
              updated = doc.entries;
              return true;
          });
    if (status == Status::OK) {
        _entries = std::move(updated);
    }
    return status;
}

} // namespace imza
