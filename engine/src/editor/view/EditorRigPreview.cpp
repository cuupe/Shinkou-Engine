#include "EditorFormat.h"
#include "EditorView.h"
#include <cmath>

namespace shinkou::editor {
using namespace animation;

void EditorView::rig_pick() {
    auto &r = *rigView;
    if (!r.active || r.orbiting)
        return;
    float best = 81;
    BoneIndex bone = InvalidBone;
    for (size_t i = 0; i < r.projected.size(); ++i) {
        if (!r.visible[i])
            continue;
        auto p = r.projected[i];
        float dx = mouse.x - p.x, dy = mouse.y - p.y, d = dx * dx + dy * dy;
        if (d < best) {
            best = d;
            bone = BoneIndex(i);
        }
    }
    if (bone == InvalidBone)
        return;
    r.select(bone, 1);
    r.filter.clear();
    r.opened.insert(bone);
    for (auto i = bone; i != InvalidBone; i = r.active->skeleton->parents[i])
        r.closed.erase(i);
    r.rebuild = true;
    r.rebuild_rows();
    size_t index = 0;
    while (index < r.rows.size() && r.rows[index].bone != bone)
        ++index;
    scroll["rig.rows"].offset = index * row;
}
void EditorView::rig_preview(Box b) {
    auto &r = *rigView;
    if (r.view == 2) {
        rig_curves(b);
        return;
    }
    auto &pose = rig_pose();
    auto &s = *r.active->skeleton;
    if (pose.model.size() != s.bone_count())
        return;
    control(b, "preview.skeleton", [this](World &) { rig_pick(); });
    canvas.begin_clip(b);
    float scale = .46f * std::min(b.width, b.height) * r.magnification / r.radius;
    auto orbit = math::FromAxisAngle({1, 0, 0}, r.pitch) * math::FromAxisAngle({0, 1, 0}, r.yaw);
    auto project = [&](math::Vec3 p) {
        auto v = math::Rotate(orbit, p - r.pivot);
        return math::Vec2{b.x + b.width * .5f + scale * v.x, b.y + b.height * .5f - scale * v.y};
    };
    auto line = [&](math::Vec2 p, math::Vec2 q, ui::ThemeColor color, float thickness = 1.f) {
        canvas.line({p.x, p.y}, {q.x, q.y}, color, thickness);
    };
    for (int i = -10; i <= 10; ++i) {
        float a = r.radius;
        auto o = r.pivot - math::Vec3{0, a * .7f, 0};
        line(project(o + math::Vec3{-a, 0, i * a * .1f}),
             project(o + math::Vec3{a, 0, i * a * .1f}), c.line);
        line(project(o + math::Vec3{i * a * .1f, 0, -a}),
             project(o + math::Vec3{i * a * .1f, 0, a}), c.line);
    }
    for (size_t i = 0; i < s.bone_count(); ++i)
        r.projected[i] = project(math::TransformPoint(pose.model[i], {}));
    const bool humanoid = r.avatar.kind == AvatarKind::Humanoid && r.avatar.ready();
    std::fill(r.visible.begin(), r.visible.end(), !humanoid || !r.mappedOnly);
    if (humanoid && r.mappedOnly) {
        for (const auto &j : r.avatar.joints)
            if (j.bone != InvalidBone)
                r.visible[j.bone] = 1;
        r.visible[r.selected] = 1;
    }
    for (size_t i = 0; i < s.bone_count(); ++i) {
        if (!r.visible[i])
            continue;
        auto parent = s.parents[i];
        while (parent != InvalidBone && !r.visible[parent])
            parent = s.parents[parent];
        if (parent != InvalidBone) {
            const bool mask = r.mode == 3 && r.selectedLayer < r.layers.size();
            float weight = mask ? r.layers[r.selectedLayer].mask.at(BoneIndex(i)) : 0.f;
            line(r.projected[parent], r.projected[i],
                 weight > .999f ? c.success : weight > 0 ? c.accent : c.dim,
                 1.25f + 2.5f * weight);
        }
    }
    for (auto &joint : r.avatar.joints)
        if (joint.bone != InvalidBone && r.avatar.kind == AvatarKind::Humanoid) {
            auto p = r.projected[joint.bone];
            canvas.rect({p.x - 2, p.y - 2, 4, 4}, c.accent, 2);
        }
    int depth = r.mode == 1 ? r.depth : (r.mode == 3 ? 0 : 1);
    for (auto i = r.selected; depth-- && s.parents[i] != InvalidBone; i = s.parents[i])
        line(r.projected[s.parents[i]], r.projected[i], c.warning, 3);
    auto tip = r.projected[r.selected];
    if (r.mode == 1 && r.hasGoal) {
        auto q = project(r.goal);
        line(tip, q, c.success, 2);
        canvas.rect({q.x - 6, q.y - 1, 12, 2}, c.success);
        canvas.rect({q.x - 1, q.y - 6, 2, 12}, c.success);
    }
    canvas.rect({tip.x - 4, tip.y - 4, 8, 8}, c.warning, 4);
    text({b.x + 10, b.bottom() - row, b.width - 15, row},
         r.name(r.selected) + label("   ·   Drag to orbit   /   Wheel to zoom   /   Pick a joint",
                                    "   ·   拖动旋转   /   滚轮缩放   /   点选关节"),
         c.dim, ui::TextAlign::Start, 12);
    canvas.end_clip();
    if (humanoid && b.width > 440)
        button(
            {b.right() - 236, b.y + 6, 86, row}, "rig.mapped", label("Mapped", "仅映射骨"),
            [this](World &) { rigView->mappedOnly = !rigView->mappedOnly; }, r.mappedOnly);
    button({b.right() - 146, b.y + 6, 66, row}, "rig.fit", label("Fit", "全景"), [this](World &) {
        auto &r = *rigView;
        r.magnification = 1;
        r.pivot = r.center;
    });
    button({b.right() - 76, b.y + 6, 68, row}, "rig.frame", label("Focus", "聚焦"),
           [this](World &) {
               auto &r = *rigView;
               r.pivot = math::TransformPoint(rig_pose().model[r.selected], {});
           });
}

void EditorView::rig_curves(Box b) {
    auto &r = *rigView;
    auto &t = *r.active;
    const auto &clip = *t.clip;
    const float duration = std::max(clip.duration(), .0001f);
    const float span = duration / r.zoom;
    const float start = std::clamp(t.time - .5f * span, 0.f, duration - span);
    const float left = b.x + 76, w = std::max(1.f, b.width - 90), top = b.y + row + 18,
                h = std::max(1.f, b.height - row * 2 - 33);
    Box plot{left, top, w, h};
    control(plot, "rig.curve", [this, left, w, start, span](World &) {
        rig_seek(start + span * std::clamp((mouse.x - left) / w, 0.f, 1.f));
    });
    auto title = r.name(r.selected) + "   /   " +
                 (r.channel == 0   ? label("Local", "位置")
                  : r.channel == 1 ? label("Euler °", "旋转 °")
                                   : label("Scale", "缩放"));
    text({b.x + 204, b.y + 6, b.width - 290, row}, title, c.fg);
    ui::ThemeColor colors[] = {c.danger, c.success, c.accent};
    for (int k = 0; k < 3; ++k)
        text({b.right() - 76 + k * 23.f, b.y + 6, 22, row}, std::string(1, char('X' + k)),
             colors[k]);
    // Bounded screen sampling, independent of skeleton size and clip length.
    constexpr int samples = 256;
    math::Vec3 values[samples + 1];
    float low = INFINITY, high = -INFINITY;
    const bool native = t.uses_native_curve(r.selected, r.channel);
    for (int n = 0; n <= samples; ++n) {
        auto time = start + span * n / samples;
        auto p = native ? t.nativeCurves(r.selected, time)
                        : clip.sample_local(*t.skeleton, r.selected, time);
        auto &v = values[n];
        v = r.channel == 0   ? p.position
            : r.channel == 1 ? math::ToEulerXYZ(p.rotation) * (180.f / math::Pi)
                             : p.scale;
        for (int k = 0; k < 3; ++k) {
            if (r.channel == 1 && n)
                v[k] = values[n - 1][k] + std::remainder(v[k] - values[n - 1][k], 360.f);
            low = std::min(low, v[k]);
            high = std::max(high, v[k]);
        }
    }
    float pad = std::max(.001f, (high - low) * .08f);
    low -= pad;
    high += pad;
    auto cy = [&](float value) { return top + h * (high - value) / (high - low); };
    canvas.rect(plot, c.raised);
    for (int k = 0; k <= 4; ++k) {
        float y = top + h * k / 4;
        canvas.line({left, y}, {left + w, y}, c.line, 1);
        text({b.x + 4, y - row / 2, 70, row}, detail::number(high - (high - low) * k / 4), c.dim,
             ui::TextAlign::Start, 11);
    }
    for (int k = 0; k < 3; ++k)
        for (int n = 1; n <= samples; ++n)
            canvas.line({left + w * (n - 1) / samples, cy(values[n - 1][k])},
                        {left + w * n / samples, cy(values[n][k])}, colors[k], 1.5f);
    float x = left + w * (t.time - start) / span;
    canvas.line({x, top}, {x, top + h}, c.fg, 1);
    text({left, b.bottom() - row, w, row},
         detail::number(start) + " – " + detail::number(start + span) + " s   ·   " +
             (native ? label("Source curve · before IK and physics", "源曲线 · IK 与物理求解前")
                     : label("Local channels · click to seek", "局部通道 · 点击定位")),
         c.dim, ui::TextAlign::Start, 12);
}
} // namespace shinkou::editor
