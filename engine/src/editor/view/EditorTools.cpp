#include "EditorView.h"
#include <iomanip>
#include <ostream>
namespace shinkou::editor {
void EditorView::activate_tool(std::string_view id) {
    for (auto &view : toolViews)
        if (view && view->toolId == id)
            view->toolWindow.activate();
}
void EditorView::write_tool_regions(std::ostream &out) const {
    if (!qaEnabled)
        return;
    for (size_t i = 0; i < menuItems.size(); ++i)
        if (menuItems[i].enabled)
            out << "menu " << std::quoted(menuItems[i].id) << ' ' << menuBase + i << '\n';
    for (const auto &view : toolViews) {
        if (!view || !view->toolWindow.handle)
            continue;
        const auto k = view->scale;
        for (const auto &[id, b] : view->qa)
            out << "surface " << std::quoted(id) << " "
                << reinterpret_cast<std::uintptr_t>(view->toolWindow.handle) << ' ' << b.x * k
                << ' ' << b.y * k << ' ' << b.width * k << ' ' << b.height * k << '\n';
    }
}
void EditorView::capture_render_stats(render::Renderer &renderer) {
    if (e.scenePreview_ && e.scenePreview_->active())
        e.scenePreview_->complete(renderer.last_error().empty());
    capture_animation(renderer);
    const auto &passes = renderer.graph().pass_timings();
    if (e.panel_visible("render-graph") && sampleElapsed >= .2f) {
        timings = passes;
        sampleElapsed = 0;
    }
    for (auto &view : toolViews) {
        if (!view || !view->profiler || view->toolWindow.minimized)
            continue;
        view->profiler->push(renderer.stats().frames,
                             float(ui::ui_performance().current(ui::UiStage::FrameInterval)),
                             surface.uploaded_bytes(), e.model_scene_instance_count(), passes,
                             stats.hierarchySubmitted, stats.hierarchyRows);
    }
}
void EditorView::draw_tools(Seconds dt) {
    constexpr const char *ids[] = {"settings", "profiler", "animation"};
    for (size_t i = 0; i < toolViews.size(); ++i) {
        auto &view = toolViews[i];
        const auto id = ids[i];
        if (view && view->toolWindow.closing)
            e.set_panel_visible(id, false);
        if (!e.panel_visible(id)) {
            if (view && view->previewRange)
                e.modelPreviewScene_.pause_animation();
            view.reset();
            continue;
        }
        if (!view) {
            view.reset(new EditorView(e, id));
            if (view->toolId == "profiler")
                view->profiler = std::make_unique<EditorProfiler>();
            if (e.nativeWindow_) {
                if (!view->toolWindow.open(e.nativeWindow_, view->surface, id)) {
                    e.push_console(std::string("Failed to open editor window: ") + id);
                    e.set_panel_visible(id, false);
                    view.reset();
                    continue;
                }
                view->windowInput.attach(view->toolWindow.handle);
            }
        }
        auto &host = view->toolWindow;
        if (view->previewRange && view->toolId == "animation") {
            const auto &state = e.assetPreviewState_.modelPreviewScene;
            if (!state || state->geometryRevision != view->clipRevision ||
                state->animationIndex != view->clipIndex)
                view->previewRange = false;
            else if (state->animationPlaying &&
                     (state->animationTime >= view->rangeEnd * state->animationDuration ||
                      state->animationTime < view->rangeStart * state->animationDuration))
                e.seek_model_animation(view->rangeStart);
        }
        if (host.minimized)
            continue;
        auto factor = host.handle ? host.effective_scale(e.layout_.uiScale) : scale;
        if (i == 2 && host.handle)
            factor = std::max(.25f, std::min({factor, host.width / 856.f, host.height / 602.f}));
        const float w = host.handle ? host.width / factor : 900.f;
        const float h = host.handle ? host.height / factor : 600.f;
        if (w <= 0 || h <= 0)
            continue;
        view->previewElapsed += std::max(0.f, float(dt));
        view->toolElapsed += std::max(0.f, float(dt));
        const auto interval = i == 2 ? 1.f / 30 : .2f;
        if (host.dirty || view->toolElapsed >= interval || factor != view->lastDpi ||
            view->qaEnabled != qaEnabled || !host.handle) {
            host.dirty = false;
            view->toolElapsed = 0;
            view->lastDpi = factor;
            view->qaEnabled = qaEnabled;
            view->begin_canvas(factor);
            view->clip = {0, 0, w, h};
            view->canvas.rect(view->clip, view->c.panel);
            const auto title = i == 0   ? label("Editor Settings", "编辑器设置")
                               : i == 1 ? label("Profiler", "性能分析器")
                                        : label("Animation", "动画");
            host.title(title + "  -  Shinkou");
            if (i == 0)
                view->settings_window(view->clip);
            if (i == 1)
                view->profiler_window(view->clip);
            if (i == 2)
                view->animation_window(view->clip);
            view->scrollbars(false);
            if (host.handle) {
                if (!view->surface.present_window(host.handle, view->canvas, host.width,
                                                  host.height)) {
                    e.push_console(std::string("Tool window rasterization failed: ") + id);
                    host.closing = true;
                } else
                    host.show();
            }
        }
        if (qaEnabled)
            qa.insert(view->qa.begin(), view->qa.end());
    }
    stats.qaRegions = qa.size();
}
void EditorView::timeline_pointer() {
    if (timeline.width <= 0)
        return;
    const auto x = std::clamp((mouse.x - timeline.x) / timeline.width, 0.f, 1.f);
    if (pressed == "profiler.timeline" && profiler && profiler->count)
        profiler->select_displayed(x);
    if (pressed == "animation.timeline") {
        if (rigView && rigView->active) {
            rig_pointer();
            return;
        }
        if (e.scenePreview_ && e.scenePreview_->active()) {
            auto &p = *e.scenePreview_;
            p.play(false);
            p.seek(x * p.playback().duration);
            return;
        }
        previewRange = false;
        e.modelPreviewScene_.pause_animation();
        e.seek_model_animation(x);
    }
}
} // namespace shinkou::editor
