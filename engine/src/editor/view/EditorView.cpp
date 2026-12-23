#include "EditorView.h"
#include "shinkou/ui/Performance.h"
#include <algorithm>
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
void EditorView::button(Box r, std::string id, std::string title, Click action, bool selected,
                        bool enabled) {
    const bool hover = enabled && r.contains(mouse);
    const bool primary = id == "toolbar.play" && !selected;
    const auto bg = primary    ? c.accent
                    : selected ? c.selected
                    : hover    ? (pressed == id ? c.selected : c.raised)
                               : c.panel;
    canvas.rect(r, bg, 3);
    if (focus == id || selected)
        canvas.border(r, selected ? c.accent : c.dim, 1 / scale, 3);
    text({r.x + 2, r.y, r.width - 4, r.height}, title,
         primary   ? c.onAccent
         : enabled ? c.fg
                   : c.dim,
         ui::TextAlign::Center);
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
    text({r.x + 6, r.y, r.width - 10, r.height}, empty ? hint : shown, empty ? c.dim : c.fg);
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
    if (s.limit > 0) {
        float h = std::max(10.f, r.height * r.height / content);
        canvas.rect({r.right() - 4, r.y + (r.height - h) * s.offset / s.limit, 3, h}, c.line, 1);
    }
    return s.offset;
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
    if (width >= 670) {
        tool(62, "toolbar.save", tr("Save"), EditorCommand::SaveScene);
        tool(54, "toolbar.undo", tr("Undo"), EditorCommand::Undo);
        tool(54, "toolbar.redo", tr("Redo"), EditorCommand::Redo);
    }
    x = std::max(x, width * .5f - 95);
    tool(66, "toolbar.play", m.playing() ? tr("Stop") : tr("Play"), EditorCommand::Play,
         m.playing());
    tool(58, "toolbar.pause", tr("Pause"), EditorCommand::Pause, m.paused());
    tool(54, "toolbar.step", tr("Step"), EditorCommand::Step);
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
void EditorView::draw(render::Renderer &renderer, World &world, Seconds dt, FrameIndex frame) {
    scale = e.ui_dpi_scale();
    const float w = e.displayWidth_ / scale, h = e.displayHeight_ / scale;
    if (area.width != w)
        ui::ui_performance().workload(ui::UiWorkload::Resize);
    if (w < 1 || h < 1)
        return;
    language.set_language(e.layout_.language);
    update_menu();
    const auto *theme = e.themeRegistry_.active();
    auto token = [&](const char *name) {
        const auto *v = theme ? theme->color(name) : nullptr;
        return v ? *v : Color{};
    };
    c = {token("background"), token("surface"),    token("surface-elevated"), token("border"),
         token("text"),       token("text-muted"), token("accent"),           token("selection"),
         token("on-accent"),  token("warning"),    token("success")};
    font = std::clamp(e.styleConfig_.fontSize - 2, 11.f, 18.f);
    row = std::max(font + 8, e.layout_.compactControls ? 22.f : 26.f);
    canvas.clear();
    canvas.set_dpi_scale(scale);
    controls.clear();
    qa.clear();
    stats = {};
    stats.qaEnabled = qaEnabled;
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
            text({r.x + 10, r.y, r.width - 20, r.height}, tr(tab.title), tab.active ? c.fg : c.dim);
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
                 backend + "    " + framebuffer_size() + "    " + std::to_string(int(scale * 100)) +
                     "%",
                 c.dim, ui::TextAlign::End, font - 1);
        }
        if (!bindingCapture.empty() &&
            std::none_of(controls.begin(), controls.end(), [&](const Control &item) {
                return item.id == "settings.binding:" + bindingCapture;
            }))
            bindingCapture.clear();
        if (e.commandSearchRequested_ || showCommands)
            commands(w, h);
        stats.qaRegions = qa.size();
    }
    if (!surface.submit(renderer, canvas, unsigned(e.displayWidth_), unsigned(e.displayHeight_)) &&
        !e.uiPresentationWarningEmitted_) {
        e.uiPresentationWarningEmitted_ = true;
        e.push_console("Editor composite failed: " + renderer.last_error());
    }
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
        text({box.x + 12, box.y, box.width - 24, 30}, tr(p.title), c.fg);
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
