#include "shinkou/World.h"
#include "shinkou/components/InputComponents.h"
#include "shinkou/editor/EditorDocument.h"
#include <cmath>
#include <iostream>
#include <stdexcept>

namespace {
using namespace shinkou;
using namespace shinkou::components;
using shinkou::editor::EditorDocument;

void require(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}

struct Backend final : input::IInputBackend {
    float jump{}, fire{}, x{}, y{};
    std::vector<input::InputEvent> queue;
    input::MouseState mouse{};
    std::vector<input::GamepadState> pads;
    bool initialize() override { return true; }
    void poll() override {}
    float control_value(std::string_view control) const override {
        if (control == "key:space") return jump;
        if (control == "key:e") return fire;
        if (control == "pad:x") return x;
        if (control == "pad:y") return y;
        return 0;
    }
    const input::MouseState &mouse_state() const override { return mouse; }
    const std::vector<input::GamepadState> &gamepads() const override { return pads; }
    const std::vector<input::InputEvent> &events() const override { return queue; }
};

void run(ObjectStorage storage, ObjectStorage other) {
    World world;
    auto backend = std::make_unique<Backend>();
    auto &keys = *backend;
    input::InputSystem input(std::move(backend));
    const std::string prefix = "PlayerOne.CustomControls.";
    input.bind_action(prefix + "Jump", {{"key:space"}});
    input.bind_action(prefix + "X", {{"pad:x"}});
    input.bind_action(prefix + "Y", {{"pad:y"}});
    input.bind_action("Jump", {{"key:e"}});
    require(input.initialize(), "device initialization");
    auto tick = [&](bool enabled = true) {
        input.poll();
        sample_game_input(world, input, enabled);
    };

    auto &a = world.create_object("P1", storage);
    auto &b = world.create_object("P2", other);
    auto *p = a.add_component<PlayerInputComponent>();
    auto *q = b.add_component<PlayerInputComponent>();
    require(p && q && !a.add_component<PlayerInputComponent>(), "one player per object");
    require(p->configure(prefix, {"X", "Y", "Jump", "Missing"}), "custom action names");
    require(!p->configure("", {"A", "A"}) && !p->configure("", {""}) &&
                !p->configure("", {std::string("A\0B", 3)}) && p->prefix() == prefix,
            "invalid configurations are atomic");
    auto &owner = a.create_child("Controls", other);
    auto *jump = owner.add_component<InputReceiverComponent>();
    auto *move = owner.add_component<InputReceiverComponent>();
    auto *second = owner.add_component<InputReceiverComponent>();
    move->action = "X";
    move->verticalAction = "Y";
    move->deadZone = .25f;
    second->source = {b.id()};
    keys.jump = 1;
    keys.x = .125f;
    tick();
    require(jump->pressed() && jump->down() && !second->down() && second->primary().bound &&
                p->action_at(2).pressed() && !p->action_at(4).bound &&
                !p->action("Missing").bound && !p->action("Other").bound,
            "mixed-storage player routing");
    require(move->axes().x == 0 && move->primary().value == keys.x, "radial dead zone");
    keys.x = -.625f;
    tick();
    require(!jump->pressed() && jump->down() && move->axes().x == -.5f, "held and rescaled");
    keys.x = keys.y = 1;
    keys.jump = 0;
    keys.fire = 1;
    tick();
    require(jump->released() && second->pressed() &&
                std::abs(move->axes().x - std::sqrt(.5f)) < 1.e-6f &&
                move->axes().x == move->axes().y, "release and clamped diagonal");
    move->deadZone = 0;
    move->clampMagnitude = false;
    move->sensitivity = -2;
    tick();
    require(move->axes().x == -2 && move->axes().y == -2, "raw axes scale");
    require(p->configure(prefix, {"Jump", "Y", "X"}), "reconfigure");
    keys.jump = 1;
    keys.y = 0;
    tick();
    require(jump->pressed() && move->primary().value == 1 && move->secondary().value == 0,
            "hint revalidated on reorder");
    keys.queue.emplace_back().type = input::InputEventType::FocusLost;
    tick();
    require(!jump->down() && !q->action("Jump").bound && !move->axes().x, "focus loss");
    keys.queue.clear();
    tick(false);
    require(!second->down(), "simulation suspended");
    tick();
    require(second->down() && !second->pressed(), "resume without phantom press");
    second->set_enabled(false);
    require(!second->down(), "receiver cleared at disable");
    second->set_enabled(true);
    p->set_enabled(false);
    tick();
    require(!jump->down() && second->down(), "disabled source");
    p->set_enabled(true);
    input.clear_action(prefix + "Jump");
    tick();
    require(!jump->primary().bound, "removed binding");
    input.bind_action(prefix + "Jump", {{"key:space"}});
    require(owner.set_storage(storage), "storage migration");
    tick();
    require(jump->pressed() && second->down(), "binding restored after migration");
    second->source = {a.id()};
    EditorDocument saved, decoded;
    std::string error, json;
    ObjectId selection{};
    require(EditorDocument::capture_subtree(a, saved, error) && saved.to_json(json, error) &&
                EditorDocument::from_json(json, decoded, error) &&
                decoded.instantiate(world, 0, selection, error), "round trip");
    auto *copy = world.find_object(selection);
    require(copy && copy != &a && copy->children().size() == 1, "prefab root");
    auto *player = copy->get_component<PlayerInputComponent>();
    auto receivers = copy->children()[0]->get_components<InputReceiverComponent>();
    require(player && player->prefix() == prefix && player->action_count() == 3 &&
                receivers.size() == 3 && receivers[2]->source.id == copy->id() &&
                receivers[1]->sensitivity == -2 && !receivers[2]->down(), "remapped, no stale state");
    second->source = {b.id()};
    b.destroy();
    tick();
    require(!second->down() && jump->down() && receivers[2]->down(), "missing explicit source");
    input.shutdown();
    sample_game_input(world, input);
    require(!jump->primary().bound, "input shutdown");
}
} // namespace

int main() {
    try {
        run(ObjectStorage::Regular, ObjectStorage::Ecs);
        run(ObjectStorage::Ecs, ObjectStorage::Regular);
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
