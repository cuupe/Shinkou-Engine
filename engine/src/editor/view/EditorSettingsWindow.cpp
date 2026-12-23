#include "EditorFormat.h"
#include "EditorView.h"
#include <cctype>
namespace shinkou::editor {
using detail::number;
using detail::parse;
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
void EditorView::appearance(Box r) {
    const float x = r.x + 10, w = r.width - 20;
    auto &state = scroll["appearance"];
    float y = r.y + 4 - state.offset;
    auto previous = clip;
    clip = r;
    canvas.begin_clip(r);
    const bool contrast = e.layout_.theme == "high-contrast";
    auto setAccent = [this](unsigned rgb) {
        e.styleConfig_.themeOverride.colors["accent"] = {
            ((rgb >> 16) & 255) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f};
        e.settingsDirty_ = true;
    };
    auto reset = [this](World &) {
        e.styleConfig_.themeOverride.colors.erase("accent");
        e.settingsDirty_ = true;
    };
    if (contrast) {
        text({x, y, w, row},
             label("High contrast uses a fixed palette", "高对比度主题使用固定配色"), c.dim);
    } else {
        const auto byte = [](float v) {
            return unsigned(std::round(std::clamp(v, 0.f, 1.f) * 255));
        };
        const auto accent = (byte(c.accent.r) << 16) | (byte(c.accent.g) << 8) | byte(c.accent.b);
        char hex[8];
        std::snprintf(hex, sizeof hex, "#%06X", accent);
        text({x, y, w * .3f, row}, label("Accent", "强调色"), c.dim);
        field({x + w * .3f, y, w * .42f, row}, "appearance.hex", hex,
              [setAccent](std::string value) {
                  if (!value.empty() && value.front() == '#')
                      value.erase(0, 1);
                  if (value.size() != 6)
                      return false;
                  unsigned rgb{};
                  auto result = std::from_chars(value.data(), value.data() + value.size(), rgb, 16);
                  if (result.ec != std::errc{} || result.ptr != value.data() + value.size())
                      return false;
                  setAccent(rgb);
                  return true;
              });
        button({x + w * .73f, y, w * .27f, row}, "appearance.reset", label("Default", "默认"),
               reset);
        y += row + 5;
        constexpr unsigned colors[] = {0x5ba7ff, 0x39c5b4, 0x9f89ff, 0xff9f55, 0xf57ca5, 0x8cc95e};
        const float stride = std::min(42.f, w * .7f / std::size(colors));
        for (size_t i = 0; i < std::size(colors); ++i) {
            const auto rgb = colors[i];
            Box b{x + w * .3f + i * stride, y, stride - 4, row};
            canvas.rect({b.x + 3, b.y + 3, b.width - 6, row - 6},
                        {(rgb >> 16) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f}, 3);
            if (accent == rgb || b.contains(mouse))
                canvas.border(b, c.fg, 1 / scale);
            if (accent == rgb)
                text(b, "✓", c.onAccent, ui::TextAlign::Center);
            control(b, "appearance.accent:" + std::to_string(i),
                    [setAccent, rgb](World &) { setAccent(rgb); });
        }
    }
    y += row + 6;
    text({x, y, w * .30f, row}, label("UI scale", "界面缩放"), c.dim);
    const float part = w * .70f / 4;
    for (int i = 0; i < 4; ++i) {
        float factor = 1.f + .25f * i;
        button(
            {x + w * .30f + i * part, y, part - 2, row},
            "appearance.zoom:" + std::to_string(100 + 25 * i), std::to_string(100 + 25 * i) + "%",
            [this, factor](World &) { change_scale(factor); },
            std::abs(e.layout_.uiScale - factor) < .001f);
    }
    y += row + 10;
    auto option = [&](const char *id, std::string title, bool EditorLayoutState::*member) {
        checkbox(
            {x, y, w, row}, id, std::move(title),
            [this, member](World &) {
                e.layout_.*member = !(e.layout_.*member);
                e.sync_layout_to_style();
                e.settingsDirty_ = true;
            },
            e.layout_.*member);
        y += row + 9;
    };
    option("appearance.compact", label("Compact rows", "紧凑行距"),
           &EditorLayoutState::compactControls);
    option("appearance.toolbar", label("Show toolbar", "显示工具栏"),
           &EditorLayoutState::showToolbar);
    option("appearance.status", label("Show status bar", "显示状态栏"),
           &EditorLayoutState::showStatusBar);
    option("appearance.docking", label("Allow docking", "允许拖动停靠"),
           &EditorLayoutState::allowDocking);
    text({x, y, w, row},
         label("Ctrl + wheel to zoom, Ctrl + 0 to reset", "Ctrl + 滚轮缩放，Ctrl + 0 恢复默认"),
         c.dim);
    scrolling("appearance", r, y + state.offset + row + 5 - r.y);
    canvas.end_clip();
    clip = previous;
}

void EditorView::settings_window(Box bounds) {
    const float side = std::min(198.f, bounds.width * .26f);
    const float margin = std::min(24.f, bounds.width * .032f);
    const float foot = std::min(54.f, bounds.height * .18f);
    const float head = std::min(67.f, bounds.height * .2f);
    const float left = side + margin;
    const float span = bounds.width - left - margin;
    canvas.rect({0, 0, side, bounds.height}, c.window);
    canvas.rect({side, 0, 1 / scale, bounds.height}, c.line);
    text({16, 0, side - 24, head}, label("Preferences", "偏好设置"), c.fg, ui::TextAlign::Start,
         16);
    struct Category {
        const char *id, *en, *zh, *keys;
    };
    const Category pages[] = {
        {"general", "General", "常规",
         "theme language backend layout scale font 主题 语言 后端 布局 缩放 字号"},
        {"appearance", "Appearance", "外观",
         "color accent toolbar status docking rows 颜色 强调色 工具栏 状态栏 停靠 行距"},
        {"camera", "Camera", "相机",
         "speed look fly sensitivity planes 飞行 视野 速度 灵敏度 裁剪"},
        {"viewport", "Viewport", "视口", "snap rotation grid render 网格 吸附 移动 旋转 渲染"},
        {"shortcuts", "Shortcuts", "快捷键", "keyboard binding keys 按键 绑定"}};
    auto folded = [](std::string value) {
        for (auto &ch : value)
            if (static_cast<unsigned char>(ch) < 128)
                ch = char(std::tolower(static_cast<unsigned char>(ch)));
        return value;
    };
    auto matches = [&](const Category &p) {
        return folded(std::string(p.en) + " " + p.zh + " " + p.keys).find(folded(settingsSearch)) !=
               std::string::npos;
    };
    float y = head;
    field(
        {10, y, side - 20, row}, "settings.search", settingsSearch,
        [this](std::string s) {
            settingsSearch = std::move(s);
            return true;
        },
        true, label("Find a category", "搜索设置"));
    y += row + 12;
    const auto navHeight = std::max(0.f, bounds.height - y);
    const auto stride = std::max(row + 4, std::min(38.f, navHeight / 5));
    auto matchesCount = std::count_if(std::begin(pages), std::end(pages), matches);
    Box nav{0, y, side, navHeight};
    y -= scrolling("categories", nav, stride * matchesCount);
    const Category *active = nullptr;
    clip = nav;
    canvas.begin_clip(nav);
    for (auto &page : pages) {
        if (!matches(page))
            continue;
        if (!active || settingsPage == page.id)
            active = &page;
    }
    for (auto &page : pages) {
        if (!matches(page))
            continue;
        Box b{8, y, side - 16, stride - 3};
        if (active == &page || b.contains(mouse))
            canvas.rect(b, active == &page ? c.selected : c.raised, 3);
        if (active == &page)
            canvas.rect({b.x, b.y + 5, 3, b.height - 10}, c.accent, 1);
        text({b.x + 12, b.y, b.width - 16, b.height}, label(page.en, page.zh),
             active == &page ? c.fg : c.dim);
        control(b, std::string("settings.") + page.id, [this, id = page.id](World &) {
            settingsPage = id;
            settingsSearch.clear();
            bindingCapture.clear();
            bindingError.clear();
        });
        y += stride;
    }
    canvas.end_clip();
    clip = bounds;
    text({left, 0, span, head},
         active ? label(active->en, active->zh) : label("No matching category", "没有匹配的设置"),
         c.fg, ui::TextAlign::Start, 19);
    const float footY = bounds.height - foot;
    canvas.rect({side, footY, bounds.width - side, 1 / scale}, c.line);
    const auto bw = std::min(96.f, (span - 6) / 2);
    const auto by = footY + (foot - row) / 2;
    const bool dirty = e.settingsDirty_;
    text({left, by, span - bw * 2 - 18, row},
         saveFailed ? savedMessage
         : dirty    ? label("Unsaved changes", "更改尚未保存")
                    : savedMessage,
         saveFailed ? c.warning : c.dim);
    button({left + span - bw * 2 - 6, by, bw, row}, "settings.close", label("Close", "关闭"),
           [this](World &) { e.set_panel_visible("settings", false); });
    button({left + span - bw, by, bw, row}, "settings.save", tr("Save"), [this](World &) {
        const bool preferences = e.save_preferences();
        saveFailed = !preferences || !e.save_layout();
        if (!saveFailed) {
            e.lastStatus_ = savedMessage = label("Preferences saved", "偏好与工作区已保存");
        } else {
            e.settingsDirty_ = true;
            savedMessage = preferences ? label("Workspace save failed", "工作区保存失败")
                                       : label("Preferences save failed", "偏好设置保存失败");
            e.push_console(preferences ? savedMessage : e.settingsStatus_);
            e.lastStatus_ = savedMessage;
        }
    });
    if (!active || footY <= head + 10)
        return;
    const std::string id = active->id;
    Box r{left, head, span, footY - head - 10};
    if (id == "appearance") {
        appearance(r);
        return;
    }
    if (id == "shortcuts") {
        shortcuts(r);
        return;
    }
    clip = r;
    canvas.begin_clip(r);
    auto &s = scroll[id];
    s.rect = r;
    y = r.y + 3 - s.offset;
    float x = r.x + 2, w = r.width - 12;
    auto line = [&](std::string value) {
        text({x, y, w, row}, value, c.dim);
        y += row + 2;
    };
    auto value = [&](std::string name, float current, auto apply) {
        const float col = id == "general" && w >= 490 ? w * .31f : w * .5f;
        text({x, y, col - 6, row}, name, c.dim);
        field({x + col, y, w - col - 2, row}, "settings." + name, number(current),
              [apply](std::string s) {
                  float n;
                  return parse(s, n) && apply(n);
              });
        y += row + 10;
    };

    if (id == "general") {
        const bool wide = w >= 490;
        const auto offset = wide ? w * .31f : 0;
        auto group = [&](std::string heading,
                         std::initializer_list<std::pair<std::string, EditorCommand>> options) {
            if (wide)
                text({x, y, offset - 4, row}, heading, c.dim);
            else
                line(heading);
            float i = offset;
            for (const auto &[name, cmd] : options) {
                const auto bw = (w - offset) / options.size();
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
            y += row + 10;
        };
        group(label("Theme", "界面主题"), {{"Dark", EditorCommand::SetDarkTheme},
                                           {"Light", EditorCommand::SetLightTheme},
                                           {"High Contrast", EditorCommand::SetHighContrastTheme}});
        group(label("Language", "界面语言"), {{"中文", EditorCommand::SetChineseLanguage},
                                              {"English", EditorCommand::SetEnglishLanguage}});

        y += 12;
        value(label("UI scale", "界面缩放"), e.layout_.uiScale, [this](float n) {
            auto style = e.styleConfig_;
            style.uiScale = n;
            return e.apply_editor_style(style, e.layout_.language);
        });
        value(label("Font size", "字号"), e.styleConfig_.fontSize, [this](float f) {
            auto style = e.styleConfig_;
            style.fontSize = f;
            return e.apply_editor_style(style, e.layout_.language);
        });

        y += 12;
        line(label("Graphics API on next launch", "下次启动时使用的图形后端"));
        float column = x;
        for (const char *api : {"dx11", "dx12", "vulkan"}) {
            button(
                {column, y, w / 3 - 2, row}, std::string("backend.") + api,
                std::string_view(api) == "dx11"   ? "Direct3D 11"
                : std::string_view(api) == "dx12" ? "Direct3D 12"
                                                  : "Vulkan",
                [this, api](World &) {
                    auto p = e.preferences_;
                    p.startupBackend = api;
                    e.set_preferences(p);
                },
                e.preferences_.startupBackend == api);
            column += w / 3;
        }
        y += row + 22;
        line(label("Workspace", "工作区"));
        command({x, y, w / 2 - 4, row}, "general:Save Layout", tr("Save Layout"),
                EditorCommand::SaveLayout);
        command({x + w / 2 + 2, y, w / 2 - 4, row}, "general:Reset Layout", tr("Reset Layout"),
                EditorCommand::ResetLayout);
        y += row + 10;
    } else if (id == "camera") {
        value(label("Fly speed", "飞行速度"), e.preferences_.camera.flySpeed, [this](float n) {
            auto p = e.preferences_;
            p.camera.flySpeed = n;
            return e.set_preferences(p);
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
            checkbox(
                {x, y, w, row}, "camera." + name, name,
                [this, member](World &) {
                    auto p = e.preferences_;
                    p.camera.*member = !(p.camera.*member);
                    e.set_preferences(p);
                },
                e.preferences_.camera.*member);
            y += row + 9;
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
        y += row + 9;

    } else if (id == "viewport") {
        value(label("Render scale", "渲染比例"), e.preferences_.viewport.renderScale,
              [this](float n) {
                  auto p = e.preferences_;
                  p.viewport.renderScale = n;
                  return e.set_preferences(p);
              });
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
        checkbox(
            {x, y, w, row}, "grid.adaptive", label("Adaptive grid", "自适应网格"),
            [this](World &) {
                auto p = e.preferences_;
                p.viewport.adaptiveGrid = !p.viewport.adaptiveGrid;
                e.set_preferences(std::move(p));
            },
            e.preferences_.viewport.adaptiveGrid);
        y += row + 9;
    }
    scrolling(id, r, y + s.offset - r.y + 6);
    canvas.end_clip();
    clip = bounds;
}
} // namespace shinkou::editor
