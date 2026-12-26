#include "shinkou/components/GameUi.h"
#include "shinkou/input/InputSystem.h"
#include "shinkou/ui/Components.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>

namespace shinkou::components {
namespace {
using ui::Rect;
constexpr auto saved = PropertyFlags::Serialized;

bool finite(math::Vec2 v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y);
}
bool positive(Rect r) noexcept {
    return r.width > 0 && r.height > 0 && std::isfinite(r.x) && std::isfinite(r.y) &&
           std::isfinite(r.right()) && std::isfinite(r.bottom());
}
Rect intersect(Rect a, Rect b) noexcept {
    const auto left = std::max(a.x, b.x), top = std::max(a.y, b.y);
    return {left, top, std::max(0.f, std::min(a.right(), b.right()) - left),
            std::max(0.f, std::min(a.bottom(), b.bottom()) - top)};
}
float unit(float x) noexcept {
    return std::isfinite(x) ? std::clamp(x, 0.f, 1.f) : 0.f;
}
ui::ThemeColor rgba(Color c) noexcept {
    return {unit(c.r), unit(c.g), unit(c.b), unit(c.a)};
}
float radius(float r, Rect box) noexcept {
    return std::isfinite(r) ? std::clamp(r, 0.f, .5f * std::min(box.width, box.height)) : 0.f;
}
bool valid_range(const GameUiSlider &s) noexcept {
    return std::isfinite(s.value) && std::isfinite(s.minimum) && std::isfinite(s.maximum) &&
           s.minimum < s.maximum && std::isfinite(s.step) && s.step >= 0;
}
template <typename T> bool active(const T *component) noexcept {
    return component && component->enabled();
}
Rect anchored(Rect r, const GameUiRectTransform &t) noexcept {
    if (!finite(t.anchorMin) || !finite(t.anchorMax) || !finite(t.pivot) || !finite(t.offset) ||
        !finite(t.size) || t.anchorMax.x < t.anchorMin.x || t.anchorMax.y < t.anchorMin.y)
        return {};
    return {r.x + r.width * t.anchorMin.x + t.offset.x - t.size.x * t.pivot.x,
            r.y + r.height * t.anchorMin.y + t.offset.y - t.size.y * t.pivot.y,
            r.width * (t.anchorMax.x - t.anchorMin.x) + t.size.x,
            r.height * (t.anchorMax.y - t.anchorMin.y) + t.size.y};
}
Rect image_bounds(Rect r, const ui::UiImageSnapshot &image, GameUiImage::Fit fit) noexcept {
    if (fit == GameUiImage::Fit::Stretch)
        return r;
    const float x = r.width / image.width, y = r.height / image.height;
    const float scale = fit == GameUiImage::Fit::Contain ? std::min(x, y) : std::max(x, y);
    const float w = scale * image.width, h = scale * image.height;
    return {r.x + .5f * (r.width - w), r.y + .5f * (r.height - h), w, h};
}

// Ranges are bounded before conversion to size_t, even for extreme scroll values.
std::size_t cell_index(double index, std::size_t count) noexcept {
    return static_cast<std::size_t>(std::clamp(index, 0., static_cast<double>(count)));
}
} // namespace

void GameUiRectTransform::define_properties(PropertyBuilder &p) {
    p.add("anchorMin", &anchorMin);
    p.add("anchorMax", &anchorMax);
    p.add("pivot", &pivot);
    p.add("offset", &offset);
    p.add("size", &size);
}
void GameUiPanel::define_properties(PropertyBuilder &p) {
    p.add("color", &color);
    p.add("radius", &radius, saved, 0, 4096, 1);
}
void GameUiLayoutGroup::define_properties(PropertyBuilder &p) {
    p.add_enum("mode", &mode, {{0, "Column"}, {1, "Row"}, {2, "Grid"}});
    p.add("cellSize", &cellSize);
    p.add("gap", &gap);
    p.add("scroll", &scroll);
    p.add("padding", &padding);
    p.add("columns", &columns, saved, 1, 100000, 1);
    p.add("fillCrossAxis", &fillCrossAxis);
}
void GameUiImage::define_properties(PropertyBuilder &p) {
    p.add("asset", &asset);
    p.add_enum("fit", &fit, {{0, "Stretch"}, {1, "Contain"}, {2, "Cover"}});
}
bool GameUiImage::bind(const std::string &key, std::shared_ptr<const ui::UiImageSnapshot> pixels) {
    if (key != asset.uri || !pixels || !pixels->valid() ||
        pixels->width > std::numeric_limits<std::uint32_t>::max() / 4u ||
        pixels->height > std::numeric_limits<std::size_t>::max() / (pixels->width * 4u))
        return false;
    boundPath_ = key;
    pixels_ = std::move(pixels);
    return true;
}
void GameUiImage::unbind() noexcept {
    boundPath_.clear();
    pixels_.reset();
}
std::shared_ptr<const ui::UiImageSnapshot> GameUiImage::snapshot() const noexcept {
    return boundPath_ == asset.uri ? pixels_ : nullptr;
}
void GameUiButton::define_properties(PropertyBuilder &p) {
    p.add("label", &label);
    p.add("interactable", &interactable);
    p.add("fontSize", &fontSize, saved, 1, 256, 1);
    p.add("radius", &radius, saved, 0, 4096, 1);
    p.add("normal", &normal);
    p.add("hover", &hover);
    p.add("pressed", &pressed);
    p.add("disabled", &disabled);
    p.add("foreground", &foreground);
}
void GameUiSlider::define_properties(PropertyBuilder &p) {
    p.add("interactable", &interactable);
    p.add("vertical", &vertical);
    p.add("minimum", &minimum);
    p.add("maximum", &maximum);
    p.add("step", &step, saved, 0, std::numeric_limits<float>::max());
    p.add("value", &value);
    p.add("track", &track);
    p.add("fill", &fill);
    p.add("thumb", &thumb);
}

void register_game_ui_components(World &world) {
    world.register_component_type<GameUiRectTransform>("GameUI.RectTransform");
    world.register_component_type<GameUiPanel>("GameUI.Panel");
    world.register_component_type<GameUiLayoutGroup>("GameUI.LayoutGroup");
    world.register_component_type<GameUiImage>("GameUI.Image");
    world.register_component_type<GameUiButton>("GameUI.Button");
    world.register_component_type<GameUiSlider>("GameUI.Slider");
}
bool has_game_ui(const GameObject &o) noexcept {
    if (o.transform_component() && o.component_count() == 1)
        return false;
    return o.has_component<GameUiText>() || o.has_component<GameUiMeter>() ||
           o.has_component<ImGuiDebugComponent>() || o.has_component<GameUiRectTransform>() ||
           o.has_component<GameUiPanel>() || o.has_component<GameUiLayoutGroup>() ||
           o.has_component<GameUiImage>() || o.has_component<GameUiButton>() ||
           o.has_component<GameUiSlider>();
}
bool is_game_ui_type(std::string_view name) noexcept {
    return name == "GameUI.Text" || name == "GameUI.Meter" || name == "GameUI.ImGui" ||
           name == "GameUI.RectTransform" || name == "GameUI.Panel" ||
           name == "GameUI.LayoutGroup" || name == "GameUI.Image" || name == "GameUI.Button" ||
           name == "GameUI.Slider";
}

struct GameUiRuntime::Impl {
    struct Node {
        const GameObject *owner;
        const GameUiRectTransform *transform;
        const GameUiPanel *panel;
        const GameUiLayoutGroup *group;
        const GameUiImage *image;
        const GameUiButton *button;
        const GameUiSlider *slider;
        const GameUiText *text;
        const GameUiMeter *meter;
        const ImGuiDebugComponent *debug;
        std::size_t begin{}, end{};
    };
    struct Item {
        std::size_t node;
        Rect rect, clip;
        bool inGroup;
    };
    struct Hit {
        ComponentId id;
        Rect rect, clip;
    };
    std::vector<Node> nodes;
    std::vector<const ImGuiDebugComponent *> debug;
    std::vector<std::size_t> children, roots;
    std::vector<Item> stack, visible;
    std::vector<Hit> hits;
    std::unordered_map<ObjectId, std::size_t> indices;
    std::vector<ObjectId> selection;
    std::uint64_t instance{}, composition{}, hierarchy{};
    bool filtered{}, pointerKnown{};
    ui::Vec2 pointer{};
    ComponentId capture{}, hover{};

    bool current(const World &w) const noexcept {
        return instance == w.instance_id() && composition == w.composition_revision() &&
               hierarchy == w.hierarchy_revision();
    }
    // A full-world layout visits only the nine UI component pools. A new
    // non-UI object can invalidate the graph without requiring a scene scan.
    template <class T> void gather(const World &world, const T *Node::*member) {
        world.each_component<T>([&](const T &component) {
            const auto &owner = component.game_object();
            if (!owner.active_in_hierarchy() || owner.destroy_requested())
                return;
            const auto entry = indices.try_emplace(owner.id(), nodes.size());
            if (entry.second) {
                nodes.push_back({});
                nodes.back().owner = &owner;
            }
            nodes[entry.first->second].*member = &component;
        });
    }
    void rebuild(const World &world, const std::vector<ObjectId> *owners) {
        instance = world.instance_id();
        composition = world.composition_revision();
        hierarchy = world.hierarchy_revision();
        filtered = owners != nullptr;
        if (owners)
            selection = *owners;
        else
            selection.clear();
        nodes.clear();
        indices.clear();
        roots.clear();
        children.clear();
        debug.clear();
        if (owners) {
            for (auto id : *owners) {
                const auto *o = world.find_object(id);
                if (!o || !o->active_in_hierarchy() || o->destroy_requested())
                    continue;
                const Node item{o, o->get_component<GameUiRectTransform>(), o->get_component<GameUiPanel>(),
                                o->get_component<GameUiLayoutGroup>(), o->get_component<GameUiImage>(),
                                o->get_component<GameUiButton>(), o->get_component<GameUiSlider>(),
                                o->get_component<GameUiText>(), o->get_component<GameUiMeter>(),
                                o->get_component<ImGuiDebugComponent>()};
                if ((item.transform || item.panel || item.group || item.image || item.button ||
                     item.slider || item.text || item.meter || item.debug) &&
                    indices.try_emplace(id, nodes.size()).second)
                    nodes.push_back(item);
            }
        } else {
            gather(world, &Node::transform);
            gather(world, &Node::panel);
            gather(world, &Node::group);
            gather(world, &Node::image);
            gather(world, &Node::button);
            gather(world, &Node::slider);
            gather(world, &Node::text);
            gather(world, &Node::meter);
            gather(world, &Node::debug);
        }
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            auto &node = nodes[i];
            if (node.debug)
                debug.push_back(node.debug);
            const auto *parent = node.owner->parent();
            if (!parent || !indices.count(parent->id()))
                roots.push_back(i);
            node.begin = children.size();
            for (const auto &child : node.owner->children()) {
                const auto found = indices.find(child->id());
                if (found != indices.end())
                    children.push_back(found->second);
            }
            node.end = children.size();
        }
        // Pool traversal order changes on swap removal. Preserve insertion
        // order for roots and respect an explicit host's order if supplied.
        if (!owners) {
            std::sort(roots.begin(), roots.end(), [&](auto a, auto b) {
                return nodes[a].owner->id() < nodes[b].owner->id();
            });
            std::sort(debug.begin(), debug.end(), [](const auto *a, const auto *b) {
                return a->game_object().id() < b->game_object().id();
            });
        }
    }

    void enqueue_grid(const Node &node, Rect r, Rect clip) {
        const auto &group = *node.group;
        auto cell = group.cellSize;
        const auto pad = group.padding;
        if (!finite(cell) || !finite(group.gap) || !finite(group.scroll) ||
            !(pad.x >= 0 && pad.y >= 0 && pad.z >= 0 && pad.w >= 0) ||
            group.gap.x < 0 || group.gap.y < 0)
            return;
        r = r.inset(ui::Insets{pad.x, pad.y, pad.z, pad.w});
        clip = intersect(clip, r);
        if (!positive(clip) || !positive(r))
            return;
        const auto count = node.end - node.begin;
        using Mode = GameUiLayoutGroup::Mode;
        const auto columns = group.mode == Mode::Column ? 1u
            : group.mode == Mode::Row ? count : std::min<std::size_t>(count, group.columns);
        if (!columns)
            return;
        const auto rows = (count - 1) / columns + 1;
        if (group.fillCrossAxis && group.mode == Mode::Column)
            cell.x = r.width;
        if (group.fillCrossAxis && group.mode == Mode::Row)
            cell.y = r.height;
        if (!(cell.x > 0 && cell.y > 0))
            return;
        const double dx = double(cell.x) + group.gap.x, dy = double(cell.y) + group.gap.y;
        const double x = double(r.x) - group.scroll.x, y = double(r.y) - group.scroll.y;
        const auto left = cell_index(std::floor((clip.x - x) / dx), columns);
        const auto top = cell_index(std::floor((clip.y - y) / dy), rows);
        const auto right = cell_index(std::ceil((clip.right() - x) / dx), columns);
        const auto bottom = cell_index(std::ceil((clip.bottom() - y) / dy), rows);
        for (auto j = bottom; j > top; --j) {
            const auto start = (j - 1) * columns;
            for (auto i = std::min(right, count - start); i > left; --i) {
                const Rect cellBox{float(x + (i - 1) * dx), float(y + (j - 1) * dy), cell.x, cell.y};
                stack.push_back({children[node.begin + start + i - 1], cellBox, clip, true});
            }
        }
    }

    void arrange(Rect viewport) {
        stack.clear();
        visible.clear();
        hits.clear();
        if (!positive(viewport))
            return;
        for (auto it = roots.rbegin(); it != roots.rend(); ++it)
            stack.push_back({*it, viewport, viewport, false});
        while (!stack.empty()) {
            auto item = stack.back();
            stack.pop_back();
            const auto &node = nodes[item.node];
            if (!item.inGroup) {
                if (active(node.transform))
                    item.rect = anchored(item.rect, *node.transform);
                else if (node.button || node.slider) {
                    item.rect.width = std::min(160.f, item.rect.width);
                    item.rect.height = std::min(36.f, item.rect.height);
                }
            }
            if (!positive(item.rect))
                continue;
            item.clip = intersect(item.clip, item.rect);
            if (!positive(item.clip))
                continue;
            visible.push_back(item);
            if (active(node.slider) && node.slider->interactable && valid_range(*node.slider))
                hits.push_back({node.slider->id(), item.rect, item.clip});
            else if (active(node.button) && node.button->interactable)
                hits.push_back({node.button->id(), item.rect, item.clip});
            if (node.begin == node.end)
                continue;
            if (active(node.group))
                enqueue_grid(node, item.rect, item.clip);
            else
                for (auto i = node.end; i > node.begin; --i)
                    stack.push_back({children[i - 1], item.rect, item.clip, false});
        }
    }

    const Hit *find_hit(ComponentId id) const noexcept {
        for (const auto &hit : hits)
            if (hit.id == id)
                return &hit;
        return nullptr;
    }
    ComponentId hit_test(ui::Vec2 point) const noexcept {
        for (auto it = hits.rbegin(); it != hits.rend(); ++it)
            if (it->clip.contains(point))
                return it->id;
        return 0;
    }
};

GameUiRuntime::GameUiRuntime() : impl_(std::make_unique<Impl>()) {}
GameUiRuntime::~GameUiRuntime() = default;

GameUiState GameUiRuntime::layout(const World &world, Rect viewport,
                                  const std::vector<ObjectId> *owners) {
    auto &ui = *impl_;
    if (ui.instance != world.instance_id())
        cancel_input();
    if (!ui.current(world) || ui.filtered != (owners != nullptr) ||
        (owners && ui.selection != *owners))
        ui.rebuild(world, owners);
    ui.arrange(viewport);
    if (ui.capture && !ui.find_hit(ui.capture))
        ui.capture = 0;
    ui.hover = ui.pointerKnown ? ui.hit_test(ui.pointer) : 0;
    for (const auto *debug : ui.debug)
        if (debug->enabled())
            return {true, debug->startCollapsed};
    return {};
}

void GameUiRuntime::paint(const World &world, ui::UiRenderList &list, GameUiImageSource *images) const {
    const auto &state = *impl_;
    if (!state.current(world))
        return;
    for (const auto &item : state.visible) {
        const auto &node = state.nodes[item.node];
        const auto r = item.rect, clip = item.clip;
        const bool partial = r.x < clip.x || r.y < clip.y || r.right() > clip.right() ||
                             r.bottom() > clip.bottom();
        const bool managed = item.inGroup || active(node.transform);
        const bool clipItem = partial || (active(node.image) && node.image->fit == GameUiImage::Fit::Cover);
        if (clipItem)
            list.begin_clip(clip);
        if (active(node.panel))
            list.rect(r, rgba(node.panel->color), radius(node.panel->radius, r));
        if (active(node.button)) {
            const auto &b = *node.button;
            const auto &color = !b.interactable ? b.disabled
                : state.hover != b.id() ? b.normal
                : state.capture == b.id() ? b.pressed : b.hover;
            list.rect(r, rgba(color), radius(b.radius, r));
        }
        if (active(node.image)) {
            auto image = node.image->snapshot();
            if (!image && images && !node.image->asset.uri.empty())
                image = images->resolve(node.image->asset.uri);
            if (image && image->valid()) {
                const auto bounds = image_bounds(r, *image, node.image->fit);
                if (positive(bounds))
                    list.image(bounds, std::move(image));
            }
        }
        if (active(node.button) && !node.button->label.empty() &&
            std::isfinite(node.button->fontSize) && node.button->fontSize > 0)
            list.text(r, node.button->label, rgba(node.button->foreground), node.button->fontSize,
                      {}, ui::TextAlign::Center, ui::TextOverflow::Ellipsis);
        if (active(node.slider) && valid_range(*node.slider)) {
            const auto &s = *node.slider;
            const float t = unit(float((double(s.value) - s.minimum) / (double(s.maximum) - s.minimum)));
            auto fill = r, thumb = r;
            if (s.vertical) {
                fill.height *= t;
                fill.y = r.bottom() - fill.height;
                thumb.height = std::min(8.f, r.height);
                thumb.y += (r.height - thumb.height) * (1 - t);
            } else {
                fill.width *= t;
                thumb.width = std::min(8.f, r.width);
                thumb.x += (r.width - thumb.width) * t;
            }
            list.rect(r, rgba(s.track), 2);
            if (positive(fill))
                list.rect(fill, rgba(s.fill), 2);
            list.rect(thumb, rgba(s.thumb), 2);
        }
        if (active(node.text)) {
            const auto &t = *node.text;
            const Rect box = managed ? r : Rect{r.x + t.x, r.y + t.y, r.width - t.x, t.size * 1.6f};
            if (positive(box) && std::isfinite(t.size) && t.size > 0) {
                const bool overflow = !managed && !clipItem &&
                    (box.x < clip.x || box.y < clip.y || box.bottom() > clip.bottom());
                if (overflow)
                    list.begin_clip(clip);
                list.text(box, t.text, {1, 1, 1, 1}, t.size);
                if (overflow)
                    list.end_clip();
            }
        }
        if (active(node.meter)) {
            const auto &m = *node.meter;
            auto box = managed ? r : Rect{r.x + m.x, r.y + m.y, m.width, m.height};
            if (positive(box)) {
                const bool overflow = !managed && !clipItem &&
                    (box.x < clip.x || box.y < clip.y || box.right() > clip.right() ||
                     box.bottom() > clip.bottom());
                if (overflow)
                    list.begin_clip(clip);
                list.rect(box, {.04f, .06f, .1f, .9f}, 2);
                box.width *= unit(m.value);
                if (box.width > 0)
                    list.rect(box, {.17f, .8f, .79f, 1}, 2);
                if (overflow)
                    list.end_clip();
            }
        }
        if (clipItem)
            list.end_clip();
    }
}

GameUiState GameUiRuntime::render(const World &world, ui::UiRenderList &list, Rect viewport) {
    const auto state = layout(world, viewport);
    paint(world, list);
    return state;
}
GameUiState GameUiRuntime::render(const World &world, const std::vector<ObjectId> &owners,
                                  ui::UiRenderList &list, Rect viewport) {
    const auto state = layout(world, viewport, &owners);
    paint(world, list);
    return state;
}

bool GameUiRuntime::process_input(World &world, const input::InputEvent &event, float dpi) {
    auto &state = *impl_;
    using Type = input::InputEventType;
    if (event.type == Type::FocusLost || state.instance != world.instance_id()) {
        cancel_input();
        return false;
    }
    const bool down = event.type == Type::MouseButtonDown;
    const bool up = event.type == Type::MouseButtonUp;
    if (down || up) {
        if (event.control != "mouse:left")
            return false;
    } else if (event.type != Type::MouseMove) {
        return false;
    }
    if (!(dpi > 0) || !std::isfinite(dpi) || !finite(event.position)) {
        cancel_input();
        return false;
    }
    const ui::Vec2 p{event.position.x / dpi, event.position.y / dpi};
    if (!std::isfinite(p.x) || !std::isfinite(p.y)) {
        cancel_input();
        return false;
    }
    state.pointerKnown = true;
    state.pointer = p;
    state.hover = state.hit_test(p);
    if (down && !event.repeat)
        state.capture = state.hover;
    if (!state.capture)
        return !up && state.hover != 0;
    const auto captured = state.capture;
    if (up)
        state.capture = 0;
    // Resolve by ID rather than retaining a pointer across routed events.
    // Objects may have been removed after layout, even during the same frame.
    auto *target = world.find_component(captured);
    if (!target || !target->is_active_and_enabled()) {
        cancel_input();
        return false;
    }
    if (auto *button = dynamic_cast<GameUiButton *>(target); button && button->interactable) {
        if (up && state.hover == captured && button->clicks_ < UINT32_MAX)
            ++button->clicks_;
        return true;
    }
    if (auto *slider = dynamic_cast<GameUiSlider *>(target);
        slider && slider->interactable && valid_range(*slider)) {
        if (const auto *hit = state.find_hit(captured)) {
            const auto r = hit->rect;
            const double fraction = std::clamp(slider->vertical
                ? (double(r.bottom()) - p.y) / r.height : (double(p.x) - r.x) / r.width, 0., 1.);
            const double lo = slider->minimum, hi = slider->maximum;
            const double raw = fraction == 1 ? hi : lo + (hi - lo) * fraction;
            const double value = slider->step > 0
                ? ui::Slider::quantize(raw, lo, hi, slider->step) : raw;
            if (std::isfinite(value) && slider->value != float(value)) {
                slider->value = float(value);
                slider->changed_ = true;
            }
            return true;
        }
    }
    cancel_input();
    return false;
}
bool GameUiRuntime::captures_pointer() const noexcept { return impl_->capture != 0; }
void GameUiRuntime::cancel_input() noexcept {
    impl_->capture = impl_->hover = 0;
    impl_->pointerKnown = false;
}
void GameUiRuntime::clear() noexcept { *impl_ = Impl{}; }
std::size_t GameUiRuntime::visible_count() const noexcept { return impl_->visible.size(); }
Rect GameUiRuntime::bounds(ObjectId id) const noexcept {
    const auto index = impl_->indices.find(id);
    if (index != impl_->indices.end())
        for (const auto &item : impl_->visible)
            if (item.node == index->second)
                return item.rect;
    return {};
}
} // namespace shinkou::components
