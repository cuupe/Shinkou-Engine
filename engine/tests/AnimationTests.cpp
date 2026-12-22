#include "shinkou/animation/Animation.h"
#include "shinkou/animation/AnimationStream.h"
#include "shinkou/animation/AnimationPageCache.h"
#include "AnimationRuntimeTests.h"
#include "AnimationRigTests.h"
#include "AnimationBlendSpaceTests.h"
#include "AnimationControllerTests.h"
#include "AnimationEcsTests.h"
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <limits>
#include <sstream>

namespace {
bool near(float lhs, float rhs, float epsilon = 0.0002f) { return std::abs(lhs - rhs) <= epsilon; }
bool near_vec(shinkou::math::Vec3 lhs, shinkou::math::Vec3 rhs) {
    return near(lhs.x, rhs.x) && near(lhs.y, rhs.y) && near(lhs.z, rhs.z);
}

bool check_animation_stream() {
    using namespace shinkou;
    using namespace shinkou::animation;
    Skeleton rig;
    rig.parents = {InvalidBone, 0};
    rig.inverseBindMatrices.assign(2, math::Mat4::Identity());
    rig.names = {"root", "arm"};
    AnimationClip walk(2);
    walk.set_name("walk");
    walk.set_duration(1);
    walk.track(0).positions = {{0, {}}, {1, {8, 0, 0}}};
    walk.events = {{0.25f, 2}, {0.75f, 3}};
    auto &arm = walk.track(1);
    arm.positions = {{0, {}}, {0.25f, {1, 0, 0}}, {0.75f, {6, 0, 0}}, {1, {9, 0, 0}}};
    arm.positionInterpolation = Interpolation::Step;
    arm.scales = {{0.4f, {1, 1, 1}}, {0.5f, {2, 1, 1}}};
    arm.rotations = {{0, {}}, {1, math::FromAxisAngle({0, 0, 1}, math::HalfPi)}};
    arm.rotationInterpolation = Interpolation::CubicSpline;
    arm.rotationTangents = {{}, {}};
    arm.rotationTangents[0].out.z = 2;
    walk.curves.push_back({"blink", {{0, 0}, {1, 1}}, Interpolation::CubicSpline,
                           {{0, 2}, {0, 0}}});

    std::stringstream file(std::ios::in | std::ios::out | std::ios::binary);
    AnimationStream stream;
    AnimationPage page;
    Animator actor(rig), reference(rig);
    if (stream.timeline() || stream.page_count() || page.covers(0) || page.evaluate(actor) ||
        bake_animation(file, rig, walk, 0) || bake_animation(file, rig, walk, 1e-10f) ||
        !bake_animation(file, rig, walk, 0.25f) || !stream.open(file, rig) ||
        stream.page_count() != 4 || stream.timeline()->name() != "walk" ||
        stream.timeline()->curves[0].name != "blink" || !stream.timeline()->track(1).positions.empty() ||
        !actor.set_clip(stream.timeline()) || !reference.set_clip(&walk))
        return false;

    // The page cursor can jump backwards and across any number of boundaries.
    for (const float t : {0.f, 0.24999f, 0.25f, 0.9f, 0.75f, 0.45f, 0.5f, 1.f}) {
        actor.seek(t);
        reference.seek(t);
        if (!stream.load(file, t, page) || !page.covers(t) || !page.evaluate(actor) ||
            !near(page.sample_curve(0, t), walk.sample_curve(0, t)))
            return false;
        for (std::size_t i = 0; i < rig.bone_count(); ++i)
            for (int j = 0; j < 16; ++j)
                if (!near(actor.pose().model[i].m[j], reference.pose().model[i].m[j]))
                    return false;
    }
    // A hit must not read. A corrupt miss must not poison the existing page.
    const auto previousEnd = static_cast<std::streamoff>(file.tellg());
    std::istringstream empty;
    if (!stream.load(empty, 0.875f, page) || stream.load(empty, 0.125f, page) ||
        stream.load(file, std::numeric_limits<float>::quiet_NaN(), page))
        return false;
    auto damaged = file.str();
    damaged[static_cast<std::size_t>(previousEnd) - 1] ^= 1;
    std::istringstream corrupt(damaged);
    AnimationPage spare;
    if (stream.load(corrupt, 1, spare) || spare.covers(1) || !page.covers(1))
        return false;
    damaged[4] ^= 1; // Unsupported version.
    std::istringstream unsupported(damaged), truncated(file.str().substr(0, 26));
    auto wrong = rig;
    wrong.names[1] = "leg";
    const auto *before = stream.timeline();
    if (stream.open(unsupported, rig) || stream.open(truncated, rig) ||
        stream.open(file, wrong) || stream.timeline() != before)
        return false;

    // Root motion and events run while a page is unavailable. Deferred sampling
    // must retain the previous pose, then account for root removal once loaded.
    actor.seek(0.875f);
    if (!actor.set_root_motion(0) || !page.evaluate(actor))
        return false;
    const auto oldPosition = actor.pose().local[1].position;
    actor.advance(0.5f);
    if (page.evaluate(actor) || !near_vec(actor.pose().local[1].position, oldPosition) ||
        !near(actor.root_motion().translation.x, 4) || actor.events().size() != 1 ||
        actor.events()[0].id != 2 || page.sample_curve(0, actor.time(), -1) != -1 ||
        !stream.load(file, actor.time(), page) || !page.evaluate(actor) ||
        !near(actor.pose().local[0].position.x, 0) || !near(actor.pose().local[1].position.x, 1))
        return false;

    AnimationClip rest(2);
    AnimationStream staticStream;
    std::stringstream staticFile;
    return bake_animation(staticFile, rig, rest) && staticStream.open(staticFile, rig) &&
           staticStream.page_count() == 1 && staticStream.load(staticFile, 0, page) &&
           !page.evaluate(actor) && actor.set_clip(staticStream.timeline()) && page.evaluate(actor);
}

bool check_streaming_jobs() {
    using namespace shinkou;
    using namespace shinkou::animation;
    using Request = AnimationPageCache::Request;
    auto rig = std::make_shared<Skeleton>();
    rig->parents = {InvalidBone, 0};
    rig->inverseBindMatrices.assign(2, math::Mat4::Identity());
    AnimationClip clip(2);
    clip.set_duration(1);
    clip.track(0).positions = {{0, {}}, {1, {4, 0, 0}}};
    clip.track(1).positions = {{0, {}}, {1, {8, 0, 0}}};
    clip.events.push_back({.25f, 42, 0});
    namespace fs = std::filesystem;
    const auto folder = fs::temp_directory_path() / ("shinkou-stream-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!fs::create_directory(folder))
        return false;
    struct TemporaryClip {
        fs::path file;
        ~TemporaryClip() {
            std::error_code error;
            fs::remove(file, error);
            fs::remove(file.parent_path(), error);
        }
    } asset{folder / "transition.sanm"};
    {
        std::ofstream output(asset.file, std::ios::binary);
        if (!bake_animation(output, *rig, clip, .25f))
            return false;
    }
    const auto open = [&] {
        return AnimationPageCache::open(std::make_unique<std::ifstream>(asset.file, std::ios::binary), rig);
    };
    auto cache = open();
    jobs::JobSystem jobs(1);
    if (!cache || cache->request(jobs, -1) != Request::Invalid ||
        cache->request(jobs, 0) != Request::Queued)
        return false;
    jobs.wait_idle();
    const auto old = cache->acquire(0);
    if (!old || cache->request(jobs, .2f) != Request::Ready ||
        cache->request(jobs, .5f) != Request::Queued)
        return false;
    jobs.wait_idle();
    const auto incoming = cache->acquire(.5f);
    const auto *timeline = cache->stream().timeline();
    Animator actor(*rig);
    if (!incoming || cache->acquire(0) != old || !actor.set_clip(timeline) ||
        !old->evaluate(actor) || !actor.cross_fade(*timeline, .25f, .5f))
        return false;
    actor.advance(.125f);
    if (actor.outgoing_clip() != timeline || !near(actor.outgoing_time(), .125f) ||
        incoming->evaluate(actor) || incoming->evaluate(actor, incoming.get()) ||
        !near(actor.pose().local[1].position.x, 0) || !incoming->evaluate(actor, old.get()) ||
        !near(actor.pose().local[1].position.x, 3))
        return false;
    // Reload while the previous cache is still valid. A page is tied to its index.
    auto replacement = open();
    if (!replacement || replacement->request(jobs, .5f) != Request::Queued ||
        cache->request(jobs, .9f) != Request::Queued)
        return false;
    jobs.wait_idle();
    const auto wrong = replacement->acquire(.625f);
    if (!wrong || wrong->evaluate(actor, old.get()) || cache->acquire(0) ||
        !cache->acquire(.9f) || !incoming->evaluate(actor, old.get()))
        return false;
    actor.advance(.25f);
    const auto last = cache->acquire(actor.time());
    if (!last || !last->evaluate(actor) || !near(actor.pose().local[1].position.x, 7))
        return false;
    // Occupy the sole worker until cancellation to force a queued miss.
    std::promise<void> resume;
    auto gate = resume.get_future().share();
    jobs.submit([gate] { gate.wait(); });
    const auto queued = cache->request(jobs, .3f);
    const auto duplicate = cache->request(jobs, .35f);
    const auto busy = cache->request(jobs, 0);
    cache->cancel();
    resume.set_value();
    jobs.wait_idle();
    if (queued != Request::Queued || duplicate != Request::Queued || busy != Request::Busy ||
        cache->acquire(.3f) || cache->acquire(.875f) != last)
        return false;

    // Missing pages defer only the visual pose. Seek, sockets, root motion and
    // event delivery have to agree even if a read completes between two ticks.
    World world;
    world.set_job_system(&jobs);
    auto &system = world.add_ecs_system<AnimationEcsSystem>(true, 1);
    auto &object = world.create_object("stream", ObjectStorage::Ecs);
    auto &socket = object.create_child("hand");
    const auto owner = object.ecs_entity();
    auto fresh = open();
    if (!fresh || !system.bind_stream(owner, fresh) || !system.find(owner)->set_root_motion(0) ||
        !system.bind_bone(owner, 1, socket) || !system.bind(world.ecs().create(), Animator(*rig)))
        return false;
    object.get_ecs_component<AnimationPlayback>()->applyRootMotion = true;
    world.update(.125f);
    jobs.wait_idle();
    world.update(0);
    if (!near(socket.transform_component()->local.position.x, 1) ||
        system.cross_fade_stream(owner, replacement, 0, 0))
        return false;
    world.update(.25f);
    if (!near(socket.transform_component()->local.position.x, 1) ||
        !near(system.read(owner)->pose().local[1].position.x, 1) ||
        !near(object.transform_component()->local.position.x, 1.5f) ||
        system.read(owner)->events().size() != 1 || system.read(owner)->events()[0].id != 42)
        return false;
    jobs.wait_idle();
    world.update(0);
    if (!near(socket.transform_component()->local.position.x, 3) ||
        !system.read(owner)->events().empty() ||
        !system.cross_fade_stream(owner, replacement, .25f, .5f))
        return false;
    fresh.reset(); // The outgoing timeline must stay alive through the fade.
    world.update(.125f);
    if (!near(socket.transform_component()->local.position.x, 3))
        return false;
    jobs.wait_idle();
    world.update(0);
    if (!near(socket.transform_component()->local.position.x, 4.5f) ||
        !system.cross_fade_stream(owner, cache, .25f, .5f))
        return false;
    world.update(.125f);
    return near(socket.transform_component()->local.position.x, 4.75f) &&
           system.cross_fade_stream(owner, cache, 0, .875f) &&
           near(system.read(owner)->pose().local[1].position.x, 7) && system.unbind(owner);
}

bool check_root_fade(const shinkou::animation::Skeleton &rig) {
    using namespace shinkou;
    using namespace shinkou::animation;
    AnimationClip outgoing(2), incoming(2);
    outgoing.set_duration(1);
    incoming.set_duration(1);
    outgoing.track(0).positions = {{0, {}}, {0.25f, {}}, {0.75f, {20, 0, 0}}};
    incoming.track(0).positions = {{0, {}}, {0.25f, {2, 0, 0}}, {0.75f, {2, 4, 0}}};
    incoming.track(0).rotations = {{0, {}}, {0.25f, math::FromAxisAngle({0, 0, 1}, math::HalfPi)}};
    incoming.events = {{0.25f, 1}, {0.5f, 2}};
    Animator p(rig);
    if (!p.set_root_motion(0) || !p.set_clip(&outgoing) || !p.cross_fade(incoming, 0.25f))
        return false;
    p.update(0.75f);
    const float offset = std::sqrt(8.0f);
    return !p.transitioning() && p.events().size() == 2 &&
           near_vec(p.root_motion().translation, {1 + offset, offset, 0});
}
}

int main() {
    using namespace shinkou;
    using namespace shinkou::animation;

    Skeleton skeleton;
    skeleton.parents = {InvalidBone, 0};
    skeleton.bindPose = {math::Transform{}, math::Transform{math::Vec3{1.0f, 0.0f, 0.0f}, math::Quat{}, math::Vec3{1, 1, 1}}};
    skeleton.inverseBindMatrices = {math::Mat4::Identity(), math::Mat4::Identity()};
    skeleton.names = {"root", "hand"};
    if (!skeleton.valid() || skeleton.find_bone("hand") != 1 || skeleton.find_bone("missing") != InvalidBone) return 1;

    AnimationClip clip(2);
    clip.set_name("move");
    clip.set_duration(1.0f);
    clip.track(0).positions = {{0.0f, {0, 0, 0}}, {1.0f, {10, 0, 0}}};
    clip.track(0).rotations = {{0.0f, math::Quat{}}, {1.0f, math::Quat{}}};
    clip.track(1).positions = {{0.0f, {1, 0, 0}}, {1.0f, {3, 0, 0}}};
    if (!clip.valid_for(skeleton)) return 2;

    Animator animator(skeleton);
    if (!animator.set_clip(&clip)) return 3;
    animator.seek(0.5f);
    if (!near(animator.pose().local[0].position.x, 5.0f) || !near(animator.pose().local[1].position.x, 2.0f)) return 4;
    if (!near(animator.pose().model[1].m[12], 7.0f)) return 5;
    const auto first = math::Slerp(math::Quat{}, math::FromAxisAngle({0, 1, 0}, math::Pi), 0.5f);
    if (!near(std::abs(math::LengthSquared(first)), 1.0f)) return 6;

    animator.set_playback_mode(PlaybackMode::Loop);
    animator.play();
    animator.update(0.75f);
    if (!near(animator.time(), 0.25f)) return 7;
    animator.set_playback_mode(PlaybackMode::Once);
    animator.seek(0.9f);
    animator.update(0.2f);
    if (animator.playing() || !near(animator.time(), 1.0f)) return 8;

    Pose blended;
    blended.reset_to_bind_pose(skeleton);
    Pose second = animator.pose();
    second.local[0].position = {20, 0, 0};
    blend(skeleton, animator.pose(), second, 0.5f, blended);
    if (!near(blended.local[0].position.x, 15.0f) || !near(blended.model[1].m[12], 18.0f)) return 9;

    std::vector<math::Mat4> skin;
    build_skin_matrices(skeleton, blended, skin);
    if (skin.size() != 2 || !near(skin[1].m[12], 18.0f)) return 10;

    AnimationSystem system;
    system.add(animator);
    system.add(animator);
    if (system.size() != 1) return 11;
    system.remove(animator);
    if (system.size() != 0) return 12;

    animator.seek(std::numeric_limits<float>::quiet_NaN());
    if (!near(animator.time(), 0.0f) || !near(animator.pose().local[0].position.x, 0.0f))
        return 13;
    animator.set_playback_mode(PlaybackMode::PingPong);
    animator.seek(0.25f);
    animator.set_speed(2.0f);
    animator.play();
    animator.update((std::numeric_limits<float>::max)());
    if (!near(animator.time(), 0.25f)) return 14;
    animator.update(0.5f);
    if (!near(animator.time(), 0.75f)) return 15;
    animator.update(0.25f);
    if (!near(animator.time(), 0.25f)) return 16;

    if (!animation_tests::run()) return 17;
    if (!animation_rig_tests()) return 18;
    if (!animation_blend_space_tests()) return 19;
    if (!animation_controller_tests()) return 20;
    if (!animation_ecs_tests()) return 21;
    if (!check_animation_stream()) return 22;
    if (!check_root_fade(skeleton)) return 23;
    if (!check_streaming_jobs()) return 24;
    std::cout << "animation tests passed\n";
    return 0;
}
