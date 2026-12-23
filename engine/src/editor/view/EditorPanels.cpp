#include "EditorView.h"
#include "shinkou/components/CameraComponent.h"
#include "shinkou/editor/EditorTextPreview.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
namespace shinkou::editor {
namespace {
std::string number(double n) {
    char buf[40];
    std::snprintf(buf, sizeof buf, "%.5g", n);
    return buf;
}
bool parse(std::string_view s, float &value) {
    auto result = std::from_chars(s.data(), s.data() + s.size(), value);
    return result.ec == std::errc{} && result.ptr == s.data() + s.size() && std::isfinite(value);
}
} // namespace
void EditorView::tree(Box r) {
    auto &m = e.uiModel_;
    hierarchy.refresh(m.object_roots(), m.hierarchy_revision(), !m.object_filter().empty());
    auto &rows = hierarchy.rows();
    stats.hierarchyRows = rows.size();
    stats.hierarchyRebuilds = hierarchy.rebuilds();
    field(
        {r.x + 8, r.y + 7, r.width - 49, row}, "hierarchy.filter", m.object_filter(),
        [this](std::string v) {
            e.uiModel_.set_object_filter(std::move(v));
            scroll["hierarchy"].offset = 0;
            return true;
        },
        true, label("Search objects", "搜索场景对象"));
    command({r.right() - 37, r.y + 7, 30, row}, "command:create-empty", "+",
            EditorCommand::CreateEmpty);
    r.y += row + 14;
    r.height -= row + 14;
    if (r.height <= 0)
        return;
    auto offset = scrolling("hierarchy", r, row * rows.size());
    auto range = ui::visible_range(rows.size(), row, offset, r.height, 0);
    auto old = clip;
    clip = r;
    canvas.begin_clip(r);
    for (auto i = range.first; i < range.last && i < rows.size(); ++i) {
        const auto &node = *rows[i].node;
        const auto id = std::to_string(node.id);
        const float y = r.y + i * row - offset, indent = r.x + 8 + 14 * rows[i].depth;
        Box line{r.x + 3, y, r.width - 8, row};
        if (node.selected || line.contains(mouse))
            canvas.rect(line, node.selected ? c.selected : c.raised, 3);
        const auto color = node.active ? c.fg : c.dim;
        if (!node.children.empty()) {
            const float mid = y + row * .5f;
            if (hierarchy.expanded(node.id)) {
                canvas.line({indent + 3, mid - 2}, {indent + 7, mid + 2}, color, 1.5f);
                canvas.line({indent + 7, mid + 2}, {indent + 11, mid - 2}, color, 1.5f);
            } else {
                canvas.line({indent + 5, mid - 4}, {indent + 9, mid}, color, 1.5f);
                canvas.line({indent + 9, mid}, {indent + 5, mid + 4}, color, 1.5f);
            }
        } else {
            if (rows[i].depth)
                canvas.rect({indent - 7, y + row * .5f, 5, 1 / scale}, c.line);
            auto *object = e.activeWorld_ ? e.activeWorld_->find_object(node.id) : nullptr;
            const bool camera = object && object->has_component<components::CameraComponent>();
            symbol({indent - 1, y, 16, row}, camera ? "camera" : "mesh",
                   node.selected ? c.fg : c.dim);
        }
        text({indent + 18, y, r.right() - indent - 26, row}, node.name, color);
        auto hasChildren = !node.children.empty();
        control(line, "hierarchy:" + id, [this, n = node.id, indent, hasChildren](World &world) {
            if (hasChildren && mouse.x < indent + 16)
                hierarchy.set_expanded(n, !hierarchy.expanded(n));
            else
                e.select_object(n, world);
        });
        if (qaEnabled)
            qa["hierarchy-name:" + node.name] = line;
        ++stats.hierarchySubmitted;
    }
    canvas.end_clip();
    clip = old;
}
void EditorView::assets(Box r) {
    auto &browser = e.assetBrowser_;
    float x = r.x + 8;
    const auto path = browser.directory;
    auto action = [&](float width, const char *id, std::string name, Click cb,
                      bool active = false) {
        if (x + width > r.right() - 4)
            return;
        button({x, r.y + 5, width, row}, id, name, std::move(cb), active);
        x += width + 3;
    };
    const float filterWidth = std::clamp(r.width * .31f, 72.f, 222.f);
    field(
        {x, r.y + 5, filterWidth, row}, "assets.filter", browser.filter,
        [this](std::string s) {
            e.set_asset_filter(std::move(s));
            scroll["assets"].offset = 0;
            return true;
        },
        true, label("Search assets", "筛选资源"));
    x += filterWidth + 6;
    action(38, "assets.up", "..",
           [this, path](World &) { e.set_asset_directory(path.parent_path()); });
    action(
        48, "assets.tree", label("Tree", "树形"),
        [this](World &) { e.set_asset_view(EditorAssetView::Tree); },
        browser.view == EditorAssetView::Tree);
    action(
        48, "assets.small", label("List", "列表"),
        [this](World &) { e.set_asset_view(EditorAssetView::SmallList); },
        browser.view == EditorAssetView::SmallList);
    action(
        50, "assets.large", label("Icons", "图标"),
        [this](World &) { e.set_asset_view(EditorAssetView::LargeIcons); },
        browser.view == EditorAssetView::LargeIcons);
    action(64, "assets.refresh", tr("Refresh"),
           [this](World &w) { e.execute_command(EditorCommand::RefreshAssets, {}, w); });
    action(68, "assets.new", label("+ Folder", "新建目录"), [this](World &) { renamePath = "."; });
    if (!browser.selection.empty()) {
        action(68, "assets.rename", tr("Rename"),
               [this](World &) { renamePath = e.assetBrowser_.selection; });
        action(56, "assets.delete", tr("Delete"),
               [this](World &) { confirmDelete = e.assetBrowser_.selection; });
    }
    float y = r.y + row + 10;
    if (!renamePath.empty()) {
        const bool create = renamePath == ".";
        field(
            {r.x + 8, y, r.width - 16, row}, "assets.edit",
            create ? "" : std::filesystem::u8path(renamePath).filename().u8string(),
            [this, create, path](std::string name) {
                if (name.empty())
                    return false;
                e.handle_asset_action(create ? EditorAssetAction::NewFolder
                                             : EditorAssetAction::Rename,
                                      create ? path.generic_u8string() : renamePath, name);
                renamePath.clear();
                return true;
            },
            false, label("Folder name", "目录名称"));
    } else if (!confirmDelete.empty()) {
        text({r.x + 8, y, r.width - 176, row}, confirmDelete, c.warning);
        button({r.right() - 160, y, 80, row}, "delete.yes", label("Delete", "确认删除"),
               [this](World &) {
                   e.handle_asset_action(EditorAssetAction::Delete, confirmDelete, {});
                   confirmDelete.clear();
               });
        button({r.right() - 80, y, 74, row}, "delete.no", tr("Cancel"),
               [this](World &) { confirmDelete.clear(); });
    } else
        text({r.x + 12, y, r.width - 20, row},
             path.generic_u8string() + "   /   " + std::to_string(browser.rows().size()) + " " +
                 label("entries", "项"),
             c.dim);
    const auto &rows = browser.rows();
    r.height = r.bottom() - y - row - 3;
    r.y = y + row + 3;
    if (r.height <= 0)
        return;
    bool icons = browser.view == EditorAssetView::LargeIcons;
    auto cols = icons ? std::max(1, int(r.width / 110)) : 1;
    float unit = (r.width - 12) / cols, stride = icons ? 74 : row;
    auto count = (rows.size() + cols - 1) / cols;
    float offset = scrolling("assets", r, stride * count);
    auto range = ui::visible_range(count, stride, offset, r.height, 0);
    auto old = clip;
    canvas.begin_clip(r);
    clip = r;
    for (size_t i = range.first * cols; i < std::min(rows.size(), range.last * cols); ++i) {
        const auto &file = e.projectFiles_[rows[i].sourceIndex];
        const auto rel = file.relativePath.generic_u8string();
        Box b{r.x + 6 + (i % cols) * unit, r.y + (i / cols) * stride - offset, unit, stride};
        if (rel == browser.selection || b.contains(mouse))
            canvas.rect(b, rel == browser.selection ? c.selected : c.raised, 3);
        float left = b.x + 8 + rows[i].depth * 14;
        if (icons)
            left = b.x + unit / 2 - 15;
        if (file.directory) {
            float top = icons ? b.y + 16 : b.y + 8;
            canvas.rect({left, top, icons ? 30.f : 14.f, icons ? 21.f : 10.f}, c.accent, 2);
            canvas.rect({left, top - 3, icons ? 13.f : 7.f, 5}, c.accent, 1);
        } else
            canvas.border(
                {left, icons ? b.y + 12 : b.y + 6, icons ? 26.f : 10.f, icons ? 30.f : 13.f}, c.dim,
                1);
        if (icons)
            text({b.x + 4, b.y + 44, b.width - 8, 26}, file.relativePath.filename().u8string(),
                 c.fg, ui::TextAlign::Center);
        else
            text({left + 22, b.y, b.right() - left - 26, row},
                 file.relativePath.filename().u8string(), c.fg);
        control(b, "asset:" + rel, [this, rel, dir = file.directory](World &) {
            if (dir) {
                if (e.asset_view() == EditorAssetView::Tree)
                    e.assetBrowser_.toggle_directory(rel);
                else
                    e.set_asset_directory(std::filesystem::u8path(rel));
            } else if (e.assetBrowser_.selection == rel)
                e.handle_asset_action(EditorAssetAction::Open, rel, {});
            else {
                e.set_selected_asset(rel);
                e.set_panel_visible("inspector", true);
                assetTab = "preview";
            }
        });
        ++visibleAssets;
    }
    if (rows.empty())
        text(r, label("No assets in this folder", "此目录下没有匹配的资源"), c.dim,
             ui::TextAlign::Center);
    canvas.end_clip();
    clip = old;
}
void EditorView::inspector(Box r) {
    if (!e.assetBrowser_.selection.empty()) {
        preview(r);
        return;
    }
    const auto &fields = e.uiModel_.inspector_fields();
    if (fields.empty()) {
        text(r, label("Select an object", "选择一个场景对象"), c.dim, ui::TextAlign::Center);
        return;
    }
    const auto owner = e.layout_.selectedObject;
    auto &state = scroll["inspector"];
    if (inspected != owner) {
        inspected = owner;
        state.offset = 0;
        collapsed.clear();
        showComponents = false;
    }
    state.rect = r;
    float y = r.y + 6 - state.offset;
    ComponentId group{};
    const float left = r.x + 10, width = r.width - 20;
    const float nameWidth = std::min(100.f, width * .32f), valueX = left + nameWidth;
    for (const auto &f : fields) {
        if (group != f.componentId) {
            group = f.componentId;
            canvas.rect({r.x, y, r.width, row}, c.raised);
            text({left, y, width, row},
                 (collapsed.count(group) ? "+   " : "−   ") + tr(f.componentName), c.fg);
            control({left, y, width, row}, "component:" + std::to_string(group),
                    [this, group](World &) {
                        if (!collapsed.erase(group))
                            collapsed.insert(group);
                    });
            y += row + 5;
        }
        if (collapsed.count(group))
            continue;
        if (y + row >= r.y && y < r.bottom()) {
            text({left, y, nameWidth - 4, row},
                 f.id.rfind("enabled:", 0) == 0 ? label("Enabled", "启用") : tr(f.label), c.dim);
            const std::string id = "field:" + f.id;
            Box value{valueX, y, width - nameWidth, row};
            if (!f.editable)
                text(value, f.value, c.fg);
            else if (f.boolean) {
                bool checked = f.value == "true" || f.value == "1";
                value.width = std::min(value.width, 58.f);
                button(
                    value, id, checked ? label("On", "开启") : label("Off", "关闭"),
                    [this, fieldId = f.id, checked](World &) {
                        e.edit_inspector_value(fieldId, !checked);
                    },
                    checked);
            } else if (f.choices && !f.choices->empty()) {
                button(value, id, f.value,
                       [this, fieldId = f.id, choices = f.choices, current = f.value](World &) {
                           auto it =
                               std::find_if(choices->begin(), choices->end(),
                                            [&](const auto &v) { return v.value == current; });
                           if (it == choices->end() || ++it == choices->end())
                               it = choices->begin();
                           e.edit_field(fieldId, it->value);
                       });
            } else {
                auto axes = [&](auto data, int count) {
                    const bool color = count == 3 && f.label == "color";
                    if constexpr (std::is_same_v<decltype(data), math::Vec3>) {
                        if (color && nameWidth >= 62) {
                            Box swatch{value.x - 21, y + row * .5f - 7, 14, 14};
                            canvas.rect(swatch,
                                        {std::clamp(data.x, 0.f, 1.f), std::clamp(data.y, 0.f, 1.f),
                                         std::clamp(data.z, 0.f, 1.f)});
                            canvas.border(swatch, c.dim, 1 / scale);
                        }
                    }
                    float stride = value.width / count;
                    for (int i = 0; i < count; ++i) {
                        float n = i == 0 ? data.x : data.y;
                        if constexpr (!std::is_same_v<decltype(data), math::Vec2>)
                            if (i == 2)
                                n = data.z;
                        if constexpr (std::is_same_v<decltype(data), math::Quat>)
                            if (i == 3)
                                n = data.w;
                        auto axisId = (f.componentName == "Transform"
                                           ? "transform:" + f.id.substr(f.id.find(':') + 1)
                                           : id) +
                                      ":" + "XYZW"[i];
                        Box b{value.x + stride * i, value.y, stride - 3, row};
                        auto apply = [this, data, owner, fieldId = f.id, i](std::string v) mutable {
                            float n;
                            if (owner != e.layout_.selectedObject || !parse(v, n))
                                return false;
                            if (i == 0)
                                data.x = n;
                            if (i == 1)
                                data.y = n;
                            if constexpr (!std::is_same_v<decltype(data), math::Vec2>)
                                if (i == 2)
                                    data.z = n;
                            if constexpr (std::is_same_v<decltype(data), math::Quat>)
                                if (i == 3)
                                    data.w = n;
                            return e.edit_inspector_value(fieldId, data);
                        };
                        scrubs.emplace(axisId,
                                       Scrub{f.id, n, f.step > 0 ? float(f.step) : .01f, apply});
                        field(b, axisId, number(n), std::move(apply));
                        if (b.width >= 44 && edit.id != axisId)
                            text({b.right() - 14, y, 12, row},
                                 std::string(1, (color ? "RGB" : "XYZW")[i]),
                                 i == 0   ? (color ? c.danger : c.warning)
                                 : i == 1 ? c.success
                                          : c.accent,
                                 ui::TextAlign::Center, 11);
                    }
                };
                if (auto v = std::get_if<math::Vec2>(&f.data))
                    axes(*v, 2);
                else if (auto v = std::get_if<math::Vec3>(&f.data))
                    axes(*v, 3);
                else if (auto v = std::get_if<math::Quat>(&f.data))
                    axes(*v, 4);
                else
                    field(value, id, f.value,
                          [this, owner, fieldId = f.id, type = f.type](std::string s) {
                              if (owner != e.layout_.selectedObject)
                                  return false;
                              if (type == PropertyType::Unknown)
                                  return e.edit_field(fieldId, s);
                              PropertyValue parsed;
                              return parse_property_text(type, s, parsed) &&
                                     e.edit_inspector_value(fieldId, parsed);
                          });
            }
        }
        y += row + 5;
    }
    button({left, y, width, row}, "component.add", label("+ Add component", "添加组件"),
           [this](World &) { showComponents = !showComponents; });
    y += row + 4;
    if (showComponents)
        for (auto &name : e.uiModel_.component_types()) {
            command({left, y, width, row}, "add:" + name, name, EditorCommand::AddComponent, name);
            y += row;
        }
    scrolling("inspector", r, y + state.offset - r.y + 8);
}
void EditorView::commands(float w, float h) {
    if (e.commandSearchRequested_) {
        e.commandSearchRequested_ = false;
        showCommands = true;
        query.clear();
        commandIndex = 0;
        scroll["commands"].offset = 0;
        edit = {"command.search", "", "",
                [this](std::string v) {
                    query = std::move(v);
                    commandIndex = 0;
                    scroll["commands"].offset = 0;
                    return true;
                },
                true};
    }
    float width = std::min(500.f, w - 30), x = (w - width) / 2;
    Box popup{x, 48, width, std::min(380.f, h - 64)};
    canvas.rect(popup, c.raised, 5);
    canvas.border(popup, c.line);
    field(
        {x + 9, 57, width - 18, row}, "command.search", query,
        [this](std::string s) {
            query = s;
            commandIndex = 0;
            scroll["commands"].offset = 0;
            return true;
        },
        true, label("Find command", "搜索命令"));
    Box list{x + 8, 64 + row, width - 16, popup.bottom() - 69 - row};
    if (list.height <= 0)
        return;
    auto lower = [](std::string str) {
        for (auto &ch : str)
            if (ch >= 'A' && ch <= 'Z')
                ch += 32;
        return str;
    };
    auto needle = lower(query);
    std::vector<const EditorActionDefinition *> matches;
    for (const auto &a : e.actionRegistry_.actions()) {
        if (a.held || a.id == "editor.commands")
            continue;
        if (needle.empty() || lower(a.label + a.id + tr(a.label)).find(needle) != std::string::npos)
            matches.push_back(&a);
    }
    commandMatches.clear();
    for (auto *a : matches)
        commandMatches.push_back(a->id);
    if (commandIndex >= matches.size())
        commandIndex = 0;
    float top = scrolling("commands", list, (row + 2) * matches.size());
    auto range = ui::visible_range(matches.size(), row + 2, top, list.height, 0);
    auto previous = clip;
    clip = list;
    canvas.begin_clip(list);
    for (auto i = range.first; i < range.last; ++i) {
        const auto &a = *matches[i];
        button(
            {list.x, list.y + i * (row + 2) - top, list.width - 6, row}, "action:" + a.id,
            tr(a.label) + "    " + e.binding_label(a.id),
            [this, id = a.id](World &world) {
                showCommands = false;
                edit = {};
                e.execute_action(id, world);
            },
            commandIndex == i, e.activeWorld_ && e.can_execute_action(a.id, *e.activeWorld_));
    }
    if (matches.empty())
        text(list, label("No matching commands", "没有匹配的命令"), c.dim, ui::TextAlign::Center);
    canvas.end_clip();
    clip = previous;
}
void EditorView::preview(Box r) {
    const auto &a = e.assetPreviewState_;
    const auto &m = e.uiModel_.media_state();
    const float x = r.x + 9, w = r.width - 18;
    float y = r.y + 5;
    text({x, y, w, row}, a.title.empty() ? a.path : a.title, c.fg);
    y += row + 4;
    button(
        {x, y, w * .5f, row}, "asset.preview", label("Preview", "预览"),
        [this](World &) { assetTab = "preview"; }, assetTab == "preview");
    button(
        {x + w * .5f + 2, y, w * .5f - 2, row}, "asset.options", tr("Settings"),
        [this](World &) { assetTab = "options"; }, assetTab == "options");
    y += row + 6;
    auto &s = e.assetSettings_;
    if (assetTab == "options") {
        if (y >= r.bottom())
            return;
        Box body{r.x, y, r.width, r.bottom() - y};
        auto previous = clip;
        clip = body;
        canvas.begin_clip(body);
        const auto scrollId = r.width > 400 ? "media-options" : "asset-options";
        const float offset = scroll[scrollId].offset;
        y -= offset;
        auto toggle = [&](std::string name, bool EditorAssetSettings::*member) {
            button(
                {x, y, w, row}, "option:" + name, tr(name),
                [this, member](World &) {
                    auto next = e.assetSettings_;
                    next.*member = !(next.*member);
                    e.set_asset_settings(next);
                },
                s.*member);
            y += row + 4;
        };
        auto numeric = [&](std::string name, float EditorAssetSettings::*member) {
            text({x, y, w * .5f, row}, tr(name), c.dim);
            field({x + w * .5f, y, w * .5f, row}, "option:" + name, number(s.*member),
                  [this, member](std::string v) {
                      auto next = e.assetSettings_;
                      return parse(v, next.*member) && e.set_asset_settings(next);
                  });
            y += row + 4;
        };
        if (a.textPreview) {
            toggle("Line numbers", &EditorAssetSettings::lineNumbers);
            numeric("Text scale", &EditorAssetSettings::textScale);
        }
        if (a.modelPreview) {
            toggle("Auto rotate", &EditorAssetSettings::modelAutoRotate);
            toggle("Wireframe", &EditorAssetSettings::modelWireframe);
        }
        if (a.imageSnapshot) {
            toggle("Checkerboard", &EditorAssetSettings::imageCheckerboard);
            numeric("Zoom", &EditorAssetSettings::imageZoom);
        }
        if (m.videoPreview)
            numeric("Video rate", &EditorAssetSettings::videoRate);
        if (m.available)
            toggle("Loop", &EditorAssetSettings::loop);
        if (m.audioPreview) {
            static constexpr const char *buses[] = {"Master", "Music",   "SFX",
                                                    "Voice",  "Ambient", "UI"};
            static_assert(std::size(buses) == audio::AudioBusCount);
            button({x, y, w, row}, "asset.bus",
                   label("Output bus   ", "输出总线   ") + buses[s.bus], [this](World &) {
                       auto next = e.assetSettings_;
                       next.bus = (next.bus + 1) % audio::AudioBusCount;
                       e.set_asset_settings(next);
                   });
            y += row + 4;
            toggle("Streaming", &EditorAssetSettings::streaming);
            numeric("Volume", &EditorAssetSettings::volume);
            numeric("Pitch", &EditorAssetSettings::pitch);
            numeric("Pan", &EditorAssetSettings::pan);
            numeric("Fade in", &EditorAssetSettings::fadeIn);
            toggle("Spatial audio", &EditorAssetSettings::spatialized);
            if (s.spatialized) {
                numeric("Min Distance", &EditorAssetSettings::minDistance);
                numeric("Max Distance", &EditorAssetSettings::maxDistance);
                numeric("Rolloff", &EditorAssetSettings::rolloff);
                numeric("Position X", &EditorAssetSettings::positionX);
                numeric("Position Y", &EditorAssetSettings::positionY);
                numeric("Position Z", &EditorAssetSettings::positionZ);
            }
            toggle("Low pass", &EditorAssetSettings::lowPass);
            if (s.lowPass)
                numeric("Cutoff (Hz)", &EditorAssetSettings::cutoffHz);
            toggle("Reverb", &EditorAssetSettings::reverb);
            if (s.reverb)
                numeric("Reverb wet", &EditorAssetSettings::reverbWet);
            button({x, y, w, row}, "asset.audio-source", label("Create audio source", "创建音源"),
                   [this](World &world) { e.create_audio_source_from_asset(world); });
            y += row + 4;
        }
        button({x, y, w, row}, "asset.save", tr("Save"),
               [this](World &) { e.save_asset_settings(); });
        y += row;
        text({x, y, w, row}, e.assetSettingsStatus_, c.dim);
        scrolling(scrollId, body, y + offset + row + 4 - body.y);
        canvas.end_clip();
        clip = previous;
        return;
    }
    text({x, y, w, row}, a.status, c.dim);
    y += row + 5;
    if (m.available) {
        const float bw = w / 4;
        command({x, y, bw, row}, "media.play", tr("Play"), EditorCommand::MediaPlay);
        command({x + bw, y, bw, row}, "media.pause", tr("Pause"), EditorCommand::MediaPause);
        command({x + 2 * bw, y, bw, row}, "media.stop", tr("Stop"), EditorCommand::MediaStop);
        command({x + 3 * bw, y, bw, row}, "media.loop", tr("Loop"), EditorCommand::MediaToggleLoop,
                {}, m.loop);
        y += row + 4;
        const float fraction =
            m.duration > 0 ? std::clamp(float(m.currentTime / m.duration), 0.f, 1.f) : 0;
        canvas.rect({x, y, w, 6}, c.raised);
        canvas.rect({x, y, w * fraction, 6}, c.accent);
        control({x, y - 2, w, 12}, "media.seek", [this, x, w](World &world) {
            e.execute_command(EditorCommand::MediaSeek, number((mouse.x - x) / w), world);
        });
        y += 9;
        text({x, y, w, row}, number(m.currentTime) + " / " + number(m.duration) + " s", c.dim);
        y += row;
    }
    if (y >= r.bottom())
        return;
    Box b{x, y, w, r.bottom() - y};
    if (a.textPreview) {
        const auto &lines = a.textPreview->lines;
        const float extent = row * s.textScale;
        float offset = scrolling(r.width > 400 ? "document" : "text", b, extent * lines.size());
        auto range = ui::visible_range(lines.size(), extent, offset, b.height, 0);
        canvas.begin_clip(b);
        for (auto i = range.first; i < range.last && i < lines.size(); ++i)
            text({x, y + i * extent - offset, w - 4, extent},
                 (s.lineNumbers ? std::to_string(i + 1) + "   " : "") + lines[i], c.fg,
                 ui::TextAlign::Start, font * s.textScale);
        canvas.end_clip();
    } else if (a.modelGpuPreviewReady && e.modelPreviewRenderer_.offscreen_color()) {
        const auto size = std::min(w, b.height * .7f);
        Box image{x + (w - size) / 2, y, size, size};
        canvas.image(image, e.modelPreviewRenderer_.offscreen_color().id);
        control(image, "preview.model", {});
        y += size + 5;
        button({x, y, w / 2, row}, "model.reset", label("Reset", "重置"),
               [this](World &) { e.reset_model_preview(); });
        button({x + w / 2, y, w / 2, row}, "model.play", label("Animation", "动画"),
               [this](World &) { e.toggle_model_animation(); });
        y += row + 4;
        button({x, y, w / 2, row}, "model.material", label("Material", "材质"),
               [this](World &) { e.select_model_material(1); });
        button({x + w / 2, y, w / 2, row}, "model.texture", label("Texture", "纹理"),
               [this](World &) { e.select_model_texture(1); });
    } else if (auto image = m.videoPreview ? m.videoPreview->firstFrame : a.imageSnapshot;
               image && image->valid()) {
        const float factor = std::min(w / image->width, b.height / image->height) * s.imageZoom;
        Box bounds{x, y, image->width * factor, image->height * factor};
        canvas.begin_clip(b);
        if (!m.videoPreview && s.imageCheckerboard) {
            const auto tile = std::max(12.f, std::max(b.width, b.height) / 48);
            canvas.begin_clip(bounds);
            for (int i = 0; i * tile < std::min(bounds.height, b.height); ++i)
                for (int j = 0; j * tile < std::min(bounds.width, b.width); ++j)
                    canvas.rect({x + j * tile, y + i * tile, tile, tile},
                                (i + j) % 2 ? c.raised : c.line);
            canvas.end_clip();
        }
        canvas.image(bounds, image);
        canvas.end_clip();
    } else if (m.audioPreview && m.audioPreview->valid()) {
        text({x, y, w, row},
             std::to_string(m.audioPreview->sampleRate) + " Hz    " +
                 std::to_string(m.audioPreview->channels) + label(" channels", " 声道"),
             c.dim);
        y += row + 4;
        const auto &peaks = m.audioPreview->peaks;
        float step = w / peaks.size();
        for (size_t i = 0; i < peaks.size(); ++i)
            canvas.rect({x + step * i, y + 42 - 40 * peaks[i], step, 80 * peaks[i]}, c.accent);
    } else
        text(b, a.assetSystemStatus, c.dim, ui::TextAlign::Center);
}
void EditorView::shortcuts(Box r) {
    const float stride = row + 4;
    const auto &bindings = e.preferences_.bindings;
    const float x = r.x + 9, w = r.width - 18;
    const auto offset = scrolling("shortcuts", r, (bindings.size() + 1) * stride + 4);
    const auto visible = ui::visible_range(bindings.size() + 1, stride, offset, r.height, 0);
    auto previous = clip;
    clip = r;
    canvas.begin_clip(r);
    for (auto i = visible.first; i < visible.last && i <= bindings.size(); ++i) {
        const float y = r.y + 2 + i * stride - offset;
        if (i == bindings.size()) {
            button({x, y, w, row}, "settings.reset-bindings",
                   label("Restore default shortcuts", "恢复默认快捷键"), [this](World &) {
                       auto p = e.preferences_;
                       p.bindings = e.actionRegistry_.default_bindings();
                       e.set_preferences(std::move(p));
                   });
            continue;
        }
        const auto &binding = bindings[i];
        const auto *action = e.actionRegistry_.find(binding.action);
        if (!action)
            continue;
        const bool capture = bindingCapture == binding.action;
        auto title = tr(action->label);
        if (action->context != EditorInputContext::Global)
            title += "  /  " + tr(editor_context_name(action->context));
        text({x, y, w * .45f - 3, row}, title, c.dim);
        auto name =
            capture
                ? (bindingError.empty() ? label("Press keys (Esc cancels)", "按组合键，Esc 取消")
                                        : bindingError)
                : (binding.key ? editor_binding_name(binding) : label("Unbound", "未绑定"));
        button(
            {x + .45f * w, y, .39f * w - 2, row}, "settings.binding:" + binding.action, name,
            [this, id = binding.action](World &) { bindingCapture = id; }, capture);
        button(
            {x + .84f * w, y, .16f * w, row}, "settings.unbind:" + binding.action, tr("Clear"),
            [this, id = binding.action](World &) { set_binding({id, 0, 0}); }, false,
            binding.key != 0);
    }
    canvas.end_clip();
    clip = previous;
}
void EditorView::tools(Box r, const std::string &id, render::Renderer &renderer) {
    float x = r.x + 10, w = r.width - 20;
    if (id == "settings") {
        const auto bw = w / 4;
        button(
            {x, r.y + 3, bw - 2, row}, "settings.general", label("General", "常规"),
            [this](World &) { shortcutSettings = appearanceSettings = false; },
            !shortcutSettings && !appearanceSettings);
        button(
            {x + bw, r.y + 3, bw - 2, row}, "settings.shortcuts", label("Shortcuts", "快捷键"),
            [this](World &) {
                shortcutSettings = true;
                appearanceSettings = false;
            },
            shortcutSettings);
        button(
            {x + 2 * bw, r.y + 3, bw - 2, row}, "settings.appearance", label("Appearance", "外观"),
            [this](World &) {
                shortcutSettings = false;
                appearanceSettings = true;
            },
            appearanceSettings);
        button({x + 3 * bw, r.y + 3, bw, row}, "settings.save", label("Save", "保存"),
               [this](World &) {
                   const bool saved = e.save_preferences() && e.save_layout();
                   if (saved)
                       e.lastStatus_ =
                           label("Preferences and workspace saved", "已保存偏好与工作区");
                   else
                       e.push_console(e.settingsStatus_);
               });
        r.y += row + 6;
        r.height -= row + 6;
        if (r.height <= 0)
            return;
        if (appearanceSettings) {
            appearance(r);
            return;
        }
        if (shortcutSettings) {
            shortcuts(r);
            return;
        }
        clip = r;
        canvas.begin_clip(r);
    }
    auto &s = scroll[id];
    s.rect = r;
    float y = r.y + 6 - s.offset;
    auto line = [&](const std::string &v) {
        if (y + row > r.y && y < r.bottom())
            text({x, y, w, row}, v, c.dim);
        y += row;
    };
    auto cmd = [&](std::string name, EditorCommand action, std::string target = {}) {
        command({x, y, w, row}, id + ":" + name, tr(name), action, target);
        y += row + 3;
    };
    if (id == "console") {
        cmd("Clear", EditorCommand::ClearConsole);
        const auto &entries = e.consoleEntries_;
        auto visible = ui::visible_range(entries.size(), row, std::max(0.f, r.y - y), r.height, 1);
        y += row * visible.first;
        for (size_t i = visible.first; i < visible.last; ++i)
            line(entries[entries.size() - 1 - i]);
        y += row * (entries.size() - visible.last);
    } else if (id == "profiler") {
        const auto &times = sampledTimes;
        const float ms = times.empty() ? 0 : times.back();
        const float hold = std::min(58.f, w / 3);
        text({x, y, w - hold - 2, row},
             number(ms) + " ms   " + std::to_string(ms > .001f ? int(std::round(1000 / ms)) : 0) +
                 " FPS",
             c.fg);
        button(
            {x + w - hold, y, hold, row}, "profiler.hold",
            freezeMetrics ? label("Live", "继续") : label("Hold", "冻结"),
            [this](World &) {
                freezeMetrics = !freezeMetrics;
                sampleElapsed = 1;
            },
            freezeMetrics);
        y += row + 2;
        canvas.rect({x, y, w, 52}, c.window);
        const float step = w / 120;
        for (size_t i = 0; i < times.size(); ++i) {
            const auto height = std::min(50.f, times[i] * 1.5f);
            canvas.rect({x + step * i, y + 51 - height, step, height},
                        times[i] > 16.67f ? c.warning : c.accent);
        }
        y += 55;
        line("P95    " + number(sampleP95) + " ms");
        line(label("UI upload   ", "界面上传   ") + number(sampleBytes / 1024.0) +
             label(" KiB/frame", " KiB/帧"));
        line(label("Draw calls   ", "绘制调用   ") + std::to_string(drawCalls));
        line(label("Instances   ", "实例   ") + std::to_string(sampleInstances));
        line(label("Hierarchy   ", "层级   ") + std::to_string(stats.hierarchySubmitted) + " / " +
             std::to_string(stats.hierarchyRows));
        line(label("Frames   ", "帧数   ") + std::to_string(sampledFrame));
    } else if (id == "render-graph") {
        line(label("Pass     •     Draws     •     CPU / GPU (ms)",
                   "渲染通道     •     绘制次数     •     CPU / GPU 毫秒"));
        for (const auto &p : timings)
            line(p.name + "     " + std::to_string(p.drawCalls) + "     " +
                 number(p.cpuNanoseconds / 1e6) + " / " + number(p.gpuNanoseconds / 1e6));
        if (!renderer.last_error().empty())
            line(renderer.last_error());
    } else if (id == "settings") {
        auto group = [&](std::initializer_list<std::pair<std::string, EditorCommand>> options) {
            float i = 0;
            for (const auto &[name, cmd] : options) {
                const auto bw = w / options.size();
                const bool active =
                    cmd == EditorCommand::SetDarkTheme    ? e.layout_.theme == "dark"
                    : cmd == EditorCommand::SetLightTheme ? e.layout_.theme == "light"
                    : cmd == EditorCommand::SetHighContrastTheme
                        ? e.layout_.theme == "high-contrast"
                    : cmd == EditorCommand::SetChineseLanguage ? language.is_chinese()
                    : cmd == EditorCommand::SetEnglishLanguage ? !language.is_chinese()
                                                               : e.layout_.compactControls;
                command({x + i, y, bw - 2, row}, "settings." + name, tr(name), cmd, {}, active);
                i += bw;
            }
            y += row + 4;
        };
        group({{"Dark", EditorCommand::SetDarkTheme},
               {"Light", EditorCommand::SetLightTheme},
               {"High Contrast", EditorCommand::SetHighContrastTheme}});
        group({{"中文", EditorCommand::SetChineseLanguage},
               {"English", EditorCommand::SetEnglishLanguage},
               {"Compact", EditorCommand::ToggleCompact}});
        auto value = [&](std::string name, float current, auto apply) {
            text({x, y, w * .48f, row}, name, c.dim);
            field({x + w * .5f, y, w * .5f, row}, "settings." + name, number(current),
                  [apply](std::string s) {
                      float n;
                      return parse(s, n) && apply(n);
                  });
            y += row + 4;
        };
        value(label("UI scale", "界面缩放"), e.layout_.uiScale, [this](float n) {
            auto style = e.styleConfig_;
            style.uiScale = n;
            return e.apply_editor_style(style, e.layout_.language);
        });
        value(label("Fly speed", "飞行速度"), e.preferences_.camera.flySpeed, [this](float n) {
            auto p = e.preferences_;
            p.camera.flySpeed = n;
            return e.set_preferences(p);
        });
        value(label("Render scale", "渲染比例"), e.preferences_.viewport.renderScale,
              [this](float n) {
                  auto p = e.preferences_;
                  p.viewport.renderScale = n;
                  return e.set_preferences(p);
              });
        value(label("Font size", "字号"), e.styleConfig_.fontSize, [this](float f) {
            auto style = e.styleConfig_;
            style.fontSize = f;
            return e.apply_editor_style(style, e.layout_.language);
        });
        auto camera = [&](std::string name, float EditorCameraSettings::*member) {
            value(std::move(name), e.preferences_.camera.*member, [this, member](float n) {
                auto p = e.preferences_;
                p.camera.*member = n;
                return e.set_preferences(p);
            });
        };
        camera(label("Field of view", "视野角度"), &EditorCameraSettings::fieldOfView);
        camera(label("Look sensitivity", "转向灵敏度"), &EditorCameraSettings::lookSensitivity);
        camera(label("Pan sensitivity", "平移灵敏度"), &EditorCameraSettings::panSensitivity);
        camera(label("Zoom sensitivity", "缩放灵敏度"), &EditorCameraSettings::zoomSensitivity);
        camera(label("Fast multiplier", "快速倍率"), &EditorCameraSettings::fastMultiplier);
        camera(label("Precise multiplier", "精确倍率"), &EditorCameraSettings::preciseMultiplier);
        camera(label("Near plane", "近裁剪面"), &EditorCameraSettings::nearPlane);
        camera(label("Far plane", "远裁剪面"), &EditorCameraSettings::farPlane);
        auto toggle = [&](std::string name, bool EditorCameraSettings::*member) {
            button(
                {x, y, w, row}, "camera." + name, name,
                [this, member](World &) {
                    auto p = e.preferences_;
                    p.camera.*member = !(p.camera.*member);
                    e.set_preferences(p);
                },
                e.preferences_.camera.*member);
            y += row + 3;
        };
        toggle(label("Invert Y", "反转 Y 轴"), &EditorCameraSettings::invertY);
        toggle(label("Planar flight", "水平飞行"), &EditorCameraSettings::planarFlight);
        button({x, y, w, row}, "camera.look-button",
               e.preferences_.camera.lookButton == 1 ? label("Look with right button", "右键转向")
                                                     : label("Look with middle button", "中键转向"),
               [this](World &) {
                   auto p = e.preferences_;
                   p.camera.lookButton = 3 - p.camera.lookButton;
                   e.set_preferences(std::move(p));
               });
        y += row + 3;
        auto setting = [&](std::string name, auto member) {
            value(std::move(name), member(e.preferences_), [this, member](float v) {
                auto p = e.preferences_;
                member(p) = v;
                return e.set_preferences(std::move(p));
            });
        };
        setting(label("Move snap X", "移动吸附 X"),
                [](auto &p) -> float & { return p.gizmo.translationStep.x; });
        setting(label("Move snap Y", "移动吸附 Y"),
                [](auto &p) -> float & { return p.gizmo.translationStep.y; });
        setting(label("Move snap Z", "移动吸附 Z"),
                [](auto &p) -> float & { return p.gizmo.translationStep.z; });
        setting(label("Rotation snap", "旋转吸附角度"),
                [](auto &p) -> float & { return p.gizmo.rotationStep; });
        setting(label("Scale snap", "缩放吸附"),
                [](auto &p) -> float & { return p.gizmo.scaleStep; });
        setting(label("Grid spacing", "网格间距"),
                [](auto &p) -> float & { return p.viewport.gridStep; });
        setting(label("Grid fade", "网格淡出距离"),
                [](auto &p) -> float & { return p.viewport.gridFadeDistance; });
        button(
            {x, y, w, row}, "grid.adaptive", label("Adaptive grid", "自适应网格"),
            [this](World &) {
                auto p = e.preferences_;
                p.viewport.adaptiveGrid = !p.viewport.adaptiveGrid;
                e.set_preferences(std::move(p));
            },
            e.preferences_.viewport.adaptiveGrid);
        y += row + 3;
        for (const char *api : {"dx11", "dx12", "vulkan"}) {
            button(
                {x, y, w, row}, std::string("backend.") + api,
                label("Startup backend   ", "启动渲染后端   ") + api,
                [this, api](World &) {
                    auto p = e.preferences_;
                    p.startupBackend = api;
                    e.set_preferences(p);
                },
                e.preferences_.startupBackend == api);
            y += row + 3;
        }
        line(e.settingsStatus_);
        cmd("Save Layout", EditorCommand::SaveLayout);
        cmd("Reset Layout", EditorCommand::ResetLayout);
        canvas.end_clip();
    } else if (id == "build") {
        auto &b = e.uiModel_.build_state();
        line(b.status);
        cmd(b.running ? "Cancel" : "Build",
            b.running ? EditorCommand::CancelBuild : EditorCommand::BuildProject);
        cmd("Refresh", EditorCommand::RefreshBuildTools);
        for (const auto &profile : b.profileIds)
            cmd(profile, EditorCommand::SelectBuildProfile, profile);
        for (const auto &f : b.profileFields) {
            text({x, y, w * .35f, row},
                 f.id.rfind("enabled:", 0) == 0 ? label("Enabled", "启用") : tr(f.label), c.dim);
            field({x + w * .36f, y, w * .64f, row}, "build:" + f.id, f.value,
                  [this, key = f.id](std::string value) {
                      return e.edit_build_profile_field(key, value);
                  });
            y += row + 4;
        }
        cmd("Save", EditorCommand::SaveBuildProfile);
        for (size_t i = 0; i < b.diagnostics.size(); ++i) {
            auto &d = b.diagnostics[i];
            cmd(d.file + "  " + d.message, EditorCommand::SelectBuildDiagnostic, std::to_string(i));
        }
        for (auto &v : b.outputLines)
            line(v);
    } else if (id == "recovery") {
        const auto &f = e.file_recovery_state();
        line(f.status);
        line(f.externalBatchStatus);
        for (auto &v : f.entries)
            line(v.kind + "    " + v.sourcePath);
        for (auto &v : f.externalChanges)
            cmd(v.path, EditorCommand::ReviewFileConflict, v.path);
        cmd("Undo", EditorCommand::Undo);
        cmd("Redo", EditorCommand::Redo);
        cmd("Clear", EditorCommand::ClearFileConflicts);
    }
    scrolling(id, r, y + s.offset - r.y + 8);
}
} // namespace shinkou::editor
