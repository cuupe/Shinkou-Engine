#pragma once

#include "shinkou/animation/Animation.h"

#include <iosfwd>
#include <memory>

namespace shinkou::animation {
struct AvatarProfile;
namespace detail {
struct AnimationIndex;
}

// Write one versioned, little-endian clip at offset zero of a fresh binary stream.
// No struct dumps or lossy resampling. Discard the output on failure.
bool bake_animation(std::ostream &output, const Skeleton &skeleton, const AnimationClip &clip,
                    float pageSeconds = 1);

// A decoded immutable time interval, shareable by many players. Destruction evicts the
// page. Keep a second page for lookahead if desired. Only an externally supplied skeleton is borrowed.
class AnimationPage {
    friend class AnimationStream;
    std::shared_ptr<const detail::AnimationIndex> index_;
    AnimationClip samples_;
    std::size_t number_{};

  public:
    bool covers(float time) const noexcept;
    // Use player.set_clip(stream.timeline()), then player.advance(dt) and page.evaluate(player).
    // During a streamed crossfade supply both pages at their respective times.
    // Missing or mismatched pages leave the last pose untouched. No I/O or allocation.
    bool evaluate(Animator &player, const AnimationPage *outgoing = nullptr) const noexcept;
    float sample_curve(std::size_t curve, float time, float fallback = 0) const noexcept;
};

class AnimationStream {
    std::shared_ptr<const detail::AnimationIndex> index_;
    bool open_impl(std::istream &, const Skeleton *);

  public:
    // Load only the directory, root tracks and gameplay metadata. Keep the skeleton and a
    // copy of this stream alive and unchanged while a player borrows the timeline pointer.
    bool open(std::istream &input, const Skeleton &skeleton);
    bool open(std::istream &, Skeleton &&) = delete;
    // SANM v2 owns its rig when no external skeleton is supplied.
    bool open(std::istream &);
    const Skeleton *skeleton() const noexcept;
    const AvatarProfile *profile() const noexcept;
    // Restore original keys, tangents and events. Strip duplicated page boundaries.
    bool read_take(std::istream &input, AnimationClip &out) const;
    const AnimationClip *timeline() const noexcept;
    std::size_t page_count() const noexcept;
    // Returns page_count() on an invalid time.
    std::size_t page_index(float time) const noexcept;
    // Supply the same seekable binary content. Read on a worker with its own input and
    // destination, then publish the completed page. A cache hit performs no I/O.
    // Failed opens and loads preserve the previous index and page respectively.
    bool load(std::istream &input, float time, AnimationPage &page) const;
};
} // namespace shinkou::animation
