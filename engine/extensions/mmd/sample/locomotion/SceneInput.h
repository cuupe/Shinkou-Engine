#pragma once
#include "Locomotion.h"
#include <bitset>
#include <stdexcept>
// clang-format off
#include <windows.h>
#include <commctrl.h>
// clang-format on

namespace shinkou::locomotion {
// Keep presses until the simulation consumes them. Polling only the current
// key state loses down/up pairs that arrive during a slow render or resize.
class SceneInput {
    HWND window_{};
    std::bitset<256> pressed_;
    static LRESULT CALLBACK receive(HWND hwnd, UINT msg, WPARAM w, LPARAM l, UINT_PTR id,
                                    DWORD_PTR data) {
        auto &self = *reinterpret_cast<SceneInput *>(data);
        switch (msg) {
        case WM_KEYDOWN:
            if (w < 256 && !(l & (1L << 30)))
                self.pressed_[w] = true;
            break;
        case WM_LBUTTONDOWN:
            self.pressed_[VK_LBUTTON] = true;
            break;
        case WM_KILLFOCUS:
        case WM_CANCELMODE:
            self.pressed_.reset();
            break;
        case WM_NCDESTROY:
            RemoveWindowSubclass(hwnd, receive, id);
            self.window_ = nullptr;
            break;
        }
        return DefSubclassProc(hwnd, msg, w, l);
    }
    Action command(bool shift) const {
        using A = Action;
        if (pressed_['R'])
            return A::Idle;
        if (pressed_['K'])
            return shift ? A::Branch1P : A::Branch1;
        if (pressed_['L'])
            return shift ? A::Branch4P : A::Branch4;
        if (pressed_['F'])
            return A::Rush;
        if (pressed_['G'])
            return A::Perfect4;
        if (pressed_['E'])
            return A::Reflect;
        if (pressed_['Q'])
            return shift ? A::ExStart : A::SwitchAttack;
        if (pressed_[VK_TAB])
            return shift ? A::SwitchIn : A::SwitchOut;
        if (pressed_['T'])
            return A::Quest;
        if (pressed_['Y'])
            return A::TurnBack;
        if (pressed_['U'])
            return A::Afk;
        constexpr A hits[] = {A::HitLFront, A::HitLBack, A::HitHFront, A::HitHBack,
                              A::FlyFront,  A::FlyBack,  A::Shake,     A::Die};
        for (unsigned i = 0; i < std::size(hits); ++i)
            if (pressed_['1' + i])
                return hits[i];
        if (pressed_['J'] || pressed_[VK_LBUTTON])
            return A::Attack1;
        return A::Count;
    }

  public:
    explicit SceneInput(HWND hwnd) : window_(hwnd) {
        const auto id = reinterpret_cast<UINT_PTR>(this);
        if (!SetWindowSubclass(hwnd, receive, id, id))
            throw std::runtime_error("Cannot attach scene controls");
    }
    ~SceneInput() {
        if (window_)
            RemoveWindowSubclass(window_, receive, reinterpret_cast<UINT_PTR>(this));
    }
    SceneInput(const SceneInput &) = delete;
    SceneInput &operator=(const SceneInput &) = delete;
    Keys read(float yaw) {
        auto down = [&](int key) { return pressed_[key] || (GetKeyState(key) & 0x8000) != 0; };
        Keys keys;
        keys.w = down('W');
        keys.a = down('A');
        keys.s = down('S');
        keys.d = down('D');
        keys.run = down(VK_SHIFT);
        keys.evade = down(VK_SPACE);
        keys.pause = down('P');
        keys.quit = down(VK_ESCAPE);
        keys.cameraYaw = yaw;
        keys.attack = down('J') || down(VK_LBUTTON);
        keys.command = command(keys.run);
        pressed_.reset();
        return keys;
    }
};
} // namespace shinkou::locomotion
