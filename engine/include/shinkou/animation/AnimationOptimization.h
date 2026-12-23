#pragma once
#include "shinkou/animation/Animation.h"
namespace shinkou::animation {
// Per-channel error at the original key times, in local space. Zero disables
// reduction for that channel. Events, STEP and Hermite keys are never edited.
struct KeyTolerance {
    float position{}, rotationRadians{}, scale{}, curve{};
    bool includeRoots{};
};
struct KeyReduction {
    std::size_t removed{};
    float positionError{}, rotationError{}, scaleError{}, curveError{};
};
// Offline operation, never called automatically on editable tracks.
bool reduce_keys(const Skeleton &, const AnimationClip &, KeyTolerance, AnimationClip &out,
                 KeyReduction &);
} // namespace shinkou::animation
