#pragma once

#include "shinkou/World.h"
#include "shinkou/animation/AnimationController.h"
#include "shinkou/animation/AnimationPageCache.h"
#include "shinkou/jobs/JobSystem.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace shinkou::animation {

// Change these fields in place. Removing the component releases the player's
// pose buffers on the system's next tick. Never cache a chunk component pointer.
struct AnimationPlayback {
    std::uint32_t interval{1}; // zero advances events/root motion only
    std::uint32_t phase{};    // evaluate when frame % interval == phase % interval
    bool enabled{true};
    bool applyRootMotion{false};

  private:
    friend class AnimationEcsSystem;
    static constexpr auto Unbound = (std::numeric_limits<std::uint32_t>::max)();
    std::uint32_t slot_{Unbound};
};
static_assert(std::is_trivially_copyable_v<AnimationPlayback>);

enum class BoneSpace : std::uint8_t { Local, Model };

// Install once with world.add_ecs_system<AnimationEcsSystem>(). Skeletons, clips
// and state machines are borrowed, immutable assets. Only the per-player
// evaluation phase may run on workers. All World access stays on the main thread.
class AnimationEcsSystem final : public EcsSystem {
    struct Output {
        ObjectId target;
        BoneIndex bone;
        BoneSpace space;
    };
    enum class Tick { Retire, Suspend, Advance, Evaluate, MissingPage };
    using Driver = std::variant<Animator, AnimationController>;
    struct Player {
        Entity owner;
        Driver driver;
        std::vector<Output> outputs;
        std::shared_ptr<AnimationPageCache> stream, outgoing;
        Tick tick{Tick::Retire};
        bool applyRoot{};

        bool sample_stream() {
            auto &actor = std::get<Animator>(driver);
            const auto page = stream->acquire(actor.time());
            if (!page)
                return false;
            if (!actor.outgoing_clip())
                return page->evaluate(actor);
            const auto previous = outgoing ? outgoing->acquire(actor.outgoing_time()) : nullptr;
            return previous && page->evaluate(actor, previous.get());
        }
    };
    std::vector<Player> players_;
    FrameIndex frame_{};
    bool refresh_;
    std::size_t grain_;

    static const Animator &view(const Driver &driver) noexcept {
        if (const auto *controller = std::get_if<AnimationController>(&driver))
            return controller->animator();
        return std::get<Animator>(driver);
    }

    Player *lookup(Entity owner, const AnimationPlayback &control) noexcept {
        const auto slot = control.slot_;
        if (slot >= players_.size() || players_[slot].owner != owner)
            return nullptr;
        return &players_[slot];
    }

    Player *lookup(Entity owner) noexcept {
        if (lifecycle_state() == LifecycleState::Constructing)
            return nullptr;
        const auto *control = world().ecs().try_get<AnimationPlayback>(owner);
        return control ? lookup(owner, *control) : nullptr;
    }

    void retire(std::size_t slot) noexcept {
        const auto last = players_.size() - 1;
        if (slot != last) {
            players_[slot] = std::move(players_[last]);
            auto *control = world().ecs().try_get<AnimationPlayback>(players_[slot].owner);
            if (control && control->slot_ == last)
                control->slot_ = static_cast<std::uint32_t>(slot);
        }
        players_.pop_back();
    }

    static bool write(GameObject &target, const math::Transform &next) noexcept {
        auto *transform = target.transform_component();
        if (!transform)
            return false;
        const auto &old = transform->local;
        const auto same = [](math::Vec3 a, math::Vec3 b) {
            return a.x == b.x && a.y == b.y && a.z == b.z;
        };
        if (same(old.position, next.position) && same(old.scale, next.scale)) {
            // The TransformComponent normalizes again. Allow a few ulps on unit
            // quaternions and treat antipodal representations as equivalent.
            const auto q =
                math::Dot(old.rotation, next.rotation) < 0 ? -next.rotation : next.rotation;
            constexpr float tolerance = 4 * std::numeric_limits<float>::epsilon();
            if (math::LengthSquared(old.rotation - q) <= tolerance * tolerance)
                return false;
        }
        return transform->set_local_transform(next);
    }

    bool publish(Player &player) {
        bool changed = false;
        if (player.applyRoot) {
            auto *owner = world().find_object(player.owner);
            if (owner && owner->transform_component()) {
                const auto &motion = view(player.driver).root_motion();
                const auto &t = motion.translation;
                const auto &r = motion.rotation;
                // Root deltas accumulate. Never discard a small non-zero step.
                if (t.x != 0 || t.y != 0 || t.z != 0 || r.x != 0 || r.y != 0 || r.z != 0) {
                    auto *transform = owner->transform_component();
                    auto next = transform->local;
                    next.position += math::Rotate(next.rotation, next.scale * t);
                    next.rotation = next.rotation * r; // normalized by the setter
                    changed = transform->set_local_transform(next);
                }
            }
        }
        if (player.tick != Tick::Evaluate || player.outputs.empty())
            return changed;

        const auto &pose = view(player.driver).pose();
        auto &outputs = player.outputs;
        const auto expired = [&](const Output &output) {
            auto *target = world().find_object(output.target);
            if (!target || target->destroy_requested())
                return true;
            if (!target->active_in_hierarchy())
                return false;
            if (output.space == BoneSpace::Local) {
                if (output.bone < pose.local.size())
                    changed |= write(*target, pose.local[output.bone]);
            } else {
                math::Transform local;
                // A sheared or singular model matrix cannot be represented by TRS.
                if (output.bone < pose.model.size() &&
                    math::Decompose(pose.model[output.bone], local))
                    changed |= write(*target, local);
            }
            return false;
        };
        outputs.erase(std::remove_if(outputs.begin(), outputs.end(), expired), outputs.end());
        return changed;
    }

    void on_update(Seconds dt) override {
        if (players_.empty())
            return;
        // Query current chunks every tick. A stale generation, removed component
        // or copied slot cannot cause another entity's player to run.
        world().ecs().each<AnimationPlayback>([&](Entity entity, const AnimationPlayback &c) {
            auto *player = lookup(entity, c);
            if (!player)
                return;
            const auto *object = world().find_object(entity);
            if (!c.enabled || (object && (!object->active_in_hierarchy() ||
                                          object->destroy_requested()))) {
                player->tick = Tick::Suspend;
                return;
            }
            const bool evaluate = c.interval == 1 ||
                                  (c.interval && frame_ % c.interval == c.phase % c.interval);
            player->tick = evaluate ? Tick::Evaluate : Tick::Advance;
            player->applyRoot = c.applyRootMotion;
        });
        // Registry requests become GameObject destruction requests at frame end.
        // Suppress writes to still-live attachment targets in the meantime.
        world().ecs().each_pending_destroy([&](Entity entity) {
            if (auto *player = lookup(entity))
                player->tick = Tick::Suspend;
        });
        ++frame_;
        auto *jobs = world().job_system();
        const auto step = [this, dt](std::size_t index) {
            auto &player = players_[index];
            if (player.tick == Tick::Retire)
                return;
            if (player.tick == Tick::Suspend) {
                // Controllers can take transitions even on a zero-length step.
                if (auto *controller = std::get_if<AnimationController>(&player.driver))
                    controller->clear_step();
                else
                    std::get<Animator>(player.driver).advance(0);
                return;
            }
            if (player.stream) {
                auto &actor = std::get<Animator>(player.driver);
                actor.advance(dt);
                if (player.tick == Tick::Evaluate && !player.sample_stream())
                    player.tick = Tick::MissingPage;
                return;
            }
            std::visit([&](auto &driver) {
                if (player.tick == Tick::Evaluate)
                    driver.update(dt);
                else
                    driver.advance(dt);
            }, player.driver);
        };
        if (jobs && grain_ && players_.size() > grain_)
            jobs->parallel_for(players_.size(), grain_, step);
        else
            for (std::size_t i = 0; i < players_.size(); ++i)
                step(i);

        bool changed = false;
        // A swap-back can only move a player already processed in this pass.
        for (std::size_t i = players_.size(); i-- > 0;) {
            auto &player = players_[i];
            if (player.tick == Tick::Retire) {
                retire(i);
                continue;
            }
            // Queue misses after the pose batch. Keep publishing root motion and events,
            // but never replace sockets or a skinned pose with partial timeline data.
            if (player.stream) {
                const auto &actor = view(player.driver);
                if (!actor.outgoing_clip())
                    player.outgoing.reset();
                if (jobs && player.tick == Tick::MissingPage) {
                    player.stream->request(*jobs, actor.time());
                    if (player.outgoing)
                        player.outgoing->request(*jobs, actor.outgoing_time());
                }
            }
            if (player.tick != Tick::Suspend)
                changed |= publish(player);
            player.tick = Tick::Retire;
        }
        if (changed && refresh_)
            world().refresh_transforms();
    }

    void on_destroy() override {
        for (auto &player : players_) {
            auto *control = world().ecs().try_get<AnimationPlayback>(player.owner);
            if (control && lookup(player.owner, *control) == &player)
                control->slot_ = AnimationPlayback::Unbound;
        }
    }

    bool bind_driver(Entity entity, Driver driver, std::shared_ptr<AnimationPageCache> stream = {}) {
        if (lifecycle_state() == LifecycleState::Constructing || !view(driver).skeleton() ||
            !world().ecs().valid(entity) || players_.size() >= AnimationPlayback::Unbound)
            return false;
        auto *control = world().ecs().try_get<AnimationPlayback>(entity);
        if (!control)
            control = &world().ecs().emplace<AnimationPlayback>(entity);
        if (control->slot_ != AnimationPlayback::Unbound)
            return false;
        players_.push_back({entity, std::move(driver), {}, std::move(stream), {}});
        control->slot_ = static_cast<std::uint32_t>(players_.size() - 1);
        return true;
    }

  public:
    // Pass true to flush once for same-frame consumers. Otherwise the host can
    // combine edits in a single World::refresh_transforms(). Grain 0 is serial.
    explicit AnimationEcsSystem(bool refresh = false, std::size_t grain = 32)
        : refresh_(refresh), grain_(grain) {}

    void reserve(std::size_t count) {
        players_.reserve(count);
    }

    // Binding and unbinding are structural operations outside chunk iteration.
    bool bind_resource(Entity entity, std::shared_ptr<const AnimationResource> asset) {
        Animator player;
        return player.bind_resource(std::move(asset)) && bind(entity, std::move(player));
    }
    bool bind(Entity entity, Animator animator) {
        return bind_driver(entity, std::move(animator));
    }
    bool bind(Entity entity, AnimationController controller) {
        return bind_driver(entity, std::move(controller));
    }

    // The system retains the timelines. Without a World job system the host
    // supplies the pages via cache.request(). Preload time zero for an immediate pose.
    bool bind_stream(Entity entity, std::shared_ptr<AnimationPageCache> stream) {
        if (!stream)
            return false;
        Animator actor(stream->skeleton());
        if (!actor.set_clip(stream->stream().timeline()))
            return false;
        if (const auto first = stream->acquire(0))
            first->evaluate(actor);
        return bind_driver(entity, std::move(actor), std::move(stream));
    }

    // Use this instead of replacing a streamed Animator's borrowed clip directly.
    // An interrupted fade needs the composed pose. An instant cut needs the
    // destination page. On a miss the caller can prefetch and retry.
    bool cross_fade_stream(Entity entity, std::shared_ptr<AnimationPageCache> next,
                           float seconds, float startTime = 0) {
        auto *player = lookup(entity);
        if (!player || !player->stream || !next || !math::IsFinite(seconds) || seconds < 0 ||
            !math::IsFinite(startTime))
            return false;
        auto &actor = std::get<Animator>(player->driver);
        if (actor.skeleton() != &next->skeleton() || actor.clip() != player->stream->stream().timeline())
            return false;
        const auto &clip = *next->stream().timeline();
        const auto first = seconds == 0 ? next->acquire(std::clamp(startTime, 0.0f, clip.duration())) : nullptr;
        if (seconds == 0 ? !first : (actor.transitioning() && !player->sample_stream()))
            return false;
        if (!actor.cross_fade(clip, seconds, startTime))
            return false;
        player->outgoing = actor.outgoing_clip() ? std::move(player->stream) : nullptr;
        player->stream = std::move(next);
        return !first || first->evaluate(actor);
    }

    bool unbind(Entity entity) {
        if (lifecycle_state() == LifecycleState::Constructing)
            return false;
        auto *control = world().ecs().try_get<AnimationPlayback>(entity);
        if (!control || !lookup(entity, *control))
            return false;
        retire(control->slot_);
        world().ecs().remove<AnimationPlayback>(entity);
        return true;
    }

    // Borrow only until the next bind/unbind/reserve or World update.
    // Mutable access is specific to the bound type. read() works for both.
    Animator *find(Entity entity) noexcept {
        auto *player = lookup(entity);
        return player ? std::get_if<Animator>(&player->driver) : nullptr;
    }
    AnimationController *find_controller(Entity entity) noexcept {
        auto *player = lookup(entity);
        return player ? std::get_if<AnimationController>(&player->driver) : nullptr;
    }
    const Animator *read(Entity entity) noexcept {
        auto *player = lookup(entity);
        return player ? &view(player->driver) : nullptr;
    }

    // Local targets mirror the bone's parent space. Model sockets should be
    // direct children of the character. Assign each Transform a single writer.
    bool bind_bone(Entity entity, BoneIndex bone, GameObject &target,
                   BoneSpace space = BoneSpace::Local) {
        auto *player = lookup(entity);
        const auto *skeleton = player ? view(player->driver).skeleton() : nullptr;
        if (!skeleton || bone >= skeleton->bone_count() || bone == InvalidBone ||
            &target.world() != &world() || target.destroy_requested() ||
            !target.transform_component())
            return false;
        for (auto &output : player->outputs)
            if (output.target == target.id()) {
                output = {target.id(), bone, space};
                return true;
            }
        player->outputs.push_back({target.id(), bone, space});
        return true;
    }

    bool unbind_bone(Entity entity, const GameObject &target) noexcept {
        auto *player = lookup(entity);
        if (!player || &target.world() != &world())
            return false;
        auto &outputs = player->outputs;
        for (auto it = outputs.begin(); it != outputs.end(); ++it)
            if (it->target == target.id()) {
                outputs.erase(it);
                return true;
            }
        return false;
    }
};

} // namespace shinkou::animation
