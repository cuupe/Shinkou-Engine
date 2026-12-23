#include "shinkou/editor/EditorAssetBrowser.h"
#include <algorithm>
#include <cctype>
#include <functional>
#include <unordered_map>

namespace shinkou::editor {
namespace {
std::string search_key(std::string text) {
    for (auto &character : text)
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    return text;
}
std::string directory_key(const std::filesystem::path &path) {
    const auto key = path.lexically_normal().generic_u8string();
    return key == "." ? std::string{} : key;
}
} // namespace

EditorAssetBrowser::Index EditorAssetBrowser::build_index(const std::vector<FileEntry> &entries) {
    Index result;
    result.paths.reserve(entries.size());
    result.folded.reserve(entries.size());
    result.sorted.reserve(entries.size());
    std::vector<std::string> names;
    names.reserve(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        result.paths.push_back(directory_key(entries[i].relativePath));
        result.folded.push_back(search_key(result.paths.back()));
        result.sorted.push_back(i);
        names.push_back(search_key(entries[i].name));
    }
    std::sort(result.sorted.begin(), result.sorted.end(), [&](size_t a, size_t b) {
        if (entries[a].directory != entries[b].directory)
            return entries[a].directory;
        if (names[a] != names[b])
            return names[a] < names[b];
        return result.paths[a] < result.paths[b];
    });
    for (auto i : result.sorted)
        result.children[directory_key(entries[i].relativePath.parent_path())].push_back(i);
    return result;
}
void EditorAssetBrowser::publish(Index index, std::uint64_t revision) {
    index_ = std::move(index);
    indexedRevision_ = revision;
    indexed_ = true;
    sourceRevision_ = ~revision;
    rows_.clear();
}
void EditorAssetBrowser::refresh(const std::vector<FileEntry> &entries, std::uint64_t revision) {
    if (!indexed_ || indexedRevision_ != revision || index_.paths.size() != entries.size())
        publish(build_index(entries), revision);
    const auto scope = directory_key(directory);
    if (sourceRevision_ == revision && cachedDirectory_ == scope && cachedFilter_ == filter &&
        cachedView_ == view && cachedExpansion_ == expansionRevision_)
        return;
    // Appending to a query can only remove matches. Preserve global sort order.
    const bool narrow = sourceRevision_ == revision && cachedDirectory_ == scope &&
                        !cachedFilter_.empty() &&
                        filter.compare(0, cachedFilter_.size(), cachedFilter_) == 0;
    sourceRevision_ = revision;
    cachedDirectory_ = scope;
    cachedFilter_ = filter;
    cachedView_ = view;
    cachedExpansion_ = expansionRevision_;
    const auto needle = search_key(filter);
    if (narrow) {
        rows_.erase(std::remove_if(rows_.begin(), rows_.end(),
                                   [&](const auto &row) {
                                       return index_.folded[row.sourceIndex].find(needle) ==
                                              std::string::npos;
                                   }),
                    rows_.end());
        return;
    }
    rows_.clear();
    if (!needle.empty()) {
        const auto prefix = scope.empty() ? std::string{} : scope + "/";
        for (auto i : index_.sorted)
            if (index_.paths[i].compare(0, prefix.size(), prefix) == 0 &&
                index_.folded[i].find(needle) != std::string::npos)
                rows_.push_back({i, 0});
        return;
    }
    const auto append = [&](const auto &self, const std::string &parent, size_t depth) -> void {
        const auto it = index_.children.find(parent);
        if (it == index_.children.end() || depth > 64)
            return;
        for (auto i : it->second) {
            if (index_.paths[i] == parent)
                continue;
            rows_.push_back({i, depth});
            const auto &path = index_.paths[i];
            if (view == EditorAssetView::Tree && entries[i].directory && expanded_.count(path))
                self(self, path, depth + 1);
        }
    };
    append(append, scope, 0);
}
void EditorAssetBrowser::toggle_directory(std::string_view path) {
    const std::string key(path);
    if (!expanded_.erase(key))
        expanded_.insert(key);
    ++expansionRevision_;
}
bool EditorAssetBrowser::expanded(std::string_view path) const {
    return expanded_.count(std::string(path)) != 0;
}
void EditorAssetBrowser::reset() {
    *this = EditorAssetBrowser{};
}
} // namespace shinkou::editor
