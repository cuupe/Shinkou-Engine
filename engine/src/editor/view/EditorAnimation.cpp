#include "EditorFormat.h"
#include "EditorView.h"
#include <cmath>

namespace shinkou::editor {
void EditorView::animation_window(Box bounds) {
    const auto &scene = e.modelPreviewScene_;
    const auto &source = scene.snapshot();
    const auto &state = e.assetPreviewState_.modelPreviewScene;
    const float width = bounds.width, height = bounds.height;
    constexpr auto mid = ui::TextAlign::Center;
    const float pad = 16, bar = row + 16;
    timeline = {};
    canvas.rect({0, 0, width, bar}, c.raised);
    const bool hasClips = source && source->animations && !source->animations->empty();
    const bool ready = hasClips && state && state->geometryRevision == source->revision &&
                       state->animationPlayable && state->animationDuration > 0 &&
                       state->animationIndex >= 0 &&
                       size_t(state->animationIndex) < source->animations->size();
    if (!ready) {
        text({pad, 0, width - 2 * pad, bar}, label("Animation clips", "动画片段"), c.fg);
        text({pad, height * .5f - 30, width - 2 * pad, 28},
             hasClips ? label("No playable tracks", "没有可预览的动画轨道")
                      : label("No animation selected", "尚未选择动画片段"),
             c.fg, mid, 17);
        text({pad, height * .5f + 3, width - 2 * pad, 28},
             label("Select an animated glTF or GLB model in Assets.",
                   "在资源浏览器中选择含动画的 glTF 或 GLB 模型。"),
             c.dim, mid);
        return;
    }
    if (clipRevision != source->revision || clipIndex != state->animationIndex) {
        clipRevision = source->revision;
        clipIndex = state->animationIndex;
        rangeStart = 0;
        rangeEnd = 1;
        previewRange = false;
        scroll["tracks"].offset = 0;
    }
    auto &entry = (*source->animations)[clipIndex];
    const auto &animation = entry.cpuClip;
    if (!animation)
        return;
    const float duration = state->animationDuration;
    auto seconds = [](float t) {
        char value[40];
        std::snprintf(value, sizeof value, "%.3f", t);
        return std::string(value);
    };
    const float u = std::clamp(state->animationTime / duration, 0.f, 1.f);
    const float buttonWidth = std::min(90.f, (width - 2 * pad) / 4);
    button(
        {pad, 8, buttonWidth, row}, "animation.play",
        state->animationPlaying ? tr("Pause") : tr("Play"),
        [this](World &) {
            auto &scene = e.modelPreviewScene_;
            if (scene.animator().playing()) {
                scene.pause_animation();
                previewRange = false;
            } else {
                const auto &s = e.assetPreviewState_.modelPreviewScene;
                if (!s)
                    return;
                if (s->animationTime < s->animationDuration * rangeStart ||
                    s->animationTime >= s->animationDuration * rangeEnd)
                    e.seek_model_animation(rangeStart);
                scene.play_animation();
                previewRange = true;
            }
        },
        state->animationPlaying);
    text({pad + buttonWidth + 10, 0, width - 2 * pad - 3 * buttonWidth - 16, bar},
         entry.name.empty() ? label("Clip ", "片段 ") + std::to_string(clipIndex + 1) : entry.name,
         c.fg);
    for (int i = 0; i < 2; ++i)
        button(
            {width - pad - buttonWidth * (2 - i), 8, buttonWidth - 4, row},
            i ? "animation.next" : "animation.previous",
            i ? label("Next", "下一段") : label("Previous", "上一段"),
            [this, i](World &) { e.select_model_animation(i ? 1 : -1); }, false,
            source->animations->size() > 1);

    const float previewH = std::clamp(height * .41f, 80.f, std::max(80.f, height - 6 * row - 88));
    Box preview{0, bar, width, previewH};
    canvas.rect(preview, c.window);
    const float extent = std::min(width, previewH) - 22;
    if (state->wireSegments) {
        const auto &segments = *state->wireSegments;
        const auto stride = 2 * std::max(size_t(1), (segments.size() + 4095) / 4096);
        auto point = [&](ui::Vec2 p) {
            return ui::Vec2{width * .5f + (p.x - .5f) * extent,
                            bar + previewH * .5f + (p.y - .5f) * extent};
        };
        canvas.begin_clip(preview);
        for (size_t i = 0; i + 1 < segments.size(); i += stride)
            canvas.line(point(segments[i]), point(segments[i + 1]), c.dim, 1 / scale);
        canvas.end_clip();
    }
    text({pad, bar + 6, width - 2 * pad, row}, e.assetBrowser_.selection, c.dim);
    control(preview, "preview.model", {});
    const float controls = bar + previewH + 7;
    text({pad, controls, width * .35f, row},
         seconds(state->animationTime) + " / " + seconds(duration) + " s", c.fg);
    const float stride = std::min(100.f, (width * .63f - pad) / 3);
    auto mark = [&](int i, const char *id, std::string name, Click click, bool enabled) {
        button({width - pad - stride * (3 - i), controls, stride - 3, row}, id, name,
               std::move(click), false, enabled);
    };
    mark(
        0, "animation.in", label("Set in", "设为入点"), [this, u](World &) { rangeStart = u; },
        u < rangeEnd);
    mark(
        1, "animation.out", label("Set out", "设为出点"), [this, u](World &) { rangeEnd = u; },
        u > rangeStart);
    mark(
        2, "animation.reset", tr("Reset"),
        [this](World &) {
            rangeStart = 0;
            rangeEnd = 1;
        },
        true);

    const float x = std::min(212.f, width * .29f), w = width - x - 22;
    const float first = controls + row + 12, last = height - 33;
    if (last <= first + row || w < 60)
        return;
    timeline = {x, first, w, last - first};
    control(timeline, "animation.timeline", {});
    canvas.rect({0, first, width, row}, c.raised);
    text({pad, first, x - pad, row}, label("Track", "轨道"), c.fg);
    const auto spacing = duration / std::clamp(int(w / 74), 1, 20);
    const auto unit = std::pow(10., std::floor(std::log10(double(spacing))));
    const auto interval = unit * (spacing <= unit       ? 1
                                  : spacing <= unit * 2 ? 2
                                  : spacing <= unit * 5 ? 5
                                                        : 10);
    for (int i = 0; i <= 20 && i * interval <= duration * 1.000001; ++i) {
        float at = x + w * float(i * interval / duration);
        canvas.rect({at, first + row - 4, 1 / scale, last - first - row + 4}, c.line);
        text({at - 32, first, 64, row}, detail::number(i * interval), c.dim, mid, 11);
    }
    canvas.rect({x + rangeStart * w, first + row - 3, (rangeEnd - rangeStart) * w, 3}, c.accent);
    Box body{0, first + row, width, last - first - row};
    const size_t tracks = animation->track_count(), count = tracks + animation->curves.size();
    const auto offset = scrolling("tracks", body, count * row);
    const auto range = ui::visible_range(count, row, offset, body.height, 0);
    canvas.begin_clip(body);
    for (size_t i = range.first; i < range.last && i < count; ++i) {
        const float y = body.y + i * row - offset;
        auto title = label("Bone ", "骨骼 ") + std::to_string(i);
        if (i < tracks && source->animationSkeleton && i < source->animationSkeleton->names.size())
            title = source->animationSkeleton->names[i];
        if (i >= tracks)
            title = animation->curves[i - tracks].name;
        text({pad, y, x - pad - 6, row}, title, c.fg);
        canvas.rect({0, y + row - 1 / scale, width, 1 / scale}, c.line);
        auto ticks = [&](const auto &keys, Color ink, float dy) {
            // Skip runs of keys projecting to the same timeline marker.
            for (auto it = keys.begin(); it != keys.end();) {
                float t = it->time;
                canvas.rect(
                    {x + std::clamp(t / duration, 0.f, 1.f) * w - 2, y + row * .5f + dy - 2, 4, 4},
                    ink, 1);
                it =
                    std::lower_bound(it + 1, keys.end(), t + duration * 5 / w,
                                     [](const auto &key, float point) { return key.time < point; });
            }
        };
        if (i < tracks) {
            const auto &track = animation->track(i);
            ticks(track.positions, c.accent, -5);
            ticks(track.rotations, c.success, 0);
            ticks(track.scales, c.warning, 5);
        } else
            ticks(animation->curves[i - tracks].keys, c.accent, 0);
    }
    canvas.end_clip();
    canvas.rect({x + u * w, first, 1.5f, last - first}, c.fg);
    text({pad, last, width - 2 * pad, 32},
         label("Preview range    ", "预览区间    ") + seconds(rangeStart * duration) + " – " +
             seconds(rangeEnd * duration) + " s",
         c.fg);
    if (width > 550) {
        for (int i = 0; i < 3; ++i) {
            float left = width - 262 + i * 85;
            canvas.rect({left, last + 12, 7, 7},
                        i == 0   ? c.accent
                        : i == 1 ? c.success
                                 : c.warning,
                        1);
            text({left + 12, last, 70, 32},
                 i == 0   ? label("Position", "位置")
                 : i == 1 ? label("Rotation", "旋转")
                          : label("Scale", "缩放"),
                 c.dim);
        }
    }
}
} // namespace shinkou::editor
