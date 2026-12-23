#pragma once
#include "shinkou/animation/RigTake.h"
#include <future>
#include <unordered_map>
#include <unordered_set>
namespace shinkou::editor {
struct RigWorkspace {
    using Clip = std::shared_ptr<const animation::AnimationClip>;
    using Take = std::shared_ptr<animation::RigTake>;
    struct Row {
        animation::BoneIndex bone;
        int channel, depth;
    };
    struct Result {
        Clip clip;
        std::size_t matches{};
        float ratio{};
        bool contactsUnavailable{};
    };
    Take active, model;
    std::vector<Clip> undo, redo;
    std::shared_ptr<const animation::Skeleton> source;
    Clip sourceClip;
    animation::AvatarTransfer::PoseSampler sampler;
    bool plantFeet{true};
    animation::Avatar sourceAvatar, avatar;
    animation::AvatarHints manual;
    animation::AvatarKind kind{};
    struct SaveResult {
        std::string saved, error;
    };
    std::future<SaveResult> saving;
    std::future<Result> work;
    std::weak_ptr<animation::RigTake> destination;
    Clip startClip;
    std::string path, sourceName, message, filter, slotFilter;
    std::vector<std::vector<animation::BoneIndex>> children;
    std::unordered_set<animation::BoneIndex> closed, opened;
    std::vector<Row> rows;
    std::vector<float> keyTimes;
    animation::BoneIndex selected{};
    int channel{1}, mode{}, actor{-1}, depth{2};
    bool rebuild{}, poseCorrection{true}, hasGoal{}, keyDirty{true};
    float zoom{1}, start{}, end{1}, spacing{}, trackY{}, trackOffset{}, poseTime{-1};
    math::Vec3 goal{}, pole{};
    std::uint64_t revision{};
    int clipIndex{-1}, view{};
    float yaw{}, pitch{}, magnification{1}, radius{1};
    math::Vec3 pivot{}, center{};
    bool orbiting{}, mappedOnly{true}, showLimits{};
    int limitIndex{};
    std::vector<unsigned char> visible;
    std::unordered_map<animation::BoneIndex, animation::JointLimit> limits;
    std::vector<math::Vec2> projected;
    std::string asset;
    std::string title() const;
    void select(animation::BoneIndex bone, int ch);
    void reset(Take take);
    void rebuild_rows();
    void map();
    void select_key_times();
    const std::string &name(animation::BoneIndex i) const;
};
} // namespace shinkou::editor
