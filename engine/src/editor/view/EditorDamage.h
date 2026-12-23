#pragma once
#include "shinkou/core/Hash.h"
#include "shinkou/ui/Render.h"
#include <algorithm>
#include <cmath>

namespace shinkou::editor {
// Half-open physical pixels. A padded footprint includes antialiasing and strokes.
struct PixelBox {
    int left{}, top{}, right{}, bottom{};
    int width() const {
        return right - left;
    }
    int height() const {
        return bottom - top;
    }
    bool empty() const {
        return right <= left || bottom <= top;
    }
    std::int64_t area() const {
        return empty() ? 0 : std::int64_t(width()) * height();
    }
    PixelBox intersect(PixelBox b) const {
        return {std::max(left, b.left), std::max(top, b.top), std::min(right, b.right),
                std::min(bottom, b.bottom)};
    }
    PixelBox joined(PixelBox b) const {
        return {std::min(left, b.left), std::min(top, b.top), std::max(right, b.right),
                std::max(bottom, b.bottom)};
    }
};

// Fingerprint the ordered commands touching each tile, including the active clip.
// The previous frame owns no strings, textures or image snapshots. An insertion,
// removal or z-order change touches only the old and new visible footprints.
class EditorDamage {
    static constexpr int edge = 48;
    struct Clip {
        PixelBox box;
        std::uint64_t hash;
    };
    std::vector<Clip> stack_;
    std::vector<std::uint64_t> previous_, current_;
    std::vector<PixelBox> footprints_, changes_;
    int width_{}, height_{};
    float scale_{};
    static PixelBox footprint(const ui::UiDrawCommand &c, float dpi) {
        auto r = c.rect;
        using Kind = ui::DrawCommandType;
        if (c.type == Kind::Line)
            r = {std::min(c.from.x, c.to.x), std::min(c.from.y, c.to.y),
                 std::abs(c.to.x - c.from.x), std::abs(c.to.y - c.from.y)};
        const float pad = c.type == Kind::BeginClip ? 0.f : 2.f + dpi * c.thickness;
        const auto bounded = [](float n) {
            return int(std::clamp(std::isfinite(n) ? n : 0.f, -1e8f, 1e8f));
        };
        return {bounded(std::floor(r.x * dpi - pad)), bounded(std::floor(r.y * dpi - pad)),
                bounded(std::ceil(r.right() * dpi + pad)),
                bounded(std::ceil(r.bottom() * dpi + pad))};
    }
    // Prefer nearby patches, but cap submission count on synchronous backends.
    void add_run(PixelBox run, unsigned limit) {
        size_t best = 0;
        std::int64_t cost = INT64_MAX;
        for (size_t i = 0; i < changes_.size(); ++i) {
            const auto extra = changes_[i].joined(run).area() - changes_[i].area() - run.area();
            if (extra < cost) {
                cost = extra;
                best = i;
            }
        }
        if (changes_.empty() || (changes_.size() < limit && cost > edge * edge))
            changes_.push_back(run);
        else
            changes_[best] = changes_[best].joined(run);
    }

  public:
    void invalidate() {
        previous_.clear();
    }
    const auto &footprints() const {
        return footprints_;
    }
    const std::vector<PixelBox> &update(const ui::UiRenderList &list, int width, int height,
                                        unsigned limit) {
        const auto dpi = list.dpi_scale();
        const PixelBox screen{0, 0, width, height};
        const int cols = (width + edge - 1) / edge, rows = (height + edge - 1) / edge;
        const bool full =
            previous_.empty() || width != width_ || height != height_ || dpi != scale_;
        width_ = width;
        height_ = height;
        scale_ = dpi;
        changes_.clear();
        current_.assign(size_t(cols) * rows, core::fnv1aOffset);
        stack_.clear();
        stack_.push_back({screen, core::fnv1aOffset});
        footprints_.clear();
        footprints_.reserve(list.size());
        for (const auto &command : list.commands()) {
            using Kind = ui::DrawCommandType;
            if (command.type == Kind::EndClip) {
                if (stack_.size() > 1)
                    stack_.pop_back();
                footprints_.push_back({});
                continue;
            }
            const auto bounds = stack_.back().box.intersect(footprint(command, dpi));
            footprints_.push_back(bounds);
            if (command.type == Kind::BeginClip) {
                stack_.push_back({bounds, ui::hash_draw_command(command, stack_.back().hash)});
                continue;
            }
            if (bounds.empty())
                continue;
            const auto stamp = ui::hash_draw_command(command, stack_.back().hash);
            for (int y = bounds.top / edge; y <= (bounds.bottom - 1) / edge; ++y) {
                auto *line = current_.data() + size_t(y) * cols;
                for (int x = bounds.left / edge; x <= (bounds.right - 1) / edge; ++x)
                    line[x] = (line[x] ^ stamp) * core::fnv1aPrime;
            }
        }
        if (full)
            changes_.push_back(screen);
        else {
            for (int y = 0; y < rows; ++y) {
                int start = -1;
                for (int x = 0; x <= cols; ++x) {
                    const auto i = size_t(y) * cols + x;
                    if (x < cols && current_[i] != previous_[i]) {
                        if (start < 0)
                            start = x;
                    } else if (start >= 0) {
                        add_run(
                            screen.intersect({start * edge, y * edge, x * edge, (y + 1) * edge}),
                            limit);
                        start = -1;
                    }
                }
            }
            std::int64_t area = 0;
            for (auto b : changes_)
                area += b.area();
            if (area * 4 >= screen.area() * 3)
                changes_.assign(1, screen);
        }
        current_.swap(previous_);
        return changes_;
    }
};
} // namespace shinkou::editor
