#pragma once
#include "EditorProfiler.h"
#include "EditorSurface.h"
#include "EditorToolWindow.h"
#include "EditorWindowInput.h"
#include "RigWorkspace.h"
#include "shinkou/World.h"
#include "shinkou/components/GameUiComponents.h"
#include "shinkou/editor/EditorHierarchy.h"
#include "shinkou/editor/EditorLayer.h"
#include "shinkou/editor/EditorLocalization.h"
#include "shinkou/editor/EditorWorldViewport.h"
#include "shinkou/input/InputSystem.h"
#include <algorithm>
#include <unordered_set>

namespace shinkou::editor {
class EditorGameUiImages;
class EditorView final {
    using Box = ui::Rect;
    using Color = ui::ThemeColor;
    using Click = std::function<void(World &)>;
    using Setter = std::function<bool(std::string)>;
    struct Control {
        Box rect;
        std::string id;
        Click click;
    };
    struct Scroll {
        Box rect, thumb;
        float offset{}, limit{};
    };
    struct Edit {
        std::string id, text, original;
        Setter commit;
        bool live = false, selected = true, invalid = false;
        size_t cursor = std::string::npos;
        void replace(std::string_view value);
        void move(EditorKey key);
    };
    EditorLayer &e;
    EditorSurface surface;
    EditorToolWindow toolWindow;
    EditorWindowInput windowInput;
    std::string toolId;
    std::array<std::unique_ptr<EditorView>, 3> toolViews;
    explicit EditorView(EditorLayer &owner, std::string id)
        : e(owner), toolId(std::move(id)), language(owner.layout_.language) {
    }
    void draw_tools(Seconds);
    void begin_canvas(float dpi);
    void settings_window(Box);
    void profiler_window(Box);
    void animation_window(Box);
    std::unique_ptr<RigWorkspace> rigView;
    void rig_window(Box);
    void rig_inspector(Box);
    void rig_preview(Box);
    void rig_curves(Box);
    void rig_pick();
    void rig_tracks(Box);
    void rig_seek(float);
    void rig_pointer();
    void rig_edit(animation::KeyAction, float destination = 0,
                  const math::Transform *value = nullptr);
    bool rig_apply(RigWorkspace::Clip, bool remember = true,
                   std::optional<unsigned> generation = {});
    void rig_file(bool save);
    void rig_transfer(bool addLayer = false);
    void rig_mix_panel(Box);
    void rig_add_layer(RigWorkspace::Clip);
    void rig_mix_bake();
    bool rig_set_layers(std::vector<animation::MotionLayer>, std::size_t selection, bool remember = true);
    void rig_pin();
    void rig_weight(bool first);
    void rig_mix_file(bool save, bool mask);
    const animation::Pose &rig_pose() const;
    void rig_switch(int);
    void rig_history(bool);
    void rig_solve();
    void timeline_pointer();
    float toolElapsed{1};
    Box timeline{}, gameDebugRect{};
    components::GameUiRuntime gameUi;
    std::shared_ptr<EditorGameUiImages> gameUiImages;
    bool gameUiVisible{};
    bool debugCollapsed{};
    render::ResourceHandle previewTarget{};
    std::shared_ptr<const ui::UiImageSnapshot> animationImage;
    float previewElapsed{1}, lastPreviewTime{-1};
    std::uint64_t imageRevision{};
    void scene_animation(Box, EditorScenePreview &);
    void capture_animation(render::Renderer &);
    std::string settingsPage = "general";
    std::string settingsSearch;
    std::string savedMessage;
    bool saveFailed{};
    float rangeStart{}, rangeEnd{1};
    int clipIndex{-1};
    std::uint64_t clipRevision{};
    bool previewRange{};
    std::unique_ptr<EditorProfiler> profiler;
    bool menuPlaying{}, menuPaused{};

    ui::UiRenderList canvas{512};
    EditorLocalization language;
    EditorHierarchy hierarchy;
    EditorUiPerformance stats;
    std::vector<render::RenderPassTiming> timings;
    std::array<EditorWorldViewport, 2> views;
    DockRect area{}, scene{};
    DockLayoutOptions options{};
    std::optional<DockNodePath> splitter;
    EditorInputFrame keys;
    EditorInputContext context = EditorInputContext::Scene;
    std::vector<Control> controls;
    std::unordered_map<std::string, Scroll> scroll;
    std::unordered_map<std::string, Box> qa;
    std::vector<EditorMenuItemModel> menuItems;
    std::string menuLanguage, pressed, focus, dragAsset, renamePath, assetTab = "preview", query,
                                                                     confirmDelete;
    Edit edit;
    Box clip{};
    ui::Vec2 mouse{}, start{};
    std::string cameraButton, scrollDrag;
    float thumbGrip{}, lastWidth{}, lastHeight{}, lastDpi{};
    std::size_t commandIndex{};
    std::vector<std::string> commandMatches;
    void scrollbars(bool popup);
    void change_scale(float);
    void appearance(Box);
    void symbol(Box, std::string_view, Color);

    std::string bindingCapture, bindingError;

    std::uint64_t menuRevision{};
    size_t exampleCount{};
    struct RangeEdit {
        Box rect;
        std::string id;
        double low{}, high{}, step{};
        ObjectId owner{};
    };
    std::unordered_map<std::string, RangeEdit> ranges;
    std::optional<RangeEdit> activeRange;
    std::string componentFilter;
    std::string choiceField;
    bool colorPalette{};
    std::size_t choiceIndex{};
    std::shared_ptr<const std::vector<EditorInspectorChoice>> choiceList;
    void range_input();
    void inspector_number(Box, const EditorInspectorField &);
    void inspector_choices(Box, const EditorInspectorField &);
    void choices_popup(Box);
    void choose(std::size_t);
    bool choiceKey(EditorKey);
    void shortcuts(Box r);
    void capture_binding(EditorKey);
    void set_binding(EditorKeyBinding);
    bool qaEnabled = false, showCommands = false, dragged = false, showComponents = false;
    float font = 14, row = 26, scale = 1;
    std::size_t texts = 0, visibleAssets = 0;
    struct Palette {
        Color window, panel, raised, line, fg, dim, accent, selected, onAccent, warning, success,
            danger;
    } c;
    std::string tr(std::string_view en) const {
        return std::string(language.text(en));
    }
    std::string label(const char *en, const char *zh) const {
        return language.is_chinese() ? zh : en;
    }
    static Box rect(DockRect d) {
        return {d.x, d.y, d.width, d.height};
    }
    static constexpr unsigned menuBase = 42000;
    void update_menu();
    void text(Box, std::string_view, Color, ui::TextAlign align = ui::TextAlign::Start,
              float size = 0);
    void control(Box, std::string, Click);
    void checkbox(Box, std::string, std::string, Click, bool);
    void button(Box, std::string, std::string, Click, bool selected = false, bool enabled = true);
    void field(Box, std::string, std::string, Setter, bool live = false, std::string hint = {});
    void command(Box, std::string, std::string, EditorCommand, std::string target = {},
                 bool selected = false);
    float scrolling(std::string id, Box r, float content);
    void finish(bool cancel);
    std::unordered_set<ComponentId> collapsed;
    struct Scrub {
        std::string id;
        float initial, step;
        Setter apply;
    };
    std::unordered_map<std::string, Scrub> scrubs;
    std::optional<Scrub> activeScrub;
    ObjectId inspected{};
    float sampleElapsed{1};
    std::size_t hierarchyCursor{};
    void key(EditorKey, World &);
    void pointer(const input::InputEvent &, World &);
    const Control *hit() const;
    void toolbar(float);
    void panel(const DockPanelLayout &, render::Renderer &, World &, Seconds, FrameIndex);
    void tree(Box);
    void assets(Box);
    void inspector(Box);
    void component_picker(Box);
    void preview(Box);
    void tools(Box, const std::string &, render::Renderer &);
    void commands(float, float);
    void viewport_panel(Box, bool, render::Renderer &, World &, Seconds);
    void gizmo(Box, World &);
    struct AxisDrag {
        std::string id;
        PropertyValue base;
        math::Vec2 direction;
        int axis{};
        float units{};
    };
    std::optional<AxisDrag> axis;
    std::unordered_map<std::string, AxisDrag> handles;
    void change_axis(float);

  public:
    void open_component_picker();
    explicit EditorView(EditorLayer &owner) : e(owner), language(owner.layout_.language) {
        update_menu();
        windowInput.attach(e.nativeWindow_);
    }
    static bool is_tool(std::string_view id) {
        return id == "settings" || id == "profiler" || id == "animation";
    }
    void activate_tool(std::string_view);
    void write_tool_regions(std::ostream &) const;
    void capture_render_stats(render::Renderer &);
    void process_input(const input::InputSystem &, World &);
    void draw(render::Renderer &, World &, Seconds, FrameIndex);
    bool menu_command(std::uint32_t, World &);
    void shutdown(render::Renderer *);
    void set_qa_enabled(bool value) {
        qaEnabled = value;
        qa.clear();
    }
    const auto &regions() const {
        return qa;
    }
    const auto &performance() const {
        return stats;
    }
    auto draw_commands() const {
        return canvas.size();
    }
    auto labeled_controls() const {
        return texts;
    }
    auto visible_assets() const {
        return visibleAssets;
    }
    auto world_model_cache_count() const {
        return views[0].cached_model_count() + views[1].cached_model_count();
    }
    DockRect viewport() const {
        return scene;
    }
    float asset_scroll() const {
        const auto it = scroll.find("assets");
        return it == scroll.end() ? 0 : it->second.offset;
    }
    const auto &focused() const {
        return edit.id.empty() ? focus : edit.id;
    }
    const auto &asset_tab() const {
        return assetTab;
    }
    const auto &asset_edit_target() const {
        return renamePath;
    }
    float font_pixels() const {
        return font * scale;
    }
    std::string framebuffer_size() const {
        return std::to_string(int(e.displayWidth_)) + "x" + std::to_string(int(e.displayHeight_));
    }
};
} // namespace shinkou::editor
