#pragma once
#include "shinkou/render/Renderer.h"
#include <iosfwd>

namespace shinkou::mmd {
struct Controls {
    render::DlssMode dlss{render::DlssMode::Off};
    float fogDensity{.016f};
    float keyLight{1}, neon{1}, bloom{.62f}, reflections{2.12f}, specular{.96f}, indirectLight{1.65f};
    float zoom{1}, yaw{};
    bool wide{}, fog{true}, rays{true}, minimized{};
    int tab{};
};
struct PanelFrame {
    int fps{};
    float originX{}, originY{};
    bool embedded{};
    double time{}, duration{};
    unsigned width{}, height{}, sourceWidth{}, sourceHeight{}, samples{};
    bool solo{}, paused{}, hasAudio{}, muted{}, physics{}, dxr{}, gi{}, ngx{}, available{};
    bool switchDance{}, togglePause{}, toggleMute{}, togglePhysics{}, seek{}, resetHistory{}, reconfigure{};
};

class ControlPanel {
    render::Renderer *renderer_{};
    void *window_{};
    float scale_{};
    bool chinese_{}, platform_{};
    void rebuild_fonts();
  public:
    ControlPanel() = default;
    ControlPanel(const ControlPanel &) = delete;
    ~ControlPanel();
    void open(render::Renderer &, void *);
    void draw(Controls &, PanelFrame &, std::ostream *trace = nullptr);
    bool active() const noexcept { return renderer_ != nullptr; }
    bool capture_keyboard() const;
};
} // namespace shinkou::mmd
