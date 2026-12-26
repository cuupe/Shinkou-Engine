#pragma once

#include "shinkou/World.h"
#include "shinkou/ui/Render.h"

namespace shinkou::input {
struct InputEvent;
}

namespace shinkou::components {

// Coordinates are logical pixels in the parent UI rectangle, Y down.
// Fixed anchors use offset as the pivot position. Stretching anchors add
// (anchorMax - anchorMin) * parentSize to size, which may then be negative.
class GameUiRectTransform final : public Component {
  public:
    math::Vec2 anchorMin{}, anchorMax{}, pivot{}, offset{}, size{160, 36};
    std::string_view type_name() const noexcept override { return "GameUI.RectTransform"; }
    void define_properties(PropertyBuilder &) override;
};

class GameUiPanel final : public Component {
  public:
    Color color{.05f, .08f, .12f, .94f};
    float radius{4};
    std::string_view type_name() const noexcept override { return "GameUI.Panel"; }
    void define_properties(PropertyBuilder &) override;
};

// The group overrides the rectangles of direct UI children. Disabled
// widgets retain their slot. Inactive objects drop out of the layout.
// Only visible rows and columns are visited after the topology is cached.
class GameUiLayoutGroup final : public Component {
  public:
    enum class Mode : std::uint8_t { Column, Row, Grid };
    Mode mode{Mode::Column};
    math::Vec2 cellSize{160, 36}, gap{4, 4}, scroll{};
    math::Vec4 padding{}; // left, top, right, bottom
    std::uint32_t columns{2};
    bool fillCrossAxis{true}; // Column fills width, Row fills height
    std::string_view type_name() const noexcept override { return "GameUI.LayoutGroup"; }
    void define_properties(PropertyBuilder &) override;
};

class GameUiImage final : public Component {
    std::string boundPath_;
    std::shared_ptr<const ui::UiImageSnapshot> pixels_;

  public:
    enum class Fit : std::uint8_t { Stretch, Contain, Cover };
    AssetRef asset{};
    Fit fit{Fit::Contain};
    std::string_view type_name() const noexcept override { return "GameUI.Image"; }
    void define_properties(PropertyBuilder &) override;

    // Publish decoded immutable BGRA8 pixels on the game thread. Passing
    // the original key prevents late asynchronous loads replacing a new asset.
    bool bind(const std::string &key, std::shared_ptr<const ui::UiImageSnapshot> pixels);
    bool bind(std::shared_ptr<const ui::UiImageSnapshot> pixels) {
        return bind(asset.uri, std::move(pixels));
    }
    void unbind() noexcept;
    std::shared_ptr<const ui::UiImageSnapshot> snapshot() const noexcept;
};

class GameUiButton final : public Component {
    friend class GameUiRuntime;
    std::uint32_t clicks_{};

  public:
    std::string label{"Button"};
    bool interactable{true};
    float fontSize{16}, radius{4};
    Color normal{.10f, .34f, .65f, 1}, hover{.16f, .45f, .86f, 1};
    Color pressed{.06f, .24f, .45f, 1}, disabled{.22f, .25f, .30f, 1}, foreground{};
    std::string_view type_name() const noexcept override { return "GameUI.Button"; }
    void define_properties(PropertyBuilder &) override;
    bool consume_click() noexcept {
        if (!clicks_)
            return false;
        --clicks_;
        return true;
    }

  protected:
    void on_disable() override { clicks_ = 0; }
};

class GameUiSlider final : public Component {
    friend class GameUiRuntime;
    bool changed_{};

  public:
    bool interactable{true}, vertical{}; // vertical increases upwards
    float value{.5f}, minimum{}, maximum{1}, step{}; // step 0 is continuous
    Color track{.15f, .19f, .24f, 1}, fill{.08f, .62f, .75f, 1}, thumb{};
    std::string_view type_name() const noexcept override { return "GameUI.Slider"; }
    void define_properties(PropertyBuilder &) override;
    bool consume_changed() noexcept { return std::exchange(changed_, false); }

  protected:
    void on_disable() override { changed_ = false; }
};

struct GameUiState {
    bool debug{}, collapsed{true};
};

// Optional fallback for visible images with no explicit snapshot. Look up
// immutable pixels only, without blocking or changing the scene in resolve().
struct GameUiImageSource {
    virtual ~GameUiImageSource() = default;
    virtual std::shared_ptr<const ui::UiImageSnapshot> resolve(const std::string &uri) = 0;
};

void register_game_ui_components(World &);
bool has_game_ui(const GameObject &) noexcept;
bool is_game_ui_type(std::string_view) noexcept;

// Keep one per viewport. Layout and input use the same clipped, back-to-front
// list. Input targets the last presented logical rectangles. Pass the DPI
// scale for native pixel coordinates or 1 for already converted positions.
class GameUiRuntime final {
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    GameUiRuntime();
    ~GameUiRuntime();
    GameUiRuntime(const GameUiRuntime &) = delete;
    GameUiRuntime &operator=(const GameUiRuntime &) = delete;

    GameUiState render(const World &, ui::UiRenderList &, ui::Rect viewport);
    GameUiState render(const World &, const std::vector<ObjectId> &owners, ui::UiRenderList &,
                       ui::Rect viewport);
    // Optional staged use for custom input loops. Painting after a structural
    // change requires another layout. Neither method retains the render list.
    GameUiState layout(const World &, ui::Rect viewport,
                       const std::vector<ObjectId> *owners = nullptr);
    void paint(const World &, ui::UiRenderList &, GameUiImageSource *images = nullptr) const;
    bool process_input(World &, const input::InputEvent &, float dpiScale = 1.f);
    bool captures_pointer() const noexcept;
    void cancel_input() noexcept;
    void clear() noexcept;
    std::size_t visible_count() const noexcept;
    ui::Rect bounds(ObjectId) const noexcept; // empty for offscreen owners
};
} // namespace shinkou::components
