#include "EditorFormat.h"
#include "EditorView.h"
#include "shinkou/animation/AnimationAsset.h"
#include "shinkou/animation/AnimationStream.h"
#include "shinkou/animation/FootPlant.h"
#include <chrono>
#include <cmath>
#include <iomanip>
#include <sstream>
namespace shinkou::editor {
using namespace animation;
namespace {
std::string lower(std::string s) {
    for (auto &c : s)
        if (c >= 'A' && c <= 'Z')
            c += 32;
    return s;
}
template <class F> void channels(const BoneTrack &t, int channel, F f) {
    if (channel < 0 || channel == 0)
        f(t.positions, 0);
    if (channel < 0 || channel == 1)
        f(t.rotations, 1);
    if (channel < 0 || channel == 2)
        f(t.scales, 2);
}
} // namespace
const std::string &RigWorkspace::name(BoneIndex i) const {
    static const std::string empty = "Root";
    auto &names = active->skeleton->names;
    return i < names.size() && !names[i].empty() ? names[i] : empty;
}
void RigWorkspace::map() {
    auto previous = std::move(avatar.reference);
    avatar = Avatar::detect(*active->skeleton, active->hints, manual, kind);
    if (avatar.kind == AvatarKind::Humanoid)
        avatar.reference = std::move(previous);
    rebuild = true;
}
void RigWorkspace::select(BoneIndex bone, int ch) {
    if (selected != bone) {
        hasGoal = false;
        depth = 2;
        limitIndex = 0;
        showLimits = false;
    }
    selected = bone;
    channel = ch;
    keyDirty = true;
}
std::string RigWorkspace::title() const {
    auto name = active->clip != active->original && !active->clip->name().empty()
                    ? std::string(active->clip->name())
                    : active->name;
    return actor < 0 ? asset + "   /   " + name : name;
}
void RigWorkspace::pin_source(AvatarTransfer::PoseSampler sampler) {
    // Keep independently captured takes available across changes of base asset.
    constexpr size_t capacity = 8;
    auto old = std::find_if(sources.begin(), sources.end(), [&](const Source &s) {
        return s.clip == active->clip && s.skeleton == active->skeleton;
    });
    if (old != sources.end())
        sources.erase(old);
    else if (sources.size() == capacity)
        sources.erase(sources.begin());
    sources.push_back({active->skeleton, active->clip, avatar, std::move(sampler), title()});
    sourceIndex = sources.size() - 1;
}
void RigWorkspace::forget_source() {
    if (!sources.empty()) {
        sources.erase(sources.begin() + sourceIndex);
        if (sourceIndex && sourceIndex == sources.size())
            --sourceIndex;
    }
}
void RigWorkspace::reset(Take take) {
    active = std::move(take);
    rows.clear();
    children.clear();
    undo.clear();
    layers.clear();
    generation = 0;
    selectedLayer = 0;
    editMask = false;
    ++layerRevision;
    redo.clear();
    closed.clear();
    opened.clear();
    filter.clear();
    message.clear();
    slotFilter.clear();
    manual.clear();
    avatar = {};
    limits.clear();
    limitIndex = 0;
    showLimits = false;
    mappedOnly = true;
    view = 0;
    yaw = pitch = 0;
    orbiting = false;
    magnification = 1;
    zoom = 1;
    start = 0;
    end = 1;
    if (mode != 3 || sources.empty())
        mode = 0;
    kind = AvatarKind::Automatic;
    hasGoal = false;
    if (!active)
        return;
    auto &s = *active->skeleton;
    children.resize(s.bone_count());
    for (size_t i = 0; i < s.bone_count(); ++i)
        if (s.parents[i] != InvalidBone)
            children[s.parents[i]].push_back(BoneIndex(i));
    map();
    auto hips = avatar.bone("hips");
    select(hips != InvalidBone ? hips : 0, 1);
    opened.insert(selected);
    Pose bind;
    bind.reset_to_bind_pose(s);
    update_model_matrices(s, bind);
    projected.resize(s.bone_count());
    visible.resize(s.bone_count(), 1);
    math::Vec3 low = math::TransformPoint(bind.model[selected], {}), high = low;
    for (const auto &m : bind.model) {
        auto p = math::TransformPoint(m, {});
        for (int i = 0; i < 3; ++i) {
            low[i] = std::min(low[i], p[i]);
            high[i] = std::max(high[i], p[i]);
        }
    }
    center = pivot = (low + high) * .5f;
    radius = std::max(.0001f, math::Length(high - low) * .5f);
}
void RigWorkspace::rebuild_rows() {
    if (!rebuild)
        return;
    rebuild = false;
    rows.clear();
    auto &s = *active->skeleton;
    auto query = lower(filter);
    std::vector<std::pair<BoneIndex, int>> stack;
    for (size_t i = s.bone_count(); i-- > 0;)
        if (s.parents[i] == InvalidBone)
            stack.emplace_back(BoneIndex(i), 0);
    while (!stack.empty()) {
        auto [bone, level] = stack.back();
        stack.pop_back();
        auto *mapped = query.empty() ? nullptr : avatar.joint(bone);
        if (query.empty() || lower(name(bone) + (mapped ? " " + mapped->slot : "")).find(query) !=
                                 std::string::npos) {
            rows.push_back({bone, -1, query.empty() ? level : 0});
            if (opened.count(bone))
                for (int c = 0; c < (active->allowScale ? 3 : 2); ++c)
                    rows.push_back({bone, c, level + 1});
        }
        if (query.empty() && closed.count(bone))
            continue;
        for (auto it = children[bone].rbegin(); it != children[bone].rend(); ++it)
            stack.emplace_back(*it, level + 1);
    }
}
void RigWorkspace::select_key_times() {
    if (!keyDirty)
        return;
    keyDirty = false;
    keyTimes.clear();
    channels(active->clip->track(selected), channel, [&](auto &keys, int) {
        for (auto &k : keys)
            keyTimes.push_back(k.time);
    });
}
const Pose &EditorView::rig_pose() const {
    return rigView->actor >= 0 ? rigView->active->pose : e.modelPreviewScene_.animator().pose();
}
void EditorView::rig_switch(int idx) {
    edit = {};
    rigView->actor = idx;
    rigView->reset({});
    toolWindow.dirty = true;
}
void EditorView::rig_seek(float time) {
    auto &r = *rigView;
    auto &t = *r.active;
    time = std::clamp(time, 0.f, t.clip->duration());
    previewRange = false;
    if (r.actor >= 0) {
        auto &p = *e.scenePreview_;
        p.play(false);
        p.seek(time - t.offset);
    } else {
        e.modelPreviewScene_.pause_animation();
        e.modelPreviewScene_.seek_animation(time);
    }
    t.time = time;
    toolWindow.dirty = true;
}
void RigWorkspace::remember() {

    // Bound the history on dense baked takes as well as tiny authoring clips.
    auto cost = [](const AnimationClip &clip) {
        size_t bytes = clip.track_count() * sizeof(BoneTrack);
        for (size_t i = 0; i < clip.track_count(); ++i) {
            const auto &t = clip.track(i);
            bytes += (t.positions.size() + t.scales.size()) * sizeof(Vec3Key) +
                     t.rotations.size() * sizeof(QuatKey);
            bytes += (t.positionTangents.size() + t.scaleTangents.size()) *
                         sizeof(Tangents<math::Vec3>) +
                     t.rotationTangents.size() * sizeof(Tangents<math::Quat>);
        }
        for (auto &c : clip.curves)
            bytes += c.keys.size() * sizeof(FloatKey);
        return bytes + clip.events.size() * sizeof(AnimationEvent);
    };
    std::unordered_set<const AnimationClip *> seen;
    auto size = [&](const History &h) {
        size_t n = seen.insert(h.clip.get()).second ? cost(*h.clip) : 0;
        for (auto &layer : h.layers) {
            n += layer.mask.weights.size() * sizeof(float) +
                 layer.envelope.size() * sizeof(FloatKey);
            if (layer.clip && seen.insert(layer.clip.get()).second)
                n += cost(*layer.clip);
        }
        return n;
    };
    auto old = snapshot();
    size_t bytes = size(old), keep = 0;
    for (auto it = undo.rbegin(); it != undo.rend() && keep < 11; ++it) {
        bytes += size(*it);
        if (bytes > (96u << 20))
            break;
        ++keep;
    }
    undo.erase(undo.begin(), undo.end() - keep);
    undo.push_back(std::move(old));
    redo.clear();
}
bool EditorView::rig_apply(RigWorkspace::Clip clip, bool remember,
                           std::optional<unsigned> generation) {
    auto &r = *rigView;
    if (!r.active || !clip || !clip->valid_for(*r.active->skeleton))
        return false;
    auto &t = *r.active;
    if (r.actor < 0 &&
        !e.modelPreviewScene_.preview_take(clip, t.time, generation.value_or(r.generation)))
        return false;
    if (remember)
        r.remember();
    if (!r.layers.empty())
        rig_set_layers({}, 0, false);
    r.generation = generation.value_or(r.generation);
    t.clip = std::move(clip);
    r.keyDirty = true;
    rig_seek(t.time);
    r.message =
        label("Preview changed · Save copy to keep edits", "预览已修改 · 保存副本可保留修改");
    return true;
}
void EditorView::rig_history(bool redo) {
    auto &r = *rigView;
    auto &stack = redo ? r.redo : r.undo;
    if (stack.empty())
        return;
    auto old = r.snapshot();
    const auto &target = stack.back();
    if (target.clip != old.clip && !rig_apply(target.clip, false, target.generation))
        return;
    if (r.actor < 0 && !rig_set_layers(target.layers, target.selected, false))
        return;
    stack.pop_back();
    (redo ? r.undo : r.redo).push_back(std::move(old));
    r.message = redo ? tr("Redo") : tr("Undo");
}
void EditorView::rig_edit(KeyAction action, float dest, const math::Transform *overrideValue) {
    auto &r = *rigView;
    auto &t = *r.active;
    if (!r.layers.empty()) {
        r.message = label("Bake or remove the layers before editing keys",
                          "请先烘焙或移除混合层，再编辑关键帧");
        return;
    }
    auto clip = std::make_shared<AnimationClip>(*t.clip);
    auto v = overrideValue ? *overrideValue : rig_pose().local[r.selected];
    r.select_key_times();
    float time = t.time;
    auto it = std::lower_bound(r.keyTimes.begin(), r.keyTimes.end(), time - 1e-5f);
    if (it != r.keyTimes.end() && std::abs(*it - time) < 1e-5f)
        time = *it;
    if (!edit_key(clip->track(r.selected), r.channel, action, time, dest, v, t.clip->duration()) ||
        !rig_apply(clip)) {
        r.message =
            label("Select a key and an unoccupied time", "请选中关键帧并确认目标时间未被占用");
        return;
    }
    if (action == KeyAction::Move)
        rig_seek(dest);
}
void EditorView::rig_file(bool save) {
    auto &r = *rigView;
    auto &t = *r.active;
    const auto path = r.output_path();
    const auto relative = std::filesystem::u8path(path + ".sanm");
    const auto profile = std::filesystem::u8path(path + ".avatar");
    std::string error;
    if (r.saving.valid())
        return;
    if (save) {
        AvatarProfile settings{r.kind, t.hints, r.manual, {}, r.avatar.reference};
        for (auto &[bone, limit] : r.limits)
            settings.limits.push_back(limit);
        std::sort(settings.limits.begin(), settings.limits.end(),
                  [](auto &a, auto &b) { return a.bone < b.bone; });
        auto sampler =
            r.actor >= 0 ? e.scenePreview_->capture_motion(r.actor) : AvatarTransfer::PoseSampler{};
        if (t.nativeCurves && !sampler) {
            r.message = label("Unable to capture motion", "无法捕获求解姿态");
            return;
        }
        auto solved = std::filesystem::u8path(path + ".solved.sanm");
        auto mix = std::filesystem::u8path(path + ".smix");
        if (!r.layers.empty())
            e.expect_editor_file_change(mix.generic_u8string());
        e.expect_editor_file_change(relative.generic_u8string());
        if (sampler)
            e.expect_editor_file_change(solved.generic_u8string());
        r.message = label("Saving motion…", "正在保存动作…");
        r.saving = std::async(
            std::launch::async,
            [relative, solved, mix, layers = r.layers, files = e.fileSystem_,
             source = AnimationSource{t.skeleton, t.clip, std::move(settings), std::move(sampler)},
             failure = label("Invalid animation or export budget exceeded",
                             "动画无效或超出导出预算")]() mutable {
                RigWorkspace::SaveResult result;
                auto saveTake = [&](const auto &path, const AnimationClip &take) {
                    std::ostringstream bytes(std::ios::binary);
                    if (!write_animation(bytes, *source.skeleton, take, source.profile) ||
                        bytes.tellp() > (256u << 20) ||
                        !files.ensure_directory(path.parent_path(), &result.error) ||
                        !files.write_text_atomic(path, bytes.str(), &result.error)) {
                        if (result.error.empty())
                            result.error = failure;
                        return false;
                    }
                    result.saved = path.generic_u8string();
                    return true;
                };
                std::ostringstream project(std::ios::binary);
                if (!layers.empty() && !write_layers(project, *source.skeleton, layers)) {
                    result.error = failure;
                    return result;
                }
                if (!saveTake(relative, *source.clip))
                    return result;
                if (!layers.empty()) {
                    if (!files.write_text_atomic(mix, project.str(), &result.error)) {
                        result.error =
                            result.saved + " · " + (result.error.empty() ? failure : result.error);
                        return result;
                    }
                    result.saved += " + " + mix.filename().u8string();
                }
                if (source.sample) {
                    AnimationAsset evaluated;
                    if (!source.import(evaluated) || !saveTake(solved, evaluated.clip))
                        result.error = result.saved + "  ·  " +
                                       (result.error.empty() ? failure : result.error);
                }
                return result;
            });
        return;
    } else {
        std::string bytes;
        bool truncated = false;
        if (e.fileSystem_.read_text_limited(relative, 256u << 20, bytes, &truncated, &error) &&
            !truncated) {
            std::istringstream input(bytes, std::ios::binary);
            AnimationStream reader;
            auto next = std::make_shared<AnimationClip>();
            if (reader.open(input, *t.skeleton) && reader.read_take(input, *next) &&
                rig_apply(next)) {
                std::string data;
                if (auto settings = reader.profile()) {
                    r.kind = settings->kind;
                    r.manual = settings->overrides;
                    r.avatar.reference = settings->reference;
                    t.hints = settings->declarations;
                    r.limits.clear();
                    for (auto &l : settings->limits)
                        r.limits.emplace(l.bone, l);
                    r.map();
                } else if (e.fileSystem_.read_text_limited(profile, 1 << 20, data, &truncated) &&
                           !truncated) {
                    std::istringstream slots(data);
                    int kind;
                    if (slots >> kind && kind >= 0 && kind <= 2) {
                        r.kind = AvatarKind(kind);
                        r.manual.clear();
                        std::string name;
                        unsigned id;
                        r.limits.clear();
                        while ((slots >> std::ws).peek() == '"' &&
                               slots >> std::quoted(name) >> id && id < t.skeleton->bone_count() &&
                               r.manual.size() < t.skeleton->bone_count())
                            r.manual.emplace_back(name, BoneIndex(id));
                        if (slots >> name && name == "#limits") {
                            while (slots >> id && id < t.skeleton->bone_count()) {
                                JointLimit l{BoneIndex(id)};
                                bool valid = true;
                                for (int k = 0; k < 3; ++k) {
                                    if (!(slots >> l.minimum[k] >> l.maximum[k]) ||
                                        !(l.minimum[k] >= -math::Pi && l.maximum[k] <= math::Pi &&
                                          l.minimum[k] <= l.maximum[k]))
                                        valid = false;
                                }
                                if (valid)
                                    r.limits.emplace(l.bone, l);
                            }
                        }
                        r.map();
                    }
                }
                r.message = label("Loaded ", "已读取 ") + path + ".sanm";
                return;
            }
        }
    }
    r.message = error.empty()
                    ? label("Clip incompatible or over budget", "骨架不兼容或片段超过预算")
                    : error;
}
void EditorView::rig_transfer(bool addLayer) {
    rigView->job = addLayer ? RigWorkspace::Job::AddLayer : RigWorkspace::Job::Transfer;
    auto &r = *rigView;
    r.jobRevision = r.layerRevision;
    r.destination = r.active;
    r.startClip = r.active->clip;
    r.avatar.limits.clear();
    for (auto &[bone, limit] : r.limits)
        r.avatar.limits.push_back(limit);
    r.message = label("Retargeting…", "正在重定向…");
    r.work = std::async(std::launch::async,
                        [src = r.source().skeleton, dst = r.active->skeleton,
                         from = r.source().avatar, to = r.avatar, clip = r.source().clip,
                         fix = r.poseCorrection, feet = r.plantFeet, sampler = r.source().sampler] {
                            AvatarTransfer transfer;
                            auto result = std::make_shared<AnimationClip>();
                            if (!transfer.bind(*src, from, *dst, to, fix))
                                return RigWorkspace::Result{};
                            FootPlantSolver solver;
                            FootPlantState state;
                            AvatarTransfer::PoseFilter filter;
                            bool unavailable = false;
                            if (feet && from.kind == AvatarKind::Humanoid) {
                                unavailable = !solver.bind(*src, from, *dst, to);
                                if (!unavailable)
                                    filter = [&](const Pose &in, Pose &out, float time) {
                                        return solver.apply(in, out, time, state);
                                    };
                            }
                            if (!transfer.bake(*clip, *result, 60, filter, sampler))
                                return RigWorkspace::Result{};
                            return RigWorkspace::Result{result, transfer.matched(),
                                                        transfer.translation_scale(), unavailable};
                        });
}
void EditorView::rig_pointer() {
    auto &r = *rigView;
    float u = std::clamp((mouse.x - timeline.x) / timeline.width, 0.f, 1.f);
    float time = r.start + u * (r.end - r.start);
    if (mouse.y >= r.trackY) {
        const auto index = size_t((mouse.y - r.trackY + r.trackOffset) / r.spacing);
        if (index < r.rows.size()) {
            auto line = r.rows[index];
            float distance = (r.end - r.start) * 6 / timeline.width;
            float snap = time;
            int channel = line.channel >= 0 ? line.channel : r.channel;
            channels(r.active->clip->track(line.bone), line.channel, [&](const auto &keys, int c) {
                auto it = std::lower_bound(keys.begin(), keys.end(), time - distance,
                                           [](auto &k, float t) { return k.time < t; });
                for (; it != keys.end() && it->time <= time + distance; ++it)
                    if (std::abs(time - it->time) <= distance) {
                        distance = std::abs(time - it->time);
                        channel = c;
                        snap = it->time;
                    }
            });
            r.select(line.bone, channel);
            time = snap;
        }
    }
    rig_seek(time);
}
void EditorView::rig_tracks(Box b) {
    auto &r = *rigView;
    auto &t = *r.active;
    const float duration = std::max(.001f, t.clip->duration());
    const float x = std::clamp(b.width * .275f, 216.f, 340.f), span = b.width - x - 18,
                top = b.y + row + 10, first = top + row;
    const auto w = b.width;
    field(
        {10, b.y + 5, x - 82, row}, "rig.search", r.filter,
        [this](std::string s) {
            rigView->filter = std::move(s);
            rigView->rebuild = true;
            scroll["rig.rows"].offset = 0;
            return true;
        },
        true, label("Filter joints", "搜索关节或人体槽位"));
    button(
        {x - 68, b.y + 5, 64, row}, "rig.expand",
        r.opened.size() == r.children.size() ? label("Collapse", "收起") : label("Expand", "展开"),
        [this](World &) {
            auto &r = *rigView;
            r.closed.clear();
            if (r.opened.size() == r.children.size())
                r.opened.clear();
            else
                for (size_t i = 0; i < r.children.size(); ++i)
                    r.opened.insert(BoneIndex(i));
            r.rebuild = true;
        },
        r.opened.size() == r.children.size());
    const auto unit = (w - x - 14) / 9;
    auto action = [&](int i, std::string id, std::string title, Click handler,
                      bool enabled = true) {
        button({x + unit * i, b.y + 5, unit - 2, row}, id, title, handler, false, enabled);
    };
    action(0, "key.prev", label("Prev key", "上一键"), [this](World &) {
        auto &r = *rigView;
        r.select_key_times();
        auto it = std::lower_bound(r.keyTimes.begin(), r.keyTimes.end(), r.active->time - 1e-5f);
        rig_seek(it == r.keyTimes.begin() ? 0 : *std::prev(it));
    });
    action(1, "key.next", label("Next key", "下一键"), [this](World &) {
        auto &r = *rigView;
        r.select_key_times();
        auto it = std::upper_bound(r.keyTimes.begin(), r.keyTimes.end(), r.active->time + 1e-5f);
        rig_seek(it == r.keyTimes.end() ? r.active->clip->duration() : *it);
    });
    action(2, "key.add", label("+ Key", "添加键"),
           [this](World &) { rig_edit(KeyAction::Insert); });
    action(3, "key.delete", label("Delete", "删除键"),
           [this](World &) { rig_edit(KeyAction::Erase); });
    if (r.actor < 0) {
        const auto u = t.time / duration;
        action(
            4, "animation.in", label("In", "设入点"), [this, u](World &) { rangeStart = u; },
            u < rangeEnd);
        action(
            5, "animation.out", label("Out", "设出点"), [this, u](World &) { rangeEnd = u; },
            u > rangeStart);
    } else {
        action(
            4, "actor.prev", label("Previous", "上一人"),
            [this](World &) { rig_switch(rigView->actor - 1); }, r.actor > 0);
        action(
            5, "actor.next", label("Next", "下一人"),
            [this](World &) { rig_switch(rigView->actor + 1); },
            size_t(r.actor + 2) < e.scenePreview_->playback().tracks.size());
    }
    action(6, "animation.reset", tr("Reset"), [this](World &) {
        rangeStart = 0;
        rangeEnd = 1;
        rigView->zoom = 1;
    });
    action(7, "rig.minus", "−", [this](World &) { rigView->zoom *= .5f; }, r.zoom > 1);
    action(8, "rig.plus", "+", [this](World &) { rigView->zoom *= 2; }, r.zoom < 1024);
    r.rebuild_rows();
    r.spacing = row;
    Box list{0, first, w, std::max(0.f, b.bottom() - first)};
    r.trackOffset = scrolling("rig.rows", list, r.rows.size() * row);
    r.trackY = first;
    timeline = {x, top, span, b.bottom() - top};
    control(timeline, "animation.timeline", {});
    canvas.rect({0, top, w, row}, c.raised);
    text({10, top, x - 12, row},
         label("Joints", "关节轨道") + "   " + std::to_string(r.rows.size()) + "    ×" +
             detail::number(r.zoom),
         c.dim);
    float sec = duration / r.zoom;
    if (pressed != "animation.timeline" || r.end <= r.start) {
        r.start = std::clamp(t.time - sec * .5f, 0.f, duration - sec);
        r.end = r.start + sec;
    }
    auto pos = [&](float time) { return x + (time - r.start) * span / (r.end - r.start); };
    for (int k = 0; k <= 8; ++k) {
        float at = x + span * k / 8;
        canvas.rect({at, top + row - 4, 1 / scale, b.bottom() - top - row + 4}, c.line);
        text({at - 27, top, 54, row}, detail::number(r.start + (r.end - r.start) * k / 8), c.dim,
             ui::TextAlign::Center, 11);
    }
    if (r.actor < 0) {
        auto lo = std::clamp(pos(rangeStart * duration), x, x + span),
             hi = std::clamp(pos(rangeEnd * duration), x, x + span);
        canvas.rect({lo, first - 3, hi - lo, 3}, c.accent);
    }
    auto old = clip;
    clip = list;
    canvas.begin_clip(list);
    auto visible = ui::visible_range(r.rows.size(), row, r.trackOffset, list.height, 1);
    const ui::ThemeColor colors[] = {c.success, c.accent, c.warning};
    for (size_t k = visible.first; k < visible.last && k < r.rows.size(); ++k) {
        auto line = r.rows[k];
        auto bone = line.bone;
        int ch = line.channel;
        const float y = first + row * k - r.trackOffset, cy = y + row * .5f;
        bool selected = r.selected == bone && (ch < 0 || r.channel == ch);
        if (selected)
            canvas.rect({0, y, w - 9, row}, c.selected);
        canvas.rect({0, y + row - 1 / scale, w - 9, 1 / scale}, c.line);
        float a = 8 + std::min(8, line.depth) * 10;
        auto id = std::to_string(bone);
        if (ch < 0) {
            if (!r.children[bone].empty())
                button({a, y, 19, row}, "branch." + id, r.closed.count(bone) ? ">" : "v",
                       [this, bone](World &) {
                           auto &r = *rigView;
                           if (!r.closed.erase(bone))
                               r.closed.insert(bone);
                           r.rebuild = true;
                       });
            a += 20;
            button({a, y, 20, row}, "channels." + id, r.opened.count(bone) ? "−" : "+",
                   [this, bone](World &) {
                       auto &r = *rigView;
                       if (!r.opened.erase(bone))
                           r.opened.insert(bone);
                       r.rebuild = true;
                       r.select(bone, 1);
                   });
            a += 25;
        } else {
            a += 36;
            canvas.rect({a, cy - 4, 6, 8}, colors[ch], 2);
            a += 13;
        }
        auto name = ch < 0    ? r.name(bone)
                    : ch == 0 ? label("Translation", "位置")
                    : ch == 1 ? label("Rotation", "旋转")
                              : label("Scale", "缩放");
        text({a, y, x - a - 45, row}, name, ch < 0 ? c.fg : colors[ch], ui::TextAlign::Start, 12);
        control({a, y, x - a, row}, "joint." + id + "." + std::to_string(ch),
                [this, bone, ch](World &) { rigView->select(bone, ch < 0 ? 1 : ch); });
        size_t count = 0;
        channels(t.clip->track(bone), ch, [&](auto &keys, int cidx) {
            count += keys.size();
            auto it = std::lower_bound(keys.begin(), keys.end(), r.start,
                                       [](auto &key, float time) { return key.time < time; });
            if (it == keys.end())
                return;
            float previous = -10;
            while (it != keys.end() && it->time <= r.end) {
                float px = pos(it->time);
                if (px - previous >= 3) {
                    auto color = ch < 0 ? c.dim : colors[cidx];
                    if (std::abs(it->time - t.time) < 1e-5f)
                        color = c.fg;
                    canvas.rect({px - 2, cy - 3, 4, 6}, color, 1);
                    previous = px;
                }
                ++it;
                if (it != keys.end() && pos(it->time) - previous < 3) {
                    auto skip = r.start + (previous + 3 - x) * (r.end - r.start) / span;
                    it = std::lower_bound(it, keys.end(), skip,
                                          [](auto &key, float time) { return key.time < time; });
                }
            }
        });
        text({x - 46, y, 40, row}, count ? std::to_string(count) : "–", c.dim, ui::TextAlign::End,
             11);
    }
    canvas.end_clip();
    clip = old;
    auto at = std::clamp(pos(t.time), x, x + span);
    canvas.rect({at, top, 1.5f, b.bottom() - top}, c.fg);
    canvas.rect({at - 4, top, 9, 5}, c.fg);
}
} // namespace shinkou::editor
