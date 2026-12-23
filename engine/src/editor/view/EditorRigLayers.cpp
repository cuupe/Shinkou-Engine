#include "EditorFormat.h"
#include "EditorView.h"
#include <cmath>
#include <cstdlib>
#include <sstream>

namespace shinkou::editor {
using namespace animation;

bool EditorView::rig_set_layers(std::vector<MotionLayer> next, std::size_t selected,
                                bool remember) {
    auto &r = *rigView;
    if (!r.active || r.actor >= 0 ||
        r.active->skeleton.get() != e.modelPreviewScene_.animator().skeleton())
        return false;
    auto plan = AnimationLayers::compile(*r.active->skeleton, next);
    if ((!next.empty() && !plan) || !e.modelPreviewScene_.preview_layers(plan)) {
        r.message = label("Layer stack incompatible with this rig", "混合层与当前骨架不兼容");
        return false;
    }
    if (remember)
        r.remember();
    r.layers = std::move(next);
    r.selectedLayer = r.layers.empty() ? 0 : std::min(selected, r.layers.size() - 1);
    ++r.layerRevision;
    e.assetPreviewState_.modelPreviewScene = e.modelPreviewScene_.state();
    e.uiModel_.set_asset_preview(e.assetPreviewState_);
    animationImage.reset();
    toolWindow.dirty = true;
    if (remember)
        r.message = label("Preview · Save layers with Ctrl+S or bake to edit keys",
                          "混合预览 · Ctrl+S 保存分层，烘焙可编辑结果");
    return true;
}
void EditorView::rig_add_layer(RigWorkspace::Clip clip) {
    auto &r = *rigView;
    if (!clip || r.layers.size() >= AnimationLayers::MaxLayers)
        return;
    auto layers = r.layers;
    MotionLayer next;
    next.clip = std::move(clip);
    next.weight = .5f;
    layers.push_back(std::move(next));
    if (rig_set_layers(std::move(layers), r.layers.size())) {
        r.mode = 3;
        r.editMask = false;
        scroll["rig.mix"].offset = 0;
    }
}
void EditorView::rig_mix_bake() {
    auto &r = *rigView;
    if (r.work.valid() || r.layers.empty())
        return;
    r.job = RigWorkspace::Job::Bake;
    r.jobRevision = r.layerRevision;
    r.destination = r.active;
    r.startClip = r.active->clip;
    r.message = label("Baking layers…", "正在烘焙混合层…");
    r.work = std::async(
        std::launch::async, [src = r.startClip, rig = r.active->skeleton, layers = r.layers] {
            auto out = std::make_shared<AnimationClip>();
            RigWorkspace::Result result;
            if (bake_layers(*rig, *src, AnimationLayers::compile(*rig, layers), *out))
                result.clip = std::move(out);
            return result;
        });
}
void EditorView::rig_mix_file(bool save, bool mask) {
    auto &r = *rigView;
    auto &s = *r.active->skeleton;
    if ((mask && r.layers.empty()) || r.saving.valid())
        return;
    auto path = std::filesystem::u8path(r.output_path() + (mask ? ".smask" : ".smix"));
    std::string data, error;
    bool cut = false, ok = false;
    if (!mask) {
        if (save || r.work.valid())
            return;
        r.job = RigWorkspace::Job::LoadLayers;
        r.jobRevision = r.layerRevision;
        r.destination = r.active;
        r.startClip = r.active->clip;
        r.message = label("Loading layers…", "正在读取混合层…");
        r.work =
            std::async(std::launch::async, [files = e.fileSystem_, path, rig = r.active->skeleton] {
                RigWorkspace::Result result;
                std::string bytes;
                bool truncated = false;
                if (files.read_text_limited(path, (32u << 20) + 16, bytes, &truncated, nullptr) &&
                    !truncated) {
                    std::istringstream stream(bytes, std::ios::binary);
                    read_layers(stream, *rig, result.layers);
                }
                return result;
            });
        return;
    }
    if (save) {
        std::ostringstream stream(std::ios::binary);
        if (write_mask(stream, s, r.layers[r.selectedLayer].mask) &&
            e.fileSystem_.ensure_directory(path.parent_path(), &error)) {
            e.expect_editor_file_change(path.generic_u8string());
            ok = e.fileSystem_.write_text_atomic(path, stream.str(), &error);
            if (ok) {
                ++e.fileScanGeneration_;
                e.assetsDirty_ = true;
            }
        }
    } else if (!save &&
               e.fileSystem_.read_text_limited(path, (32u << 20) + 16, data, &cut, &error) &&
               !cut) {
        std::istringstream input(data, std::ios::binary);
        auto next = r.layers;
        ok = read_mask(input, s, next[r.selectedLayer].mask) &&
             rig_set_layers(std::move(next), r.selectedLayer);
    }
    if (ok)
        r.message =
            (save ? tr("Saved") : label("Loaded", "已载入")) + "  " + path.generic_u8string();
    else
        r.message = error.empty() ? label("Missing or incompatible layer file",
                                          "分层或蒙版文件不存在或不兼容")
                                  : error;
}
void EditorView::rig_weight(bool first) {
    if (!rigView)
        return;
    auto &r = *rigView;
    if (r.actor >= 0 || !r.active || r.selectedLayer >= r.layers.size() || r.barWidth <= 0)
        return;
    float weight = std::clamp((mouse.x - r.barLeft) / r.barWidth, 0.f, 1.f);
    if (!e.modelPreviewScene_.preview_weight(r.selectedLayer, weight))
        return;
    if (first)
        r.remember();
    r.layers[r.selectedLayer].weight = weight;
    ++r.layerRevision;
    e.assetPreviewState_.modelPreviewScene = e.modelPreviewScene_.state();
    e.uiModel_.set_asset_preview(e.assetPreviewState_);
    toolWindow.dirty = true;
}
void EditorView::rig_mix_panel(Box b) {
    auto &r = *rigView;
    auto &t = *r.active;
    const float step = row + 4;
    float x = b.x, y = b.y, w = b.width;
    auto pin = [this](World &) { rig_pin(); };
    if (r.actor >= 0) {
        button({x, y, w, row}, "mix.pin", label("Capture solved motion", "将求解动作设为源"), pin,
               true);
        text({x, y + step, w, row},
             label("Select a model or native take to layer it", "选择模型或原生动作作为混合目标"),
             c.dim, ui::TextAlign::Start, 12);
        return;
    }
    button({x, y, w * .29f - 3, row}, "mix.pin", label("Set source", "设为源"), pin, false,
           r.layers.empty());
    button(
        {x + w * .29f, y, w * .26f - 3, row}, "mix.add", label("+ Layer", "+ 添加层"),
        [this](World &) {
            auto &r = *rigView;
            if (!r.source().clip || r.work.valid())
                return;
            if (!r.source().sampler && (r.source().skeleton == r.active->skeleton ||
                                        matching_rig(*r.source().skeleton, *r.active->skeleton)))
                rig_add_layer(r.source().clip);
            else if (r.avatar.ready() && r.source().avatar.ready() &&
                     r.avatar.kind == r.source().avatar.kind)
                rig_transfer(true);
            else
                r.message =
                    label("Complete the Avatar mapping first", "不同骨架需先完成 Avatar 映射");
        },
        true, r.source().clip && !r.work.valid() && r.layers.size() < AnimationLayers::MaxLayers);
    button(
        {x + w * .55f, y, w * .25f - 3, row}, "mix.restore", label("Load layers", "读取分层"),
        [this](World &) { rig_mix_file(false, false); }, false,
        !r.saving.valid() && !r.work.valid());
    button(
        {x + w * .8f, y, w * .2f, row}, "mix.bake", label("Bake", "烘焙"),
        [this](World &) { rig_mix_bake(); }, false, !r.layers.empty() && !r.work.valid());
    y += step;
    if (!r.sources.empty()) {
        for (int dir : {-1, 1})
            button(
                {dir < 0 ? x : x + w - 58, y, 26, row},
                dir < 0 ? "mix.source.prev" : "mix.source.next", dir < 0 ? "<" : ">",
                [this, dir](World &) {
                    auto &r = *rigView;
                    auto i = int(r.sourceIndex) + dir;
                    if (i >= 0 && size_t(i) < r.sources.size())
                        r.sourceIndex = size_t(i);
                },
                false, dir < 0 ? r.sourceIndex > 0 : r.sourceIndex + 1 < r.sources.size());
        text({x + 30, y, w - 92, row},
             label("Source ", "源 ") + std::to_string(r.sourceIndex + 1) + "/" +
                 std::to_string(r.sources.size()) + "  " + r.source().name,
             c.dim, ui::TextAlign::Start, 12);
        button({x + w - 28, y, 28, row}, "mix.source.forget", "×",
               [this](World &) { rigView->forget_source(); });
    } else
        text({x, y, w, row},
             label("Set a source, then select a base clip", "先设为源，再切换到要混合的基础动作"),
             c.dim, ui::TextAlign::Start, 12);
    y += step;
    if (r.layers.empty()) {
        text({x, y, w, row}, label("Base  ", "基础层  ") + r.title(), c.fg);
        text({x, y + step, w, row},
             label("Add a layer to adjust its mask and weight",
                   "添加混合层后，可调整骨骼蒙版和权重"),
             c.dim, ui::TextAlign::Start, 12);
        return;
    }
    const size_t index = r.selectedLayer;
    auto &l = r.layers[index];
    auto change = [this, index](auto action) {
        auto &r = *rigView;
        if (index >= r.layers.size() || index != r.selectedLayer)
            return false;
        auto next = r.layers;
        action(next[index]);
        return rig_set_layers(std::move(next), index);
    };
    auto name = !l.clip                  ? label("Blend space", "混合空间")
                : l.clip->name().empty() ? label("Motion", "动作")
                                         : std::string(l.clip->name());
    for (int dir : {-1, 1})
        button(
            {dir < 0 ? x : x + w * .57f - 28, y, 28, row}, dir < 0 ? "mix.prev" : "mix.next",
            dir < 0 ? "<" : ">",
            [this, dir](World &) {
                auto &r = *rigView;
                auto next = int(r.selectedLayer) + dir;
                if (next >= 0 && size_t(next) < r.layers.size())
                    r.selectedLayer = size_t(next);
                scroll["rig.mix"].offset = 0;
            },
            false, dir < 0 ? index > 0 : index + 1 < r.layers.size());
    text({x + 31, y, w * .57f - 62, row},
         std::to_string(index + 1) + "/" + std::to_string(r.layers.size()) + "  " + name, c.fg,
         ui::TextAlign::Start, 12);
    for (int i = 0; i < 2; ++i)
        button(
            {x + w * (.58f + .21f * i), y, w * .21f - 2, row}, i ? "mix.mask" : "mix.settings",
            i ? label("Mask", "蒙版") : label("Layer", "图层"),
            [this, i](World &) {
                rigView->editMask = i;
                scroll["rig.mix"].offset = 0;
                if (i)
                    rigView->view = 1;
            },
            r.editMask == bool(i));
    y += step;
    Box area{x, y, w, std::max(0.f, b.bottom() - y)};
    auto old = clip;
    clip = area;
    canvas.begin_clip(area);
    w -= 12;
    auto offset = scroll["rig.mix"].offset;
    y -= offset;
    auto cell = [&](int i, int count) { return Box{x + i * w / count, y, w / count - 3, row}; };
    auto numeric = [&](Box box, std::string id, float value, float low, float high, auto set) {
        field(box, "mix." + id, detail::number(value), [low, high, set](std::string value) {
            char *end = nullptr;
            float n = std::strtof(value.c_str(), &end);
            if (value.empty() || end != value.c_str() + value.size() || !(n >= low && n <= high))
                return false;
            return set(n);
        });
    };
    if (r.editMask) {
        auto id = r.selected;
        text({x, y, w * .52f, row}, r.name(id), c.fg, ui::TextAlign::Start, 12);
        button(
            {x + w * .52f, y, w * .25f - 3, row}, "mix.branch",
            r.branch ? label("Branch", "子树") : label("Joint", "单骨"),
            [this](World &) { rigView->branch = !rigView->branch; }, r.branch);
        auto paint = [this, change, id](float value) {
            return change([this, id, value](MotionLayer &layer) {
                layer.mask.paint(*rigView->active->skeleton, id, value, rigView->branch);
            });
        };
        numeric({x + w * .77f, y, w * .23f, row}, "bone", l.mask.at(id), 0, 1, paint);
        y += step;
        for (int i = 0; i < 5; ++i)
            button(
                cell(i, 5), "mix.paint" + std::to_string(i), std::to_string(25 * i) + "%",
                [paint, i](World &) { paint(i * .25f); },
                std::abs(l.mask.at(id) - i * .25f) < .001f);
        y += step;
        auto preset = [this, change](BodyRegion region) {
            AvatarMask mask;
            if (mask.select(*rigView->active->skeleton, rigView->avatar, region))
                change([&](MotionLayer &layer) { layer.mask = std::move(mask); });
            else
                rigView->message = label("Required joint is unmapped", "该分区缺少必要的映射关节");
        };
        button(cell(0, 3), "mix.full", label("All", "全身"),
               [preset](World &) { preset(BodyRegion::Full); });
        button(cell(1, 3), "mix.none", label("Clear", "清空"), [this, change](World &) {
            change([this](MotionLayer &l) {
                l.mask.weights.assign(rigView->active->skeleton->bone_count(), 0);
            });
        });
        button(cell(2, 3), "mix.invert", label("Invert", "反选"), [this, change](World &) {
            change([this](MotionLayer &l) {
                if (l.mask.weights.empty())
                    l.mask.weights.assign(rigView->active->skeleton->bone_count(), 0);
                else
                    for (auto &v : l.mask.weights)
                        v = 1 - v;
            });
        });
        y += step;
        if (r.avatar.kind == AvatarKind::Humanoid) {
            const std::string names[] = {label("Upper", "上身"),     label("Lower", "下身"),
                                         label("Head", "头颈"),      label("Left arm", "左臂"),
                                         label("Right arm", "右臂"), label("Left leg", "左腿"),
                                         label("Right leg", "右腿"), label("Left hand", "左手"),
                                         label("Right hand", "右手")};
            for (int i = 0; i < 9; ++i) {
                button(cell(i % 3, 3), "mix.region" + std::to_string(i), names[i],
                       [preset, i](World &) { preset(BodyRegion(i + 1)); });
                if (i % 3 == 2)
                    y += step;
            }
        }
        button(cell(0, 2), "mix.saveMask", label("Save mask", "保存蒙版"),
               [this](World &) { rig_mix_file(true, true); });
        button(cell(1, 2), "mix.loadMask", label("Load mask", "读取蒙版"),
               [this](World &) { rig_mix_file(false, true); });
        y += step;
        text({x, y, w, row},
             label("Gray 0   ·   Blue partial   ·   Green 1",
                   "灰色 0   ·   蓝色部分影响   ·   绿色 1"),
             c.dim, ui::TextAlign::Start, 12);
        y += step;
    } else {
        text({x, y, 63, row}, label("Weight", "层权重"), c.dim, ui::TextAlign::Start, 12);
        auto left = x + 65, span = w - 135;
        r.barLeft = left;
        r.barWidth = span;
        canvas.rect({left, y + row * .5f - 2, span, 4}, c.line, 2);
        canvas.rect({left, y + row * .5f - 2, span * l.weight, 4}, c.accent, 2);
        canvas.rect({left + span * l.weight - 4, y + row * .5f - 6, 8, 12}, c.fg, 3);
        control({left - 4, y, span + 8, row}, "mix.weightbar", {});
        numeric({x + w - 60, y, 60, row}, "weight", l.weight, 0, 1,
                [change](float n) { return change([n](auto &l) { l.weight = n; }); });
        y += step;
        button(
            cell(0, 3), "mix.enabled",
            l.enabled ? label("Enabled", "已启用") : label("Muted", "已静音"),
            [change](World &) { change([](auto &l) { l.enabled = !l.enabled; }); }, l.enabled);
        button(
            cell(1, 3), "mix.override", label("Override", "覆盖"),
            [change](World &) { change([](auto &l) { l.mode = LayerMode::Override; }); },
            l.mode == LayerMode::Override);
        button(
            cell(2, 3), "mix.additive", label("Additive", "叠加"),
            [change](World &) { change([](auto &l) { l.mode = LayerMode::Additive; }); },
            l.mode == LayerMode::Additive);
        y += step;
        if (l.mode == LayerMode::Additive) {
            button(
                cell(0, 2), "mix.bind", label("Bind reference", "绑定姿态参考"),
                [change](World &) { change([](auto &l) { l.firstFrame = false; }); },
                !l.firstFrame);
            button(
                cell(1, 2), "mix.first", label("First frame", "首帧参考"),
                [change](World &) { change([](auto &l) { l.firstFrame = true; }); }, l.firstFrame);
            y += step;
        }
        for (int k = 0; k < 3; ++k)
            button(
                cell(k, 3), "mix.channel" + std::to_string(k),
                k == 0   ? label("Position", "位置")
                : k == 1 ? label("Rotation", "旋转")
                         : label("Scale", "缩放"),
                [change, k](World &) {
                    change([k](auto &l) {
                        auto &c = l.channels;
                        auto &flag = k == 0 ? c.translation : k == 1 ? c.rotation : c.scale;
                        flag = !flag;
                    });
                },
                k == 0   ? l.channels.translation
                : k == 1 ? l.channels.rotation
                         : l.channels.scale);
        y += step;
        button(
            cell(0, 2), "mix.sync",
            l.syncPhase ? label("Match phase", "同步相位") : label("Match seconds", "按秒对齐"),
            [change](World &) { change([](auto &l) { l.syncPhase = !l.syncPhase; }); },
            l.syncPhase);
        button(cell(1, 2), "mix.playback",
               l.playback == PlaybackMode::Loop   ? label("Loop", "循环")
               : l.playback == PlaybackMode::Once ? label("Once", "单次")
                                                  : label("Ping-pong", "往返"),
               [change](World &) {
                   change([](auto &l) { l.playback = PlaybackMode((int(l.playback) + 1) % 3); });
               });
        y += step;
        text(cell(0, 4), label("Speed", "速率"), c.dim, ui::TextAlign::Start, 12);
        numeric(cell(1, 4), "speed", l.speed, -100, 100,
                [change](float n) { return change([n](auto &l) { l.speed = n; }); });
        text(cell(2, 4), label("Phase", "偏移周期"), c.dim, ui::TextAlign::Center, 12);
        numeric(cell(3, 4), "offset", l.offset, -100, 100,
                [change](float n) { return change([n](auto &l) { l.offset = n; }); });
        y += step;
        for (int i = 0; i < 2; ++i)
            button(
                cell(i, 3), i ? "mix.later" : "mix.earlier",
                i ? label("Later", "后移") : label("Earlier", "前移"),
                [this, index, i](World &) {
                    auto next = rigView->layers;
                    auto dst = i ? index + 1 : index - 1;
                    if (dst < next.size() && index < next.size()) {
                        std::swap(next[index], next[dst]);
                        rig_set_layers(std::move(next), dst);
                    }
                },
                false, i ? index + 1 < r.layers.size() : index > 0);
        button(cell(2, 3), "mix.delete", label("Remove", "移除层"), [this, index](World &) {
            auto next = rigView->layers;
            if (index < next.size()) {
                next.erase(next.begin() + index);
                rig_set_layers(std::move(next), index);
            }
        });
        y += step;
        const float phase = t.clip->duration() > 0 ? t.time / t.clip->duration() : 0;
        text({x, y, w, row},
             label("Weight multiplier  ·  ", "权重乘数  ·  ") + detail::number(t.time) + " s",
             c.dim, ui::TextAlign::Start, 12);
        y += step;
        auto chart = Box{x, y, w, row * 1.8f};
        canvas.rect(chart, c.window, 3);
        auto pt = [=](FloatKey key) {
            return ui::Vec2{x + key.time * w, y + 4 + (chart.height - 8) * (1 - key.value)};
        };
        auto last = pt({0, l.envelope.empty() ? 1.f : l.envelope.front().value});
        for (auto k : l.envelope) {
            auto p = pt(k);
            canvas.line(last, p, c.accent, 1.5f);
            canvas.rect({p.x - 2, p.y - 2, 4, 4}, c.fg, 2);
            last = p;
        }
        canvas.line(last, {x + w, last.y}, c.accent, 1.5f);
        canvas.rect({x + phase * w, y, 1, chart.height}, c.warning);
        control(chart, "mix.seek", [this, chart](World &) {
            rig_seek(std::clamp((mouse.x - chart.x) / chart.width, 0.f, 1.f) *
                     rigView->active->clip->duration());
        });
        y += chart.height + 4;
        numeric(cell(0, 3), "keyWeight", r.keyWeight, 0, 1, [this](float n) {
            rigView->keyWeight = n;
            return true;
        });
        for (int i = 0; i < 2; ++i)
            button(
                cell(i + 1, 3), i ? "mix.key.remove" : "mix.key.set",
                i ? label("Delete key", "删除键") : label("Set key", "写入键"),
                [this, change, phase, i](World &) {
                    change([&](MotionLayer &l) {
                        auto &keys = l.envelope;
                        keys.erase(std::remove_if(
                                       keys.begin(), keys.end(),
                                       [&](auto k) { return std::abs(k.time - phase) < 1.e-5f; }),
                                   keys.end());
                        if (!i)
                            keys.insert(
                                std::lower_bound(keys.begin(), keys.end(), phase,
                                                 [](auto &k, float p) { return k.time < p; }),
                                {phase, rigView->keyWeight});
                    });
                },
                false, !i || !l.envelope.empty());
        y += step;
    }
    scrolling("rig.mix", area, y + offset - area.y);
    canvas.end_clip();
    clip = old;
}
} // namespace shinkou::editor
