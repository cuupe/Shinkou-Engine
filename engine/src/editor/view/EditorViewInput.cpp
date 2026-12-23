#include "EditorView.h"
#include "shinkou/ui/Performance.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#ifdef SHINKOU_PLATFORM_WINDOWS
#include <windows.h>
#endif
namespace shinkou::editor {
namespace {
EditorKey key_code(std::string_view s) {
    if (s.substr(0, 4) == "key:")
        s.remove_prefix(4);
    if (s == "Return")
        return EditorKey::Enter;
    if (s == "Left Ctrl" || s == "Right Ctrl")
        return EditorKey::Control;
    if (s == "Left Shift" || s == "Right Shift")
        return EditorKey::Shift;
    if (s == "Left Alt" || s == "Right Alt")
        return EditorKey::Alt;
    for (unsigned i = 1; i < unsigned(EditorKey::Count); ++i)
        if (editor_key_name(EditorKey(i)) == s)
            return EditorKey(i);
    return EditorKey::None;
}
#ifdef SHINKOU_PLATFORM_WINDOWS
bool copy_text(void *window, const std::string &text) {
    if (!window || text.empty())
        return false;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.c_str(), -1, nullptr, 0);
    if (n <= 0)
        return false;
    auto storage = GlobalAlloc(GMEM_MOVEABLE, sizeof(wchar_t) * n);
    if (!storage)
        return false;
    auto *memory = static_cast<wchar_t *>(GlobalLock(storage));
    if (!memory) {
        GlobalFree(storage);
        return false;
    }
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, memory, n);
    GlobalUnlock(storage);
    if (OpenClipboard(static_cast<HWND>(window))) {
        bool ok = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, storage);
        CloseClipboard();
        if (ok)
            return true;
    }
    GlobalFree(storage);
    return false;
}
std::string paste_text(void *window) {
    std::string result;
    if (!window || !OpenClipboard(static_cast<HWND>(window)))
        return result;
    if (auto storage = GetClipboardData(CF_UNICODETEXT)) {
        if (auto *p = static_cast<const wchar_t *>(GlobalLock(storage))) {
            auto max = std::min<size_t>(8192, GlobalSize(storage) / sizeof(wchar_t));
            int n = 0;
            while (size_t(n) < max && p[n] && p[n] != L'\n' && p[n] != L'\r')
                ++n;
            result.resize(WideCharToMultiByte(CP_UTF8, 0, p, n, nullptr, 0, nullptr, nullptr));
            WideCharToMultiByte(CP_UTF8, 0, p, n, result.data(), int(result.size()), nullptr,
                                nullptr);
            GlobalUnlock(storage);
        }
    }
    CloseClipboard();
    return result;
}
#endif
} // namespace
void EditorView::Edit::replace(std::string_view v) {
    if (selected) {
        text.clear();
        cursor = 0;
    }
    cursor = std::min(cursor, text.size());
    if (text.size() + v.size() > 8192)
        return;
    text.insert(cursor, v);
    cursor += v.size();
    selected = invalid = false;
    if (live)
        commit(text);
}
void EditorView::Edit::move(EditorKey k) {
    cursor = std::min(cursor, text.size());
    auto prev = cursor, next = cursor;
    if (prev)
        do {
            --prev;
        } while (prev && (text[prev] & 0xc0) == 0x80);
    if (next < text.size())
        do {
            ++next;
        } while (next < text.size() && (text[next] & 0xc0) == 0x80);
    if (k == EditorKey::Backspace || k == EditorKey::Delete) {
        if (!selected) {
            if (k == EditorKey::Backspace) {
                text.erase(prev, cursor - prev);
                cursor = prev;
            } else
                text.erase(cursor, next - cursor);
        }
        replace("");
        return;
    }
    if (k == EditorKey::Home || k == EditorKey::Left)
        cursor = k == EditorKey::Home || selected ? 0 : prev;
    else
        cursor = k == EditorKey::End || selected ? text.size() : next;
    selected = false;
}
const EditorView::Control *EditorView::hit() const {
    for (auto it = controls.rbegin(); it != controls.rend(); ++it)
        if (it->rect.contains(mouse))
            return &*it;
    return nullptr;
}
void EditorView::finish(bool cancel) {
    if (edit.id.empty())
        return;
    if (cancel) {
        if (edit.live)
            edit.commit(edit.original);
    } else if (!edit.live && edit.text != edit.original && !edit.commit(edit.text)) {
        edit.invalid = true;
        return;
    }
    edit = {};
}
void EditorView::set_binding(EditorKeyBinding candidate) {
    auto preferences = e.preferences_;
    auto &bindings = preferences.bindings;
    const auto conflict = EditorInputRouter::conflict(e.actionRegistry_, bindings, candidate);
    if (!conflict.empty()) {
        bindingError = label("Used by ", "已占用  ") + tr(conflict);
        return;
    }
    for (auto &binding : bindings)
        if (binding.action == candidate.action) {
            binding = std::move(candidate);
            if (e.set_preferences(std::move(preferences))) {
                bindingCapture.clear();
                bindingError.clear();
            } else
                bindingError = e.settingsStatus_;
            return;
        }
}
void EditorView::capture_binding(EditorKey k) {
    const auto *action = e.actionRegistry_.find(bindingCapture);
    if (!action || k == EditorKey::Escape) {
        bindingCapture.clear();
        bindingError.clear();
        return;
    }
    if (!action->held && (k == EditorKey::Control || k == EditorKey::Shift || k == EditorKey::Alt))
        return;
    set_binding({bindingCapture, static_cast<std::uint16_t>(k),
                 static_cast<std::uint8_t>(action->held ? 0 : keys.modifiers)});
}
void EditorView::key(EditorKey k, World &world) {
    if (!bindingCapture.empty()) {
        capture_binding(k);
        return;
    }
    if ((activeScrub || axis) && k != EditorKey::Escape)
        return;
    if (k == EditorKey::Escape) {
        if (activeScrub) {
            activeScrub.reset();
            e.finish_inspector_edit(true);
        }
        if (axis) {
            axis.reset();
            e.finish_inspector_edit(true);
        }
        finish(true);
        pressed.clear();
        splitter.reset();
        cameraButton.clear();
        confirmDelete.clear();
        renamePath.clear();
        showCommands = false;
        return;
    }
    if (!edit.id.empty()) {
        if (k == EditorKey::Enter || k == EditorKey::Tab) {
            finish(false);
            if (showCommands && edit.id.empty()) {
                for (auto &v : controls)
                    if (v.id.rfind("action:", 0) == 0) {
                        v.click(world);
                        break;
                    }
            }
        } else if (k == EditorKey::A && (keys.modifiers & ControlModifier))
            edit.selected = true;
        else if (k == EditorKey::Left || k == EditorKey::Right || k == EditorKey::Home ||
                 k == EditorKey::End || k == EditorKey::Backspace || k == EditorKey::Delete)
            edit.move(k);
#ifdef SHINKOU_PLATFORM_WINDOWS
        else if (keys.modifiers & ControlModifier) {
            if (k == EditorKey::V) {
                auto value = paste_text(e.nativeWindow_);
                if (!value.empty())
                    edit.replace(value);
            }
            if ((k == EditorKey::C || k == EditorKey::X) && edit.selected &&
                copy_text(e.nativeWindow_, edit.text) && k == EditorKey::X)
                edit.replace("");
        }
#endif
        return;
    }
    if (showCommands)
        return;
    if (context == EditorInputContext::Hierarchy) {
        auto &s = scroll["hierarchy"];
        if (k == EditorKey::Home || k == EditorKey::End) {
            s.offset = k == EditorKey::Home ? 0 : s.limit;
            return;
        }
    }
    if (focus.rfind("asset:", 0) == 0) {
        if (k == EditorKey::F2) {
            renamePath = e.assetBrowser_.selection;
            return;
        }
        if (k == EditorKey::Delete) {
            confirmDelete = e.assetBrowser_.selection;
            return;
        }
        if (k == EditorKey::Enter) {
            e.handle_asset_action(EditorAssetAction::Open, e.assetBrowser_.selection, {});
            return;
        }
    }
    if (cameraButton.empty()) {
        for (auto mode : {EditorInputContext::Global, context}) {
            auto actions =
                e.inputRouter_.route(e.actionRegistry_, e.preferences_.bindings, keys, mode);
            for (size_t i = 0; i < actions.count; ++i)
                e.execute_action(actions.actions[i]->id, world);
            if (mode == context)
                break;
        }
    }
}
void EditorView::pointer(const input::InputEvent &event, World &world) {
    using Type = input::InputEventType;
    const auto previous = mouse;
    if (event.type != Type::MouseWheel || event.position.x || event.position.y)
        mouse = {event.position.x / scale, event.position.y / scale};
    if (event.type == Type::MouseWheel) {
        const float amount = event.delta.y ? event.delta.y : event.value;
        if (scene.contains({mouse.x, mouse.y}) && !showCommands)
            e.navigate_viewport(ViewportNavigation::Zoom, {0, amount});
        else
            for (auto &[id, s] : scroll)
                if (s.rect.contains(mouse) && (!showCommands || id == "commands"))
                    s.offset = std::clamp(s.offset - amount * row * 3, 0.f, s.limit);
        ui::ui_performance().workload(ui::UiWorkload::Scroll);
        return;
    }
    const auto *item = hit();
    const auto id = item ? item->id : std::string{};
    if (event.type == Type::MouseButtonDown) {
        bindingCapture.clear();
        bindingError.clear();
        if (edit.id != id) {
            finish(id.rfind("hierarchy:", 0) == 0 && !edit.live);
            if (!edit.id.empty())
                return;
        }
        if (showCommands && id.rfind("action:", 0) != 0 && id != "command.search") {
            showCommands = false;
            return;
        }
        if (event.control != "mouse:left") {
            if (id == "viewport.surface")
                cameraButton = event.control;
            return;
        }
        start = mouse;
        dragged = false;
        pressed = focus = id;
        if (!showCommands && e.layout_.allowDocking) {
            if (auto bar = e.dockWorkspace_.hit_test_splitter(area, {mouse.x, mouse.y}, options)) {
                splitter = bar->path;
                return;
            }
        }
        if (id.rfind("hierarchy", 0) == 0)
            context = EditorInputContext::Hierarchy;
        else if (id.rfind("viewport", 0) == 0)
            context = EditorInputContext::Scene;
        else
            context = EditorInputContext::Global;
        if (id.rfind("asset:", 0) == 0)
            dragAsset = id.substr(6);
        if (auto it = handles.find(id);
            it != handles.end() && e.begin_inspector_edit(it->second.id))
            axis = it->second;
        return;
    }
    if (event.type == Type::MouseMove) {
        float dx = mouse.x - start.x, dy = mouse.y - start.y;
        dragged = dragged || dx * dx + dy * dy > 16;
        if (splitter)
            e.dockWorkspace_.drag_splitter(*splitter, math::Vec2{mouse.x, mouse.y}, area, options);
        else if (dragged && (activeScrub || scrubs.count(pressed))) {
            if (!activeScrub) {
                auto item = scrubs.at(pressed);
                if (!e.begin_inspector_edit(item.id))
                    return;
                edit = {};
                activeScrub = std::move(item);
            }
            activeScrub->apply(std::to_string(activeScrub->initial + dx * activeScrub->step));
        } else if (axis)
            change_axis((dx * axis->direction.x + dy * axis->direction.y) * axis->units);
        else if (!cameraButton.empty()) {
            const bool look =
                (cameraButton == "mouse:right") == (e.preferences_.camera.lookButton == 1);
            e.navigate_viewport(look ? ViewportNavigation::Orbit : ViewportNavigation::Pan,
                                {(mouse.x - previous.x) * scale, (mouse.y - previous.y) * scale});
        } else if (pressed == "preview.model")
            e.navigate_model_preview(ViewportNavigation::Orbit,
                                     {mouse.x - previous.x, mouse.y - previous.y});
        return;
    }
    if (event.type == Type::MouseButtonUp) {
        if (cameraButton == event.control)
            cameraButton.clear();
        if (event.control != "mouse:left")
            return;
        if (activeScrub) {
            e.finish_inspector_edit();
            activeScrub.reset();
        } else if (axis) {
            e.finish_inspector_edit();
            axis.reset();
        } else if (splitter)
            splitter.reset();
        else if (dragged && !dragAsset.empty() && scene.contains({mouse.x, mouse.y}))
            e.drop_asset_to_viewport(dragAsset, {mouse.x, mouse.y});
        else if (dragged && pressed.rfind("tab:", 0) == 0 && id.rfind("tab:", 0) == 0 &&
                 id != pressed && e.layout_.allowDocking)
            e.dockWorkspace_.move_tab(pressed.substr(4), id.substr(4));
        else if (item && pressed == id && item->click) {
            auto click = item->click;
            click(world);
        }
        pressed.clear();
        dragAsset.clear();
    }
}
void EditorView::process_input(const input::InputSystem &input, World &world) {
    ui::UiTimer timer(ui::UiStage::Input);
    using Type = input::InputEventType;
    scale = e.ui_dpi_scale();
    for (const auto &ev : windowInput.poll(input)) {
        ui::ui_performance().workload(ev.type == Type::MouseMove ? ui::UiWorkload::Hover
                                                                 : ui::UiWorkload::Input);
        switch (ev.type) {
        case Type::MouseButtonDown:
        case Type::MouseButtonUp:
        case Type::MouseWheel:
        case Type::MouseMove:
            pointer(ev, world);
            break;
        case Type::TextInput:
            if (!edit.id.empty() && !(keys.modifiers & ControlModifier) && !ev.text.empty() &&
                edit.text.size() < 8192) {
                edit.replace(ev.text);
                ui::ui_performance().workload(ui::UiWorkload::Filter);
            }
            break;
        case Type::KeyDown:
        case Type::KeyUp: {
            const auto k = key_code(ev.control);
            if (k == EditorKey::None)
                break;
            const auto idx = static_cast<size_t>(k);
            bool down = ev.type == Type::KeyDown;
            keys.down[idx] = down;
            keys.modifiers = (keys.down[size_t(EditorKey::Control)] ? ControlModifier : 0) |
                             (keys.down[size_t(EditorKey::Shift)] ? ShiftModifier : 0) |
                             (keys.down[size_t(EditorKey::Alt)] ? AltModifier : 0);
            if (down && (!ev.repeat || k == EditorKey::Backspace)) {
                keys.pressed[idx] = true;
                key(k, world);
                keys.pressed[idx] = false;
            }
            break;
        }
        case Type::FocusLost:
            bindingCapture.clear();
            bindingError.clear();
            if (activeScrub) {
                activeScrub.reset();
                e.finish_inspector_edit(true);
            }
            keys = {};
            pressed.clear();
            cameraButton.clear();
            splitter.reset();
            dragAsset.clear();
            if (axis) {
                axis.reset();
                e.finish_inspector_edit(true);
            }
            break;
        default:
            break;
        }
    }
}
} // namespace shinkou::editor
