#include "shinkou/components/ReverbComponents.h"
#include "shinkou/audio/AudioSystem.h"
#include "shinkou/editor/EditorDocument.h"
#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using namespace shinkou;
using namespace shinkou::components;
using namespace shinkou::audio;
using Zone = AudioReverbZoneComponent;
using Result = ReverbApplyResult;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

bool near(float a, float b) {
    return std::abs(a - b) < .000005f;
}

void hierarchy(ObjectStorage storage) {
    World world;
    const auto other = storage == ObjectStorage::Regular ? ObjectStorage::Ecs : ObjectStorage::Regular;
    auto &root = world.create_object("hall", other);
    auto &owner = root.create_child("room", storage);
    root.transform_component()->set_position({100, 0, 0});
    owner.transform_component()->set_position({0, 3, 0});
    auto *z = dynamic_cast<Zone *>(owner.add_component("AudioReverbZone"));
    CHECK(z && !owner.add_component<Zone>());
    CHECK(z->set_property("wet", .8f));
    z->priority = -10;
    z->mask = 4;
    z->innerRadius = 2;
    z->outerRadius = 6;
    z->delaySeconds = 1.25f;
    z->feedback = -.6f;
    z->damping = .84f;
    world.refresh_transforms();
    const auto at = [&](float distance) {
        return sample_reverb(world, {100, 3, distance}, 4);
    };
    CHECK(at(0).wet == .8f && at(2).wet == .8f && at(6).wet == 0);
    CHECK(near(at(3).wet, .675f) && near(at(4).wet, .4f) && near(at(-5).wet, .125f));
    CHECK(at(5).delaySeconds == 1.25f && at(5).feedback == -.6f && at(5).damping == .84f);
    CHECK(sample_reverb(world, {100, 3, 0}, 2).wet == 0);
    root.set_active(false);
    CHECK(at(0).wet == 0);
    root.set_active(true);
    z->set_enabled(false);
    CHECK(at(0).wet == 0);
    z->set_enabled(true);
    CHECK(owner.set_storage(other));
    world.refresh_transforms();
    CHECK(at(0).wet == .8f);
    CHECK(owner.set_storage(storage));
    world.refresh_transforms();
    CHECK(z->set_property("damping", .99f) && z->set_property("feedback", -.99f));
    CHECK(!z->set_property("feedback", -1.0));

    editor::EditorDocument document, parsed;
    std::string json, error;
    ObjectId selected{};
    CHECK(editor::EditorDocument::capture(world, owner.id(), document, error));
    CHECK(document.to_json(json, error) && editor::EditorDocument::from_json(json, parsed, error));
    CHECK(parsed.restore(world, selected, error));
    auto *copy = world.find_object(selected);
    CHECK(copy && copy->storage() == storage);
    auto *zone = copy->get_component<Zone>();
    CHECK(zone && zone->priority == -10 && zone->mask == 4 && zone->wet == .8f);
    CHECK(zone->delaySeconds == 1.25f && zone->feedback == -.99f && zone->damping == .99f);
    CHECK(zone->innerRadius == 2 && zone->outerRadius == 6);
    copy->destroy();
    CHECK(at(0).wet == 0);
}

void priorities_and_edge_cases() {
    World world;
    CHECK(!sample_reverb(world, {}).wet);
    auto *a = world.create_object("outside").add_component<Zone>();
    auto *b = world.create_object("inside", ObjectStorage::Ecs).add_component<Zone>();
    a->innerRadius = 10;
    a->outerRadius = 11;
    b->innerRadius = 2;
    b->outerRadius = 6;
    a->wet = .4f;
    b->wet = .8f;
    a->delaySeconds = .1f;
    b->delaySeconds = .4f;
    a->feedback = -.6f;
    b->feedback = .6f;
    world.refresh_transforms();
    auto sample = sample_reverb(world, {});
    CHECK(near(sample.wet, .6f) && near(sample.delaySeconds, .3f) && near(sample.feedback, .2f));
    a->priority = Zone::minPriority;
    b->priority = Zone::maxPriority;
    CHECK(sample_reverb(world, {}).wet == .8f);
    CHECK(sample_reverb(world, {6, 0, 0}).wet == .4f);
    sample = sample_reverb(world, {4, 0, 0});
    CHECK(near(sample.wet, .6f) && near(sample.delaySeconds, .3f));
    b->wet = 0;
    CHECK(sample_reverb(world, {}).wet == 0);
    sample = sample_reverb(world, {4, 0, 0});
    CHECK(near(sample.wet, .2f) && sample.delaySeconds == .1f);
    const auto nan = std::numeric_limits<float>::quiet_NaN();
    CHECK(sample_reverb(world, {nan, 0, 0}).wet == 0);
    b->wet = nan;
    CHECK(sample_reverb(world, {}).wet == .4f);
    a->innerRadius = a->outerRadius = 2;
    CHECK(sample_reverb(world, {1, 0, 0}).wet == .4f);
    CHECK(sample_reverb(world, {2, 0, 0}).wet == 0);
    a->outerRadius = 0;
    CHECK(sample_reverb(world, {}).wet == 0);
    a->outerRadius = std::numeric_limits<float>::infinity();
    CHECK(sample_reverb(world, {}).wet == 0);
    a->outerRadius = 2.e30f;
    a->innerRadius = 0;
    CHECK(near(sample_reverb(world, {1.e30f, 0, 0}).wet, .2f));
    a->innerRadius = nan;
    CHECK(sample_reverb(world, {}).wet == 0);
}

void smoothing() {
    World world;
    auto *z = world.create_object("hall").add_component<Zone>();
    z->wet = .8f;
    z->delaySeconds = .5f;
    ReverbZoneRuntime runtime;
    runtime.halfLifeSeconds = .25f;
    CHECK(!runtime.update(world, {}, 0).wet);
    CHECK(near(runtime.update(world, {}, .25f).wet, .4f));
    CHECK(runtime.current().delaySeconds == .5f);
    CHECK(near(runtime.update(world, {}, -1).wet, .4f));
    CHECK(near(runtime.update(world, {}, std::numeric_limits<float>::infinity()).wet, .4f));
    runtime.reset();
    for (int i = 0; i < 30; ++i)
        runtime.update(world, {}, 1.f / 120);
    CHECK(near(runtime.current().wet, .4f));
    z->delaySeconds = 1;
    CHECK(near(runtime.update(world, {}, .25f).delaySeconds, .75f));
    z->game_object().destroy();
    CHECK(near(runtime.update(world, {}, .25f).wet, .3f));
    CHECK(runtime.current().delaySeconds == .75f);
    World next;
    CHECK(!runtime.update(next, {}, 0).wet);
    runtime.halfLifeSeconds = 0;
    auto *live = next.create_object("live").add_component<Zone>();
    CHECK(runtime.update(next, {}, 0).wet == live->wet);
    CHECK(!runtime.update(next, {}, .01f, 0).wet);
}

void mixing() {
    constexpr auto busIndex = static_cast<std::size_t>(AudioBus::Sfx);
    const auto trackId = make_audio_handle(0, 1);
    const ReverbSlot slot{{AudioBus::Sfx}, 1, "Room"};
    const ReverbSlot track{{AudioBus::Count, trackId}, 0, "Cave"};
    AudioEffectDesc room{AudioEffectType::Reverb};
    room.name = "Room";
    room.mix = .5f;
    room.smoothingSeconds = 0;
    AudioEffectDesc gain{AudioEffectType::Gain};
    gain.amount = .5f;
    AudioMixSnapshot mix;
    auto &rack = mix.buses[busIndex].effects;
    rack = {gain, room};
    mix.tracks.push_back({trackId, AudioBus::Music, {}});
    mix.tracks[0].strip.effects.push_back(room);
    auto &cave = mix.tracks[0].strip.effects[0];
    cave.name = "Cave";
    cave.bypass = true;
    const ReverbSample wet{1, .2f, -.2f, .6f};
    CHECK(apply_reverb(mix, {{AudioBus::Count}, 1, "Room"}, wet) == Result::InvalidSlot);
    CHECK(apply_reverb(mix, {{AudioBus::Sfx}, 1, ""}, wet) == Result::InvalidSlot);
    CHECK(apply_reverb(mix, {{AudioBus::Sfx}, 0, "Room"}, wet) == Result::InvalidSlot);
    CHECK(apply_reverb(mix, {{AudioBus::Sfx}, 2, "Room"}, wet) == Result::InvalidSlot);
    CHECK(apply_reverb(mix, {{AudioBus::Sfx}, 1, "Other"}, wet) == Result::InvalidSlot);
    CHECK(apply_reverb(mix, {{AudioBus::Sfx, make_audio_handle(0, 2)}, 1, "Room"}, wet)
          == Result::InvalidSlot);
    CHECK(apply_reverb(mix, slot, {1.1f}) == Result::InvalidSample);
    CHECK(apply_reverb(mix, slot, {1, 0, 1, 0}) == Result::InvalidSample);
    CHECK(rack[0] == gain && rack[1] == room);
    rack.push_back(room);
    CHECK(apply_reverb(mix, slot, wet) == Result::InvalidSlot);
    rack.pop_back();
    CHECK(apply_reverb(mix, track, wet) == Result::Applied);
    CHECK(cave.bypass && cave.wet == 1 && cave.mix == .5f && rack[1] == room);
    CHECK(apply_reverb(mix, slot, wet) == Result::Applied);
    CHECK(apply_reverb(mix, slot, wet) == Result::Unchanged);
    CHECK(rack[0] == gain && rack[1].mix == .5f && rack[1].feedback == -.2f);
    CHECK(apply_reverb(mix, slot, {}) == Result::Applied);
    CHECK(!rack[1].wet && rack[1].delaySeconds == .2f);

    AudioMixer mixer({}, 1, 8);
    CHECK(mixer.publish(mix));
    std::array<float, 16> samples{}, out{};
    std::array<const float *, AudioBusCount> feeds{};
    samples.fill(1);
    feeds[busIndex] = samples.data();
    CHECK(mixer.process(feeds.data(), feeds.size(), out.data(), 8));
    CHECK(near(out[0], .5f));
    CHECK(apply_reverb(mixer, slot, wet, 0) == Result::Applied);
    CHECK(apply_reverb(mixer, slot, wet) == Result::Unchanged);
    CHECK(mixer.process(feeds.data(), feeds.size(), out.data(), 8));
    CHECK(near(out[0], .25f)); // gain 0.5, global mix 0.5, no early echoes
    CHECK(mixer.snapshot().buses[busIndex].effects[0] == gain);

    AudioSystem system(create_null_audio_backend(), AudioConfig{});
    CHECK(apply_reverb(system, slot, wet) == Result::PublishFailed);
    CHECK(system.initialize());
    CHECK(system.try_set_bus_effects(AudioBus::Sfx, {gain, room}));
    CHECK(apply_reverb(system, slot, wet, 0) == Result::Applied);
    CHECK(apply_reverb(system, slot, wet) == Result::Unchanged);
    const auto actual = system.mix_snapshot();
    CHECK(actual.buses[busIndex].effects[1].wet == 1 && actual.buses[busIndex].effects[0] == gain);
    system.shutdown();
}
} // namespace

int main() {
    try {
        hierarchy(ObjectStorage::Regular);
        hierarchy(ObjectStorage::Ecs);
        priorities_and_edge_cases();
        smoothing();
        mixing();
        std::cout << "Audio reverb zone tests passed\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
