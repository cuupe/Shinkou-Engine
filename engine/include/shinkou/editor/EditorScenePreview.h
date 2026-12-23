#pragma once
#include "shinkou/animation/RigTake.h"
#include "shinkou/editor/EditorViewportController.h"
#include "shinkou/render/Renderer.h"
#include "shinkou/ui/Render.h"

namespace shinkou::editor {
// An extension records into the editor-owned graph. It must never submit or present.
struct ViewportRay;
struct ScenePlayback {
    struct Track {
        std::string name;
        std::vector<float> times;
    };
    std::string title;
    float time{}, duration{};
    bool playing{};
    std::vector<Track> tracks;
};
class EditorScenePreview {
  public:
    virtual ~EditorScenePreview() = default;
    virtual void update(World &, EditorViewportController &, float dt, bool playing,
                        bool paused) = 0;
    virtual bool active() const = 0;
    virtual bool record(render::Renderer &, render::ResourceHandle color, unsigned width,
                        unsigned height, render::RenderView &camera, bool game) = 0;
    virtual void complete(bool success) = 0;
    virtual ObjectId pick(const ViewportRay &) const = 0;
    virtual std::string_view error() const = 0;
    virtual const ScenePlayback &playback() const = 0;
    virtual std::shared_ptr<animation::RigTake> rig(std::size_t) {
        return {};
    }
    // Optional capture of a scene's solved motion, independent of the live world.
    virtual animation::AvatarTransfer::PoseSampler capture_motion(std::size_t) {
        return {};
    }
    virtual void play(bool) = 0;
    virtual void seek(float seconds) = 0;
    virtual void game_ui(render::Renderer &, void *window, ui::Rect pixels, bool debugVisible,
                         bool collapsed) = 0;
};
} // namespace shinkou::editor
