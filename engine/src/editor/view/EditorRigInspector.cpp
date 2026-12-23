#include "EditorFormat.h"
#include "EditorView.h"
#include "shinkou/animation/Kinematics.h"
#include <cmath>
#include <cstdlib>

namespace shinkou::editor {
using namespace animation;
namespace {
math::Vec3 point(const Pose &p, BoneIndex bone) {
    return math::TransformPoint(p.model[bone], {});
}
std::string lower(std::string s) {
    for (char &c : s)
        if (c >= 'A' && c <= 'Z')
            c += 32;
    return s;
}
} // namespace
void EditorView::rig_pin() {
    auto &r = *rigView;
    auto sampler =
        r.actor >= 0 ? e.scenePreview_->capture_motion(r.actor) : AvatarTransfer::PoseSampler{};
    if (r.active->nativeCurves && !sampler) {
        r.message = label("Cannot capture the native pose", "无法捕获原生动作姿态");
        return;
    }
    r.pin_source(std::move(sampler));
    r.message = r.mode == 3 ? label("Source pinned · Select the base and add a layer",
                                    "动作源已保留 · 选择基础动作后添加层")
                            : label("Select a destination asset · Apply motion",
                                    "请选择目标模型，然后点击应用动作");
}
void EditorView::rig_solve() {
    if (!rigView->layers.empty()) {
        rigView->message =
            label("Bake or remove the layers before IK", "请先烘焙或移除混合层，再求解 IK");
        return;
    }
    auto &r = *rigView;
    auto &t = *r.active;
    auto &s = *t.skeleton;
    auto pose = rig_pose();
    const auto tip = r.selected;
    auto root = tip;
    for (int k = 0; k < r.depth && root != InvalidBone; ++k)
        root = s.parents[root];
    if (root == InvalidBone)
        return;
    IkResult result;
    math::ConstArrayView<JointLimit> limits;
    unsigned iterations = 32;
    for (const auto &chain : t.chains)
        if (chain.tip == tip) {
            limits = {chain.limits.data(), chain.limits.size()};
            iterations = std::clamp(chain.iterations, 1u, 128u);
            break;
        }
    std::vector<JointLimit> authored;
    if (t.chains.empty()) {
        for (auto i = s.parents[tip];; i = s.parents[i]) {
            auto it = r.limits.find(i);
            if (it != r.limits.end())
                authored.push_back(it->second);
            if (i == root)
                break;
        }
        limits = {authored.data(), authored.size()};
    }
    bool analytic = !limits.size() && r.depth == 2 &&
                    solve_two_bone_ik(s, pose, root, s.parents[tip], tip, r.goal, r.pole);
    const bool fabrik = !analytic && r.depth > 2 && t.chains.empty() &&
                        solve_fabrik_ik(s, pose, root, tip, r.goal, limits, result, iterations);
    if (!analytic && !fabrik &&
        !solve_chain_ik(s, pose, root, tip, r.goal, limits, result, iterations)) {
        r.message = label("Degenerate IK chain", "IK 链退化或变换不可逆");
        return;
    }
    auto next = std::make_shared<AnimationClip>(*t.clip);
    for (auto i = s.parents[tip];; i = s.parents[i]) {
        if (!edit_key(next->track(i), 1, KeyAction::Insert, std::min(t.time, next->duration()), 0,
                      pose.local[i], next->duration()))
            return;
        if (i == root)
            break;
    }
    const auto error = math::Length(r.goal - point(pose, tip));
    if (rig_apply(next))
        r.message = (analytic ? label("Two-bone IK", "双骨 IK")
                              : (fabrik ? label("FABRIK iterations ", "FABRIK 迭代 ")
                                        : label("CCD iterations ", "CCD 迭代 ")) +
                                    std::to_string(result.iterations)) +
                    label("    Residual  ", "    末端误差  ") + detail::number(error) +
                    label("    Rotation keys written", "    已写入旋转键");
}
void EditorView::rig_inspector(Box b) {
    auto &r = *rigView;
    auto &t = *r.active;
    if (r.work.valid() && r.work.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        RigWorkspace::Result result;
        try {
            result = r.work.get();
        } catch (...) {
            r.startClip.reset();
            r.message = label("Animation job failed", "动画处理失败");
            return;
        }
        if (r.destination.lock() == r.active && r.startClip == t.clip &&
            r.jobRevision == r.layerRevision) {
            if (r.job == RigWorkspace::Job::LoadLayers) {
                r.message =
                    !result.layers.empty() && rig_set_layers(std::move(result.layers), 0)
                        ? label("Layer stack restored", "已读取混合层")
                        : label("Missing or incompatible layer file", "分层文件不存在或不兼容");
            } else if (r.job == RigWorkspace::Job::Bake) {
                r.message = result.clip && rig_apply(result.clip, true, r.generation + 1)
                                ? label("Baked · Save to ", "已烘焙 · 将另存到 ") +
                                      r.output_path() + ".sanm"
                                : label("Bake failed or over budget", "烘焙失败或超出预算");
            } else if (r.job == RigWorkspace::Job::AddLayer && result.clip) {
                rig_add_layer(result.clip);
            } else if (result.clip && rig_apply(result.clip)) {
                rangeStart = 0;
                rangeEnd = 1;
                rig_seek(0);
                r.message = label("Transferred ", "已重定向 ") + std::to_string(result.matches) +
                            label(" joints  ·  Scale ", " 个关节   ·   位移倍率 ") +
                            detail::number(result.ratio);
                if (result.contactsUnavailable)
                    r.message += label("   ·   Unsupported leg chain, skipped foot lock",
                                       "   ·   腿链不兼容，已跳过脚部锁定");
            } else
                r.message = label("Incompatible rigs or missing required joints",
                                  "无法重定向，请检查骨架类型、必需关节与片段长度");
        } else
            r.message = label("Target changed · result discarded", "目标已更改，已丢弃旧结果");
        r.startClip.reset();
    }
    const auto &s = *t.skeleton;
    auto &pose = rig_pose();
    if (r.selected >= s.bone_count() || r.selected >= pose.local.size())
        return;
    auto selected = r.selected;
    const float x = b.x + 10, w = b.width - 20, gap = 4;
    auto y = b.y + 5;
    auto old = clip;
    clip = b;
    canvas.begin_clip(b);
    canvas.rect(b, c.panel);
    canvas.rect({b.x, b.y, 1, b.height}, c.line);
    for (int i = 0; i < 4; ++i)
        button(
            {x + i * w / 4, y, w / 4 - 3, row}, "rig.tab." + std::to_string(i),
            i == 0   ? label("Joint FK", "关节 FK")
            : i == 1 ? label("IK", "约束 IK")
            : i == 2 ? std::string("Avatar")
                     : label("Blend", "混合"),
            [this, i](World &) {
                rigView->mode = i;
                scroll["rig.slots"].offset = 0;
            },
            r.mode == i);
    y += row + gap;
    if (r.mode == 3) {
        rig_mix_panel({x, y, w, std::max(0.f, b.bottom() - y - 4)});
        canvas.end_clip();
        clip = old;
        return;
    }
    auto info = [&](std::string title, std::string value) {
        text({x, y, w * .32f, row}, title, c.dim, ui::TextAlign::Start, 12);
        text({x + w * .32f, y, w * .68f, row}, value, c.fg, ui::TextAlign::Start, 12);
        y += row;
    };
    auto number = [&](Box box, std::string id, float n, std::function<void(float)> apply) {
        std::string shown = detail::number(n);
        if (shown.size() > 8) {
            char compact[32];
            std::snprintf(compact, sizeof compact, "%.2g", n);
            shown = compact;
        }
        field(box, id, shown, [apply](std::string value) {
            char *end = nullptr;
            auto n = std::strtof(value.c_str(), &end);
            if (value.empty() || end != value.c_str() + value.size() || !std::isfinite(n) ||
                std::abs(n) > 1e7f)
                return false;
            apply(n);
            return true;
        });
    };
    auto vector = [&](std::string id, std::string name, math::Vec3 v,
                      std::function<void(int, float)> apply) {
        text({x, y, 68, row}, name, c.dim, ui::TextAlign::Start, 12);
        const float unit = (w - 69) / 3;
        for (int k = 0; k < 3; ++k) {
            float l = x + 69 + k * unit;
            text({l, y, 13, row},
                 k == 0   ? "X"
                 : k == 1 ? "Y"
                          : "Z",
                 k == 0   ? c.danger
                 : k == 1 ? c.success
                          : c.accent,
                 ui::TextAlign::Start, 11);
            number({l + 13, y, unit - 16, row}, id + "." + std::to_string(k), v[k],
                   [apply, k](float n) { apply(k, n); });
        }
        y += row + 3;
    };
    std::string current = std::to_string(selected) + "   " + r.name(selected);
    if (auto *j = r.avatar.joint(selected))
        current += "   /   " + j->slot;
    info(label("Joint", "关节"), current);
    if (r.mode == 0) {
        auto parent = s.parents[selected];
        info(label("Parent", "父关节"), parent == InvalidBone ? "—" : r.name(parent));
        auto v = pose.local[selected];
        for (int channel = 0; channel < (t.allowScale ? 3 : 2); ++channel) {
            auto values = channel == 0   ? v.position
                          : channel == 1 ? math::ToEulerXYZ(v.rotation) * (180 / math::Pi)
                                         : v.scale;
            vector("fk." + std::to_string(channel),
                   channel == 0   ? label("Local", "局部位置")
                   : channel == 1 ? label("Euler °", "旋转 °")
                                  : label("Scale", "缩放"),
                   values, [this, selected, channel](int axis, float n) {
                       auto &r = *rigView;
                       if (!r.active || selected != r.selected)
                           return;
                       auto v = rig_pose().local[selected];
                       if (channel == 1) {
                           auto angles = math::ToEulerXYZ(v.rotation);
                           angles[axis] = n * (math::Pi / 180);
                           v.rotation = math::FromEulerXYZ(angles);
                       } else if (channel == 0)
                           v.position[axis] = n;
                       else
                           v.scale[axis] = n;
                       r.select(selected, channel);
                       rig_edit(KeyAction::Insert, 0, &v);
                   });
        }
        auto p = point(pose, selected);
        info(label("Model XYZ", "模型坐标"),
             detail::number(p.x) + "   " + detail::number(p.y) + "   " + detail::number(p.z));
        r.select_key_times();
        auto it = std::lower_bound(r.keyTimes.begin(), r.keyTimes.end(), t.time - 1e-5f);
        bool at = it != r.keyTimes.end() && std::abs(*it - t.time) < 1e-5f;
        const auto ch = r.channel;
        auto &track = t.clip->track(selected);
        auto mode = ch == 0   ? track.positionInterpolation
                    : ch == 1 ? track.rotationInterpolation
                              : track.scaleInterpolation;
        text({x, y, 72, row}, label("Key time", "键时间 s"), c.dim, ui::TextAlign::Start, 12);
        number({x + 72, y, 84, row}, "key.time", at ? *it : t.time, [this, at](float n) {
            if (at)
                rig_edit(KeyAction::Move, n);
            else
                rig_seek(n);
        });
        button(
            {x + 161, y, w - 161, row}, "key.interpolation",
            mode == Interpolation::Step          ? label("Step", "阶梯")
            : mode == Interpolation::CubicSpline ? label("Cubic", "三次样条")
            : t.uses_native_curve(selected, ch)  ? label("Source", "源插值")
                                                 : label("Linear", "线性"),
            [this](World &) {
                auto &r = *rigView;
                auto next = std::make_shared<AnimationClip>(*r.active->clip);
                auto &track = next->track(r.selected);
                auto &m = r.channel == 0   ? track.positionInterpolation
                          : r.channel == 1 ? track.rotationInterpolation
                                           : track.scaleInterpolation;
                m = m == Interpolation::Step ? Interpolation::Linear : Interpolation::Step;
                rig_apply(next);
            },
            false, r.layers.empty() && mode != Interpolation::CubicSpline);
        y += row + 2;
        info(label("Keys", "通道键数"),
             std::to_string(r.keyTimes.size()) + "   ·   " +
                 (at ? label("On key", "当前位于关键帧") : label("Between keys", "采样姿态")));
        if (!t.chains.empty())
            info(label("IK chains", "IK 链"), std::to_string(t.chains.size()));
    } else if (r.mode == 1) {
        int ancestors = 0;
        for (auto i = selected; s.parents[i] != InvalidBone && ancestors < 128; i = s.parents[i])
            ++ancestors;
        r.depth = std::min(std::max(1, r.depth), std::max(1, ancestors));
        auto root = selected;
        for (int k = 0; k < std::min(ancestors, r.depth); ++k)
            root = s.parents[root];
        if (!r.hasGoal) {
            r.goal = point(pose, selected);
            auto mid = s.parents[selected];
            r.pole = mid == InvalidBone ? r.goal : point(pose, mid);
            if (mid != InvalidBone) {
                const auto d = math::Length(point(pose, root) - r.goal);
                r.pole.z += .5f * d;
            }
            r.hasGoal = true;
        }
        text({x, y, 70, row}, label("Depth", "链长度"), c.dim);
        number({x + 70, y, 56, row}, "ik.depth", float(r.depth), [this, ancestors](float n) {
            rigView->depth = std::clamp(int(n), 1, std::max(1, ancestors));
            rigView->hasGoal = false;
        });
        text({x + 136, y, w - 136, row}, r.name(root) + " → " + r.name(selected), c.fg,
             ui::TextAlign::Start, 12);
        y += row + 3;
        bool constrained = false;
        for (auto i = selected; i != root; i = s.parents[i])
            constrained |= r.limits.count(s.parents[i]) != 0;
        if (t.chains.empty() && ancestors) {
            button(
                {x, y, w * .48f, row}, "ik.target", label("Target", "末端目标"),
                [this](World &) { rigView->showLimits = false; }, !r.showLimits);
            button(
                {x + w * .49f, y, w * .51f, row}, "ik.limits", label("Joint limits", "关节限位"),
                [this](World &) { rigView->showLimits = true; }, r.showLimits);
            y += row + 3;
        }
        if (r.showLimits && ancestors && t.chains.empty()) {
            r.limitIndex = std::clamp(r.limitIndex, 0, r.depth - 1);
            auto link = s.parents[selected];
            for (int k = 0; k < r.limitIndex; ++k)
                link = s.parents[link];
            auto found = r.limits.find(link);
            const bool enabled = found != r.limits.end();
            button(
                {x, y, 27, row}, "ik.link.prev", "<", [this](World &) { --rigView->limitIndex; },
                false, r.limitIndex > 0);
            text({x + 31, y, w - 149, row}, r.name(link), c.fg, ui::TextAlign::Start, 12);
            button(
                {x + w - 113, y, 27, row}, "ik.link.next", ">",
                [this](World &) { ++rigView->limitIndex; }, false, r.limitIndex + 1 < r.depth);
            button(
                {x + w - 82, y, 82, row}, "ik.link.enable",
                enabled ? label("Enabled", "已启用") : label("Enable", "启用"),
                [this, link](World &) {
                    auto &limits = rigView->limits;
                    if (!limits.erase(link)) {
                        const math::Vec3 max{math::Pi, math::Pi, math::Pi};
                        limits.emplace(link, JointLimit{link, -max, max});
                    }
                },
                enabled);
            y += row + 3;
            if (enabled) {
                for (int hi = 0; hi < 2; ++hi) {
                    auto degrees =
                        (hi ? found->second.maximum : found->second.minimum) * (180 / math::Pi);
                    vector(hi ? "ik.max" : "ik.min",
                           hi ? label("Max °", "上限 °") : label("Min °", "下限 °"), degrees,
                           [this, link, hi](int axis, float deg) {
                               auto it = rigView->limits.find(link);
                               if (it == rigView->limits.end())
                                   return;
                               auto &l = it->second;
                               auto radians = std::clamp(deg, -180.f, 180.f) * (math::Pi / 180.f);
                               if (hi)
                                   l.maximum[axis] = std::max(l.minimum[axis], radians);
                               else
                                   l.minimum[axis] = std::min(l.maximum[axis], radians);
                           });
                }
            } else
                info(label("Space", "参考系"),
                     label("Relative to bind pose", "相对绑定姿态的 XYZ 角度"));
        } else {
            vector("ik.goal", label("Goal", "目标"), r.goal,
                   [this](int k, float n) { rigView->goal[k] = n; });
            if (r.depth == 2)
                vector("ik.pole", label("Pole", "弯曲提示"), r.pole,
                       [this](int k, float n) { rigView->pole[k] = n; });
        }
        button({x, y, w * .32f, row}, "ik.reset", tr("Reset"),
               [this](World &) { rigView->hasGoal = false; });
        button(
            {x + w * .33f, y, w * .67f, row}, "ik.solve",
            label("Solve + key rotations", "求解并写入旋转键"), [this](World &) { rig_solve(); },
            true, ancestors > 0);
        y += row + 3;
        info(label("Solver", "求解器"), !constrained && r.depth == 2
                                            ? label("Two-bone / CCD", "双骨 · CCD 回退")
                                            : label("CCD chain", "CCD 多关节"));
        if (!t.chains.empty()) {
            Box area{x, y, w, std::max(0.f, b.bottom() - y - 2)};
            auto offset = scrolling("rig.slots", area, t.chains.size() * row);
            canvas.begin_clip(area);
            clip = area;
            for (size_t k = 0; k < t.chains.size(); ++k) {
                auto &ik = t.chains[k];
                const auto top = y + row * k - offset;
                button(
                    {x, top, w - 60, row}, "chain." + std::to_string(k),
                    r.name(ik.goal) + " → " + r.name(ik.tip) + "   " +
                        std::to_string(ik.links.size()) + " / " + std::to_string(ik.iterations),
                    [this, k](World &) {
                        auto &r = *rigView;
                        auto &chain = r.active->chains[k];
                        r.select(chain.tip, 1);
                        r.depth = std::max(1, int(chain.links.size()));
                        r.goal = point(rig_pose(), chain.goal);
                        r.pole =
                            chain.links.empty() ? r.goal : point(rig_pose(), chain.links.front());
                        r.hasGoal = true;
                        r.filter = r.name(chain.tip);
                        r.opened.insert(chain.tip);
                        r.rebuild = true;
                        scroll["rig.rows"].offset = 0;
                        r.message =
                            rigView->name(chain.goal) + label("   Links ", "   链节 ") +
                            std::to_string(chain.links.size()) + label("   Limits ", "   角限制 ") +
                            std::to_string(chain.limits.size()) +
                            label("   Iterations ", "   迭代 ") + std::to_string(chain.iterations) +
                            label("   IK keys ", "   IK 键 ") +
                            std::to_string(chain.switches.size());
                        for (auto i : chain.links)
                            r.message += "  " + r.name(i);
                    },
                    ik.tip == selected);
                button(
                    {x + w - 60, top, 50, row}, "chain.enable." + std::to_string(k),
                    ik.enabled && ik.active ? "ON" : "OFF",
                    [this, k](World &) {
                        auto &r = *rigView;
                        auto &chain = r.active->chains[k];
                        chain.enabled = !chain.enabled;
                        rig_seek(r.active->time);
                    },
                    ik.enabled && ik.active);
            }
            canvas.end_clip();
        }
    } else {
        const bool human = r.avatar.kind == AvatarKind::Humanoid;
        button(
            {x, y, w * .34f, row}, "avatar.kind",
            human ? label("Humanoid", "人形") : label("Generic", "通用"),
            [this](World &) {
                auto &r = *rigView;
                r.kind = r.avatar.kind == AvatarKind::Humanoid ? AvatarKind::Generic
                                                               : AvatarKind::Humanoid;
                r.manual.clear();
                r.map();
                scroll["rig.slots"].offset = 0;
            },
            human);
        text({x + w * .36f, y, w * .41f, row},
             std::to_string(r.avatar.mapped) + " / " + std::to_string(r.avatar.joints.size()) +
                 label("   Missing ", "   缺失 ") + std::to_string(r.avatar.missingRequired),
             r.avatar.ready() ? c.success : c.warning, ui::TextAlign::Start, 12);
        button({x + w * .79f, y, w * .21f, row}, "avatar.auto", label("Auto", "自动"),
               [this](World &) {
                   auto &r = *rigView;
                   r.manual.clear();
                   r.kind = AvatarKind::Automatic;
                   r.map();
                   scroll["rig.slots"].offset = 0;
               });
        y += row + 3;
        button(
            {x, y, w * .36f, row}, "avatar.pin", label("Set source", "设为动作源"),
            [this](World &) { rig_pin(); }, false, r.layers.empty());
        button(
            {x + w * .37f, y, w * .35f, row}, "avatar.apply", label("Retarget", "应用动作"),
            [this](World &) { rig_transfer(); }, true,
            r.layers.empty() && r.avatar.ready() && r.source().clip && !r.work.valid() &&
                r.source().avatar.kind == r.avatar.kind);
        button(
            {x + w * .73f, y, w * .27f, row}, "avatar.fix", label("Align", "姿势校正"),
            [this](World &) { rigView->poseCorrection = !rigView->poseCorrection; },
            r.poseCorrection, human);
        y += row + 2;
        text({x, y, w * .71f, row},
             label("Source  ", "源  ") +
                 (r.source().clip ? r.source().name : label("Not set", "未设置")),
             c.dim, ui::TextAlign::Start, 12);
        button(
            {x + w * .73f, y, w * .27f, row}, "avatar.feet", label("Foot lock", "脚部锁定"),
            [this](World &) { rigView->plantFeet = !rigView->plantFeet; }, human && r.plantFeet,
            human);
        y += row + 2;
        if (human) {
            button(
                {x, y, w * .66f, row}, "avatar.reference",
                label("Use current pose as reference", "将当前姿态设为参考姿态"),
                [this](World &) {
                    auto &reference = rigView->avatar.reference;
                    reference.clear();
                    for (auto &t : rig_pose().local)
                        reference.push_back(math::Normalize(t.rotation));
                },
                !r.avatar.reference.empty());
            button(
                {x + w * .68f, y, w * .32f, row}, "avatar.bind",
                label("Use bind pose", "使用绑定姿态"),
                [this](World &) { rigView->avatar.reference.clear(); }, r.avatar.reference.empty());
            y += row + 2;
        }
        field(
            {x, y, w, row}, "avatar.search", r.slotFilter,
            [this](std::string text) {
                rigView->slotFilter = std::move(text);
                scroll["rig.slots"].offset = 0;
                return true;
            },
            true, label("Filter slots", "搜索映射槽位"));
        y += row + 4;
        Box area{x, y, w, std::max(0.f, b.bottom() - y - 2)};
        auto &sc = scroll["rig.slots"];
        float pos = y - sc.offset;
        canvas.begin_clip(area);
        clip = area;
        auto query = lower(r.slotFilter);
        const auto &slots =
            !human && r.source().avatar.kind == AvatarKind::Generic && r.source().clip
                ? r.source().avatar.joints
                : r.avatar.joints;
        for (auto &slot : slots) {
            if (!query.empty() && lower(slot.slot).find(query) == std::string::npos)
                continue;
            if (pos + row >= y && pos < area.bottom()) {
                auto id = &slots == &r.avatar.joints ? slot.bone : r.avatar.bone(slot.slot);
                const bool valid = id != InvalidBone;
                text({x, pos, w * .43f, row}, slot.slot,
                     valid           ? c.fg
                     : slot.required ? c.warning
                                     : c.dim,
                     ui::TextAlign::Start, 12);
                button(
                    {x + w * .43f, pos, w * .38f, row}, "slot." + slot.slot,
                    valid ? r.name(id) : label("Missing", "未映射"),
                    [this, id](World &) {
                        auto &r = *rigView;
                        r.select(id, 1);
                        r.opened.insert(id);
                        r.filter = r.name(id);
                        r.rebuild = true;
                        scroll["rig.rows"].offset = 0;
                        auto *j = r.avatar.joint(id);
                        if (j) {
                            const char *explain[] = {"Missing",   "Metadata", "Alias",  "Hierarchy",
                                                     "Ambiguous", "Invalid",  "Manual", "Geometry"};
                            r.message = j->slot + "   →   " + r.name(id) + "    /    " +
                                        explain[int(j->evidence)] + "  " +
                                        std::to_string(j->confidence()) + "/100";
                        }
                    },
                    id == selected, valid);
                button({x + w * .81f, pos, w * .19f - 8, row}, "assign." + slot.slot,
                       label("Bind", "绑定"), [this, slot = slot.slot](World &) {
                           auto &r = *rigView;
                           auto edits = r.manual;
                           edits.erase(std::remove_if(edits.begin(), edits.end(),
                                                      [&](auto &j) {
                                                          return j.first == slot ||
                                                                 j.second == r.selected;
                                                      }),
                                       edits.end());
                           edits.emplace_back(slot, r.selected);
                           auto candidate = Avatar::detect(*r.active->skeleton, r.active->hints,
                                                           edits, r.avatar.kind);
                           if (candidate.bone(slot) != r.selected ||
                               candidate.missingRequired > r.avatar.missingRequired) {
                               r.message = label("Invalid hierarchy or duplicate",
                                                 "父子链不兼容或槽位冲突");
                               return;
                           }
                           r.manual = std::move(edits);
                           candidate.reference = std::move(r.avatar.reference);
                           r.avatar = std::move(candidate);
                           r.rebuild = true;
                           r.message = slot + "   →   " + r.name(r.selected);
                       });
            }
            pos += row;
        }
        scrolling("rig.slots", area, pos + sc.offset - y);
        canvas.end_clip();
    }
    canvas.end_clip();
    clip = old;
}
} // namespace shinkou::editor
