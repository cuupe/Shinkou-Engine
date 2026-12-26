#include "shinkou/components/InputComponents.h"
#include "shinkou/World.h"
#include <algorithm>
#include <unordered_set>

namespace shinkou::components {

PlayerInputComponent::PlayerInputComponent() {
    configure({}, {"MoveX", "MoveY", "Jump", "Fire"});
}

bool PlayerInputComponent::configure(std::string prefix, const std::vector<std::string> &names) {
    if (names.size() > MaxPropertyArraySize || prefix.find('\0') != std::string::npos)
        return false;
    std::unordered_set<std::string_view> unique;
    std::vector<Slot> next;
    next.reserve(names.size());
    for (const auto &name : names) {
        if (name.empty() || name.find('\0') != std::string::npos || !unique.emplace(name).second)
            return false;
        next.push_back({name, prefix + name, {}});
    }
    prefix_ = std::move(prefix);
    slots_ = std::move(next);
    return true;
}

ActionSample PlayerInputComponent::action_at(std::size_t i) const noexcept {
    return i < slots_.size() ? slots_[i].sample : ActionSample{};
}

ActionSample PlayerInputComponent::read(std::string_view name, std::size_t &hint) const noexcept {
    if (name.empty())
        return {};
    if (hint < slots_.size() && slots_[hint].name == name)
        return slots_[hint].sample;
    for (std::size_t i = 0; i < slots_.size(); ++i)
        if (slots_[i].name == name) {
            hint = i;
            return slots_[i].sample;
        }
    return {};
}

ActionSample PlayerInputComponent::action(std::string_view name) const noexcept {
    std::size_t hint = 0;
    return read(name, hint);
}

void PlayerInputComponent::sample(const input::InputSystem &input) noexcept {
    for (auto &slot : slots_) {
        auto &value = slot.sample;
        if (!input.read_action(slot.key, value.value, value.state) || !std::isfinite(value.value))
            value = {};
        else
            value.bound = true;
    }
}

void PlayerInputComponent::clear_samples() noexcept {
    for (auto &slot : slots_)
        slot.sample = {};
}

void PlayerInputComponent::define_properties(PropertyBuilder &p) {
    p.add_custom("prefix", PropertyType::String, [this] { return PropertyValue{prefix_}; },
        [this](const PropertyValue &v) {
            const auto *prefix = std::get_if<std::string>(&v);
            if (!prefix)
                return false;
            std::vector<std::string> names;
            names.reserve(slots_.size());
            for (const auto &slot : slots_)
                names.push_back(slot.name);
            return configure(*prefix, names);
        });
    p.add_custom("actions", PropertyType::Array, [this] {
        PropertyArray names;
        names.values.reserve(slots_.size());
        for (const auto &slot : slots_)
            names.values.emplace_back(slot.name);
        return PropertyValue{std::move(names)};
    }, [this](const PropertyValue &v) {
        const auto *items = std::get_if<PropertyArray>(&v);
        if (!items || items->values.size() > MaxPropertyArraySize)
            return false;
        std::vector<std::string> names;
        names.reserve(items->values.size());
        for (const auto &item : items->values) {
            const auto *name = std::get_if<std::string>(&item);
            if (!name)
                return false;
            names.push_back(*name);
        }
        return configure(prefix_, names);
    });
}

void InputReceiverComponent::clear_samples() noexcept {
    x_ = y_ = {};
    axes_ = {};
}

void InputReceiverComponent::sample() noexcept {
    auto &owner = game_object();
    const auto *node = source.id ? owner.world().find_object(source.id) : &owner;
    const PlayerInputComponent *player = nullptr;
    while (node) {
        player = node->get_component<PlayerInputComponent>();
        if (source.id || player)
            break;
        node = node->parent();
    }
    if (!player || !player->is_active_and_enabled()) {
        clear_samples();
        return;
    }
    x_ = player->read(action, xHint_);
    y_ = player->read(verticalAction, yHint_);
    axes_ = {};
    if (!std::isfinite(deadZone) || deadZone < 0 || deadZone >= 1 ||
        !std::isfinite(sensitivity) || std::abs(sensitivity) > 100)
        return;
    const math::Vec2 raw{x_.value, y_.value};
    const auto length2 = raw.x * raw.x + raw.y * raw.y;
    if (length2 <= deadZone * deadZone)
        return;
    if (!deadZone && (!clampMagnitude || length2 <= 1)) {
        axes_ = raw * sensitivity;
        return;
    }
    const float length = std::sqrt(length2);
    const float magnitude = (length - deadZone) / (1.f - deadZone);
    const float adjusted = clampMagnitude ? std::min(magnitude, 1.f) : magnitude;
    axes_ = raw * (sensitivity * adjusted / length);
}

void InputReceiverComponent::define_properties(PropertyBuilder &p) {
    p.add("source", &source);
    p.add("action", &action);
    p.add("verticalAction", &verticalAction);
    p.add("sensitivity", &sensitivity, PropertyFlags::Serialized, -100, 100, .01);
    p.add("deadZone", &deadZone, PropertyFlags::Serialized, 0, .999, .01);
    p.add("clampMagnitude", &clampMagnitude);
    p.add_read_only("axes", PropertyType::Vec2, [this] { return PropertyValue{axes_}; });
    p.add_read_only("down", PropertyType::Bool, [this] { return PropertyValue{down()}; });
}

void sample_game_input(World &world, const input::InputSystem &input, bool enabled) noexcept {
    const auto &events = input.events();
    enabled = enabled && std::none_of(events.begin(), events.end(), [](const auto &event) {
        return event.type == input::InputEventType::FocusLost;
    });
    world.each_component<PlayerInputComponent>([&](auto &player) {
        if (enabled && player.is_active_and_enabled())
            player.sample(input);
        else
            player.clear_samples();
    });
    world.each_component<InputReceiverComponent>([enabled](auto &receiver) {
        if (enabled && receiver.is_active_and_enabled())
            receiver.sample();
        else
            receiver.clear_samples();
    });
}

void register_input_components(World &world) {
    world.register_component_type<PlayerInputComponent>("PlayerInput");
    world.register_component_type<InputReceiverComponent>("InputReceiver");
}
} // namespace shinkou::components
