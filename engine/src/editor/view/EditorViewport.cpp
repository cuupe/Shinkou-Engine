#include "EditorView.h"
#include "EditorGameUiImages.h"
#include "shinkou/components/GameUi.h"
#include <algorithm>
#include <cmath>
namespace shinkou::editor {
void EditorView::viewport_panel(Box r, bool game, render::Renderer &renderer, World &world,
                                Seconds dt) {
    if (!game) {
        if (!cameraButton.empty() &&
            ((cameraButton == "mouse:right") == (e.preferences_.camera.lookButton == 1)))
            e.fly_viewport(e.inputRouter_.route(e.actionRegistry_, e.preferences_.bindings, keys,
                                                EditorInputContext::FlyCamera),
                           dt);
        float x = r.x + 6;
        const char *actions[] = {"tool.select", "tool.move", "tool.rotate", "tool.scale",
                                 "tool.space",  "tool.snap", "view.grid"};
        const std::string names[] = {label("Select", "选择"),
                                     label("Move", "移动"),
                                     label("Rotate", "旋转"),
                                     label("Scale", "缩放"),
                                     e.preferences_.gizmo.localSpace ? label("Local", "局部")
                                                                     : label("World", "世界"),
                                     label("Snap", "吸附"),
                                     label("Grid", "网格")};
        for (int i = 0; i < 7; ++i) {
            if (i == 4) {
                canvas.rect({x + 4, r.y + 8, 1 / scale, 16}, c.line);
                x += 12;
            }
            const float width = (language.is_chinese() ? 45 : 55) + (i >= 5 ? 5 : 0);
            if (x + width > r.right() - 4)
                break;
            const bool checked = i < 4    ? int(e.viewportController_.tool()) == i - 1
                                 : i == 4 ? false
                                 : i == 5 ? e.preferences_.gizmo.snapping
                                          : e.preferences_.viewport.gridVisible;
            const auto id = i == 0   ? "viewport.select-tool"
                            : i < 4  ? "viewport.operation:" + std::to_string(i - 1)
                            : i == 4 ? "viewport.local-space"
                            : i == 5 ? "viewport.snapping"
                                     : "viewport.grid";
            button(
                {x, r.y + 4, width, 24}, id, names[i],
                [this, action = actions[i]](World &w) { e.execute_action(action, w); }, checked);
            x += width + 3;
        }
        if (r.right() - x >= 104)
            button({r.right() - 103, r.y + 4, 98, 24}, "viewport.camera", tr(e.renderViewMode_),
                   [this](World &w) {
                       static const std::vector<std::string> modes = {
                           "Perspective", "Front", "Back", "Left", "Right", "Top", "Bottom"};
                       auto it = std::find(modes.begin(), modes.end(), e.renderViewMode_);
                       e.renderViewMode_ =
                           it == modes.end() || ++it == modes.end() ? modes.front() : *it;
                       e.apply_render_view_mode(w, e.renderViewMode_);
                   });
        canvas.rect({r.x, r.y + 32 - 1 / scale, r.width, 1 / scale}, c.line);
        r.y += 32;
        r.height -= 32;
    }
    if (r.width <= 1 || r.height <= 1)
        return;
    if (!game)
        scene = {r.x, r.y, r.width, r.height};
    auto &view = views[game ? 1 : 0];
    const auto width =
        unsigned(std::max(1.f, std::round(r.width * scale * e.preferences_.viewport.renderScale)));
    const auto height =
        unsigned(std::max(1.f, std::round(r.height * scale * e.preferences_.viewport.renderScale)));
    auto camera = game ? render::extract_render_view(world, float(width) / height)
                       : e.viewportController_.view(float(width) / height);
    auto *preview = e.scenePreview_.get();
    const bool custom = preview && preview->active();
    bool rendered = renderer.capabilities().api != render::BackendApi::Null &&
                    (custom || camera.has_camera()) &&
                    view.render(renderer, world, width, height, e.modelSceneInstances_,
                                !game && e.preferences_.viewport.gridVisible, &camera,
                                &e.preferences_.viewport, preview, game);
    if (rendered) {
        canvas.image(r, view.texture().id);
        if (custom)
            previewTarget = view.texture();
    } else {
        canvas.rect(r, c.window);
        if (custom)
            text(r, preview->error(), c.warning, ui::TextAlign::Center);
        else
            text(r,
                 camera.has_camera() ? label("Viewport unavailable", "视口不可用")
                                     : label("No active camera", "没有活动的场景相机"),
                 c.dim, ui::TextAlign::Center);
    }
    if (game) {
        canvas.begin_clip(r);
        gameUiVisible = true;
        const auto hud = gameUi.layout(world, r, &e.gameUiOwners_);
        if (!gameUiImages)
            gameUiImages = std::make_shared<EditorGameUiImages>();
        gameUiImages->begin(e.fileSystem_, e.assetIndex_);
        gameUi.paint(world, canvas, gameUiImages.get());
        canvas.end_clip();
        if (rendered && hud.debug) {
            gameDebugRect = {std::round(r.x * scale), std::round(r.y * scale),
                             std::round(r.width * scale), std::round(r.height * scale)};
            debugCollapsed = hud.collapsed;
        }
        control(r, "game.surface", {});
        return;
    }
    e.modelSceneRenderState_ = view.model_state();
    control(r, "viewport.surface", [this, &renderer, r](World &w) {
        auto &v = views[0];
        if (!dragged && e.scenePreview_ && e.scenePreview_->active()) {
            auto ray = make_viewport_ray(v.view().viewProjection, {mouse.x - r.x, mouse.y - r.y},
                                         {r.width, r.height});
            if (ray)
                e.select_object(e.scenePreview_->pick(*ray), w);
            return;
        }
        if (!dragged && v.width() && v.height())
            e.select_object(v.pick(w, renderer, e.modelSceneInstances_,
                                   {(mouse.x - r.x) * v.width() / r.width,
                                    (mouse.y - r.y) * v.height() / r.height}),
                            w);
    });
    if (rendered) {
        canvas.begin_clip(r);
        gizmo(r, world);
        canvas.end_clip();
    }
}
void EditorView::gizmo(Box r, World &world) {
    const auto tool = e.viewportController_.tool();
    if (tool == EditorTransformTool::Select)
        return;
    auto *object = world.find_object(e.layout_.selectedObject);
    if (!object)
        return;
    auto *t = object->get_component<components::TransformComponent>();
    if (!t)
        return;
    const auto matrix = t->world_matrix();
    const auto center = math::TransformPoint(matrix, {});
    auto project = [&](math::Vec3 pt) -> std::optional<ui::Vec2> {
        const auto v =
            math::TransformVector4(views[0].view().viewProjection, {pt.x, pt.y, pt.z, 1});
        if (v.w <= .0001f || v.z < 0 || v.z > v.w)
            return {};
        return ui::Vec2{r.x + r.width * (.5f + .5f * v.x / v.w),
                        r.y + r.height * (.5f - .5f * v.y / v.w)};
    };
    auto origin = project(center);
    if (!origin || !r.contains(*origin))
        return;
    const Color colors[] = {{1, .35f, .3f}, {.34f, .9f, .5f}, {.32f, .65f, 1}};
    const math::Vec3 unit[] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    const auto field = std::to_string(t->id()) + ":__local";
    if (qaEnabled)
        qa["viewport.gizmo-center"] = {origin->x - 2, origin->y - 2, 4, 4};
    for (int i = 0; i < 3; ++i) {
        auto dir = e.preferences_.gizmo.localSpace || tool == EditorTransformTool::Scale
                       ? math::Normalize(math::TransformVector(matrix, unit[i]))
                       : unit[i];
        auto end = project(center + dir * .1f);
        if (!end)
            continue;
        const float length = std::hypot(end->x - origin->x, end->y - origin->y);
        if (length < .1f)
            continue;
        const math::Vec2 axisDir{(end->x - origin->x) / length, (end->y - origin->y) / length};
        const ui::Vec2 tip{origin->x + axisDir.x * 68, origin->y + axisDir.y * 68};
        auto id = std::string("viewport.axis:") + "XYZ"[i];
        const auto color = pressed == id ? c.warning : colors[i];
        canvas.line(*origin, tip, color, 2.5f);
        canvas.rect({tip.x - 5, tip.y - 5, 10, 10}, color,
                    tool == EditorTransformTool::Scale ? 0 : 5);
        text({tip.x - 8, tip.y - 23, 16, 17}, id.substr(id.size() - 1), color,
             ui::TextAlign::Center, 12);
        if (!r.contains(tip))
            continue;
        control({tip.x - 9, tip.y - 9, 18, 18}, id, {});
        handles[id] = {field, t->local, axisDir, i,
                       tool == EditorTransformTool::Translate ? .1f / length : .012f};
    }
}
void EditorView::change_axis(float distance) {
    auto pose = std::get<math::Transform>(axis->base);
    const math::Vec3 unit[] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    auto delta = unit[axis->axis];
    const auto &g = e.preferences_.gizmo;
    auto snap = [&](float step) {
        return g.snapping && step > 0 ? std::round(distance / step) * step : distance;
    };
    auto *object = e.activeWorld_->find_object(e.layout_.selectedObject);
    if (!object)
        return;
    math::Mat4 parent = math::Mat4::Identity();
    if (auto *p = object->parent())
        if (auto *t = p->get_component<components::TransformComponent>())
            parent = t->world_matrix();
    if (!g.localSpace)
        delta = math::TransformVector(math::InverseOrIdentity(parent), delta);
    switch (e.viewportController_.tool()) {
    case EditorTransformTool::Translate: {
        auto step = g.translationStep;
        pose.position =
            pose.position + (g.localSpace ? math::Rotate(pose.rotation, delta) : delta) *
                                snap(axis->axis == 0   ? step.x
                                     : axis->axis == 1 ? step.y
                                                       : step.z);
        break;
    }
    case EditorTransformTool::Rotate: {
        auto q = math::FromAxisAngle(math::Normalize(delta), snap(g.rotationStep * .017453293f));
        pose.rotation = math::Normalize(g.localSpace ? pose.rotation * q : q * pose.rotation);
        break;
    }
    case EditorTransformTool::Scale:
        pose.scale = pose.scale + unit[axis->axis] * snap(g.scaleStep);
        break;
    default:
        return;
    }
    e.edit_inspector_value(axis->id, pose);
}
} // namespace shinkou::editor
