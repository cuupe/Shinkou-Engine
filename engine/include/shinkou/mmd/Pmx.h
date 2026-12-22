#pragma once

#include "shinkou/Math.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace shinkou::mmd {

// Positions, rotations, axes and IK limits use the original left-handed PMX
// coordinate system. All text is UTF-8. Optional indices are -1 when absent.
struct PmxVertex {
    math::Vec3 position{}, normal{};
    math::Vec2 uv{};
    std::array<int, 4> bones{-1, -1, -1, -1};
    std::array<float, 4> weights{};
    std::uint8_t deform{}; // 0 BDEF1, 1 BDEF2, 2 BDEF4, 3 SDEF, 4 QDEF
    math::Vec3 sdefC{}, sdefR0{}, sdefR1{};
    float edgeScale{};
};

struct PmxMaterial {
    std::string name;
    math::Vec4 diffuse{};
    math::Vec3 ambient{};
    int texture{-1};
    std::uint32_t firstIndex{}, indexCount{};
    bool doubleSided{};
    math::Vec3 specular{};
    float shininess{};
    std::uint8_t flags{};
    math::Vec4 edgeColor{};
    float edgeSize{};
    int sphereTexture{-1}, toonTexture{-1};
    std::uint8_t sphereMode{};
    bool sharedToon{};
};

struct PmxIkLink {
    int bone{-1};
    bool limited{};
    math::Vec3 minAngle{}, maxAngle{}; // radians
};

struct PmxBone {
    std::string name;
    math::Vec3 position{}; // absolute bind position
    int parent{-1};
    int layer{};
    std::uint16_t flags{};
    int appendParent{-1};
    float appendWeight{};
    bool appendRotation{}, appendTranslation{}, appendLocal{};
    math::Vec3 fixedAxis{}, localAxisX{}, localAxisZ{};
    int ikTarget{-1}; // effector; this bone is the IK goal
    int ikIterations{};
    float ikAngleLimit{};
    std::vector<PmxIkLink> ikLinks;
};

struct PmxVertexMorph {
    std::uint32_t vertex{};
    math::Vec3 offset{};
};

struct PmxGroupMorph {
    int morph{-1};
    float weight{};
};

struct PmxBoneMorph {
    int bone{-1};
    math::Vec3 translation{};
    math::Quat rotation{};
};

struct PmxMorph {
    std::string name;
    std::uint8_t panel{}, type{};
    std::vector<PmxVertexMorph> vertices;
    std::vector<PmxGroupMorph> groups;
    std::vector<PmxBoneMorph> bones;
};

struct PmxRigidBody {
    std::string name;
    int bone{-1};
    std::uint8_t group{}, shape{}, mode{}; // sphere/box/capsule, follow/dynamic/aligned
    std::uint16_t collisionMask{0xffff}; // set bits enable collisions
    math::Vec3 size{}, position{}, rotation{};
    float mass{}, linearDamping{}, angularDamping{}, restitution{}, friction{};
};

struct PmxJoint {
    std::string name;
    std::uint8_t type{};
    int a{-1}, b{-1};
    math::Vec3 position{}, rotation{};
    math::Vec3 linearMin{}, linearMax{}, angularMin{}, angularMax{};
    math::Vec3 linearSpring{}, angularSpring{};
};

struct PmxSoftBody {
    struct Anchor {
        int rigidBody{-1};
        std::uint32_t vertex{};
        bool nearMode{};
    };
    std::string name;
    std::uint8_t shape{}, group{}, flags{};
    int material{-1};
    std::uint16_t collisionMask{};
    int linkDistance{}, clusters{}, aeroModel{};
    float mass{}, margin{};
    std::array<float,12> config{};
    std::array<float,6> cluster{};
    std::array<int,4> iterations{};
    math::Vec3 stiffness{};
    std::vector<Anchor> anchors;
    std::vector<std::uint32_t> pins;
};

struct PmxModel {
    std::string name;
    std::vector<PmxVertex> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<std::string> textures;
    std::vector<PmxMaterial> materials;
    std::vector<PmxBone> bones;
    std::vector<PmxMorph> morphs;
    float version{};
    std::vector<PmxRigidBody> rigidBodies;
    std::vector<PmxJoint> joints;
    std::size_t softBodyCount{};
    std::vector<PmxSoftBody> softBodies;
};

// Texture names remain references only. The reader performs no external file
// access. On failure model is unchanged, and error describes the location.
bool load_pmx(const std::filesystem::path &path, PmxModel &model, std::string &error);

} // namespace shinkou::mmd
