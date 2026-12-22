#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>

#include "shinkou/audio/AudioSystem.h"
#include "shinkou/audio/AudioPreset.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <cwchar>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr wchar_t kWindowClassName[] = L"ShinkouAudioMixerTestWindow";
constexpr wchar_t kWindowTitle[] = L"Shinkou Audio Mixer Test";
constexpr std::size_t kBusCount = static_cast<std::size_t>(shinkou::audio::AudioBus::Count);
constexpr std::size_t kVoiceCount = 4;
using shinkou::audio::AudioEffectDesc;
using shinkou::audio::AudioEffectParameterInfo;
using shinkou::audio::AudioEffectType;
using EffectRack = std::vector<AudioEffectDesc>;

constexpr int kBusVolumeBase = 100;
constexpr int kBusMuteBase = 200;
constexpr int kBusSoloBase = 210;
constexpr int kVoicePlayBase = 300;
constexpr int kVoiceStopBase = 400;
constexpr int kVoiceLoopBase = 500;
constexpr int kVoiceVolumeBase = 600;
constexpr int kVoicePanBase = 700;
constexpr int kPlayAll = 800;
constexpr int kStopAll = 801;
constexpr int kOpenFile = 802;
constexpr int kExternalPlay = 803;
constexpr int kExternalStop = 804;
constexpr int kExternalLoop = 805;
constexpr int kExternalBus = 806;
enum : int {
    kEffectTarget = 900, kEffectType, kEffectAdd, kEffectCopy, kEffectLoad, kEffectSave,
    kEffectInsert, kEffectUp, kEffectDown, kEffectRemove, kEffectBypass, kEffectParameter,
    kEffectValue, kEffectReset, kRouteApply
};

constexpr std::array<shinkou::audio::AudioBus, kBusCount> kBuses{
    shinkou::audio::AudioBus::Master,
    shinkou::audio::AudioBus::Music,
    shinkou::audio::AudioBus::Sfx,
    shinkou::audio::AudioBus::Voice,
    shinkou::audio::AudioBus::Ambient,
    shinkou::audio::AudioBus::UI,
};

constexpr std::array<const wchar_t*, kBusCount> kBusNames{
    L"Master", L"Music", L"SFX", L"Voice", L"Ambient", L"UI"
};

struct VoiceDefinition {
    const wchar_t* name;
    const char* shortName;
    double frequency;
    shinkou::audio::AudioBus bus;
};

constexpr std::array<VoiceDefinition, kVoiceCount> kVoiceDefinitions{
    VoiceDefinition{L"Music 220 Hz", "Music", 220.0, shinkou::audio::AudioBus::Music},
    VoiceDefinition{L"SFX 330 Hz", "SFX", 330.0, shinkou::audio::AudioBus::Sfx},
    VoiceDefinition{L"Voice 440 Hz", "Voice", 440.0, shinkou::audio::AudioBus::Voice},
    VoiceDefinition{L"Ambient 550 Hz", "Ambient", 550.0, shinkou::audio::AudioBus::Ambient},
};

shinkou::audio::AudioPcmBuffer make_tone(double frequency, std::size_t index) {
    constexpr double twoPi = 6.283185307179586476925286766559;
    shinkou::audio::AudioPcmBuffer pcm;
    pcm.format.layout = shinkou::audio::AudioChannelLayout::Mono;
    pcm.format.channels = 1;
    pcm.format.sampleRate = 48000;
    // All fixture frequencies have an integer number of cycles in one second.
    pcm.resize_frames(pcm.format.sampleRate);
    for (std::size_t frame = 0; frame < pcm.frame_count(); ++frame) {
        const double phase = twoPi * frequency * frame / pcm.format.sampleRate;
        double sample = std::sin(phase);
        if (index == 3)
            sample = 0.68 * sample + 0.22 * std::sin(phase * 1.5);
        pcm.samples[frame] = static_cast<float>(sample * 0.30);
    }
    return pcm;
}

std::wstring widen(const std::string& value) {
    if (value.empty()) return {};
    const auto size = MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (size <= 0) return std::wstring(value.begin(), value.end());
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), size);
    return result;
}

class AudioMixerTestWindow final {
    HINSTANCE instance_{};
    HWND window_{};
    HFONT font_{};
    HFONT titleFont_{};

    HWND title_{};
    HWND intro_{};
    HWND mixerGroup_{};
    HWND voicesGroup_{};
    HWND effectsGroup_{};
    HWND externalGroup_{};
    HWND diagnosticsGroup_{};
    HWND status_{};
    HWND diagnostics_{};
    HWND error_{};

    std::array<HWND, kBusCount> busLabels_{};
    std::array<HWND, kBusCount> busSliders_{};
    std::array<HWND, kBusCount> busMute_{}, busSolo_{};
    std::array<HWND, kBusCount> busValues_{};
    std::array<HWND, kVoiceCount> voicePlay_{};
    std::array<HWND, kVoiceCount> voiceStop_{};
    std::array<HWND, kVoiceCount> voiceLoop_{};
    std::array<HWND, kVoiceCount> voiceVolume_{};
    std::array<HWND, kVoiceCount> voicePan_{};
    std::array<HWND, kVoiceCount> voiceVolumeValues_{};
    std::array<HWND, kVoiceCount> voicePanValues_{};

    HWND playAll_{};
    HWND stopAll_{};
    HWND externalPathControl_{};
    HWND openFile_{};
    HWND externalPlay_{};
    HWND externalStop_{};
    HWND externalLoop_{};
    HWND externalBus_{};

    HWND effectTarget_{}, effectType_{}, effectAdd_{}, effectCopy_{}, effectLoad_{}, effectSave_{};
    HWND effectInsert_{}, effectUp_{}, effectDown_{}, effectRemove_{}, effectBypass_{};
    HWND effectParameter_{}, effectValue_{}, effectReadout_{}, effectReset_{}, effectMeter_{};

    HWND sendLabel_{}, sendBus_{}, sendGain_{}, sendValue_{}, sendPre_{};
    HWND keyLabel_{}, keyBus_{}, routeApply_{};

    std::array<HWND, kVoiceCount> voiceLabels_{};
    std::unique_ptr<shinkou::audio::AudioSystem> audio_{};
    std::array<shinkou::audio::AudioAssetId, kVoiceCount> voiceAssets_{};
    std::array<shinkou::audio::AudioTrackId, kVoiceCount> voiceTracks_{};
    std::array<shinkou::audio::AudioVoiceId, kVoiceCount> voices_{};
    std::array<float, kVoiceCount> voiceVolumes_{};
    std::array<float, kVoiceCount> voicePans_{};
    std::array<bool, kVoiceCount> voiceLoops_{};
    shinkou::audio::AudioAssetId externalAsset_{0};
    shinkou::audio::AudioVoiceId externalVoice_{0};
    std::filesystem::path externalFilePath_{};
    std::array<EffectRack, kBusCount + kVoiceCount> racks_{};
    std::size_t target_{};
    std::size_t insert_{};
    std::uint64_t nextName_{1};
    const AudioEffectParameterInfo* parameter_{};
    bool sliderDirty_{};
    std::wstring statusMessage_{};
    std::wstring errorMessage_{};

    static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
        auto* self = reinterpret_cast<AudioMixerTestWindow*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            self = static_cast<AudioMixerTestWindow*>(create->lpCreateParams);
            self->window_ = window;
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        return self ? self->handle_message(message, wParam, lParam) : DefWindowProcW(window, message, wParam, lParam);
    }

    HWND create_control(const wchar_t* className, const wchar_t* text, DWORD style, int id) {
        auto control = CreateWindowExW(
            0, className, text, WS_CHILD | WS_VISIBLE | style,
            0, 0, 0, 0, window_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance_, nullptr);
        if (control) SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
        return control;
    }

    HWND create_button(const wchar_t* text, int id, DWORD style = BS_PUSHBUTTON) {
        return create_control(L"BUTTON", text, style, id);
    }

    HWND create_label(const wchar_t* text, DWORD style = SS_LEFT) {
        return create_control(L"STATIC", text, style, 0);
    }

    HWND create_slider(int id, int minimum, int maximum, int value) {
        const auto slider = create_control(TRACKBAR_CLASSW, L"", TBS_NOTICKS | TBS_HORZ, id);
        if (!slider) return nullptr;
        SendMessageW(slider, TBM_SETRANGE, TRUE, MAKELONG(minimum, maximum));
        SendMessageW(slider, TBM_SETPOS, TRUE, value);
        return slider;
    }

    static void move_control(HWND control, int x, int y, int width, int height) {
        if (control) SetWindowPos(control, nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
    }

    void set_text(HWND control, const std::wstring& text) {
        if (control) SetWindowTextW(control, text.c_str());
    }

    void layout() {
        RECT client{};
        GetClientRect(window_, &client);
        const int width = std::max(860L, client.right - client.left);
        const int margin = 18;

        move_control(title_, margin, 8, 245, 25);
        move_control(intro_, 270, 12, width - 290, 20);

        const int mixerTop = 35;
        const int mixerHeight = 174;
        move_control(mixerGroup_, margin, mixerTop, width - margin * 2, mixerHeight);
        const int busSliderWidth = width - 367;
        for (std::size_t i = 0; i < kBusCount; ++i) {
            const int y = mixerTop + 22 + static_cast<int>(i) * 24;
            move_control(busLabels_[i], 30, y + 2, 88, 20);
            move_control(busSliders_[i], 126, y, busSliderWidth, 23);
            move_control(busValues_[i], width - 232, y + 2, 50, 20);
            move_control(busMute_[i], width - 155, y, 64, 23);
            if (i != 0) move_control(busSolo_[i], width - 87, y, 60, 23);
        }

        const int voicesTop = mixerTop + mixerHeight + 5;
        const int voicesHeight = 149;
        move_control(voicesGroup_, margin, voicesTop, width - margin * 2, voicesHeight);
        move_control(playAll_, width - 190, voicesTop + 6, 78, 24);
        move_control(stopAll_, width - 105, voicesTop + 6, 78, 24);
        const int sliderWidth = (width - 485) / 2;
        const int panX = 302 + sliderWidth;
        for (std::size_t i = 0; i < kVoiceCount; ++i) {
            const int y = voicesTop + 34 + static_cast<int>(i) * 28;
            move_control(voiceLabels_[i], 30, y + 2, 100, 20);
            move_control(voicePlay_[i], 135, y, 48, 24);
            move_control(voiceStop_[i], 187, y, 48, 24);
            move_control(voiceVolume_[i], 242, y, sliderWidth, 24);
            move_control(voiceVolumeValues_[i], 246 + sliderWidth, y + 2, 42, 20);
            move_control(voicePan_[i], panX, y, sliderWidth, 24);
            move_control(voicePanValues_[i], panX + sliderWidth + 4, y + 2, 54, 20);
            move_control(voiceLoop_[i], width - 97, y, 68, 24);
        }

        const int effectsTop = voicesTop + voicesHeight + 5;
        const int effectsHeight = 177;
        move_control(effectsGroup_, margin, effectsTop, width - margin * 2, effectsHeight);
        // Combo box height includes the opened drop-down list.
        const int row = effectsTop + 23;
        move_control(effectTarget_, 30, row, 174, 245);
        move_control(effectType_, 214, row, width - 627, 260);
        move_control(effectAdd_, width - 405, row, 66, 24);
        move_control(effectCopy_, width - 331, row, 91, 24);
        move_control(effectLoad_, width - 224, row, 93, 24);
        move_control(effectSave_, width - 123, row, 93, 24);
        move_control(effectInsert_, 30, row + 31, width - 440, 233);
        move_control(effectUp_, width - 405, row + 31, 66, 24);
        move_control(effectDown_, width - 331, row + 31, 91, 24);
        move_control(effectRemove_, width - 224, row + 31, 93, 24);
        move_control(effectBypass_, width - 123, row + 31, 93, 24);
        move_control(effectParameter_, 30, row + 62, 174, 205);
        move_control(effectValue_, 214, row + 62, width - 490, 25);
        move_control(effectReadout_, width - 270, row + 65, 135, 20);
        move_control(effectReset_, width - 123, row + 62, 93, 24);
        move_control(sendLabel_, 30, row + 96, 42, 21);
        move_control(sendBus_, 74, row + 93, 130, 175);
        move_control(sendGain_, 214, row + 93, width - 748, 25);
        move_control(sendValue_, width - 528, row + 96, 48, 21);
        move_control(sendPre_, width - 468, row + 93, 100, 24);
        move_control(keyLabel_, width - 358, row + 96, 76, 21);
        move_control(keyBus_, width - 278, row + 93, 146, 175);
        move_control(routeApply_, width - 123, row + 93, 93, 24);
        move_control(effectMeter_, 30, row + 127, width - 60, 21);

        const int externalTop = effectsTop + effectsHeight + 5;
        move_control(externalGroup_, margin, externalTop, width - margin * 2, 57);
        move_control(externalPathControl_, 30, externalTop + 22, width - 515, 24);
        move_control(openFile_, width - 477, externalTop + 22, 89, 24);
        move_control(externalBus_, width - 380, externalTop + 22, 113, 160);
        move_control(externalLoop_, width - 259, externalTop + 22, 70, 24);
        move_control(externalPlay_, width - 180, externalTop + 22, 70, 24);
        move_control(externalStop_, width - 102, externalTop + 22, 72, 24);

        const int diagnosticsTop = externalTop + 62;
        move_control(diagnosticsGroup_, margin, diagnosticsTop, width - margin * 2, 91);
        move_control(status_, 30, diagnosticsTop + 21, width - 60, 20);
        move_control(diagnostics_, 30, diagnosticsTop + 42, width - 60, 20);
        move_control(error_, 30, diagnosticsTop + 63, width - 60, 20);
    }

    void set_error(const std::wstring& message) {
        errorMessage_ = message;
        set_text(error_, errorMessage_);
    }

    void set_status(const std::wstring& message) {
        statusMessage_ = message;
        set_text(status_, statusMessage_);
    }

    void update_bus_value(std::size_t index) {
        const auto position = static_cast<int>(SendMessageW(busSliders_[index], TBM_GETPOS, 0, 0));
        set_text(busValues_[index], std::to_wstring(position) + L"%");
    }

    void update_voice_value(std::size_t index) {
        const auto volume = static_cast<int>(SendMessageW(voiceVolume_[index], TBM_GETPOS, 0, 0));
        const auto pan = static_cast<int>(SendMessageW(voicePan_[index], TBM_GETPOS, 0, 0)) - 100;
        set_text(voiceVolumeValues_[index], std::to_wstring(volume) + L"%");
        set_text(voicePanValues_[index], pan == 0 ? L"C" : (std::to_wstring(pan) + L"%"));
    }

    static std::size_t selection(HWND combo) {
        const auto index = SendMessageW(combo, CB_GETCURSEL, 0, 0);
        return index < 0 ? 0 : static_cast<std::size_t>(index);
    }

    static void add_option(HWND combo, const std::wstring& text) {
        SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
    }

    void update_readout(float value) {
        wchar_t label[64]{};
        std::swprintf(label, std::size(label), L"%.6g %ls", static_cast<double>(value),
                      widen(parameter_->unit).c_str());
        set_text(effectReadout_, label);
    }

    void show_parameter() {
        const auto& rack = racks_[target_];
        parameter_ = nullptr;
        if (insert_ < rack.size()) {
            auto index = selection(effectParameter_);
            for (const auto& field : shinkou::audio::audio_effect_parameters()) {
                if (field.applies_to(rack[insert_].type) && index-- == 0) {
                    parameter_ = &field;
                    break;
                }
            }
        }
        for (HWND item : {effectParameter_, effectValue_, effectReset_})
            EnableWindow(item, parameter_ != nullptr);
        if (!parameter_) {
            set_text(effectReadout_, L"");
            return;
        }
        const float value = rack[insert_].*parameter_->member;
        const bool cutoff = parameter_->member == &AudioEffectDesc::cutoffHz;
        const auto steps = cutoff ? 2048L :
            std::lround((parameter_->maximum - parameter_->minimum) / parameter_->step);
        const auto position = cutoff ? std::lround(steps * std::log(value / parameter_->minimum) /
                                                   std::log(cutoff_limit() / parameter_->minimum)) :
            std::lround((value - parameter_->minimum) / parameter_->step);
        SendMessageW(effectValue_, TBM_SETRANGEMAX, FALSE, steps);
        SendMessageW(effectValue_, TBM_SETPAGESIZE, 0, std::max(1L, steps / 50));
        SendMessageW(effectValue_, TBM_SETPOS, TRUE, position);
        update_readout(value);
    }

    void show_insert() {
        const auto& rack = racks_[target_];
        const bool hasEffect = insert_ < rack.size();
        EnableWindow(effectUp_, hasEffect && insert_ != 0);
        EnableWindow(effectDown_, hasEffect && insert_ + 1 < rack.size());
        for (HWND item : {effectInsert_, effectRemove_, effectBypass_})
            EnableWindow(item, hasEffect);
        EnableWindow(effectCopy_, hasEffect && rack.size() < shinkou::audio::MaxAudioInserts);
        EnableWindow(effectAdd_, rack.size() < shinkou::audio::MaxAudioInserts);
        SendMessageW(effectBypass_, BM_SETCHECK,
                     hasEffect && rack[insert_].bypass ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(effectParameter_, CB_RESETCONTENT, 0, 0);
        if (hasEffect) {
            for (const auto& field : shinkou::audio::audio_effect_parameters())
                if (field.applies_to(rack[insert_].type))
                    add_option(effectParameter_, widen(field.name));
            SendMessageW(effectParameter_, CB_SETCURSEL, 0, 0);
        }
        show_parameter();
    }

    void show_chain(std::size_t focus) {
        const auto& rack = racks_[target_];
        insert_ = rack.empty() ? 0 : std::min(focus, rack.size() - 1);
        SendMessageW(effectInsert_, CB_RESETCONTENT, 0, 0);
        if (rack.empty())
            add_option(effectInsert_, L"No inserts. Select an effect above and click Add.");
        for (std::size_t i = 0; i < rack.size(); ++i) {
            const auto& effect = rack[i];
            auto label = std::to_wstring(i + 1) + L". " + widen(audio_effect_name(effect.type));
            if (effect.bypass) label += L"  [bypass]";
            if (!effect.name.empty()) label += L"    " + widen(effect.name);
            add_option(effectInsert_, label);
        }
        SendMessageW(effectInsert_, CB_SETCURSEL, insert_, 0);
        show_insert();
    }

    bool publish(EffectRack rack) {
        if (!audio_ || !audio_->initialized()) return false;
        const bool ok = target_ < kBusCount
            ? audio_->try_set_bus_effects(kBuses[target_], rack)
            : audio_->try_set_track_effects(voiceTracks_[target_ - kBusCount], rack);
        if (!ok) {
            set_error(widen(audio_->last_error()));
            return false;
        }
        racks_[target_] = std::move(rack);
        set_error(L"");
        return true;
    }

    float cutoff_limit() const {
        return std::min(parameter_->maximum, 0.49f * audio_->config().mixFormat.sampleRate);
    }

    float slider_value() const {
        const float position = static_cast<float>(SendMessageW(effectValue_, TBM_GETPOS, 0, 0));
        if (parameter_->member == &AudioEffectDesc::cutoffHz) {
            const auto ratio = cutoff_limit() / parameter_->minimum;
            return std::round(parameter_->minimum * std::pow(ratio, position / 2048.0f));
        }
        return std::clamp(parameter_->minimum + position * parameter_->step,
                          parameter_->minimum, parameter_->maximum);
    }

    // Coalesce slider motion at the UI timer rate. Flush before switching
    // selections so one final drag never edits the next parameter or target.
    void flush_slider(bool reset = false) {
        if (!parameter_ || (!sliderDirty_ && !reset)) return;
        sliderDirty_ = false;
        auto rack = racks_[target_];
        rack[insert_].*parameter_->member = reset ? parameter_->defaultValue : slider_value();
        if (!publish(std::move(rack)) || reset) show_parameter();
    }

    void preset_dialog(bool save) {
        wchar_t fileName[4096]{};
        OPENFILENAMEW dialog{};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = window_;
        dialog.lpstrFilter = L"Shinkou FX (*.skfx)\0*.skfx\0";
        dialog.lpstrDefExt = L"skfx";
        dialog.lpstrFile = fileName;
        dialog.nMaxFile = static_cast<DWORD>(std::size(fileName));
        dialog.Flags = OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR |
                       (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
        if (!(save ? GetSaveFileNameW(&dialog) : GetOpenFileNameW(&dialog))) return;
        std::string error;
        if (save) {
            if (!shinkou::audio::save_audio_preset(fileName, racks_[target_], error)) {
                set_error(widen(error));
                return;
            }
        } else {
            EffectRack rack;
            if (!shinkou::audio::load_audio_preset(fileName, rack, error)) {
                set_error(widen(error));
                return;
            }
            if (!publish(std::move(rack))) return;
            show_chain(0);
        }
        set_error(L"");
        set_status(std::wstring(save ? L"Saved " : L"Loaded ") + fileName);
    }

    void edit_chain(int id) {
        auto rack = racks_[target_];
        std::size_t focus = insert_;
        if (id == kEffectAdd || id == kEffectCopy) {
            AudioEffectDesc effect;
            if (id == kEffectCopy) {
                if (insert_ >= rack.size()) return;
                effect = rack[insert_];
                focus = insert_ + 1;
            } else {
                effect.type = static_cast<AudioEffectType>(selection(effectType_));
                focus = rack.size();
            }
            do {
                effect.name = "FX " + std::to_string(nextName_++);
            } while (std::any_of(rack.begin(), rack.end(), [&](const auto& other) {
                return other.name == effect.name;
            }));
            rack.insert(rack.begin() + static_cast<std::ptrdiff_t>(focus), std::move(effect));
        } else if (insert_ >= rack.size()) {
            return;
        } else if (id == kEffectBypass) {
            rack[insert_].bypass = !rack[insert_].bypass;
        } else if (id == kEffectRemove) {
            rack.erase(rack.begin() + static_cast<std::ptrdiff_t>(insert_));
        } else if (id == kEffectUp || id == kEffectDown) {
            focus = id == kEffectUp ? insert_ - 1 : insert_ + 1;
            if (focus >= rack.size()) return;
            std::swap(rack[insert_], rack[focus]);
        } else {
            return;
        }
        const bool ok = publish(std::move(rack));
        show_chain(ok ? focus : insert_);
        if (ok) set_status(L"实时效果链已更新。");
    }

    void update_send_gain() {
        set_text(sendValue_, std::to_wstring(SendMessageW(sendGain_, TBM_GETPOS, 0, 0)) + L"%");
    }

    void route(bool apply) {
        const bool active = target_ != 0 && audio_ && audio_->supports_mixing();
        for (HWND item : {sendBus_, sendGain_, sendPre_, keyBus_, routeApply_})
            EnableWindow(item, active);
        if (!active) {
            SendMessageW(sendBus_, CB_SETCURSEL, 0, 0);
            SendMessageW(keyBus_, CB_SETCURSEL, 0, 0);
            SendMessageW(sendPre_, BM_SETCHECK, BST_UNCHECKED, 0);
            SendMessageW(sendGain_, TBM_SETPOS, TRUE, 25);
            set_text(sendValue_, L"");
            return;
        }
        auto snapshot = audio_->mix_snapshot();
        shinkou::audio::AudioMixStrip* strip{};
        if (target_ < kBusCount) {
            strip = &snapshot.buses[target_];
        } else {
            auto* track = snapshot.find_track(voiceTracks_[target_ - kBusCount]);
            if (!track) return;
            strip = &track->strip;
        }
        if (apply) {
            strip->sends.clear();
            if (const auto send = selection(sendBus_); send > 0 && send <= kBusCount) {
                const float level = static_cast<float>(SendMessageW(sendGain_, TBM_GETPOS, 0, 0));
                const bool pre = SendMessageW(sendPre_, BM_GETCHECK, 0, 0) == BST_CHECKED;
                strip->sends.push_back({{kBuses[send - 1], 0}, level * 0.01f, pre});
            }
            const auto key = selection(keyBus_);
            strip->sidechain = {key == 0 ? shinkou::audio::AudioBus::Count : kBuses[key], 0};
            if (audio_->apply_mix(std::move(snapshot))) {
                set_error(L"");
                set_status(L"已更新发送与侧链路由。");
            } else {
                set_error(widen(audio_->last_error()));
                route(false);
            }
            return;
        }
        const auto* send = strip->sends.empty() ? nullptr : &strip->sends.front();
        SendMessageW(sendBus_, CB_SETCURSEL, send ? 1 + static_cast<int>(send->target.bus) : 0, 0);
        SendMessageW(sendGain_, TBM_SETPOS, TRUE, send ? std::lround(100 * send->gain) : 25);
        update_send_gain();
        SendMessageW(sendPre_, BM_SETCHECK, send && send->preFader ? BST_CHECKED : BST_UNCHECKED, 0);
        const auto key = strip->sidechain.bus;
        SendMessageW(keyBus_, CB_SETCURSEL,
                     key == shinkou::audio::AudioBus::Count ? 0 : static_cast<int>(key), 0);
    }

    bool initialize_audio() {
        shinkou::audio::AudioConfig config;
        config.maxVoices = 32;
        config.maxAssets = 16;
        config.maxTracks = 8;
        config.startDevice = true;
        config.outputChannels = 2;
        config.mixFormat.channels = 2;
        config.mixFormat.sampleRate = 48000;
        audio_ = std::make_unique<shinkou::audio::AudioSystem>(
            shinkou::audio::create_audio_backend(), config);
        if (!audio_->initialize()) {
            set_error(L"音频设备初始化失败: " + widen(audio_->last_error()));
            return false;
        }

        voiceVolumes_.fill(1.0f);
        voicePans_.fill(0.0f);
        voiceLoops_.fill(true);
        for (std::size_t i = 0; i < kVoiceCount; ++i) {
            voiceAssets_[i] = audio_->load_pcm(make_tone(kVoiceDefinitions[i].frequency, i));
            if (voiceAssets_[i] == 0) {
                set_error(L"测试音频加载失败: " + widen(audio_->last_error()));
                return false;
            }
            voiceTracks_[i] = audio_->create_track({
                kVoiceDefinitions[i].shortName, kVoiceDefinitions[i].bus, 1.0f, false});
            if (voiceTracks_[i] == 0) {
                set_error(L"无法创建音频测试轨道");
                return false;
            }
        }
        for (std::size_t i = 0; i < kBusCount; ++i) {
            audio_->set_bus_volume(kBuses[i], 1.0f);
            audio_->set_bus_muted(kBuses[i], false);
        }
        set_status(L"点击 Play all 开始播放。选择总线或轨道，可调整效果与路由。");
        set_error(L"");
        return true;
    }

    void play_voice(std::size_t index) {
        if (!audio_ || voiceAssets_[index] == 0) return;
        if (voices_[index] != 0) audio_->stop(voices_[index]);
        shinkou::audio::AudioPlayParams params;
        params.bus = kVoiceDefinitions[index].bus;
        params.track = voiceTracks_[index];
        params.loop = voiceLoops_[index];
        params.volume = voiceVolumes_[index];
        params.pan = voicePans_[index];
        voices_[index] = audio_->play(voiceAssets_[index], params);
        if (voices_[index] == 0) {
            set_error(L"声部播放失败: " + widen(audio_->last_error()));
            return;
        }
        set_status(std::wstring(L"正在播放 ") + kVoiceDefinitions[index].name + L"；可叠加其它声部测试总线混音。\n");
        set_error(L"");
    }

    void stop_voice(std::size_t index) {
        if (audio_ && voices_[index] != 0) audio_->stop(voices_[index]);
        voices_[index] = 0;
    }

    void play_external() {
        if (!audio_ || externalAsset_ == 0) {
            set_error(L"请先选择音频文件");
            return;
        }
        if (externalVoice_ != 0) audio_->stop(externalVoice_);
        const auto selection = static_cast<int>(SendMessageW(externalBus_, CB_GETCURSEL, 0, 0));
        shinkou::audio::AudioPlayParams params;
        params.bus = kBuses[static_cast<std::size_t>(std::clamp(selection, 0, static_cast<int>(kBusCount - 1)))];
        params.loop = SendMessageW(externalLoop_, BM_GETCHECK, 0, 0) == BST_CHECKED;
        externalVoice_ = audio_->play(externalAsset_, params);
        if (externalVoice_ == 0) {
            set_error(L"外部音频播放失败: " + widen(audio_->last_error()));
            return;
        }
        set_status(L"正在播放外部音频。");
        set_error(L"");
    }

    void open_external_file() {
        if (!audio_ || !audio_->initialized()) return;
        wchar_t fileName[4096]{};
        OPENFILENAMEW dialog{};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = window_;
        dialog.lpstrFilter = L"Audio (*.wav, *.mp3, *.flac)\0*.wav;*.mp3;*.flac\0All files\0*.*\0";
        dialog.lpstrFile = fileName;
        dialog.nMaxFile = static_cast<DWORD>(std::size(fileName));
        dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (!GetOpenFileNameW(&dialog)) return;

        const std::filesystem::path path(fileName);
        const auto asset = audio_->load(path, true);
        if (asset == 0) {
            set_error(L"音频加载失败: " + widen(audio_->last_error()));
            return;
        }
        if (externalVoice_ != 0) audio_->stop(externalVoice_);
        if (externalAsset_ != 0 && externalAsset_ != asset) audio_->unload(externalAsset_);
        externalAsset_ = asset;
        externalVoice_ = 0;
        externalFilePath_ = path;
        set_text(externalPathControl_, externalFilePath_.wstring());
        set_status(L"已加载音频。选择总线后点击 Play。");
        set_error(L"");
    }

    void update_audio() {
        if (!audio_) return;
        flush_slider();
        audio_->update(0.05f);
        for (auto& voice : voices_)
            if (voice != 0 && audio_->state(voice) == shinkou::audio::AudioVoiceState::Invalid) voice = 0;
        if (externalVoice_ != 0 && audio_->state(externalVoice_) == shinkou::audio::AudioVoiceState::Invalid)
            externalVoice_ = 0;

        const auto info = audio_->diagnostics();
        const auto meter = target_ < kBusCount
            ? audio_->bus_meter(kBuses[target_])
            : audio_->track_meter(voiceTracks_[target_ - kBusCount]);
        const auto db = [](float value) { return 20.0 * std::log10(std::max(1.0e-6f, value)); };
        wchar_t text[256]{};
        std::swprintf(text, std::size(text),
            L"Input %5.1f dBFS      Peak %5.1f dBFS      RMS %5.1f dBFS      Clips %llu      DSP %.3f ms",
            db(meter.inputPeak), db(meter.peak), db(meter.rms),
            static_cast<unsigned long long>(meter.clippedSamples), meter.cpuMilliseconds);
        set_text(effectMeter_, text);
        std::swprintf(text, std::size(text),
            L"Voices %u      Assets %u      Dropped %u      Mix %.3f ms      Over budget %llu      Underruns %llu",
            info.activeVoices, static_cast<unsigned>(audio_->asset_count()), info.droppedVoices,
            info.mixCpuMilliseconds, static_cast<unsigned long long>(info.overBudgetBlocks),
            static_cast<unsigned long long>(info.underruns));
        set_text(diagnostics_, text);
    }

    void handle_command(int id, int notification) {
        if (notification == CBN_SELCHANGE) {
            flush_slider();
            if (id == kEffectTarget) {
                target_ = selection(effectTarget_);
                show_chain(0);
                route(false);
            } else if (id == kEffectInsert) {
                insert_ = selection(effectInsert_);
                show_insert();
            } else if (id == kEffectParameter) {
                show_parameter();
            }
            return;
        }
        if (notification != BN_CLICKED) return;
        flush_slider();
        if (id > kBusSoloBase && id < kBusSoloBase + static_cast<int>(kBusCount)) {
            const auto index = static_cast<std::size_t>(id - kBusSoloBase);
            const bool solo = SendMessageW(busSolo_[index], BM_GETCHECK, 0, 0) == BST_CHECKED;
            if (!audio_ || !audio_->set_bus_solo(kBuses[index], solo)) {
                SendMessageW(busSolo_[index], BM_SETCHECK, solo ? BST_UNCHECKED : BST_CHECKED, 0);
                if (audio_) set_error(widen(audio_->last_error()));
            }
            return;
        }
        if (id >= kBusMuteBase && id < kBusMuteBase + static_cast<int>(kBusCount)) {
            const auto index = static_cast<std::size_t>(id - kBusMuteBase);
            const bool muted = SendMessageW(busMute_[index], BM_GETCHECK, 0, 0) == BST_CHECKED;
            if (audio_) audio_->set_bus_muted(kBuses[index], muted);
            return;
        }
        if (id >= kVoicePlayBase && id < kVoicePlayBase + static_cast<int>(kVoiceCount)) {
            play_voice(static_cast<std::size_t>(id - kVoicePlayBase));
            return;
        }
        if (id >= kVoiceStopBase && id < kVoiceStopBase + static_cast<int>(kVoiceCount)) {
            stop_voice(static_cast<std::size_t>(id - kVoiceStopBase));
            return;
        }
        if (id >= kVoiceLoopBase && id < kVoiceLoopBase + static_cast<int>(kVoiceCount)) {
            const auto index = static_cast<std::size_t>(id - kVoiceLoopBase);
            voiceLoops_[index] = SendMessageW(voiceLoop_[index], BM_GETCHECK, 0, 0) == BST_CHECKED;
            if (audio_ && voices_[index] != 0) audio_->set_loop(voices_[index], voiceLoops_[index]);
            return;
        }
        switch (id) {
        case kPlayAll:
            for (std::size_t i = 0; i < kVoiceCount; ++i) play_voice(i);
            break;
        case kStopAll:
            if (audio_) audio_->stop_all(shinkou::audio::AudioBus::Master);
            for (auto& voice : voices_) voice = 0;
            if (externalVoice_ != 0 && audio_) audio_->stop(externalVoice_);
            externalVoice_ = 0;
            set_status(L"已停止全部声部。\n");
            break;
        case kOpenFile:
            open_external_file();
            break;
        case kExternalPlay:
            play_external();
            break;
        case kExternalStop:
            if (audio_ && externalVoice_ != 0) audio_->stop(externalVoice_);
            externalVoice_ = 0;
            break;
        case kEffectLoad:
        case kEffectSave:
            preset_dialog(id == kEffectSave);
            break;
        case kEffectAdd:
        case kEffectCopy:
        case kEffectUp:
        case kEffectDown:
        case kEffectBypass:
        case kEffectRemove:
            edit_chain(id);
            break;
        case kEffectReset:
            flush_slider(true);
            break;
        case kRouteApply:
            route(true);
            break;
        case kExternalLoop:
            if (audio_ && externalVoice_ != 0)
                audio_->set_loop(externalVoice_,
                                 SendMessageW(externalLoop_, BM_GETCHECK, 0, 0) == BST_CHECKED);
            break;
        default:
            break;
        }
    }

    void handle_scroll(HWND slider) {
        for (std::size_t i = 0; i < kBusCount; ++i) {
            if (slider == busSliders_[i]) {
                const auto value = static_cast<float>(SendMessageW(slider, TBM_GETPOS, 0, 0)) / 100.0f;
                if (audio_) audio_->set_bus_volume(kBuses[i], value);
                update_bus_value(i);
                return;
            }
        }
        for (std::size_t i = 0; i < kVoiceCount; ++i) {
            if (slider == voiceVolume_[i]) {
                voiceVolumes_[i] = static_cast<float>(SendMessageW(slider, TBM_GETPOS, 0, 0)) / 100.0f;
                if (audio_ && voices_[i] != 0) audio_->set_volume(voices_[i], voiceVolumes_[i]);
                update_voice_value(i);
                return;
            }
            if (slider == voicePan_[i]) {
                voicePans_[i] = static_cast<float>(SendMessageW(slider, TBM_GETPOS, 0, 0) - 100) / 100.0f;
                if (audio_ && voices_[i] != 0) audio_->set_pan(voices_[i], voicePans_[i]);
                update_voice_value(i);
                return;
            }
        }
        if (slider == sendGain_) update_send_gain();
        if (slider == effectValue_ && parameter_) {
            update_readout(slider_value());
            sliderDirty_ = true;
        }
    }

    void create_controls() {
        title_ = create_label(L"Shinkou Audio Mixer Test", SS_LEFT);
        SendMessageW(title_, WM_SETFONT, reinterpret_cast<WPARAM>(titleFont_), TRUE);
        intro_ = create_label(L"Bus and track inserts     /     Pre and post sends     /     Sidechain", SS_LEFT);

        mixerGroup_ = create_control(L"BUTTON", L"Mixer buses", BS_GROUPBOX, 0);
        for (std::size_t i = 0; i < kBusCount; ++i) {
            busLabels_[i] = create_label(kBusNames[i]);
            busSliders_[i] = create_slider(kBusVolumeBase + static_cast<int>(i), 0, 100, 100);
            busMute_[i] = create_button(L"Mute", kBusMuteBase + static_cast<int>(i), BS_AUTOCHECKBOX);
            if (i != 0)
                busSolo_[i] = create_button(L"Solo", kBusSoloBase + static_cast<int>(i), BS_AUTOCHECKBOX);
            busValues_[i] = create_label(L"100%", SS_RIGHT);
        }

        voicesGroup_ = create_control(L"BUTTON", L"Test voices / tracks", BS_GROUPBOX, 0);
        playAll_ = create_button(L"Play all", kPlayAll);
        stopAll_ = create_button(L"Stop all", kStopAll);
        for (std::size_t i = 0; i < kVoiceCount; ++i) {
            voiceLabels_[i] = create_label(kVoiceDefinitions[i].name);
            voicePlay_[i] = create_button(L"Play", kVoicePlayBase + static_cast<int>(i));
            voiceStop_[i] = create_button(L"Stop", kVoiceStopBase + static_cast<int>(i));
            voiceVolume_[i] = create_slider(kVoiceVolumeBase + static_cast<int>(i), 0, 100, 100);
            voiceVolumeValues_[i] = create_label(L"100%", SS_RIGHT);
            voicePan_[i] = create_slider(kVoicePanBase + static_cast<int>(i), 0, 200, 100);
            voicePanValues_[i] = create_label(L"C", SS_RIGHT);
            voiceLoop_[i] = create_button(L"Loop", kVoiceLoopBase + static_cast<int>(i), BS_AUTOCHECKBOX);
            SendMessageW(voiceLoop_[i], BM_SETCHECK, BST_CHECKED, 0);
        }

        effectsGroup_ = create_control(L"BUTTON", L"Inserts and routing", BS_GROUPBOX, 0);
        const auto combo = [&](int id) {
            return create_control(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, id);
        };
        effectTarget_ = combo(kEffectTarget);
        for (const auto name : kBusNames) add_option(effectTarget_, std::wstring(L"Bus / ") + name);
        for (const auto& voice : kVoiceDefinitions)
            add_option(effectTarget_, L"Track / " + widen(voice.shortName));
        SendMessageW(effectTarget_, CB_SETCURSEL, 0, 0);
        effectType_ = combo(kEffectType);
        for (unsigned i = 0; i < static_cast<unsigned>(AudioEffectType::Custom); ++i)
            add_option(effectType_, widen(audio_effect_name(static_cast<AudioEffectType>(i))));
        SendMessageW(effectType_, CB_SETCURSEL, static_cast<WPARAM>(AudioEffectType::LowPass), 0);
        effectAdd_ = create_button(L"Add", kEffectAdd);
        effectCopy_ = create_button(L"Duplicate", kEffectCopy);
        effectLoad_ = create_button(L"Load FX...", kEffectLoad);
        effectSave_ = create_button(L"Save FX...", kEffectSave);
        effectInsert_ = combo(kEffectInsert);
        effectUp_ = create_button(L"Up", kEffectUp);
        effectDown_ = create_button(L"Down", kEffectDown);
        effectRemove_ = create_button(L"Remove", kEffectRemove);
        effectBypass_ = create_button(L"Bypass", kEffectBypass, BS_AUTOCHECKBOX);
        effectParameter_ = combo(kEffectParameter);
        effectValue_ = create_slider(kEffectValue, 0, 100, 0);
        effectReadout_ = create_label(L"", SS_RIGHT);
        effectReset_ = create_button(L"Default", kEffectReset);
        sendLabel_ = create_label(L"Send");
        sendBus_ = combo(0);
        add_option(sendBus_, L"Off");
        for (auto name : kBusNames) add_option(sendBus_, name);
        sendGain_ = create_slider(0, 0, 100, 25);
        sendValue_ = create_label(L"", SS_RIGHT);
        sendPre_ = create_button(L"Pre-fader", 0, BS_AUTOCHECKBOX);
        keyLabel_ = create_label(L"Sidechain");
        keyBus_ = combo(0);
        add_option(keyBus_, L"Self");
        for (std::size_t i = 1; i < kBusCount; ++i) add_option(keyBus_, kBusNames[i]);
        routeApply_ = create_button(L"Route", kRouteApply);
        effectMeter_ = create_label(L"");
        show_chain(0);
        route(false);

        externalGroup_ = create_control(L"BUTTON", L"External stream", BS_GROUPBOX, 0);
        externalPathControl_ = create_control(L"EDIT", L"未选择文件", ES_AUTOHSCROLL | ES_READONLY | WS_BORDER, 0);
        openFile_ = create_button(L"Open...", kOpenFile);
        externalBus_ = create_control(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, kExternalBus);
        for (const auto name : kBusNames) SendMessageW(externalBus_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(name));
        SendMessageW(externalBus_, CB_SETCURSEL, 2, 0);
        externalLoop_ = create_button(L"Loop", kExternalLoop, BS_AUTOCHECKBOX);
        SendMessageW(externalLoop_, BM_SETCHECK, BST_CHECKED, 0);
        externalPlay_ = create_button(L"Play", kExternalPlay);
        externalStop_ = create_button(L"Stop", kExternalStop);

        diagnosticsGroup_ = create_control(L"BUTTON", L"Diagnostics", BS_GROUPBOX, 0);
        status_ = create_label(L"");
        diagnostics_ = create_label(L"");
        error_ = create_label(L"");
        layout();
        for (std::size_t i = 0; i < kBusCount; ++i) update_bus_value(i);
        for (std::size_t i = 0; i < kVoiceCount; ++i) update_voice_value(i);
    }

    void shutdown_audio() {
        if (audio_) {
            audio_->stop_all(shinkou::audio::AudioBus::Master);
            audio_->shutdown();
            audio_.reset();
        }
    }

    LRESULT handle_message(UINT message, WPARAM wParam, LPARAM lParam) {
        switch (message) {
        case WM_CREATE:
            font_ = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
            titleFont_ = CreateFontW(-20, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
            create_controls();
            if (initialize_audio()) {
                SetTimer(window_, 1, 50, nullptr);
            } else {
                // Keep the original device or resource error visible on failed startup.
                shutdown_audio();
                set_status(L"混音工具启动失败，请查看下方具体错误。");
            }
            return 0;
        case WM_SIZE:
            layout();
            return 0;
        case WM_TIMER:
            update_audio();
            return 0;
        case WM_COMMAND:
            if (audio_) handle_command(LOWORD(wParam), HIWORD(wParam));
            return 0;
        case WM_HSCROLL:
            if (audio_) handle_scroll(reinterpret_cast<HWND>(lParam));
            return 0;
        case WM_GETMINMAXINFO: {
            auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
            info->ptMinTrackSize.x = 900;
            info->ptMinTrackSize.y = 750;
            return 0;
        }
        case WM_DESTROY:
            KillTimer(window_, 1);
            shutdown_audio();
            if (font_) DeleteObject(font_);
            if (titleFont_) DeleteObject(titleFont_);
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(window_, message, wParam, lParam);
        }
    }

public:
    explicit AudioMixerTestWindow(HINSTANCE instance) : instance_(instance) {}

    int run(int showCommand) {
        INITCOMMONCONTROLSEX commonControls{sizeof(INITCOMMONCONTROLSEX), ICC_BAR_CLASSES};
        InitCommonControlsEx(&commonControls);

        WNDCLASSW windowClass{};
        windowClass.hInstance = instance_;
        windowClass.lpfnWndProc = &AudioMixerTestWindow::window_proc;
        windowClass.lpszClassName = kWindowClassName;
        windowClass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        RegisterClassW(&windowClass);

        window_ = CreateWindowExW(
            0, kWindowClassName, kWindowTitle, WS_OVERLAPPEDWINDOW,
            CW_USEDEFAULT, CW_USEDEFAULT, 1000, 765,
            nullptr, nullptr, instance_, this);
        if (!window_) return 1;
        ShowWindow(window_, showCommand);
        UpdateWindow(window_);

        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        return static_cast<int>(message.wParam);
    }
};

} // namespace

int WINAPI WinMain(HINSTANCE instance, HINSTANCE, LPSTR, int showCommand) {
    AudioMixerTestWindow application(instance);
    return application.run(showCommand);
}
