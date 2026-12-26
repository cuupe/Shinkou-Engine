#include "shinkou/components/ReverbComponents.h"
#include <chrono>
#include <cmath>
#include <iostream>

// A listener moves through adjacent dry and reverberant rooms. Every second
// frame is halfway between two centers. Compare against the closed-form mix
// for those points independently of the measured duration.
bool benchmark_reverb(std::size_t count, std::size_t frames) {
    using namespace shinkou;
    using namespace shinkou::components;
    using Clock = std::chrono::steady_clock;
    if (!count || !frames)
        return false;
    World world;
    world.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        auto &owner = world.create_object({}, (i & 1) ? ObjectStorage::Regular : ObjectStorage::Ecs);
        owner.transform_component()->set_position({4.f * float(i), 0, 0});
        auto *zone = owner.add_component<AudioReverbZoneComponent>();
        zone->priority = (i & 1) ? 2 : -2;
        zone->wet = (i & 1) ? .8f : .2f;
        zone->innerRadius = 1;
        zone->outerRadius = 3;
    }
    world.refresh_transforms();
    Clock::duration time{};
    constexpr std::size_t warmup = 8;
    for (std::size_t i = 0; i < frames + warmup; ++i) {
        const auto room = (i / 2 * 13) % count;
        const float offset = (i & 1) ? 2.f : 0.f;
        const math::Vec3 listener{4.f * float(room) + offset, 0, 0};
        const float centerWet = (room & 1) ? .8f : .2f;
        const float expected = !offset ? centerWet : room + 1 == count ? centerWet * .5f : .45f;
        const auto start = Clock::now();
        const auto sample = sample_reverb(world, listener);
        const auto finish = Clock::now();
        if (!(std::abs(sample.wet - expected) < 1.e-5f) || sample.delaySeconds != .25f)
            return false;
        if (i >= warmup)
            time += finish - start;
    }
    const double seconds = std::chrono::duration<double>(time).count();
    std::cout << "AudioReverbZone zones=" << count << " frames=" << frames
              << " sample_us=" << seconds * 1.e6 / frames
              << " zones/s=" << frames * double(count) / seconds << " validated\n";
    return true;
}
