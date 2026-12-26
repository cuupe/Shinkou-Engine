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
void EditorView::update_menu() {
#ifdef SHINKOU_PLATFORM_WINDOWS
    auto hwnd = static_cast<HWND>(e.nativeWindow_);
    if (!hwnd || (menuLanguage == language.language() && menuRevision == e.preferencesRevision_ &&
                  exampleCount == e.examples_.size() && menuPlaying == e.uiModel_.playing() &&
                  menuPaused == e.uiModel_.paused()))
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
    menuPlaying = e.uiModel_.playing();
    menuPaused = e.uiModel_.paused();
    for (const auto &group : e.uiModel_.menus()) {
        auto popup = CreatePopupMenu();
        for (auto item : group.items) {
            if (item.separator) {
                AppendMenuW(popup, MF_SEPARATOR, 0, nullptr);
                continue;
            }
            if (item.command == EditorCommand::Pause)
                item.enabled = menuPlaying;
            if (item.command == EditorCommand::Step)
                item.enabled = menuPlaying && menuPaused;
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
    if (!e.examples_.empty()) {
        auto popup = CreatePopupMenu();
        for (const auto &example : e.examples_) {
            AppendMenuW(popup, MF_STRING, menuBase + menuItems.size(), wide(example.name).c_str());
            menuItems.push_back(
                {"example." + example.id, example.name, {}, example.id, EditorCommand::None});
        }
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(popup),
                    wide(label("Examples", "示例场景")).c_str());
    }
    auto old = GetMenu(hwnd);
    if (SetMenu(hwnd, menu)) {
        if (old)
            DestroyMenu(old);
        menuLanguage = language.language();
        menuRevision = e.preferencesRevision_;
        exampleCount = e.examples_.size();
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
    if (item.id.rfind("example.", 0) == 0)
        return e.open_example(item.target, world);
    if (item.enabled)
        e.execute_command(item.command, item.target, world);
    return true;
}
void EditorView::shutdown(render::Renderer *renderer) {
    for (auto &tool : toolViews)
        tool.reset();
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
    if (id == "toolbar.play") {
        if (id == "toolbar.play" && e.uiModel_.playing())
            bar(3, 3, 10, 10);
        else {
            line(3, 2, 3, 14);
            line(3, 2, 12, 8);
            line(12, 8, 3, 14);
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
void EditorView::checkbox(Box value, std::string id, std::string title, Click action,
                          bool checked) {
    if (!title.empty()) {
        if (value.contains(mouse))
            canvas.rect(value, c.raised, 2);
        text({value.x, value.y, value.width - 28, value.height}, title, c.fg);
    }
    Box check{title.empty() ? value.x + 2 : value.right() - 20, value.y + (value.height - 14) / 2,
              14, 14};
    canvas.rect(check, checked ? c.accent : c.window, 2);
    if (value.contains(mouse) || !checked)
        canvas.border(check, c.dim, 1 / scale);
    if (checked) {
        canvas.line({check.x + 3, check.y + 7}, {check.x + 6, check.y + 10}, c.onAccent, 1.6f);
        canvas.line({check.x + 6, check.y + 10}, {check.x + 11, check.y + 4}, c.onAccent, 1.6f);
    }
    control(value, std::move(id), std::move(action));
}
void EditorView::button(Box r, std::string id, std::string title, Click action, bool selected,
                        bool enabled) {
    if (r.width <= 0 || r.height <= 0 || r.bottom() <= clip.y || r.y >= clip.bottom())
        return;
    const bool hover = enabled && r.contains(mouse);
    const bool primary = (id == "toolbar.play" && !selected) || id == "settings.save";
    const bool fieldAction = id.rfind("field:", 0) == 0 || id.rfind("settings.binding:", 0) == 0;
    const bool segment = toolId == "settings" &&
                         (id.rfind("settings.", 0) == 0 || id.rfind("backend.", 0) == 0 ||
                          id.rfind("appearance.zoom:", 0) == 0) &&
                         !fieldAction && id.rfind("settings.unbind:", 0) != 0 && !primary;
    const bool outlined = fieldAction || id == "component.add" || segment ||
                          id.rfind("general:", 0) == 0 || id == "profiler.hold" ||
                          id == "profiler.budget" || id == "profiler.export" ||
                          id == "camera.look-button" || id == "appearance.reset";
    const bool hot = hover && !primary;
    const bool destructive = id == "delete.yes" || id == "assets.delete";
    const bool glyph =
        r.width >= 61 && (id == "toolbar.play" || id == "toolbar.pause" || id == "toolbar.save" ||
                          id == "toolbar.undo" || id == "toolbar.redo");
    const auto bg = primary                                ? c.accent
                    : (selected || (hot && pressed == id)) ? c.selected
                    : hot                                  ? c.raised
                    : (fieldAction || segment)             ? c.window
                                                           : c.panel;
    auto ink = primary ? c.onAccent : !enabled ? c.dim : destructive ? c.danger : c.fg;
    if (!enabled && !(c.window == c.panel))
        ink = {.56f * c.panel.r + .44f * ink.r, .56f * c.panel.g + .44f * ink.g,
               .56f * c.panel.b + .44f * ink.b};
    const bool toggle = id == "viewport.grid" || id == "viewport.snapping";
    if (toggle) {
        if (hot)
            canvas.rect(r, c.raised, 3);
        const float size = 7;
        Box marker{r.x + 3, r.y + (r.height - size) / 2, size, size};
        if (selected)
            canvas.rect(marker, c.accent, 2);
        else
            canvas.border(marker, c.dim, 1 / scale);
        text({r.x + 11, r.y, r.width - 11, r.height}, title, selected || hot ? c.fg : c.dim,
             ui::TextAlign::Center, std::min(font, 13.f));
        control(r, std::move(id), std::move(action));
        return;
    }
    if (primary || selected || hot || outlined)
        canvas.rect(r, bg, 3);
    if ((primary && hover) || (outlined && !selected) || (selected && c.panel == c.window))
        canvas.border(r, primary ? c.onAccent : selected ? c.accent : c.line, 1 / scale);
    if (selected && !primary && (!segment || c.panel == c.window))
        canvas.rect({r.x + 4, r.bottom() - 2 / scale, r.width - 8, 2 / scale}, c.accent);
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
    if (active || r.contains(mouse) || c.window == c.panel || id == "settings.search")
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
void EditorView::toolbar(float w) {
    const auto &model = e.uiModel_;
    const bool running = model.playing();
    const float pad = 10, unit = std::min(86.f, w * .34f);
    const float center = (w - unit) * .5f;
    const auto slash = e.scenePath_.find_last_of("/\\");
    const auto name = e.scenePath_.substr(slash == std::string::npos ? 0 : slash + 1);
    canvas.rect({0, 0, w, 42}, c.panel);
    float x = pad;
    if (center > 322) {
        const float span = std::min(215.f, center - 242);
        symbol({x + 4, 0, 16, 42}, "viewport", c.dim);
        text({x + 28, 0, span - 32, 42}, name + (e.sceneDirty_ ? "  *" : ""),
             e.sceneDirty_ ? c.warning : c.fg);
        x += span;
        canvas.rect({x, 11, 1 / scale, 20}, c.line);
        x += 10;
    }
    auto action = [&](const char *id, const char *title, const char *key, float size) {
        if (x + size > center - 6)
            return;
        const bool enabled = e.activeWorld_ && e.can_execute_action(key, *e.activeWorld_);
        button(
            {x, 7, size, 28}, id, tr(title),
            [this, key](World &world) { e.execute_action(key, world); }, false, enabled);
        x += size + 3;
    };
    action("toolbar.save", "Save", "scene.save", 68);
    action("toolbar.undo", "Undo", "edit.undo", 68);
    action("toolbar.redo", "Redo", "edit.redo", 68);
    command({center, 7, unit, 28}, "toolbar.play", running ? tr("Stop") : label("Run", "运行"),
            EditorCommand::Play, {}, running);
    float right = center + unit + 8;
    if (running && right + 76 <= w) {
        command({right, 7, 76, 28}, "toolbar.pause", model.paused() ? tr("Resume") : tr("Pause"),
                EditorCommand::Pause, {}, model.paused());
        right += 82;
    }
    const float search = std::min(232.f, w - right - 2 * pad);
    if (search > 100) {
        Box box{w - pad - search, 7, search, 28};
        canvas.rect(box, c.window, 3);
        if (box.contains(mouse) || showCommands || c.window == c.panel)
            canvas.border(box, showCommands ? c.accent : c.line, 1 / scale);
        symbol({box.x + 9, 7, 16, 28}, "commands", c.dim);
        const auto chord = e.binding_label("editor.commands");
        bool hint = search >= 208 && !chord.empty();
        text({box.x + 33, 7, search - (hint ? 135 : 40), 28}, label("Commands", "搜索命令"), c.dim);
        if (hint)
            text({box.right() - 101, 7, 90, 28}, chord, c.dim, ui::TextAlign::End, 11);
        control(box, "commands", [this](World &) { e.commandSearchRequested_ = true; });
    }
}
void EditorView::begin_canvas(float dpi) {
    language.set_language(e.layout_.language);
    scale = dpi;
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
    ranges.clear();
    for (auto &s : scroll)
        s.second.rect = {};
}
void EditorView::draw(render::Renderer &renderer, World &world, Seconds dt, FrameIndex frame) {
    if (e.panel_visible("render-graph"))
        sampleElapsed += std::max(0.f, float(dt));
    else
        sampleElapsed = 1;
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
    begin_canvas(scale);
    if (e.scenePreview_) {
        e.scenePreview_->update(world, e.viewportController_, dt, e.uiModel_.playing(),
                                e.uiModel_.paused());
    }
    previewTarget = {};
    gameDebugRect = {};
    gameUiVisible = false;
    update_menu();
    const float top = e.layout_.showToolbar ? 42 : 0, bottom = e.layout_.showStatusBar ? 24 : 0;
    area = {0, top, w, std::max(0.f, h - top - bottom)};
    options.tabBarHeight = 30;
    options.tabWidth = language.is_chinese() ? 106 : 125;
    options.splitterThickness = 3;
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
            const bool icon = r.width >= 86 && (language.is_chinese() || tab.title.size() <= 9);
            if (icon)
                symbol({r.x + 9, r.y, 16, r.height}, tab.panelId, tab.active ? c.fg : c.dim);
            const float inset = icon ? 31 : 7;
            text({r.x + inset, r.y, r.width - inset - 4, r.height},
                 tab.panelId == "viewport" ? label("Scene", "场景") : tr(tab.title),
                 tab.active ? c.fg : c.dim);
            control(r, "tab:" + tab.panelId,
                    [this, id = tab.panelId](World &) { e.dockWorkspace_.activate_tab(id); });
        }
        for (const auto &p : layout.panels)
            if (p.renderable)
                panel(p, renderer, world, dt, frame);
        if (!gameUiVisible)
            gameUi.cancel_input();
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
            auto status = e.lastStatus_;
            if (status.empty() || status.rfind("AssetSystem manifest ready", 0) == 0 ||
                status.rfind("Layout loaded", 0) == 0 || status == "Simulation stopped")
                status = label("Ready", "就绪");
            if (status == "Simulation running")
                status = label("Running", "模拟运行中");
            if (status == "Simulation paused")
                status = label("Paused", "模拟已暂停");
            const bool error = status.find("failed") != std::string::npos ||
                               status.find("error") != std::string::npos;
            canvas.rect({10, h - 14, 6, 6},
                        error                  ? c.danger
                        : e.uiModel_.playing() ? c.success
                                               : c.dim,
                        3);
            text({24, h - bottom, w - 240, bottom}, status, error ? c.danger : c.dim,
                 ui::TextAlign::Start, font - 1);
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
        if (!choiceField.empty())
            choices_popup({0, 0, w, h});
        if (e.commandSearchRequested_ || showCommands) {
            commands(w, h);
            scrollbars(true);
        }
        stats.qaRegions = qa.size();
    }
    const bool custom = e.scenePreview_ && e.scenePreview_->active();
    const bool debug = gameDebugRect.width > 0 && !showCommands && choiceField.empty();
    if (e.gameOverlay_)
        e.gameOverlay_(renderer, e.nativeWindow_, debug && !custom ? gameDebugRect : Box{},
                       debugCollapsed);
    if (custom)
        e.scenePreview_->game_ui(renderer, e.nativeWindow_, gameDebugRect, debug, debugCollapsed);
    if (!surface.submit(renderer, canvas, unsigned(e.displayWidth_), unsigned(e.displayHeight_)) &&
        !e.uiPresentationWarningEmitted_) {
        e.uiPresentationWarningEmitted_ = true;
        e.push_console("Editor composite failed: " + renderer.last_error());
    }
    stats.uploadBytes = surface.uploaded_bytes();
    stats.uploadRegions = surface.patches();
    draw_tools(dt);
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
