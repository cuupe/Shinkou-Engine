#pragma once

#include "shinkou/components/GameUiComponents.h"
#include "shinkou/editor/EditorAssetIndex.h"
#include "shinkou/editor/EditorImagePreview.h"
#include <chrono>
#include <future>
#include <unordered_map>

namespace shinkou::editor {
// Preview-only fallback. A runtime binding always wins. Resolve only the
// visible paths and keep at most one bounded decode outstanding per view.
class EditorGameUiImages final : public components::GameUiImageSource {
    using Image = std::shared_ptr<const ui::UiImageSnapshot>;
    struct Entry {
        Image image;
        std::uint64_t stamp{}, lastFrame{};
        bool attempted{};
    };

    static constexpr std::size_t capacity = 64;
    std::unordered_map<std::string, Entry> cache_;
    std::shared_ptr<const EditorAssetIndexSnapshot> index_;
    std::filesystem::path root_;
    std::future<EditorImagePreviewResult> pending_;
    std::uint64_t generation_{}, frame_{};

  public:
    void begin(const FileSystemService &files, std::shared_ptr<const EditorAssetIndexSnapshot> index) {
        ++frame_;
        if (root_ != files.root()) {
            root_ = files.root();
            cache_.clear();
            ++generation_;
        }
        if (index != index_) {
            index_ = std::move(index);
            for (auto it = cache_.begin(); it != cache_.end();) {
                const auto *file = index_ ? index_->find(it->first) : nullptr;
                if (!file || file->writeStamp != it->second.stamp ||
                    file->descriptor.kind != AssetPreviewKind::Image)
                    it = cache_.erase(it);
                else
                    ++it;
            }
        }
        if (pending_.valid() &&
            pending_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            try {
                auto result = pending_.get();
                auto found = cache_.find(result.path);
                if (result.generation == generation_ && found != cache_.end() &&
                    found->second.stamp == result.sourceStamp)
                    found->second.image = std::move(result.snapshot);
            } catch (const std::exception &) {
                // Leave the failed entry empty until the source changes.
            }
        }
    }

    Image resolve(const std::string &path) override {
        if (path.empty() || !index_ || root_.empty())
            return {};
        auto it = cache_.find(path);
        if (it == cache_.end()) {
            if (cache_.size() >= capacity) {
                auto oldest = cache_.end();
                for (auto candidate = cache_.begin(); candidate != cache_.end(); ++candidate)
                    if (candidate->second.lastFrame + 1 < frame_ &&
                        (oldest == cache_.end() ||
                         candidate->second.lastFrame < oldest->second.lastFrame))
                        oldest = candidate;
                if (oldest == cache_.end())
                    return {};
                cache_.erase(oldest);
            }
            const auto *file = index_->find(path);
            it = cache_.try_emplace(path).first;
            if (file && file->descriptor.kind == AssetPreviewKind::Image)
                it->second.stamp = file->writeStamp;
            else
                it->second.attempted = true;
        }
        auto &entry = it->second;
        entry.lastFrame = frame_;
        if (!entry.attempted && !pending_.valid()) {
            entry.attempted = true;
            try {
                pending_ = std::async(std::launch::async, [root = root_, path, generation = generation_,
                                                           stamp = entry.stamp] {
                    return load_editor_image_preview(FileSystemService(root), path, generation, stamp);
                });
            } catch (const std::system_error &) {
                // The view can still paint the rest of the HUD.
            }
        }
        return entry.image;
    }
};
} // namespace shinkou::editor
