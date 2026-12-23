#include "EditorFormat.h"
#include "EditorView.h"
#include <cmath>
#include <cstring>

namespace shinkou::editor {
namespace {
void draw_preview(ui::UiRenderList &canvas, ui::Rect bounds,
                  const std::shared_ptr<const ui::UiImageSnapshot> &image) {
    auto k = std::min(bounds.width / image->width, bounds.height / image->height);
    const auto w = k * image->width, h = k * image->height;
    canvas.image({bounds.x + (bounds.width - w) / 2, bounds.y + (bounds.height - h) / 2, w, h},
                 image);
}
} // namespace
void EditorView::capture_animation(render::Renderer &renderer) {
    auto &window = toolViews[2];
    if (!window || window->toolWindow.minimized || !window->toolWindow.handle ||
        window->previewElapsed < 1.f / 15 || !renderer.last_error().empty())
        return;
    const auto &model = e.assetPreviewState_.modelPreviewScene;
    const auto *stage =
        e.scenePreview_ && e.scenePreview_->active() ? &e.scenePreview_->playback() : nullptr;
    const float time = stage ? stage->time : model ? model->animationTime : 0.f;
    const bool playing = stage ? stage->playing : model && model->animationPlaying;
    // A paused scene may still change (camera, lighting, materials). Throttle
    // its readbacks, but refresh immediately on a seek or when resuming.
    if (!playing && window->animationImage && window->lastPreviewTime == time &&
        window->previewElapsed < .25f)
        return;
    auto source = previewTarget;
    if (!stage && !source && e.assetPreviewState_.modelGpuPreviewReady)
        source = e.modelPreviewRenderer_.offscreen_color();
    if (!source) {
        window->animationImage.reset();
        return;
    }
    window->lastPreviewTime = time;
    window->previewElapsed = 0;
    render::TextureReadback frame;
    auto *desc = renderer.resource_description(source);
    const auto *texture = desc ? std::get_if<render::TextureDesc>(desc) : nullptr;
    if (!texture || texture->format != "bgra8" ||
        std::uint64_t(texture->width) * texture->height > 16777216 ||
        !renderer.read_texture({source}, frame) || !frame.valid()) {
        window->animationImage.reset();
        return;
    }
    auto img = std::make_shared<ui::UiImageSnapshot>();
    img->revision = ++window->imageRevision;
    // Store at most a 1280-pixel preview. The source viewport remains native resolution.
    auto stride = std::max(1u, (std::max(frame.width, frame.height) + 1279) / 1280);
    img->width = std::max(1u, frame.width / stride);
    img->height = std::max(1u, frame.height / stride);
    img->bgraPremultiplied.resize(size_t(img->width) * img->height * 4);
    for (unsigned y = 0; y < img->height; ++y) {
        auto *src = frame.data.data() + size_t(y) * stride * frame.rowPitch;
        auto *dst = img->bgraPremultiplied.data() + size_t(y) * img->width * 4;
        for (unsigned x = 0; x < img->width; ++x) {
            std::memcpy(dst + x * 4, src + size_t(x) * stride * 4, 4);
            dst[x * 4 + 3] = 255;
        }
    }
    window->animationImage = std::move(img);
    window->toolWindow.dirty = true;
}

void EditorView::scene_animation(Box b, EditorScenePreview &scene) {
    const auto &s = scene.playback();
    const auto w = b.width, h = b.height, bar = row + 16;
    timeline = {};
    if (s.duration <= 0) {
        text(b,
             scene.error().empty() ? label("Waiting for viewport", "等待视口渲染")
                                   : std::string(scene.error()),
             c.dim, ui::TextAlign::Center);
        return;
    }
    canvas.rect({0, 0, w, bar}, c.raised);
    button(
        {14, 8, 86, row}, "animation.play", s.playing ? tr("Pause") : tr("Play"),
        [this](World &) {
            auto &p = *e.scenePreview_;
            p.play(!p.playback().playing);
        },
        s.playing);
    text({114, 0, w - 314, bar}, s.title, c.fg);
    for (int j = 0; j < 2; ++j) {
        button(
            {w - 196 + j * 92, 8, 86, row}, j ? "animation.next" : "animation.previous",
            j ? label("Next key", "下一关键点") : label("Prev key", "上一关键点"),
            [this, j](World &) {
                auto &p = *e.scenePreview_;
                const auto &s = p.playback();
                if (s.tracks.empty())
                    return;
                const auto &keys = s.tracks[0].times;
                auto pos =
                    std::lower_bound(keys.begin(), keys.end(), s.time + (j ? .002f : -.002f));
                p.play(false);
                p.seek(j ? (pos == keys.end() ? s.duration : *pos)
                         : (pos == keys.begin() ? 0 : *std::prev(pos)));
            },
            false, !s.tracks.empty() && !s.tracks[0].times.empty());
    }
    const float y =
        std::clamp(h * .61f, bar + 96, std::max(bar + 96, h - (s.tracks.size() + 1) * row - 8));
    Box view{0, bar, w, y - bar};
    canvas.rect(view, c.window);
    if (animationImage)
        draw_preview(canvas, view, animationImage);
    else
        text(view, label("Preparing 3D preview", "准备 3D 预览"), c.dim, ui::TextAlign::Center);
    const float x = std::min(w * .28f, 170.f), span = w - x - 30, top = y + row + 7;
    text({14, y, x - 16, row + 7}, label("Seconds", "时间（秒）"), c.dim);
    text({x, y, span, row + 7},
         detail::number(s.time) + "  /  " + detail::number(s.duration) + " s", c.fg);
    text({x + 150, y, span - 150, row + 7},
         label("Space to play · Drag to seek", "空格播放或暂停   拖动时间轴定位"), c.dim,
         ui::TextAlign::End, 12);
    canvas.rect({0, top, w, row}, c.raised);
    text({14, top, x - 18, row}, label("Tracks", "轨道"), c.fg);
    timeline = {x, top, span, h - top};
    control(timeline, "animation.timeline", {});
    int interval = int(std::ceil(s.duration / (std::max(2, int(span / 72)) * 5))) * 5;
    for (int t = 0; t <= s.duration; t += std::max(1, interval)) {
        float at = x + t * span / s.duration;
        canvas.rect({at, top + row - 4, 1 / scale, h - top - row + 4}, c.line);
        text({at - 24, top, 48, row}, std::to_string(t), c.dim, ui::TextAlign::Center, 11);
    }
    float bottom = top + row;
    for (auto &track : s.tracks) {
        text({14, bottom, x - 20, row}, track.name, c.fg);
        canvas.rect({x, bottom + row * .35f, span, row * .3f}, c.selected, 2);
        float prev = -5;
        for (float t : track.times) {
            auto k = x + std::clamp(t / s.duration, 0.f, 1.f) * span;
            if (k - prev < 3)
                continue;
            prev = k;
            canvas.rect({k - 2, bottom + row * .5f - 4, 4, 8}, c.accent);
        }
        bottom += row;
    }
    const float pos = x + span * std::clamp(s.time / s.duration, 0.f, 1.f);
    canvas.rect({pos, top, 1.5f, h - top}, c.fg);
    canvas.rect({pos - 4, top, 9, 5}, c.fg);
}
void EditorView::animation_window(Box bounds) {
    if (e.scenePreview_ && e.scenePreview_->active()) {
        scene_animation(bounds, *e.scenePreview_);
        return;
    }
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
    if (animationImage)
        draw_preview(canvas, preview, animationImage);
    else if (state->wireSegments) {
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
