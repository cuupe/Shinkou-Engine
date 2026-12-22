#pragma once
#include "shinkou/render/TextureModel.h"
#include <algorithm>
#include <list>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace shinkou::render {
// Only uninitialized GPU textures enter this cache. Transitions continue from
// the last submitted state. Eviction must use the backend's normal retirement
// path because previously submitted frames may still reference the resource.
template <class Record> class NativeTextureCache {
    static constexpr std::size_t maxTextureBytes = 64u * 1024u * 1024u;
    static constexpr std::size_t maxCacheBytes = 256u * 1024u * 1024u;
    static constexpr std::uint64_t keepIdleFrames = 3;
    struct Key {
        TextureDesc texture;
        std::size_t bytes;
    };
    struct Entry {
        Key key;
        Record record;
        std::uint64_t lastFrame;
    };
    std::list<Entry> available_;
    std::unordered_map<std::uint32_t, Key> live_;
    std::size_t maxEntries_;
    std::size_t bytes_{0};
    std::uint64_t frame_{0};

    static const TextureDesc *cacheable(const ResourceDesc &description) {
        const auto *texture = std::get_if<TextureDesc>(&description);
        if (!texture || !texture->initialData.empty() || !texture->initialSubresources.empty() ||
            texture->generateMips)
            return nullptr;
        return texture;
    }
    static auto identity(const TextureDesc &t) {
        return std::tie(t.width, t.height, t.layers, t.mipLevels, t.formatKind, t.dimension,
                        t.depth, t.sampleCount, t.renderTarget, t.depthStencil, t.storage, t.hdr,
                        t.resolve, t.resolveMode, t.format, t.colorSpace, t.retainCpuCopy);
    }
    template <class Retire> void evict(typename std::list<Entry>::iterator entry, Retire &retire) {
        retire(entry->record);
        bytes_ -= entry->key.bytes;
        available_.erase(entry);
    }

  public:
    explicit NativeTextureCache(std::size_t maxEntries = 64) : maxEntries_(maxEntries) {
    }
    // Creation and cache lookups precede begin_frame, so only entries that
    // were not needed by this frame can expire here.
    template <class Retire> void begin_frame(Retire retire) {
        ++frame_;
        while (!available_.empty() && frame_ - available_.front().lastFrame > keepIdleFrames)
            evict(available_.begin(), retire);
    }
    template <class Match, class Retire> bool evict_one(Match matches, Retire retire) {
        const auto found = std::find_if(available_.begin(), available_.end(),
                                        [&](const auto &entry) { return matches(entry.record); });
        if (found == available_.end())
            return false;
        evict(found, retire);
        return true;
    }
    void forget(ResourceHandle handle) {
        live_.erase(handle.id);
    }
    std::optional<Record> take(ResourceHandle handle, const ResourceDesc &description) {
        const auto *texture = cacheable(description);
        if (!texture)
            return std::nullopt;
        const auto found =
            std::find_if(available_.begin(), available_.end(), [&](const auto &entry) {
                return entry.record.kind == handle.kind &&
                       identity(entry.key.texture) == identity(*texture);
            });
        if (found == available_.end())
            return std::nullopt;
        bytes_ -= found->key.bytes;
        live_.insert_or_assign(handle.id, std::move(found->key));
        std::optional<Record> record{std::in_place, std::move(found->record)};
        available_.erase(found);
        return record;
    }
    void track(ResourceHandle handle, const ResourceDesc &description, std::size_t nativeBytes = 0) {
        const auto *texture = cacheable(description);
        if (!texture || !maxEntries_)
            return;
        if (!nativeBytes && !texture_storage_bytes(*texture, nativeBytes))
            return;
        if (nativeBytes <= maxTextureBytes)
            live_.insert_or_assign(handle.id, Key{*texture, nativeBytes});
    }
    template <class Retire> bool recycle(ResourceHandle handle, Record &record, Retire retire) {
        const auto found = live_.find(handle.id);
        if (found == live_.end())
            return false;
        auto requested = std::move(found->second);
        live_.erase(found);
        while (available_.size() >= maxEntries_ || requested.bytes > maxCacheBytes - bytes_)
            evict(available_.begin(), retire);
        bytes_ += requested.bytes;
        available_.push_back({std::move(requested), std::move(record), frame_});
        return true;
    }
    template <class Release> void clear(Release release) {
        for (auto &entry : available_)
            release(entry.record);
        available_.clear();
        live_.clear();
        bytes_ = 0;
    }
};
} // namespace shinkou::render
