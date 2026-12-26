#include "shinkou/World.h"
#include "shinkou/components/CameraComponent.h"
#include "shinkou/components/ConstraintComponents.h"
#include "shinkou/components/InputComponents.h"
#include <charconv>
#include <chrono>
#include <iostream>
#include <vector>

bool benchmark_ik(std::size_t count, std::size_t frames);
bool benchmark_game_ui(std::size_t count, std::size_t frames);
bool benchmark_timeline(std::size_t count, std::size_t frames);
bool benchmark_reverb(std::size_t count, std::size_t frames);

namespace {
using namespace shinkou;
using namespace shinkou::components;
using Clock = std::chrono::steady_clock;

ObjectStorage storage(std::size_t i) {
    return i % 2 ? ObjectStorage::Regular : ObjectStorage::Ecs;
}

template <class F> void measure(const char *name, std::size_t count, std::size_t frames, F step) {
    for (unsigned i = 0; i != 8; ++i)
        step(i);
    const auto start = Clock::now();
    for (std::size_t i = 0; i < frames; ++i)
        step(i);
    const auto seconds = std::chrono::duration<double>(Clock::now() - start).count();
    std::cout << name << " mixed count=" << count << " frames=" << frames
              << " us/frame=" << seconds * 1.e6 / frames
              << " items/s=" << double(count) * frames / seconds << '\n';
}

struct AxisBackend final : input::IInputBackend {
    input::MouseState mouse{};
    std::vector<input::InputEvent> events_;
    std::vector<input::GamepadState> pads;
    bool initialize() override { return true; }
    void poll() override {}
    float control_value(std::string_view name) const override { return name == "X" ? .75f : -.5f; }
    const input::MouseState &mouse_state() const override { return mouse; }
    const std::vector<input::GamepadState> &gamepads() const override { return pads; }
    const std::vector<input::InputEvent> &events() const override { return events_; }
};

bool receivers(std::size_t count, std::size_t frames) {
    World world;
    world.reserve(count + (count + 63) / 64);
    input::InputSystem input(std::make_unique<AxisBackend>());
    const std::string prefix = "Gameplay.Player1.";
    input.bind_action(prefix + "MoveX", {{"X"}});
    input.bind_action(prefix + "MoveY", {{"Y"}});
    if (!input.initialize())
        return false;
    input.poll();
    GameObject *player = nullptr;
    for (std::size_t i = 0; i < count; ++i) {
        if (i % 64 == 0) {
            player = &world.create_object("Player", storage(i / 64));
            if (!player->add_component<PlayerInputComponent>()->configure(prefix, {"MoveX", "MoveY"}))
                return false;
        }
        auto &object = player->create_child({}, storage(i));
        auto *receiver = object.add_component<InputReceiverComponent>();
        receiver->action = "MoveX";
        receiver->verticalAction = "MoveY";
        if (i & 2)
            receiver->source = {player->id()};
    }
    measure("Input routing", count, frames, [&](std::size_t) { sample_game_input(world, input); });
    std::size_t valid = 0;
    world.each_component<InputReceiverComponent>([&](const InputReceiverComponent &r) {
        valid += r.down() && r.axes().x == .75f && r.axes().y == -.5f;
    });
    return valid == count;
}

bool constraints(std::size_t count, std::size_t frames, bool face) {
    World world;
    world.reserve(count + 1);
    auto &target = world.create_object("Target");
    if (face)
        target.add_component<CameraComponent>();
    std::vector<GameObject *> owners;
    owners.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        auto &owner = world.create_object({}, storage(i));
        owners.push_back(&owner);
        if (face)
            owner.add_component<BillboardComponent>();
        else if (!owner.add_component<ParentConstraintComponent>()->bind(target, false))
            return false;
    }
    measure(face ? "Billboard" : "ParentConstraint", count, frames, [&](std::size_t i) {
        target.transform_component()->set_position({(i & 1) ? 1.f : -1.f, 2, 3});
        world.update(1.f / 60);
    });
    auto goal = target.transform_component()->local.position;
    if (face)
        goal = math::Normalize(goal);
    for (auto *owner : owners) {
        const auto &m = owner->transform_component()->world_matrix();
        const auto actual = face ? math::TransformVector(m, {0, 0, 1}) : math::TransformPoint(m, {});
        if (!(math::Length(actual - goal) < 1.e-5f))
            return false;
    }
    return true;
}

bool positive(std::string_view text, std::size_t &value, std::size_t upper) {
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size() && value && value <= upper;
}
} // namespace

int main(int argc, char **argv) {
    std::size_t count = 1024, frames = 60;
    if (argc > 3 || (argc > 1 && !positive(argv[1], count, 65536)) ||
        (argc > 2 && !positive(argv[2], frames, 100000))) {
        std::cerr << "Usage: shinkou_gameplay_benchmarks [items 1..65536] [frames 1..100000]\n";
        return 2;
    }
    if (!receivers(count, frames) || !constraints(count, frames, false) ||
        !constraints(count, frames, true) || !benchmark_timeline(count, frames) ||
        !benchmark_ik(count, frames) || !benchmark_game_ui(count, frames) ||
        !benchmark_reverb(count, frames)) {
        std::cerr << "Gameplay benchmark validation failed\n";
        return 1;
    }
    return 0;
}
