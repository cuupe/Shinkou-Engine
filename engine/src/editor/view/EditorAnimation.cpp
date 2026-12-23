#include "EditorFormat.h"
#include "EditorView.h"
#include "shinkou/animation/AnimationAsset.h"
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
    if (!window || (window->rigView && window->rigView->active && window->rigView->view) ||
        window->toolWindow.minimized || !window->toolWindow.handle ||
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
    text({114, 0, 125, bar}, s.title, c.fg);
    button(
        {240, 8, 130, row}, "animation.joints", label("Joint editor", "展开关节轨道"),
        [this](World &) { rig_switch(0); }, false, s.tracks.size() > 1);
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
        if (&track == &s.tracks.front())
            text({14, bottom, x - 20, row}, track.name, c.fg);
        else {
            const int i = int(&track - s.tracks.data()) - 1;
            button({6, bottom, x - 12, row - 1}, "animation.actor." + std::to_string(i),
                   ">  " + track.name, [this, i](World &) { rig_switch(i); });
        }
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
    if (!rigView)
        rigView = std::make_unique<RigWorkspace>();
    auto &r = *rigView;
    // Complete publication even if the user has already switched away from the take.
    if (r.saving.valid() &&
        r.saving.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        try {
            auto result = r.saving.get();
            if (!result.saved.empty()) {
                ++e.fileScanGeneration_;
                e.assetsDirty_ = true;
            }
            r.message = result.error.empty() ? tr("Saved") + "  " + result.saved : result.error;
        } catch (...) {
            r.message = label("Motion export failed", "动作导出失败");
        }
    }
    auto *stage = e.scenePreview_ && e.scenePreview_->active() ? e.scenePreview_.get() : nullptr;
    const auto &model = e.modelPreviewScene_.snapshot();
    timeline = {};
    if (stage) {
        if (r.actor < 0 || size_t(r.actor + 1) >= stage->playback().tracks.size()) {
            if (r.active)
                r.reset({});
            r.actor = -1;
            scene_animation(bounds, *stage);
            return;
        }
        auto take = stage->rig(r.actor);
        if (!take) {
            r.actor = -1;
            scene_animation(bounds, *stage);
            return;
        }
        if (take != r.active) {
            edit = {};
            r.reset(take);
            r.path = "assets/Animations/" + stage->playback().title + "-" + std::to_string(r.actor);
            scroll["rig.rows"].offset = 0;
        }
    } else if (model && model->animationSkeleton && model->animationSkeleton->bone_count()) {
        int index = e.modelPreviewScene_.animation_index();
        if (!r.model || r.revision != model->revision || r.clipIndex != index ||
            r.model->skeleton != model->animationSkeleton) {
            r.revision = clipRevision = model->revision;
            r.clipIndex = clipIndex = index;
            r.model = std::make_shared<animation::RigTake>();
            r.model->skeleton = model->animationSkeleton;
            r.model->hints = model->humanoidBones;
            auto &scene = e.modelPreviewScene_;
            if (index >= 0) {
                auto &entry = (*model->animations)[index];
                r.model->original = entry.cpuClip;
                r.model->name = entry.name;
            } else {
                auto rest = std::make_shared<animation::AnimationClip>(
                    model->animationSkeleton->bone_count());
                rest->set_duration(1);
                rest->set_name("Bind pose");
                r.model->original = rest;
                r.model->name = label("Bind pose", "绑定姿态");
            }
            r.model->clip = scene.working_clip() ? scene.working_clip() : r.model->original;
            if (!scene.animator().clip() && !scene.preview_take(r.model->clip, 0)) {
                edit = {};
                r.reset({});
                r.model.reset();
                text(bounds, label("Invalid pose", "骨架姿态不可用"), c.dim, ui::TextAlign::Center);
                return;
            }
        }
        if (r.active != r.model) {
            r.actor = -1;
            edit = {};
            r.reset(r.model);
            r.generation = e.modelPreviewScene_.bake_generation();
            if (auto plan = e.modelPreviewScene_.animator().layers())
                for (std::size_t i = 0; i < plan->size(); ++i)
                    r.layers.push_back(plan->layer(i));
            if (auto p = model->avatarProfile) {
                r.kind = p->kind;
                r.manual = p->overrides;
                r.avatar.reference = p->reference;
                for (auto &limit : p->limits)
                    r.limits.emplace(limit.bone, limit);
                r.map();
            }
            auto asset = std::filesystem::u8path(e.assetBrowser_.selection).lexically_normal();
            r.asset = asset.filename().u8string();
            auto relative = asset.lexically_relative("assets");
            if (relative.empty() || relative.is_absolute() || *relative.begin() == "..")
                relative = asset.filename();
            r.path = "assets/Animations/" + relative.generic_u8string() + "-" +
                     std::to_string(std::max(0, index));
            if (model->sourceFormat == "sanm") {
                asset.replace_extension();
                r.path = asset.generic_u8string();
            }
            if (model->skeletonOnly)
                r.view = 1;
            scroll["rig.rows"].offset = 0;
            rangeStart = 0;
            rangeEnd = 1;
            previewRange = false;
        }
        r.model->time = e.modelPreviewScene_.animator().time();
    } else {
        if (r.active)
            r.reset({});
        text(bounds,
             label("Select a rigged model or motion asset",
                   "请选择带骨架的模型或动作资源"),
             c.dim, ui::TextAlign::Center, 16);
        return;
    }
    rig_window(bounds);
}

void EditorView::rig_window(Box b) {
    auto &r = *rigView;
    auto &t = *r.active;
    auto *stage = r.actor >= 0 ? e.scenePreview_.get() : nullptr;
    const float w = b.width, bar = row + 14;
    bool playing = stage ? stage->playback().playing : e.modelPreviewScene_.animator().playing();
    canvas.rect({0, 0, w, bar}, c.raised);
    button(
        {9, 7, 67, row}, "animation.play", playing ? tr("Pause") : tr("Play"),
        [this](World &) {
            if (rigView->actor >= 0) {
                auto &p = *e.scenePreview_;
                p.play(!p.playback().playing);
            } else {
                auto &s = e.modelPreviewScene_;
                if (!s.animator().playing() &&
                    (s.animator().time() < rangeStart * s.animator().clip()->duration() ||
                     s.animator().time() >= rangeEnd * s.animator().clip()->duration()))
                    e.seek_model_animation(rangeStart);
                s.toggle_animation();
                previewRange = s.animator().playing();
            }
        },
        playing);
    if (stage)
        button({81, 7, 92, row}, "animation.overview", label("Overview", "舞台总览"),
               [this](World &) { rig_switch(-1); });
    else
        for (int i = 0; i < 2; ++i)
            button(
                {81 + i * 46.f, 7, 43, row}, i ? "animation.next" : "animation.previous",
                i ? ">" : "<", [this, i](World &) { e.select_model_animation(i ? 1 : -1); }, false,
                e.modelPreviewScene_.snapshot()->animationCount > 1);
    text({183, 0, w - 538, bar},
         r.title() + "    " + std::to_string(t.skeleton->bone_count()) + label(" joints", " 关节"),
         c.fg);
    button(
        {w - 347, 7, 76, row}, "rig.undo", tr("Undo"), [this](World &) { rig_history(false); },
        false, !r.undo.empty());
    button(
        {w - 267, 7, 76, row}, "rig.redo", tr("Redo"), [this](World &) { rig_history(true); },
        false, !r.redo.empty());
    button(
        {w - 187, 7, 83, row}, "rig.load", label("Load", "读取副本"),
        [this](World &) { rig_file(false); }, false, !r.saving.valid());
    button(
        {w - 100, 7, 90, row}, "rig.save",
        (r.actor < 0 && r.output_path() + ".sanm" == e.assetBrowser_.selection)
            ? tr("Save")
            : label("Save copy", "保存副本"),
        [this](World &) { rig_file(true); }, true, !r.saving.valid());
    const float inspector = std::clamp(w * .345f, 324.f, 438.f);
    float y = std::min(b.height - 6 * row - 61, std::max(bar + 9 * row + 22, b.height * .54f));
    Box preview{0, bar, w - inspector - 1, y - bar};
    canvas.rect(preview, c.window);
    if (r.view)
        rig_preview(preview);
    else if (animationImage)
        draw_preview(canvas, preview, animationImage);
    else
        text(preview, label("Preparing pose", "正在准备姿态预览"), c.dim, ui::TextAlign::Center);
    if (!stage && !r.view)
        control(preview, "preview.model", {});
    for (int k = 0; k < 3; ++k) {
        Box tab{preview.x + 8 + 62.f * k, preview.y + 6, 60, row};
        canvas.rect(tab, c.raised);
        button(
            tab, "rig.view." + std::to_string(k),
            k == 0   ? label("3D", "模型")
            : k == 1 ? label("Bones", "骨架")
                     : label("Curves", "曲线"),
            [this, k](World &) { rigView->view = k; }, r.view == k);
    }
    rig_inspector({w - inspector, bar, inspector, y - bar});
    canvas.rect({0, y, w, 1}, c.line);
    rig_tracks({0, y + 1, w, b.height - y - row - 1});
    canvas.rect({0, b.height - row, w, row}, c.raised);
    text({12, b.height - row, w - 208, row}, r.message.empty() ? r.output_path() + ".sanm" : r.message,
         c.dim, ui::TextAlign::Start, 12);
    text({w - 195, b.height - row, 181, row},
         detail::number(t.time) + " / " + detail::number(t.clip->duration()) + " s", c.fg,
         ui::TextAlign::End, 12);
}
} // namespace shinkou::editor
