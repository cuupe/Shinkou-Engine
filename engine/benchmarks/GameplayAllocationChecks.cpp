#include "shinkou/components/GameComponents.h"
#include "shinkou/animation/AnimationAsset.h"
#include <cstdlib>
#include <cstdio>
#include <new>
#include <limits>
#if defined(_WIN32)
#include <malloc.h>
#endif

// Isolated benchmark executable only. Count the calling thread's C++
// allocations after warmup, including over-aligned storage. Do not measure
// asset loading, backend activity, C allocations or unrelated worker threads.
static void free_aligned(void *p) noexcept {
#if defined(_WIN32)
    _aligned_free(p);
#else
    std::free(p);
#endif
}

thread_local bool probe{};
thread_local std::size_t calls{};
void *operator new(std::size_t n) {
    calls += probe;
    if (auto *p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void *operator new[](std::size_t n) { return ::operator new(n); }
void *operator new(std::size_t n, std::align_val_t a) {
    calls += probe;
    const std::size_t alignment = std::size_t(a);
#if defined(_WIN32)
    if (auto *p = _aligned_malloc(n ? n : 1, alignment))
        return p;
#else
    if (alignment && n <= (std::numeric_limits<std::size_t>::max)() - alignment) {
        const auto size = n ? ((n + alignment - 1) / alignment) * alignment : alignment;
        if (auto *p = std::aligned_alloc(alignment, size))
            return p;
    }
#endif
    throw std::bad_alloc();
}
void *operator new[](std::size_t n, std::align_val_t a) { return ::operator new(n, a); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t) noexcept { std::free(p); }
void operator delete(void *p, std::align_val_t) noexcept { free_aligned(p); }
void operator delete[](void *p, std::align_val_t) noexcept { free_aligned(p); }
void operator delete(void *p, std::size_t, std::align_val_t) noexcept { free_aligned(p); }
void operator delete[](void *p, std::size_t, std::align_val_t) noexcept { free_aligned(p); }

using namespace shinkou;
using namespace shinkou::animation;
using namespace shinkou::components;

struct Pad : input::IInputBackend {
    input::MouseState m;
    std::vector<input::GamepadState> g;
    std::vector<input::InputEvent> e;
    bool initialize() override { return true; }
    void poll() override {}
    float control_value(std::string_view) const override { return .75f; }
    const input::MouseState &mouse_state() const override { return m; }
    const std::vector<input::GamepadState> &gamepads() const override { return g; }
    const std::vector<input::InputEvent> &events() const override { return e; }
};

int main() {
    World world;
    input::InputSystem input(std::make_unique<Pad>());
    input.bind_action("FirstPlayer.LongPrefix.Jump", {{"X"}});
    if (!input.initialize()) return 2;
    input.poll();
    AnimationAsset asset;
    auto &s = asset.skeleton;
    s.parents = {InvalidBone, 0, 1};
    s.bindPose.resize(3);
    s.bindPose[1].position = s.bindPose[2].position = {1, 0, 0};
    s.inverseBindMatrices.assign(3, math::Mat4::Identity());
    asset.clip.resize_tracks(3);
    asset.clip.set_duration(1);
    auto clip = AnimationResource::publish(std::move(asset));
    AnimationClip timeline(1);
    timeline.set_duration(1);
    timeline.track(0).positions = {{0, {}}, {1, {0, 2, 0}}};
    auto resource = TimelineResource::publish(std::move(timeline));
    auto &target = world.create_object("goal");
    target.add_component<CameraComponent>();
    auto &root = world.create_object("UI");
    auto *grid = root.add_component<GameUiLayoutGroup>();
    grid->mode = GameUiLayoutGroup::Mode::Grid;
    grid->columns = 8;
    grid->cellSize = {72, 28};
    grid->gap = {};
    auto *p = root.add_component<PlayerInputComponent>();
    p->configure("FirstPlayer.LongPrefix.", {"Jump"});
    for (int i = 0; i < 128; ++i) {
        auto &owner = root.create_child({}, i % 2 ? ObjectStorage::Regular : ObjectStorage::Ecs);
        owner.add_component<GameUiButton>();
        owner.add_component<AudioReverbZoneComponent>();
        owner.add_component<InputReceiverComponent>();
        if (!owner.add_component<AnimatorComponent>()->bind(clip)) return 2;
        owner.add_component<IkRigComponent>()->target = {target.id()};
        auto *track = owner.add_component<TimelinePlayerComponent>();
        if (!track->bind(resource, {{owner.id()}})) return 2;
        track->mode = PlaybackMode::Loop;
        owner.add_component<BillboardComponent>();
        auto &socket = owner.create_child({}, i % 2 ? ObjectStorage::Ecs : ObjectStorage::Regular);
        socket.add_component<ParentConstraintComponent>()->bind(target, false);
    }
    GameUiRuntime uiRuntime;
    ui::UiRenderList commands;
    // Warm both storage paths and fill every visible grid slot.
    std::size_t sum[4]{};
    float wet = 0;
    for (int frame = 0; frame < 144; ++frame) {
        probe = frame >= 16;
        calls = 0;
        sample_game_input(world, input);
        sum[0] += calls;
        calls = 0;
        target.transform_component()->set_position({1, frame % 2 ? -.5f : 1.f, 0});
        world.update(1.f / 60);
        sum[1] += calls;
        calls = 0;
        commands.clear();
        grid->scroll.y = float(frame % 6)*28;
        uiRuntime.render(world, commands, {0, 0, 576, 280});
        sum[2] += calls;
        calls = 0;
        wet += sample_reverb(world, {}).wet;
        sum[3] += calls;
        probe = false;
    }
    const bool valid = p->action("Jump").down() && wet > 0 && commands.size() == 160;
    std::printf("128 mixed actors + 128 sockets / 128 frames. C++ new calls "
                "input=%zu world=%zu ui=%zu reverb=%zu valid=%d\n",
                sum[0], sum[1], sum[2], sum[3], int(valid));
    return valid && !(sum[0] || sum[1] || sum[2] || sum[3]) ? 0 : 1;
}
