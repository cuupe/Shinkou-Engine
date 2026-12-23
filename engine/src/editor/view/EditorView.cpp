#include "EditorView.h"
#include "shinkou/ui/Performance.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#ifdef SHINKOU_PLATFORM_WINDOWS
#include <windows.h>
#endif
namespace shinkou::editor {
namespace {
constexpr unsigned menuBase = 42000;
}
void EditorView::update_menu() {
#ifdef SHINKOU_PLATFORM_WINDOWS
    auto hwnd = static_cast<HWND>(e.nativeWindow_);
    if (!hwnd || (menuLanguage == language.language() && menuRevision == e.preferencesRevision_))
        return;
    auto menu = CreateMenu();
    if (!menu)
        return;
    auto wide = [](const std::string &s) {
        int size = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
        std::wstring result(size, L' ');
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, result.data(), size);
        return result;
    };
    menuItems.clear();
    for (const auto &group : e.uiModel_.menus()) {
        auto popup = CreatePopupMenu();
        for (auto item : group.items) {
            if (item.separator) {
                AppendMenuW(popup, MF_SEPARATOR, 0, nullptr);
                continue;
            }
            auto title = tr(item.label);
            if (auto *action = e.actionRegistry_.find_command(item.command, item.target))
                item.shortcut = e.binding_label(action->id);
            if (!item.shortcut.empty())
                title += "\t" + item.shortcut;
            AppendMenuW(popup, item.enabled ? MF_STRING : MF_GRAYED, menuBase + menuItems.size(),
                        wide(title).c_str());
            menuItems.push_back(std::move(item));
        }
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(popup),
                    wide(tr(group.label)).c_str());
    }
    auto old = GetMenu(hwnd);
    if (SetMenu(hwnd, menu)) {
        if (old)
            DestroyMenu(old);
        menuLanguage = language.language();
        menuRevision = e.preferencesRevision_;
        DrawMenuBar(hwnd);
    } else
        DestroyMenu(menu);
#endif
}
bool EditorView::menu_command(std::uint32_t id, World &world) {
    if (id < menuBase || id - menuBase >= menuItems.size())
        return false;
    const auto item = menuItems[id - menuBase];
    bindingCapture.clear();
    finish(false);
    if (item.enabled)
        e.execute_command(item.command, item.target, world);
    return true;
}
void EditorView::shutdown(render::Renderer *renderer) {
    if (renderer) {
        for (auto &view : views)
            view.release(*renderer);
        surface.release(*renderer);
    }
#ifdef SHINKOU_PLATFORM_WINDOWS
    auto window = static_cast<HWND>(e.nativeWindow_);
    if (!menuLanguage.empty() && IsWindow(window)) {
        auto menu = GetMenu(window);
        if (SetMenu(window, nullptr) && menu)
            DestroyMenu(menu);
    }
#endif
}
void EditorView::text(Box r, std::string_view s, Color color, ui::TextAlign align, float size) {
    if (s.empty() || r.width <= 0 || r.height <= 0)
        return;
    canvas.text(r, s, color, size > 0 ? size : font, {}, align, ui::TextOverflow::Ellipsis);
    ++texts;
}
void EditorView::control(Box r, std::string id, Click action) {
    float right = std::min(r.right(), clip.right()), bottom = std::min(r.bottom(), clip.bottom());
    r.x = std::max(r.x, clip.x);
    r.y = std::max(r.y, clip.y);
    r.width = right - r.x;
    r.height = bottom - r.y;
    if (r.width <= 0 || r.height <= 0)
        return;
    if (qaEnabled)
        qa[id] = r;
    controls.push_back({r, std::move(id), std::move(action)});
}
// Glyphs use the same logical coordinates and semantic colors as the labels.
// The text remains the accessible, localized description of each action.
void EditorView::symbol(Box r, std::string_view id, Color ink) {
    const float x = r.x, y = r.y + (r.height - 16) * .5f;
    const auto line = [&](float x0, float y0, float x1, float y1, float weight = 1.35f) {
        canvas.line({x + x0, y + y0}, {x + x1, y + y1}, ink, weight);
    };
    const auto bar = [&](float l, float t, float w, float h) {
        canvas.rect({x + l, y + t, w, h}, ink, .7f);
    };
    if (id == "toolbar.play" || id == "toolbar.step") {
        if (id == "toolbar.play" && e.uiModel_.playing())
            bar(3, 3, 10, 10);
        else {
            line(3, 2, 3, 14);
            line(3, 2, 12, 8);
            line(12, 8, 3, 14);
            if (id == "toolbar.step")
                bar(13, 2, 1.7f, 12);
        }
    } else if (id == "toolbar.pause") {
        bar(4, 2, 3, 12);
        bar(10, 2, 3, 12);
    } else if (id == "toolbar.undo" || id == "toolbar.redo") {
        bool undo = id == "toolbar.undo";
        float a = undo ? 2 : 14, b = undo ? 6 : 10, d = undo ? 13 : 3;
        line(b, 2, a, 6);
        line(a, 6, b, 10);
        line(a, 6, 8, 6);
        line(8, 6, d, 8);
        line(d, 8, d, 13);
    } else if (id == "toolbar.save") {
        canvas.border({x + 2, y + 2, 12, 12}, ink, 1.35f);
        bar(5, 2, 6, 4);
        canvas.border({x + 5, y + 9, 6, 5}, ink, 1.1f);
    } else if (id == "viewport" || id == "mesh") {
        line(8, 1, 14, 4.5f);
        line(14, 4.5f, 8, 8);
        line(8, 8, 2, 4.5f);
        line(2, 4.5f, 8, 1);
        line(2, 4.5f, 2, 11);
        line(14, 4.5f, 14, 11);
        line(2, 11, 8, 15);
        line(14, 11, 8, 15);
        line(8, 8, 8, 15);
    } else if (id == "camera") {
        canvas.border({x + 1, y + 4, 9, 8}, ink, 1.3f);
        line(10, 7, 15, 4);
        line(15, 4, 15, 12);
        line(15, 12, 10, 9);
    } else if (id == "game") {
        canvas.border({x + 1.5f, y + 2.5f, 13, 9}, ink, 1.3f);
        bar(5, 13, 6, 1.5f);
        bar(7, 11, 2, 2);
    } else if (id == "assets") {
        canvas.border({x + 1.5f, y + 4.5f, 13, 9}, ink, 1.3f);
        bar(1, 2, 6, 2);
    } else if (id == "console") {
        line(2, 4, 6, 8);
        line(6, 8, 2, 12);
        bar(8, 11, 6, 1.5f);
    } else if (id == "hierarchy") {
        bar(1, 1, 5, 5);
        bar(10, 4, 5, 4);
        bar(10, 11, 5, 4);
        line(3, 4, 3, 13);
        line(3, 6, 10, 6);
        line(3, 13, 10, 13);
    } else if (id == "inspector" || id == "settings") {
        for (int i = 0; i < 3; ++i) {
            line(1, 3 + i * 5, 15, 3 + i * 5);
            bar(i == 1 ? 9 : 4, 1 + i * 5, 3, 4);
        }
    } else if (id == "profiler") {
        bar(2, 9, 3, 5);
        bar(7, 3, 3, 11);
        bar(12, 6, 3, 8);
    } else if (id == "commands") {
        canvas.border({x + 1.5f, y + 1.5f, 10, 10}, ink, 1.3f);
        line(11, 11, 15, 15);
    } else {
        canvas.border({x + 2, y + 2, 12, 12}, ink, 1.25f);
        bar(4, 5, 8, 1);
        bar(4, 9, 5, 1);
    }
}
void EditorView::button(Box r, std::string id, std::string title, Click action, bool selected,
                        bool enabled) {
    if (r.width <= 0 || r.height <= 0 || r.bottom() <= clip.y || r.y >= clip.bottom())
        return;
    const bool hover = enabled && r.contains(mouse);
    const bool primary = id == "toolbar.play" && !selected;
    const bool destructive = id == "delete.yes" || id == "assets.delete";
    const bool glyph =
        r.width >= 61 && (id == "toolbar.play" || id == "toolbar.step" || id == "toolbar.pause" ||
                          id == "toolbar.save" || id == "toolbar.undo" || id == "toolbar.redo");
    const auto bg = primary    ? c.accent
                    : selected ? c.selected
                    : hover    ? (pressed == id ? c.selected : c.raised)
                               : c.panel;
    const auto ink = primary ? c.onAccent : !enabled ? c.dim : destructive ? c.danger : c.fg;
    canvas.rect(r, bg, 4);
    if (focus == id || selected || (primary && hover))
        canvas.border(r, selected ? c.accent : primary ? c.onAccent : c.dim, 1 / scale, 4);
    if (glyph)
        symbol({r.x + 8, r.y, 16, r.height}, id, ink);
    const float indent = glyph ? 25 : 2;
    text({r.x + indent, r.y, r.width - indent - (glyph ? 5 : 2), r.height}, title, ink,
         ui::TextAlign::Center, glyph ? std::min(14.f, font) : font);
    if (enabled)
        control(r, std::move(id), std::move(action));
}
void EditorView::command(Box r, std::string id, std::string title, EditorCommand cmd,
                         std::string target, bool selected) {
    button(
        r, std::move(id), std::move(title),
        [this, cmd, target = std::move(target)](World &w) { e.execute_command(cmd, target, w); },
        selected);
}
void EditorView::field(Box r, std::string id, std::string value, Setter setter, bool live,
                       std::string hint) {
    const bool active = edit.id == id;
    canvas.rect(r, active && edit.selected ? c.selected : c.window, 3);
    if (active || r.contains(mouse) || c.window == c.panel)
        canvas.border(r, active ? (edit.invalid ? c.warning : c.accent) : c.line, active ? 1.5f : 1,
                      3);
    auto shown = active ? edit.text : value;
    const bool empty = shown.empty() && !active;
    if (active) {
        if (edit.invalid)
            shown += "  !";
        else if (!edit.selected)
            shown.insert(std::min(edit.cursor, shown.size()), "|");
    }
    const bool axis = !active && r.width >= 44 && scrubs.count(id) != 0;
    text({r.x + 5, r.y, r.width - (axis ? 19 : 9), r.height}, empty ? hint : shown,
         empty ? c.dim : c.fg);
    control(r, id, [this, id, value = std::move(value), setter = std::move(setter), live](World &) {
        if (edit.id != id)
            edit = {id, value, value, setter, live};
        else
            edit.selected = false;
    });
}
float EditorView::scrolling(std::string id, Box r, float content) {
    auto &s = scroll[id];
    s.rect = r;
    s.limit = std::max(0.f, content - r.height);
    s.offset = std::clamp(s.offset, 0.f, s.limit);
    return s.offset;
}
void EditorView::scrollbars(bool popup) {
    for (auto &[id, s] : scroll) {
        if ((id == "commands") != popup)
            continue;
        s.thumb = {};
        auto r = s.rect;
        if (r.height <= 1 || r.width <= 10 || s.limit <= 0)
            continue;
        const float h =
            std::min(r.height, std::max(18.f, r.height * r.height / (s.limit + r.height)));
        Box track{r.right() - 9, r.y, 9, r.height};
        s.thumb = {track.x, r.y + (r.height - h) * s.offset / s.limit, track.width, h};
        bool hot = track.contains(mouse) || scrollDrag == id;
        const float width = hot ? 6.f : 3.f;
        canvas.rect({track.right() - width - 1, s.thumb.y, width, h},
                    scrollDrag == id ? c.accent
                    : hot            ? c.dim
                                     : c.line,
                    width * .5f);
        control(track, "scroll:" + id, {});
        if (qaEnabled)
            qa["thumb:" + id] = s.thumb;
    }
}
void EditorView::change_scale(float value) {
    if (!std::isfinite(value))
        return;
    e.layout_.uiScale = std::clamp(value, .5f, 3.f);
    e.styleConfig_.uiScale = e.layout_.uiScale;
    e.settingsDirty_ = true;
}
void EditorView::toolbar(float width) {
    canvas.rect({0, 0, width, 42}, c.raised);
    const auto &m = e.uiModel_;
    float x = 8;
    auto tool = [&](float w, std::string id, std::string name, EditorCommand cmd,
                    bool active = false) {
        command({x, 7, w, 28}, std::move(id), std::move(name), cmd, {}, active);
        x += w + 4;
    };
    if (width >= 700) {
        tool(72, "toolbar.save", tr("Save"), EditorCommand::SaveScene);
        tool(70, "toolbar.undo", tr("Undo"), EditorCommand::Undo);
        tool(70, "toolbar.redo", tr("Redo"), EditorCommand::Redo);
    }
    const float unit = std::min(width > 620 ? 74.f : 54.f, std::max(1.f, (width - 24) / 3));
    const float center = width * .5f - (unit * 3 + 8) * .5f;
    if (center - x > 125) {
        const auto slash = e.scenePath_.find_last_of("/\\");
        const auto sceneName = e.scenePath_.substr(slash == std::string::npos ? 0 : slash + 1);
        canvas.rect({x + 8, 12, 1 / scale, 18}, c.line);
        text({x + 20, 7, center - x - 28, 28}, sceneName + (e.sceneDirty_ ? "  *" : ""),
             e.sceneDirty_ ? c.warning : c.dim);
    }
    x = std::max(x, center);
    tool(unit, "toolbar.play", m.playing() ? tr("Stop") : tr("Play"), EditorCommand::Play,
         m.playing());
    tool(unit, "toolbar.pause", tr("Pause"), EditorCommand::Pause, m.paused());
    tool(unit, "toolbar.step", tr("Step"), EditorCommand::Step);
    float right = width - 8;
    auto panelButton = [&](const char *id, std::string name, float w) {
        if (right - w < x)
            return;
        right -= w;
        button(
            {right, 7, w, 28}, std::string("toolbar.") + id, name,
            [this, id](World &) { e.set_panel_visible(id, !e.panel_visible(id)); },
            e.panel_visible(id));
        right -= 5;
    };
    panelButton("settings", tr("Settings"), 68);
    panelButton("profiler", label("Profiler", "性能"), 70);
    panelButton("render-graph", label("Render graph", "渲染图"), 98);
    if (right - x > 100)
        button({right - 100, 7, 100, 28}, "commands", label("Commands", "命令搜索"),
               [this](World &) { e.commandSearchRequested_ = true; });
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
        text({x, y, w, row}, label("High contrast keeps system colors", "高对比度主题使用固定配色"),
             c.dim);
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
        const float stride = w / std::size(colors);
        for (size_t i = 0; i < std::size(colors); ++i) {
            const auto rgb = colors[i];
            Box b{x + i * stride, y, stride - 4, row};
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
    text({x, y, w * .28f, row}, label("UI scale", "界面缩放"), c.dim);
    const float part = w * .72f / 4;
    for (int i = 0; i < 4; ++i) {
        float factor = 1.f + .25f * i;
        button(
            {x + w * .28f + i * part, y, part - 2, row},
            "appearance.zoom:" + std::to_string(100 + 25 * i), std::to_string(100 + 25 * i) + "%",
            [this, factor](World &) { change_scale(factor); },
            std::abs(e.layout_.uiScale - factor) < .001f);
    }
    y += row + 4;
    auto option = [&](const char *id, std::string title, bool EditorLayoutState::*member) {
        button(
            {x, y, w, row}, id, std::move(title),
            [this, member](World &) {
                e.layout_.*member = !(e.layout_.*member);
                e.sync_layout_to_style();
                e.settingsDirty_ = true;
            },
            e.layout_.*member);
        y += row + 3;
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
void EditorView::draw(render::Renderer &renderer, World &world, Seconds dt, FrameIndex frame) {
    if (e.panel_visible("profiler") || e.panel_visible("render-graph"))
        sampleElapsed += std::max(0.f, float(dt));
    else {
        sampleElapsed = 1;
        freezeMetrics = false;
        sampled = false;
        intervalBytes = sampleFrames = 0;
    }
    scale = e.ui_dpi_scale();
    const float w = e.displayWidth_ / scale, h = e.displayHeight_ / scale;
    if (lastWidth != w || lastHeight != h || lastDpi != scale) {
        ui::ui_performance().workload(ui::UiWorkload::Resize);
        lastWidth = w;
        lastHeight = h;
        lastDpi = scale;
    }
    if (w < 1 || h < 1)
        return;
    language.set_language(e.layout_.language);
    update_menu();
    const auto *theme = e.themeRegistry_.active();
    auto token = [&](const char *name) {
        if (e.layout_.theme != "high-contrast") {
            const auto &colors = e.styleConfig_.themeOverride.colors;
            if (auto it = colors.find(name); it != colors.end())
                return it->second;
        }
        const auto *v = theme ? theme->color(name) : nullptr;
        return v ? *v : Color{};
    };
    c = {token("background"), token("surface"),    token("surface-elevated"), token("border"),
         token("text"),       token("text-muted"), token("accent"),           token("selection"),
         token("on-accent"),  token("warning"),    token("success"),          token("danger")};
    if (e.layout_.theme != "high-contrast" && e.styleConfig_.themeOverride.colors.count("accent")) {
        const Color white{1, 1, 1}, black{0, 0, 0};
        c.onAccent = ui::contrast_ratio(white, c.accent) > ui::contrast_ratio(black, c.accent)
                         ? white
                         : black;
        const auto mix = [](Color a, Color b, float f) {
            return Color{a.r + (b.r - a.r) * f, a.g + (b.g - a.g) * f, a.b + (b.b - a.b) * f};
        };
        c.selected = mix(c.panel, c.accent, .32f);
        if (!ui::check_contrast(c.fg, c.selected).passes)
            c.selected = mix(c.panel, c.accent, .16f);
    }
    font = std::clamp(e.styleConfig_.fontSize - 2, 11.f, 18.f);
    row = std::max(font + 8, e.layout_.compactControls ? 22.f : 26.f);
    canvas.clear();
    canvas.set_dpi_scale(scale);
    controls.clear();
    qa.clear();
    stats = {};
    stats.qaEnabled = qaEnabled;
    stats.sceneCandidates = e.modelSceneInstances_.size();
    texts = visibleAssets = 0;
    scene = {};
    handles.clear();
    scrubs.clear();
    for (auto &s : scroll)
        s.second.rect = {};
    const float top = e.layout_.showToolbar ? 42 : 0, bottom = e.layout_.showStatusBar ? 24 : 0;
    area = {0, top, w, std::max(0.f, h - top - bottom)};
    options.tabBarHeight = 30;
    options.tabWidth = 112;
    options.splitterThickness = 4;
    options.splitterHitSlop = 1;
    DockLayoutResult layout;
    {
        ui::UiTimer timer(ui::UiStage::Layout);
        layout = e.dockWorkspace_.layout(area, options);
    }
    {
        ui::UiTimer timer(ui::UiStage::Paint);
        clip = {0, 0, w, h};
        canvas.rect(clip, c.window);
        if (top)
            toolbar(w);
        if (top)
            canvas.rect({0, top - 1 / scale, w, 1 / scale}, c.line);
        for (const auto &tab : layout.tabs) {
            const auto r = rect(tab.rect);
            if (tab.active || r.contains(mouse))
                canvas.rect(r, tab.active ? c.panel : c.raised);
            if (tab.active)
                canvas.rect({r.x, r.y, r.width, 2}, c.accent);
            const bool icon = r.width >= 96 && (language.is_chinese() || tab.title.size() <= 9);
            if (icon)
                symbol({r.x + 9, r.y, 16, r.height}, tab.panelId, tab.active ? c.fg : c.dim);
            const float inset = icon ? 31 : 7;
            text({r.x + inset, r.y, r.width - inset - 4, r.height}, tr(tab.title),
                 tab.active ? c.fg : c.dim);
            control(r, "tab:" + tab.panelId,
                    [this, id = tab.panelId](World &) { e.dockWorkspace_.activate_tab(id); });
        }
        for (const auto &p : layout.panels)
            if (p.renderable)
                panel(p, renderer, world, dt, frame);
        for (const auto &bar : layout.splitters)
            if (rect(bar.hitZone).contains(mouse))
                canvas.rect(rect(bar.bar), c.accent);
        for (const auto &bar : layout.splitters) {
            if (c.panel == c.raised || c.window == c.panel) {
                auto b = rect(bar.bar);
                if (b.width > b.height)
                    b.height = 1 / scale;
                else
                    b.width = 1 / scale;
                canvas.rect(b, c.line);
            }
        }
        scrollbars(false);
        if (bottom) {
            canvas.rect({0, h - bottom, w, bottom}, c.raised);
            canvas.rect({10, h - 14, 6, 6}, c.success, 3);
            text({24, h - bottom, w - 240, bottom}, e.lastStatus_, c.dim, ui::TextAlign::Start,
                 font - 1);
            auto api = renderer.capabilities().api;
            std::string backend = api == render::BackendApi::DirectX11   ? "D3D11"
                                  : api == render::BackendApi::DirectX12 ? "D3D12"
                                  : api == render::BackendApi::Vulkan    ? "Vulkan"
                                                                         : "Null";
            text({w - 210, h - bottom, 198, bottom},
                 backend + "    " + framebuffer_size() + "    " +
                     std::to_string(int(std::lround(scale * 100))) + "%",
                 c.dim, ui::TextAlign::End, font - 1);
        }
        if (!bindingCapture.empty() &&
            std::none_of(controls.begin(), controls.end(), [&](const Control &item) {
                return item.id == "settings.binding:" + bindingCapture;
            }))
            bindingCapture.clear();
        if (e.commandSearchRequested_ || showCommands) {
            commands(w, h);
            scrollbars(true);
        }
        stats.qaRegions = qa.size();
    }
    if (!surface.submit(renderer, canvas, unsigned(e.displayWidth_), unsigned(e.displayHeight_)) &&
        !e.uiPresentationWarningEmitted_) {
        e.uiPresentationWarningEmitted_ = true;
        e.push_console("Editor composite failed: " + renderer.last_error());
    }
    stats.uploadBytes = surface.uploaded_bytes();
    stats.uploadRegions = surface.patches();
}
void EditorView::panel(const DockPanelLayout &p, render::Renderer &r, World &w, Seconds dt,
                       FrameIndex frame) {
    auto box = rect(p.rect);
    const auto &id = p.panelId;
    if (box.width <= 0 || box.height <= 0)
        return;
    auto old = clip;
    canvas.begin_clip(box);
    canvas.rect(box, c.panel);
    if (p.tabIndex == kDockNoIndex) {
        canvas.rect({box.x, box.y, box.width, 30}, c.raised);
        canvas.rect({box.x, box.y + 30 - 1 / scale, box.width, 1 / scale}, c.line);
        symbol({box.x + 10, box.y, 16, 30}, id, c.dim);
        text({box.x + 33, box.y, box.width - 41, 30}, tr(p.title), c.fg);
        if (id == "hierarchy" && box.width > 150)
            text({box.right() - 76, box.y, 64, 30}, std::to_string(w.object_count()), c.dim,
                 ui::TextAlign::End, font - 1);
        box.y += 30;
        box.height -= 30;
    }
    if (box.height > 0) {
        clip = box;
        canvas.begin_clip(box);
        if (id == "hierarchy")
            tree(box);
        else if (id == "viewport" || id == "game")
            viewport_panel(box, id == "game", r, w, dt);
        else if (id == "inspector")
            inspector(box);
        else if (id == "assets")
            assets(box);
        else if (id == "media")
            preview(box);
        else {
            auto it = std::find_if(e.panels_.begin(), e.panels_.end(),
                                   [&](const auto &v) { return v.id == id; });
            if (it != e.panels_.end() && it->draw) {
                auto callback = it->draw;
                EditorPanelContext context{r, w, e.uiModel_, e.layout_, frame, dt, &canvas, box};
                callback(context);
            } else
                tools(box, id, r);
        }
        canvas.end_clip();
    }
    clip = old;
    canvas.end_clip();
}
} // namespace shinkou::editor
