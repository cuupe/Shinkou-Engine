#include "shinkou/mmd/Motion.h"
#include "SkinnedCloth.h"
#include "shinkou/animation/RigTake.h"
#include "shinkou/jobs/JobSystem.h"
#include "shinkou/mmd/Pmx.h"
#include "shinkou/physics/SpringRig.h"
#include "shinkou/render/PbrRenderPipeline.h"
#include <chrono>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <unordered_map>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(SHINKOU_VMD_ICONV)
#include <iconv.h>
#endif

namespace shinkou::mmd {
namespace motion_detail {

using math::Vec3;
using math::Quat;

// A fixed-width VMD field may cut a CP932 double-byte character in half.
// Drop just that incomplete trailing character, never consume the next field.
std::string decode(const char *bytes, std::size_t width) {
    std::size_t n = 0;
    while (n < width && bytes[n]) {
        const auto c = static_cast<unsigned char>(bytes[n]);
        if ((c >= 0x81 && c <= 0x9f) || (c >= 0xe0 && c <= 0xfc)) {
            if (n + 1 == width || !bytes[n + 1])
                break;
            ++n;
        }
        ++n;
    }
    if (!n)
        return {};
    char out[96]{};
#if defined(_WIN32)
    wchar_t wide[32]{};
    const int count = MultiByteToWideChar(932, MB_ERR_INVALID_CHARS, bytes,
                                          static_cast<int>(n), wide, 32);
    if (count <= 0)
        return {};
    const auto len = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, count, out,
                                         sizeof(out), nullptr, nullptr);
    return std::string(out, static_cast<std::size_t>(len));
#elif defined(SHINKOU_VMD_ICONV)
    iconv_t cv = iconv_open("UTF-8", "CP932");
    if (cv == (iconv_t)-1)
        cv = iconv_open("UTF-8", "SHIFT_JIS");
    if (cv == (iconv_t)-1)
        return {};
    char *source = const_cast<char *>(bytes), *dest = out;
    std::size_t left = sizeof(out);
    const auto status = iconv(cv, &source, &n, &dest, &left);
    iconv_close(cv);
    return status == static_cast<std::size_t>(-1) ? std::string{} : std::string(out, dest);
#else
    (void)out;
    return std::string(bytes, n); // ASCII-only builds
#endif
}

using NameMap = std::unordered_map<std::string, int>;

struct Input {
    std::vector<char> data;
    std::size_t cursor{};
    bool ok{true};

    const char *take(std::size_t n) {
        if (!ok || n > data.size() - cursor) {
            ok = false;
            return nullptr;
        }
        const auto *p = data.data() + cursor;
        cursor += n;
        return p;
    }
    std::uint32_t word() {
        const auto *p = reinterpret_cast<const std::uint8_t *>(take(4));
        return p ? p[0] | (std::uint32_t(p[1]) << 8) | (std::uint32_t(p[2]) << 16) |
                       (std::uint32_t(p[3]) << 24) : 0;
    }
    std::uint32_t count(std::size_t stride) {
        const auto n = word();
        if (n > (data.size() - cursor) / stride) {
            ok = false;
            return 0;
        }
        return n;
    }
    float scalar() {
        const auto bits = word();
        float f;
        std::memcpy(&f, &bits, sizeof(f));
        if (!math::IsFinite(f))
            ok = false;
        return f;
    }
    int target(const NameMap &map, std::size_t width) {
        const auto *p = take(width);
        if (!p)
            return -1;
        const auto name = decode(p, width);
        auto it = map.find(name);
        return !name.empty() && it != map.end() ? it->second : -1;
    }
};

struct BoneKey {
    std::uint32_t frame;
    Vec3 translation;
    Quat rotation;
    std::uint8_t control[16]; // x1,y1,x2,y2 interleaved over X,Y,Z,R
};
struct WeightKey { std::uint32_t frame; float value; };
struct IkKey { std::uint32_t frame; bool enabled; };

template <class T> void sort_keys(std::vector<T> &keys) {
    std::stable_sort(keys.begin(), keys.end(), [](const T &a, const T &b) {
        return a.frame < b.frame;
    });
}

template <class T> auto upper(const std::vector<T> &keys, double time) {
    return std::upper_bound(keys.begin(), keys.end(), time,
        [](double t, const T &key) { return t < key.frame; });
}

float easing(const std::uint8_t *p, float x) {
    if (p[0] == p[4] && p[8] == p[12])
        return x;
    const auto cubic = [](float t, float a, float b) {
        const float u = 1 - t;
        return t * (3 * u * (u * a + t * b) + t * t);
    };
    const auto control = [&](int i) { return (std::min)(1.f, p[i] / 127.f); };
    const float x1 = control(0), x2 = control(8);
    // Invert the authored cubic in time, including flat endpoint tangents.
    float lo = 0, hi = 1;
    for (int i = 0; i < 16; ++i) {
        const auto mid = (lo + hi) * .5f;
        if (cubic(mid, x1, x2) < x)
            lo = mid;
        else
            hi = mid;
    }
    return cubic((lo + hi) * .5f, control(4), control(12));
}

struct Transform {
    Vec3 position;
    Quat rotation;
};

Transform sample_bone(const std::vector<BoneKey> &keys, double frame) {
    if (keys.empty())
        return {};
    const auto next = upper(keys, frame);
    const auto &a = next == keys.begin() ? *next : *(next - 1);
    if (next == keys.end() || frame <= a.frame)
        return {a.translation, a.rotation};
    const auto &b = *next;
    const float t = static_cast<float>((frame - a.frame) / (b.frame - a.frame));
    Transform pose{};
    for (int i = 0; i < 3; ++i)
        pose.position[i] = math::Lerp(a.translation[i], b.translation[i], easing(b.control + i, t));
    pose.rotation = math::Slerp(a.rotation, b.rotation, easing(b.control + 3, t));
    return pose;
}

float sample_weight(const std::vector<WeightKey> &keys, double frame) {
    if (keys.empty())
        return 0;
    const auto next = upper(keys, frame);
    if (next == keys.begin())
        return next->value;
    const auto &a = *(next - 1);
    if (next == keys.end())
        return a.value;
    const auto t = static_cast<float>((frame - a.frame) / (next->frame - a.frame));
    return math::Lerp(a.value, next->value, t);
}

Quat unit(Quat q) {
    const float n = math::LengthSquared(q);
    return n > 1e-20f && math::IsFinite(n) ? q * (1 / std::sqrt(n)) : Quat{};
}

Vec3 normal(Vec3 value, Vec3 fallback = {}) {
    const auto n = math::LengthSquared(value);
    return n > 1e-20f && math::IsFinite(n) ? value * (1 / std::sqrt(n)) : fallback;
}

// PMX supports negative grants (shoulder cancellation) and ratios above one.
Quat weighted(Quat q, float weight) {
    if (weight == 1)
        return q;
    if (weight == -1)
        return math::Conjugate(q);
    if (q.w < 0)
        q = -q;
    const Vec3 axis{q.x, q.y, q.z};
    const float length = std::sqrt(math::LengthSquared(axis));
    if (length < 1e-8f)
        return {};
    const float angle = std::atan2(length, q.w) * weight;
    const auto xyz = axis * (std::sin(angle) / length);
    return {xyz.x, xyz.y, xyz.z, std::cos(angle)};
}

Quat alignment(Vec3 a, Vec3 b, float maximum) {
    a = normal(a);
    b = normal(b);
    if (math::LengthSquared(a) == 0 || math::LengthSquared(b) == 0)
        return {};
    auto axis = math::Cross(a, b);
    const float length = std::sqrt(math::LengthSquared(axis));
    const float cosine = math::Dot(a, b);
    if (length < 1e-7f) {
        if (cosine >= 0)
            return {};
        axis = math::Cross(a, std::abs(a.x) < .8f ? Vec3{1, 0, 0} : Vec3{0, 1, 0});
    }
    return math::FromAxisAngle(axis, (std::min)(maximum, std::atan2(length, cosine)));
}

// PMX stores body and joint frames in model space. Rebase once, before
// feeding the animated kinematic pose to the engine's local physics island.
struct Dynamics {
    struct Binding {
        Transform offset{}, previous{}, target{};
        bool follows{};
    };
    physics::SpringRig rig{{0,-98.1f,0}};
    std::vector<Binding> bindings;
    std::vector<int> driver;
    double last{-1}, remainder{};
    MotionPhysicsStats stats{};

    static Quat rotation(Vec3 r) {
        return math::FromAxisAngle({0,1,0},r.y)*math::FromAxisAngle({1,0,0},r.x)*
               math::FromAxisAngle({0,0,1},r.z);
    }
    bool bind(const PmxModel &model) {
        using namespace physics;
        driver.assign(model.bones.size(),-1);
        bindings.resize(model.rigidBodies.size());
        for (std::size_t i=0; i<bindings.size(); ++i) {
            const auto &r = model.rigidBodies[i];
            if (r.group>15 || r.shape>2 || r.mode>2 || r.bone < -1 ||
                (r.bone>=0 && std::size_t(r.bone)>=model.bones.size())) return false;
            auto &link = bindings[i];
            link.offset = {r.position,rotation(r.rotation)};
            if (r.bone>=0) link.offset.position -= model.bones[r.bone].position;
            link.follows = !r.mode || r.mass<=0;
            if (!link.follows && r.bone>=0) driver[r.bone] = int(i);
            BodyDesc body;
            body.position = r.position;
            body.rotation = link.offset.rotation;
            body.kinematic = link.follows;
            body.mass = r.mass;
            // PMX damping is a fraction lost per second. The engine expects
            // exponential drag coefficients. A small drag stabilizes long chains.
            auto drag = [](float d) { return .6f-std::log(std::clamp(1.f-d,.0001f,1.f)); };
            body.linearDamping = drag(r.linearDamping);
            body.angularDamping = drag(r.angularDamping);
            body.filter = {1u<<r.group,r.collisionMask};
            const auto size = [](float v) { return std::max(.001f,std::abs(v)); };
            const Vec3 h{size(r.size.x),size(r.size.y),size(r.size.z)};
            auto shape = r.shape==0 ? ShapeDesc::sphere(h.x) :
                         r.shape==1 ? ShapeDesc::box(h) : ShapeDesc::capsule(h.x,h.y*.5f);
            const float f = std::clamp(r.friction,0.f,1.f);
            shape.material = {f,f,std::clamp(r.restitution,0.f,1.f)};
            body.shapes.push_back(shape);
            if (!rig.add_body(std::move(body))) return false;
            if (!link.follows) ++stats.dynamicBodies;
        }
        for (const auto &j : model.joints) {
            if (j.type!=0 || j.a<0 || j.b<0) continue;
            rig.add_joint({std::size_t(j.a),std::size_t(j.b),j.position,rotation(j.rotation),
                           j.linearMin,j.linearMax,j.angularMin,j.angularMax,
                           j.linearSpring,j.angularSpring});
        }
        stats.joints = rig.joints();
        return true;
    }

    void apply(double time, const PmxModel &model, const std::vector<int> &order,
               const std::vector<Transform> &local, std::vector<Transform> &world,
               const std::vector<bool> &draped) {
        const auto start = std::chrono::steady_clock::now();
        stats.steps = stats.contacts = stats.movedBones = 0;
        stats.maxAngle = 0;
        stats.clothCcd = {};
        stats.clothLayers = {};
        stats.clothSelfCandidates = stats.clothSelfContacts = 0;
        stats.clothSelfDepth = 0;
        constexpr double dt = 1./60;
        // Absolute times arrive as floats. At minute-long offsets adjacent
        // 60 Hz samples can differ by several microseconds. Keep the signed
        // residual so rounding never alternates a missed and a double step.
        const double tolerance = std::min(.0001, std::max(1.,time)*std::numeric_limits<float>::epsilon());
        const bool reset = last<0 || time<last || time-last>6*dt+tolerance;
        const double elapsed = reset ? 0 : time-last;
        if (reset) remainder = 0;
        for (std::size_t i=0; i<bindings.size(); ++i) {
            auto &b = bindings[i];
            int bone = model.rigidBodies[i].bone;
            const Transform parent = bone>=0 ? world[bone] : Transform{};
            b.target = {parent.position+math::Rotate(parent.rotation,b.offset.position),
                        parent.rotation*b.offset.rotation};
            if (reset) rig.teleport(i,b.target.position,b.target.rotation);
        }
        remainder += elapsed;
        while (remainder+tolerance>=dt) {
            remainder -= dt;
            const auto t = float(std::clamp(1.-remainder/std::max(1.e-8,elapsed),0.,1.));
            for (std::size_t i=0; i<bindings.size(); ++i) {
                auto &b = bindings[i];
                const auto p = math::Lerp(b.previous.position,b.target.position,t);
                const auto q = math::Nlerp(b.previous.rotation,b.target.rotation,t);
                if (b.follows) {
                    rig.teleport(i,p,q);
                } else {
                    // Aligned panels stay near their animated attachment.
                    // Free links retain more inertia during turns.
                    const bool aligned = model.rigidBodies[i].mode==2;
                    rig.drive(i,p,q,aligned ? 2.8f : 1.45f,aligned ? 3.f : 2.1f);
                }
            }
            rig.step();
            ++stats.steps;
            stats.contacts += rig.contacts();
        }
        last = time;
        for (auto &b : bindings) b.previous = b.target;
        float minDot = 1;
        for (int i : order) {
            const auto &bone = model.bones[i];
            const auto animated = world[i];
            if (bone.parent>=0) {
                const auto &parent = world[bone.parent];
                auto offset = bone.position-model.bones[bone.parent].position+local[i].position;
                world[i] = {parent.position+math::Rotate(parent.rotation,offset),
                            unit(parent.rotation*local[i].rotation)};
            }
            const int index = driver[i];
            if (index<0) continue;
            const auto &link = bindings[index];
            const auto &body = rig.state(index);
            auto q = unit(body.rotation*math::Conjugate(link.offset.rotation));
            // Avoid an unstable hair-tip twist folding back over the parent
            // during a fast turn. Keep the simulated swing within a cone in
            // animation space, with a smaller range on thin garment panels.
            const auto &rigid = model.rigidBodies[index];
            const bool panel = rigid.shape==1;
            // An inferred skirt also receives contact and cloth motion below.
            // Limit its residual swing around FK before processing children.
            const bool garment = !draped.empty() && draped[i];
            const float halfLimit = garment ? .105f : panel ? .37f : .68f;
            float alignment = std::abs(math::Dot(animated.rotation,q));
            if (alignment<std::cos(halfLimit))
                q = math::Slerp(animated.rotation,q,halfLimit/std::acos(alignment));
            const auto p = body.position-math::Rotate(q,link.offset.position);
            // Aligned bodies keep the FK origin. Bound translation error on
            // fully dynamic links to prevent stretching across discontinuities.
            if (rigid.mode==1) {
                const auto d = p-world[i].position;
                const float dist = math::Length(d);
                const float limit=garment ? .035f : .18f;
                world[i].position += d*(dist>limit ? limit/dist : 1.f);
            }
            world[i].rotation = q;
            float dot = std::abs(math::Dot(animated.rotation,q));
            if (dot < .99996f) ++stats.movedBones;
            minDot = std::min(dot,minDot);
        }
        stats.maxAngle = 2.f*std::acos(minDot);
        stats.milliseconds = std::chrono::duration<double,std::milli>(
            std::chrono::steady_clock::now()-start).count();
    }
};

} // namespace motion_detail

using namespace motion_detail;

struct MotionPlayer::Impl {
    std::unique_ptr<Dynamics> dynamics;
    const PmxModel *model{};
    std::uint32_t lastFrame{};
    std::shared_ptr<animation::RigTake> inspection;
    std::vector<animation::BoneIndex> sorted;
    std::shared_ptr<const animation::AnimationClip> applied;
    animation::Animator edits;
    double sampledFrame{};
    void publish_pose();
    using BoneTracks=std::vector<std::vector<BoneKey>>;
    // Filled during import and immutable thereafter. Offline sampling and
    // curve inspection share the authored keys without retaining mesh data.
    std::shared_ptr<BoneTracks> bones=std::make_shared<BoneTracks>();
    std::vector<std::vector<WeightKey>> morphs;
    std::vector<std::vector<IkKey>> switches;
    std::vector<int> boneOrder, morphOrder, ikOrder;
    std::vector<Transform> animated, local, world, skin;
    // CPU-only affine columns. Each multiply accumulates all three output
    // coordinates together, independently of the renderer's row upload format.
    using Columns = std::array<math::Vec4, 4>;
    // One joint's four columns fit in one cache line even for random
    // influences. Keep the public math and GPU vertex layouts unchanged.
    struct alignas(64) Joint {
        Columns columns;
    };
    static_assert(sizeof(Joint) == sizeof(Columns));
    std::vector<Joint> palette;
    std::vector<Vec3> offsets;
    std::vector<float> weights;

    struct PanelPoint {
        std::size_t vertex;
        float influence, left, clearance;
    };
    std::vector<PanelPoint> panel;
    std::vector<bool> skirt;
    SkinnedCloth cloth;
    bool clothEnabled{}, legRig{}, handClearance{};
    std::array<int,2> ankles{};
    void solve_cloth(double seconds,std::vector<render::PbrMeshVertex> &output);
    int pelvis{-1};
    std::array<int, 2> hips{}, knees{};
    std::array<int, 2> elbows{}, wrists{}, palms{};
    float radius{};
    std::array<float,2> hipRadius{};

    bool prepare(bool vertexMorphs = true);
    std::shared_ptr<const animation::Skeleton> poseRig;
    std::shared_ptr<const animation::Skeleton> make_rig();
    void skin_transforms();
    void bind_skirt();
    struct ThighFrame {
        Quat rotation{}, inverse{};
        Vec3 origin{};
        float bends[2]{};
    };
    ThighFrame thigh_frame() const;
    void clear_thighs(const ThighFrame &frame, std::vector<render::PbrMeshVertex> &output,
                      std::size_t first, std::size_t end) const;
    bool read(Input &in);
    void forward();
    void solve(int goal);
    void clear_hands();
    void animate(double frame, bool skirtCollision);
    void deform(std::vector<render::PbrMeshVertex> &output, std::size_t first, std::size_t end) const;
};

bool MotionPlayer::Impl::read(Input &in) {
    const auto *header = in.take(30);
    if (!header)
        return false;
    if (std::memcmp(header, "Vocaloid Motion Data 0002", 25) == 0)
        in.take(20);
    else if (std::memcmp(header, "Vocaloid Motion Data file", 25) == 0)
        in.take(10);
    else
        return false;
    NameMap boneIds, morphIds;
    for (std::size_t i = 0; i < bones->size(); ++i)
        boneIds.emplace(model->bones[i].name, static_cast<int>(i));
    for (std::size_t i = 0; i < morphs.size(); ++i)
        morphIds.emplace(model->morphs[i].name, static_cast<int>(i));

    bool matched = false;
    const auto frameNumber = [&] {
        const auto frame = in.word();
        lastFrame = (std::max)(lastFrame, frame);
        return frame;
    };
    const auto boneCount = in.count(111);
    for (std::uint32_t k = 0; in.ok && k < boneCount; ++k) {
        const int index = in.target(boneIds, 15);
        BoneKey key{};
        key.frame = frameNumber();
        key.translation = {in.scalar(), in.scalar(), in.scalar()};
        key.rotation = unit({in.scalar(), in.scalar(), in.scalar(), in.scalar()});
        const auto *curve = in.take(64);
        if (!curve)
            return false;
        if (index >= 0) {
            std::memcpy(key.control, curve, sizeof(key.control));
            (*bones)[index].push_back(key);
            matched = true;
        }
    }
    const auto morphCount = in.count(23);
    for (std::uint32_t k = 0; in.ok && k < morphCount; ++k) {
        const int index = in.target(morphIds, 15);
        WeightKey key{frameNumber(), in.scalar()};
        if (index >= 0) {
            morphs[index].push_back(key);
            matched = true;
        }
    }
    // Camera, light and self-shadow sections are optional in older exports.
    for (std::size_t stride : {61, 28, 9}) {
        if (in.cursor == in.data.size())
            break;
        const auto count = in.count(stride);
        in.take(count * stride);
    }
    if (in.cursor < in.data.size()) {
        const auto frames = in.count(9);
        for (std::uint32_t k = 0; in.ok && k < frames; ++k) {
            const auto frame = frameNumber();
            in.take(1); // model visibility is handled separately from the pose
            const auto count = in.count(21);
            for (std::uint32_t j = 0; in.ok && j < count; ++j) {
                const int index = in.target(boneIds, 20);
                const auto *enabled = in.take(1);
                if (enabled && index >= 0)
                    switches[index].push_back({frame, *enabled != 0});
            }
        }
    }
    if (!in.ok || !matched)
        return false;
    for (auto &keys : *bones)
        sort_keys(keys);
    for (auto &keys : morphs)
        sort_keys(keys);
    for (auto &keys : switches)
        sort_keys(keys);
    return true;
}

bool MotionPlayer::Impl::prepare(bool vertexMorphs) {
    const auto n = model->bones.size(), m = model->morphs.size();
    if (!n || n > 65536 || m > 65536)
        return false;
    bones->resize(n);
    switches.resize(n);
    morphs.resize(m);
    weights.resize(m);
    if (vertexMorphs)
        offsets.resize(model->vertices.size());
    animated.resize(n);
    local.resize(n);
    world.resize(n);
    skin.resize(n);
    if (!model->vertices.empty())
        palette.resize(n);

    // Kahn ordering covers out-of-order parents and additive rotation sources.
    // Resolve groups in the opposite direction: a group contributes to its children.
    const auto order = [](const auto &edges, auto &sorted) {
        std::vector<unsigned> pending(edges.size());
        for (auto &targets : edges)
            for (auto i : targets)
                ++pending[i];
        for (std::size_t i = 0; i < edges.size(); ++i)
            if (!pending[i])
                sorted.push_back(static_cast<int>(i));
        for (std::size_t j = 0; j < sorted.size(); ++j)
            for (auto i : edges[sorted[j]])
                if (!--pending[i])
                    sorted.push_back(i);
        return sorted.size() == edges.size();
    };
    const auto bone = [n](int i) { return i >= 0 && static_cast<std::size_t>(i) < n; };
    std::vector<std::vector<int>> edges(n);
    for (std::size_t i = 0; i < n; ++i) {
        const auto &b = model->bones[i];
        world[i].position = b.position;
        if (b.parent != -1) {
            if (!bone(b.parent))
                return false;
            edges[b.parent].push_back(static_cast<int>(i));
        }
        if ((b.appendRotation || b.appendTranslation) && b.appendParent != -1) {
            if (!bone(b.appendParent))
                return false;
            edges[b.appendParent].push_back(static_cast<int>(i));
        }
        if (b.ikTarget != -1 && !b.ikLinks.empty()) {
            if (!bone(b.ikTarget))
                return false;
            for (const auto &link : b.ikLinks)
                if (!bone(link.bone))
                    return false;
            ikOrder.push_back(static_cast<int>(i));
        }
    }
    if (!order(edges, boneOrder))
        return false;
    std::stable_sort(ikOrder.begin(), ikOrder.end(), [this](int a, int b) {
        return model->bones[a].layer < model->bones[b].layer;
    });
    edges.assign(m, {});
    for (std::size_t i = 0; i < m; ++i) {
        const auto &morph = model->morphs[i];
        for (const auto &group : morph.groups) {
            if (group.morph < 0 || static_cast<std::size_t>(group.morph) >= m)
                return false;
            edges[i].push_back(group.morph);
        }
        for (const auto &v : morph.vertices)
            if (v.vertex >= model->vertices.size())
                return false;
        for (const auto &b : morph.bones)
            if (!bone(b.bone))
                return false;
    }
    if (!order(edges, morphOrder))
        return false;
    for (const auto &v : model->vertices)
        for (unsigned i = 0; i < 4; ++i)
            if (!math::IsFinite(v.weights[i]) || v.weights[i] < 0 ||
                (v.weights[i] > 0 && !bone(v.bones[i])))
                return false;
    bind_skirt();
    handClearance = !panel.empty();
    return true;
}

void MotionPlayer::Impl::bind_skirt() {
    const auto find = [this](const char *name) {
        for (std::size_t i = 0; i < model->bones.size(); ++i)
            if (model->bones[i].name == name)
                return static_cast<int>(i);
        return -1;
    };
    pelvis = find(u8"下半身");
    auto leg = [&](const char *name) {
        auto d=std::string(name)+"D";
        const int id=find(d.c_str());
        return id<0 ? find(name) : id;
    };
    hips = {leg(u8"右足"), leg(u8"左足")};
    knees = {leg(u8"右ひざ"), leg(u8"左ひざ")};
    ankles = {leg(u8"右足首"), leg(u8"左足首")};
    std::vector<float> clothWeight(model->vertices.size());
    legRig=pelvis>=0 && hips[0]>=0 && hips[1]>=0 && knees[0]>=0 && knees[1]>=0;
    if (!legRig) {
        cloth.bind(*model,clothWeight,1);
        return;
    }
    skirt.resize(bones->size());
    for (int i : boneOrder) {
        const auto &b = model->bones[i];
        skirt[i] = b.name.find(u8"裙")!=std::string::npos || b.name.find(u8"后摆")!=std::string::npos ||
                   b.name.find(u8"スカート")!=std::string::npos || b.name.find("skirt")!=std::string::npos ||
                   b.name.find("Skirt")!=std::string::npos || (b.parent>=0 && skirt[b.parent]);
    }
    if (std::find(skirt.begin(), skirt.end(), true)==skirt.end() && model->softBodies.empty())
        return;
    elbows = {find(u8"右ひじ"),find(u8"左ひじ")};
    wrists = {find(u8"右手首"),find(u8"左手首")};
    palms = {find(u8"右中指１"),find(u8"左中指１")};

    // Estimate the thigh radius plus a small fabric allowance from the rig scale.
    const auto center = (world[hips[0]].position + world[hips[1]].position) * .5f;
    for (int k = 0; k < 2; ++k)
        radius += .09f * math::Length(world[knees[k]].position - world[hips[k]].position);
    if (!(radius > math::Epsilon) || !math::IsFinite(radius))
        return;
    const float halfSpan=.5f*std::abs(world[hips[1]].position.x-world[hips[0]].position.x)/radius;
    for (std::size_t i = 0; i < model->vertices.size(); ++i) {
        const auto &v = model->vertices[i];
        float w = 0;
        for (unsigned j = 0; j < 4; ++j)
            if (v.weights[j] > 0 && skirt[v.bones[j]])
                w += v.weights[j];
        if (w <= 0)
            continue;
        // PMX front is -Z. Feather the side seams and pin the waistband and back drape.
        const auto p = (v.position - center) / radius;
        clothWeight[i]=math::SmoothStep(.04f,.78f,w)*(1-math::SmoothStep(.2f,1.25f,p.y));
        w = math::Clamp01(w) * math::SmoothStep(-.55f, .45f, -p.z) *
            (1 - math::SmoothStep(.05f, 1.18f, p.y)) * math::SmoothStep(-5.f, -3.8f, p.y);
        if (w > 0) {
            // Bridge the gap between both thighs with a small amount of sag.
            // Fade the tangent out on the side panels beyond the leg silhouette.
            const float x=std::abs(p.x);
            const float side=math::SmoothStep(halfSpan,halfSpan+1.35f,x);
            const float support=math::SmoothStep(0.f,std::max(.1f,halfSpan),x);
            const float gap=radius*(.86f+.24f*support)*(1-.5f*side);
            panel.push_back({i,w*(1-side),math::SmoothStep(-1.f,1.f,p.x),gap});
        }
    }
    // The upper thigh is often wider than the capsule authored for
    // rigid links. Fit a second short capsule to weighted leg vertices.
    for (unsigned k=0; k<2; ++k) {
        const Vec3 a=world[hips[k]].position, d=world[knees[k]].position-a;
        const float l2=math::LengthSquared(d);
        hipRadius[k]=radius;
        if (l2<=radius*radius) continue;
        std::vector<float> widths;
        for (const auto &v : model->vertices) {
            const auto rel=v.position-a;
            const float along=math::Dot(d,rel)/l2;
            if (along<-.15f || along>.22f) continue;
            for (int j=0; j<4; ++j)
                if (v.bones[j]==hips[k] && v.weights[j]>.28f)
                    widths.push_back(math::Length(rel-d*along));
        }
        if (widths.size()>8) {
            auto bound=widths.begin()+widths.size()*95/100;
            std::nth_element(widths.begin(),bound,widths.end());
            hipRadius[k]=std::clamp(*bound,radius,radius*1.44f);
        }
    }
    cloth.bind(*model,clothWeight,radius);
}

void MotionPlayer::Impl::solve_cloth(double seconds,std::vector<render::PbrMeshVertex> &output) {
    if (!clothEnabled || !dynamics || !cloth.active()) return;
    const auto start = std::chrono::steady_clock::now();
    cloth.begin();
    if (legRig) for (int k=0; k<2; ++k) {
        const auto a=world[hips[k]].position, b=world[knees[k]].position;
        // Inset both ends to avoid inflating the waist and kneecap.
        if (hipRadius[k]>radius)
            cloth.capsule(math::Lerp(a,b,-.025f),math::Lerp(a,b,.065f),hipRadius[k]);
        cloth.capsule(math::Lerp(a,b,.065f),math::Lerp(a,b,.95f),radius*1.035f);
        if (ankles[k]>=0) cloth.capsule(b,world[ankles[k]].position,radius*.75f);
        if (wrists[k]>=0 && palms[k]>=0)
            cloth.capsule(world[wrists[k]].position,world[palms[k]].position,radius*.32f);
    }
    auto &s=dynamics->stats;
    cloth.solve(seconds,output,dynamics->rig,s);
    s.clothMilliseconds=std::chrono::duration<double,std::milli>(
        std::chrono::steady_clock::now()-start).count();
}

MotionPlayer::Impl::ThighFrame MotionPlayer::Impl::thigh_frame() const {
    ThighFrame frame;
    if (panel.empty())
        return frame;
    // Work in pelvis space so leaning and turning preserve the cloth's front side.
    frame.rotation = world[pelvis].rotation;
    frame.inverse = math::Conjugate(frame.rotation);
    frame.origin = (world[hips[0]].position + world[hips[1]].position) * .5f;
    for (int k = 0; k < 2; ++k) {
        const auto d = math::Rotate(frame.inverse, world[knees[k]].position - world[hips[k]].position);
        if (d.z < 0)
            frame.bends[k] = std::clamp(std::atan2(-d.z, -d.y), 0.f, 1.85f);
    }
    return frame;
}

void MotionPlayer::Impl::clear_thighs(const ThighFrame &frame,
                                       std::vector<render::PbrMeshVertex> &output,
                                       std::size_t first, std::size_t end) const {
    const auto &[rotation, inverse, origin, bends] = frame;
    if ((bends[0] == 0 && bends[1] == 0) || panel.empty() || end <= panel.front().vertex ||
        first > panel.back().vertex)
        return;
    // bind_skirt appends at most one point per vertex in increasing order.
    // Each task corrects only the positions and normals it just produced.
    auto it = std::lower_bound(panel.begin(), panel.end(), first,
                               [](const PanelPoint &p, std::size_t i) { return p.vertex < i; });
    // In the sagittal plane the thigh is a ray with a rounded contact
    // radius. A point already in front of the tangent needs no rotation.
    // Measure from the hip, not the waistband: swinging the upper panel
    // around a second pivot amplifies the motion already supplied by PMX.
    for (; it != panel.end() && it->vertex < end; ++it) {
        const auto &point = *it;
        auto &v = output[point.vertex];
        const auto p = math::Rotate(inverse,v.position-origin);
        if (p.y>=0) continue;
        const float bend=math::Lerp(bends[0],bends[1],point.left);
        const float r=std::sqrt(p.y*p.y+p.z*p.z);
        const float tangent=std::asin(std::min(.97f,point.clearance/std::max(r,math::Epsilon)));
        const float angle=std::clamp(bend+tangent-std::atan2(-p.z,-p.y),0.f,bend) *
                          point.influence*math::SmoothStep(0.f,.55f*radius,-p.y);
        if (angle<=0) continue;
        const auto swing=math::FromAxisAngle({1,0,0},angle);
        v.position=origin+math::Rotate(rotation,math::Rotate(swing,p));
        v.normal=math::Rotate(rotation,math::Rotate(swing,math::Rotate(inverse,v.normal)));
    }
}

void MotionPlayer::Impl::forward() {
    for (int i : boneOrder) {
        const auto &b = model->bones[i];
        auto t = animated[i];
        if (b.appendParent >= 0 && (b.appendRotation || b.appendTranslation)) {
            const auto &source = b.appendLocal ? animated[b.appendParent] : local[b.appendParent];
            if (b.appendRotation)
                t.rotation = unit(t.rotation * weighted(source.rotation, b.appendWeight));
            if (b.appendTranslation)
                t.position += source.position * b.appendWeight;
        }
        if (b.flags & 0x400) {
            const auto axis = normal(b.fixedAxis);
            if (math::LengthSquared(axis) > 0) {
                const auto q = t.rotation;
                const auto twist = axis * math::Dot(axis, {q.x, q.y, q.z});
                t.rotation = unit({twist.x, twist.y, twist.z, q.w});
            }
        }
        local[i] = t;
        if (b.parent < 0) {
            world[i] = {b.position + t.position, t.rotation};
        } else {
            const auto &parent = world[b.parent];
            const auto offset = b.position - model->bones[b.parent].position + t.position;
            world[i] = {parent.position + math::Rotate(parent.rotation, offset),
                        unit(parent.rotation * t.rotation)};
        }
    }
}

void MotionPlayer::Impl::solve(int goal) {
    const auto &chain = model->bones[goal];
    const auto target = world[goal].position;
    const int effector = chain.ikTarget;
    const int iterations = std::clamp(chain.ikIterations, 0, 64);
    const auto limit = std::abs(chain.ikAngleLimit);
    if (!iterations || !(limit > 0))
        return;

    // Direct solution for an X-hinge knee. Keep the PMX rest bend and hip-to-ankle
    // lateral offset. A generic CCD iteration can get stuck on a straight knee.
    if (chain.ikLinks.size() == 2) {
        const auto &hinge = chain.ikLinks[0];
        const int knee = hinge.bone, hip = chain.ikLinks[1].bone;
        if (hinge.limited && !chain.ikLinks[1].limited &&
            hinge.minAngle.y == 0 && hinge.maxAngle.y == 0 &&
            hinge.minAngle.z == 0 && hinge.maxAngle.z == 0 &&
            model->bones[knee].parent == hip && model->bones[effector].parent == knee) {
            const auto a = model->bones[knee].position - model->bones[hip].position +
                           local[knee].position;
            const auto b = model->bones[effector].position - model->bones[knee].position +
                           local[effector].position;
            const auto desired = target - world[hip].position;
            const float dot = a.y * b.y + a.z * b.z, cross = a.z * b.y - a.y * b.z;
            const float radius = std::hypot(dot, cross);
            if (radius > math::Epsilon * math::Length(a) * math::Length(b)) {
                const float projection = (math::LengthSquared(desired) - math::LengthSquared(a) -
                                          math::LengthSquared(b)) * .5f - a.x * b.x;
                const float bend = std::acos(std::clamp(projection / radius, -1.f, 1.f));
                const float flexion = std::atan2(cross, dot) +
                                      (hinge.maxAngle.x <= 0 ? -bend : bend);
                const float lower = (std::min)(hinge.minAngle.x, hinge.maxAngle.x);
                const float upper = (std::max)(hinge.minAngle.x, hinge.maxAngle.x);
                const auto q = math::FromAxisAngle({1, 0, 0}, std::clamp(flexion, lower, upper));
                animated[knee].rotation = q;
                const auto delta = alignment(a + math::Rotate(q, b),
                    math::Rotate(math::Conjugate(world[hip].rotation), desired), limit * iterations);
                animated[hip].rotation = unit(animated[hip].rotation * delta);
                forward(); // Includes dependent leg-D, shoe and toe bones.
                return;
            }
        }
    }

    const bool direct = chain.ikLinks.size() == 1 && !chain.ikLinks.front().limited;
    for (int pass = 0; pass < (direct ? 1 : iterations); ++pass) {
        const float before = math::LengthSquared(world[effector].position - target);
        if (before < 1e-10f)
            break;
        for (const auto &link : chain.ikLinks) {
            const auto &pivot = world[link.bone];
            const auto inv = math::Conjugate(pivot.rotation);
            const auto delta = alignment(math::Rotate(inv, world[effector].position - pivot.position),
                math::Rotate(inv, target - pivot.position), direct ? limit * iterations : limit);
            auto q = unit(animated[link.bone].rotation * delta);
            if (link.limited) {
                auto angles = math::ToEulerXYZ(q);
                for (int j = 0; j < 3; ++j)
                    angles[j] = std::clamp(angles[j], (std::min)(link.minAngle[j], link.maxAngle[j]),
                                           (std::max)(link.minAngle[j], link.maxAngle[j]));
                q = math::FromEulerXYZ(angles);
            }
            animated[link.bone].rotation = q;
            forward();
        }
        if (math::LengthSquared(world[effector].position - target) >= before)
            break;
    }
}

void MotionPlayer::Impl::clear_hands() {
    if (!handClearance)
        return;
    // A lifted front panel can cover resting fingers on a different rig.
    // Rotate the forearm, preserving segment lengths and the authored finger pose.
    const auto inverse = math::Conjugate(world[pelvis].rotation);
    const auto side = math::Rotate(world[pelvis].rotation,{1,0,0});
    bool changed = false;
    for (unsigned k=0; k<2; ++k) {
        const int elbow = elbows[k];
        if (elbow < 0 || wrists[k] < 0 || palms[k] < 0)
            continue;
        const auto hip = world[hips[k]].position;
        const auto thigh = math::Rotate(inverse,world[knees[k]].position-hip);
        const auto axis = normal(thigh);
        if (axis.z >= -.08f)
            continue;
        const auto out = normal({0,-axis.z,axis.y});
        float turn = 0;
        for (int joint : {wrists[k],palms[k]}) {
            const auto d = math::Rotate(inverse,world[joint].position-hip);
            const auto lever = math::Rotate(inverse,world[joint].position-world[elbow].position);
            const float depth = math::Dot(d,out)/radius;
            const float along = math::Dot(d,axis)/radius;
            const float weight = math::SmoothStep(-.65f,.15f,depth) *
                                 math::SmoothStep(-1.1f,.3f,along) *
                                 (1-math::SmoothStep(1.1f,2.f,std::abs(d.x)/radius));
            const float gain = math::Dot(math::Cross({1,0,0},lever),out);
            if (gain > .3f*radius)
                turn = std::max(turn,weight*std::clamp((1.72f-depth)*radius/gain,0.f,.52f));
        }
        if (turn < .001f)
            continue;
        const auto localAxis = math::Rotate(math::Conjugate(world[elbow].rotation),side);
        auto &q = animated[elbow].rotation;
        q = unit(q * math::FromAxisAngle(localAxis,turn));
        changed = true;
    }
    if (changed) forward();
}

void MotionPlayer::Impl::animate(double frame, bool skirtCollision) {
    for (std::size_t i = 0; i < bones->size(); ++i)
        animated[i] = sample_bone((*bones)[i], frame);
    std::fill(offsets.begin(), offsets.end(), Vec3{});
    for (std::size_t i = 0; i < morphs.size(); ++i)
        weights[i] = sample_weight(morphs[i], frame);
    for (int i : morphOrder) {
        const float weight = weights[i];
        if (!weight || !math::IsFinite(weight))
            continue;
        const auto &morph = model->morphs[i];
        for (const auto &g : morph.groups)
            weights[g.morph] += g.weight * weight;
        for (const auto &v : morph.vertices)
            offsets[v.vertex] += v.offset * weight;
        for (const auto &b : morph.bones) {
            auto &t = animated[b.bone];
            t.position += b.translation * weight;
            t.rotation = unit(t.rotation * weighted(b.rotation, weight));
        }
    }
    forward();
    std::size_t chainIndex = 0;
    for (int i : ikOrder) {
        const auto &track = switches[i];
        const auto next = upper(track, frame);
        bool active = next == track.begin() || (next - 1)->enabled;
        if (inspection) {
            auto &chain = inspection->chains[chainIndex++];
            chain.active = active;
            active = active && chain.enabled;
        }
        if (active)
            solve(i);
    }
    if (skirtCollision)
        clear_hands();
    if (dynamics) {
        static const std::vector<bool> unrestrained;
        dynamics->apply(frame/30., *model, boneOrder, local, world,
                        skirtCollision ? skirt : unrestrained);
    }
    sampledFrame = frame;
    if (inspection)
        publish_pose();
    skin_transforms();
}

void MotionPlayer::Impl::skin_transforms() {
    if (palette.empty())
        return; // An offline pose sampler need not carry geometry.
    for (std::size_t i = 0; i < world.size(); ++i) {
        skin[i] = world[i];
        skin[i].position -= math::Rotate(world[i].rotation, model->bones[i].position);
        // Rigid FK already produces unit rotations. Expand each basis once,
        // keeping the quaternion path for PMX SDEF and QDEF.
        const auto q = skin[i].rotation;
        const Vec3 x = math::Rotate(q, {1, 0, 0});
        const Vec3 y = math::Rotate(q, {0, 1, 0});
        const Vec3 z = math::Rotate(q, {0, 0, 1});
        const auto &p = skin[i].position;
        palette[i].columns = {{{x.x, x.y, x.z, 0}, {y.x, y.y, y.z, 0},
                               {z.x, z.y, z.z, 0}, {p.x, p.y, p.z, 1}}};
    }
}

void MotionPlayer::Impl::deform(std::vector<render::PbrMeshVertex> &output,
                                std::size_t first, std::size_t end) const {
    for (std::size_t i = first; i < end; ++i) {
        const auto &v = model->vertices[i];
        const auto p = offsets.empty() ? v.position : v.position + offsets[i];
        Vec3 point{}, direction{};
        if (v.deform == 3 && v.weights[0] > 0 && v.weights[1] > 0) {
            // SDEF applies the interpolated rotation about C, plus each joint's
            // contribution at its corrected radius. Preserve authored slot order.
            const auto &a = skin[v.bones[0]], &b = skin[v.bones[1]];
            const float x = v.weights[0], y = v.weights[1];
            const auto rotation = math::Slerp(a.rotation, b.rotation, y);
            const auto radius = v.sdefR0 * x + v.sdefR1 * y;
            const auto r0 = v.sdefC + (v.sdefR0 - radius) * .5f;
            const auto r1 = v.sdefC + (v.sdefR1 - radius) * .5f;
            point = math::Rotate(rotation, p - v.sdefC) +
                    (math::Rotate(a.rotation, r0) + a.position) * x +
                    (math::Rotate(b.rotation, r1) + b.position) * y;
            direction = math::Rotate(rotation, v.normal);
        } else if (v.deform == 4) {
            // QDEF. Accumulate twice the dual component, aligning quaternion signs.
            Quat real{0, 0, 0, 0}, dual{0, 0, 0, 0};
            for (unsigned j = 0; j < 4; ++j) {
                if (v.weights[j] <= 0)
                    continue;
                const auto &bone = skin[v.bones[j]];
                const auto t = bone.position;
                const auto q = bone.rotation * (math::Dot(real, bone.rotation) < 0
                                                 ? -v.weights[j] : v.weights[j]);
                real = real + q;
                dual = dual + Quat{t.x, t.y, t.z, 0} * q;
            }
            const auto rotation = unit(real);
            const float length2 = math::LengthSquared(real);
            const auto offset = length2 > 0 ? (dual * math::Conjugate(real)) * (1 / length2)
                                            : Quat{0, 0, 0, 0};
            point = math::Rotate(rotation, p) + Vec3{offset.x, offset.y, offset.z};
            direction = math::Rotate(rotation, v.normal);
        } else {
            // Preserve the authored influence order and the x, y, z, w
            // reduction order of the scalar dot products.
            Columns blend{};
            // Inspect the actual slots, since a nominal BDEF1 can still be
            // sparse or carry extra influences in a programmatically built mesh.
            const bool single = v.weights[0] == 1.f && v.weights[1] == 0.f &&
                                v.weights[2] == 0.f && v.weights[3] == 0.f;
            bool weighted = single;
            if (single) {
                blend = palette[v.bones[0]].columns;
            } else {
                for (unsigned j = 0; j < 4; ++j) {
                    const float w = v.weights[j];
                    if (w <= 0)
                        continue;
                    const auto &columns = palette[v.bones[j]].columns;
                    for (unsigned k = 0; k < 4; ++k)
                        blend[k] += columns[k] * w;
                    weighted = true;
                }
            }
            if (weighted) {
                const auto apply = [&](Vec3 value, float w) {
                    const auto r = blend[0] * value.x + blend[1] * value.y +
                                   blend[2] * value.z + blend[3] * w;
                    return Vec3{r.x, r.y, r.z};
                };
                point = apply(p, 1);
                direction = apply(v.normal, 0);
            } else {
                point = p;
                direction = v.normal;
            }
        }
        output[i] = {point, v.uv, normal(direction, v.normal)};
    }
}

MotionPlayer::MotionPlayer() = default;
MotionPlayer::~MotionPlayer() = default;
MotionPlayer::MotionPlayer(MotionPlayer &&) noexcept = default;
MotionPlayer &MotionPlayer::operator=(MotionPlayer &&) noexcept = default;

bool MotionPlayer::load(const std::filesystem::path &vmd, const PmxModel &model, std::string &error) {
    error.clear();
    std::ifstream file(vmd, std::ios::binary | std::ios::ate);
    const std::streamoff size = file.tellg();
    if (size < 48 || size > (128ll << 20)) {
        error = "VMD unavailable, truncated or larger than 128 MiB";
        return false;
    }
    Input input;
    input.data.resize(static_cast<std::size_t>(size));
    file.seekg(0);
    if (!file.read(input.data.data(), static_cast<std::streamsize>(size))) {
        error = "VMD read failed";
        return false;
    }
    auto next = std::make_unique<Impl>();
    next->model = &model;
    if (!next->prepare()) {
        error = "Invalid PMX bone, skin, morph or IK dependencies";
        return false;
    }
    if (!next->read(input)) {
        error = "VMD data invalid or no matching PMX tracks at byte " + std::to_string(input.cursor);
        return false;
    }
    impl_ = std::move(next);
    return true;
}

std::shared_ptr<const animation::Skeleton> MotionPlayer::Impl::make_rig() {
    using namespace animation;
    auto skeleton = std::make_shared<Skeleton>();
    const auto n = boneOrder.size();
    if (n > InvalidBone)
        return {};
    sorted.resize(n);
    for (std::size_t i = 0; i < n; ++i)
        sorted[boneOrder[i]] = BoneIndex(i);
    for (auto raw : boneOrder) {
        const auto &b = model->bones[raw];
        skeleton->parents.push_back(b.parent < 0 ? InvalidBone : sorted[b.parent]);
        skeleton->names.push_back(b.name);
        const auto offset = b.position - (b.parent < 0 ? Vec3{} : model->bones[b.parent].position);
        skeleton->bindPose.push_back({offset, {}});
        skeleton->inverseBindMatrices.push_back(math::Translation(-b.position));
    }
    return skeleton->valid() ? skeleton : nullptr;
}

std::shared_ptr<const animation::Skeleton> MotionPlayer::bind_model(const PmxModel &model) {
    auto next = std::make_unique<Impl>();
    next->model = &model;
    if (!next->prepare(false) || !(next->poseRig = next->make_rig()))
        return {};
    impl_ = std::move(next);
    return impl_->poseRig;
}

bool MotionPlayer::deform_pose(const animation::Pose &pose, float seconds,
                               std::vector<render::PbrMeshVertex> &output, jobs::JobSystem *workers) {
    if (!impl_ || !impl_->poseRig || !math::IsFinite(seconds) || seconds < 0 ||
        pose.local.size() != impl_->boneOrder.size())
        return false;
    auto &d = *impl_;
    for (std::size_t i = 0; i < pose.local.size(); ++i) {
        const auto &t = pose.local[i];
        const auto q = math::LengthSquared(t.rotation);
        if (!math::IsFinite(math::LengthSquared(t.position)) || !math::IsFinite(q) ||
            q <= math::Epsilon * math::Epsilon ||
            !(math::LengthSquared(t.scale - Vec3{1,1,1}) < 1.e-10f))
            return false; // PMX local channels are rigid.
        d.animated[d.boneOrder[i]] = {t.position - d.poseRig->bindPose[i].position, unit(t.rotation)};
    }
    d.forward();
    if (d.dynamics) {
        static const std::vector<bool> unrestrained;
        d.dynamics->apply(seconds, *d.model, d.boneOrder, d.local, d.world,
                          skirtCollision_ ? d.skirt : unrestrained);
    }
    d.skin_transforms();
    skin_mesh(seconds, output, workers);
    return true;
}

std::shared_ptr<animation::RigTake> MotionPlayer::inspect_rig() {
    using namespace animation;
    if (!impl_ || impl_->poseRig)
        return {};
    auto &d = *impl_;
    if (d.inspection)
        return d.inspection;
    auto take = std::make_shared<RigTake>();
    auto skeleton = d.make_rig();
    if (!skeleton)
        return {};
    const auto n = d.boneOrder.size();
    auto clip = std::make_shared<AnimationClip>(n);
    clip->set_duration(duration());
    clip->set_name("VMD");
    for (auto raw : d.boneOrder) {
        const auto offset = skeleton->bindPose[d.sorted[raw]].position;
        auto &t = clip->track(d.sorted[raw]);
        for (auto &key : (*d.bones)[raw]) {
            float stamp = std::min(duration(), key.frame / 30.f);
            if (!t.positions.empty() && stamp == t.positions.back().time) {
                t.positions.pop_back();
                t.rotations.pop_back();
            }
            t.positions.push_back({stamp, offset + key.translation});
            t.rotations.push_back({stamp, unit(key.rotation)});
        }
    }
    if (!clip->valid_for(*skeleton))
        return {};
    for (int i : d.ikOrder) {
        const auto &b = d.model->bones[i];
        IkChain c;
        c.goal = d.sorted[i];
        c.tip = d.sorted[b.ikTarget];
        c.angle = b.ikAngleLimit;
        c.iterations = unsigned(std::max(0, b.ikIterations));
        for (auto &link : b.ikLinks) {
            c.links.push_back(d.sorted[link.bone]);
            if (link.limited)
                c.limits.push_back({d.sorted[link.bone], link.minAngle, link.maxAngle});
        }
        for (auto &key : d.switches[i]) {
            c.switches.push_back({key.frame / 30.f, key.enabled ? 1.f : 0.f});
            if (key.frame <= d.sampledFrame)
                c.active = key.enabled;
        }
        take->chains.push_back(std::move(c));
    }
    take->skeleton = skeleton;
    take->original = take->clip = clip;
    take->allowScale = false;
    take->nativeCurves = [keys = std::shared_ptr<const Impl::BoneTracks>(d.bones),
                          order = d.boneOrder, skeleton](BoneIndex bone, float seconds) {
        if (bone >= order.size() || !math::IsFinite(seconds))
            return math::Transform{};
        const auto v = sample_bone((*keys)[order[bone]], seconds * 30.);
        return math::Transform{skeleton->bindPose[bone].position + v.position, v.rotation};
    };
    take->pose.resize(n);
    d.inspection = take;
    d.publish_pose();
    return take;
}

std::function<const animation::Pose *(float)> MotionPlayer::capture_sampler() {
    const auto take = inspect_rig();
    if (!take || !take->clip || !take->clip->valid_for(*take->skeleton))
        return {};
    // Freeze only the model data read by animate(). No mesh buffers, GPU
    // objects, vertex morph deltas or simulation objects cross the thread.
    const auto &live = *impl_;
    auto model = std::make_shared<PmxModel>();
    model->bones = live.model->bones;
    model->rigidBodies = live.model->rigidBodies;
    model->joints = live.model->joints;
    model->morphs.resize(live.model->morphs.size());
    for (size_t i = 0; i < model->morphs.size(); ++i) {
        model->morphs[i].groups = live.model->morphs[i].groups;
        model->morphs[i].bones = live.model->morphs[i].bones;
    }
    auto player = std::make_shared<MotionPlayer>();
    player->impl_ = std::make_unique<Impl>();
    auto &d = *player->impl_;
    d.model = model.get();
    if (!d.prepare())
        return {};
    d.bones = live.bones;
    d.switches = live.switches;
    d.morphs = live.morphs;
    d.lastFrame = live.lastFrame;
    d.sorted = live.sorted;
    d.inspection = std::make_shared<animation::RigTake>(*take);
    d.handClearance = live.handClearance;
    d.elbows = live.elbows;
    d.wrists = live.wrists;
    d.palms = live.palms;
    d.hips = live.hips;
    d.knees = live.knees;
    d.radius = live.radius;
    d.pelvis = live.pelvis;
    d.skirt = live.skirt;
    player->skirtCollision_ = skirtCollision_;
    const bool physics = bool(live.dynamics);
    return [model, player, physics](float seconds) -> const animation::Pose * {
        if (!math::IsFinite(seconds) || seconds < 0)
            return nullptr;
        auto &d = *player->impl_;
        auto frame = seconds >= player->duration() ? double(d.lastFrame) : seconds * 30.;
        // A repeat bake must start from a fresh island, even for a one-key take.
        if (physics) {
            if (frame <= d.sampledFrame)
                d.dynamics.reset();
            if (!d.dynamics && !player->set_physics_enabled(true))
                return nullptr;
        }
        d.animate(frame, player->skirtCollision_);
        return &d.inspection->pose;
    };
}

// Evaluate only edited channels in the generic sampler. Untouched VMD curves keep
// their native Bezier, append, IK and physics results instead of being resampled.
void MotionPlayer::Impl::publish_pose() {
    auto &take = *inspection;
    take.time = float(sampledFrame / 30.);
    auto &pose = take.pose;
    const auto &s = *take.skeleton;
    auto& changed=take.channelOverrides;
    if (applied != take.clip) {
        changed.assign(boneOrder.size(), 0);
        if (take.clip != take.original && edits.set_skeleton(s) &&
            edits.set_clip(take.clip.get())) {
            edits.set_playback_mode(animation::PlaybackMode::Once);
            for (size_t i = 0; i < changed.size(); ++i) {
                auto &a = take.original->track(i);
                auto &b = take.clip->track(i);
                auto different = [](const auto &x, const auto &y) {
                    if (x.size() != y.size())
                        return true;
                    for (size_t j = 0; j < x.size(); ++j)
                        if (x[j].time != y[j].time ||
                            math::LengthSquared(x[j].value - y[j].value) > 0)
                            return true;
                    return false;
                };
                changed[i] = (different(a.positions, b.positions) ||
                                      a.positionInterpolation != b.positionInterpolation
                                  ? 1
                                  : 0) |
                             (different(a.rotations, b.rotations) ||
                                      a.rotationInterpolation != b.rotationInterpolation
                                  ? 2
                                  : 0);
            }
        }
        applied = take.clip;
    }
    if (applied != take.original)
        edits.seek(take.time);
    for (size_t i = 0; i < boneOrder.size(); ++i) {
        const auto &w = world[boneOrder[i]];
        auto &t = pose.local[i];
        auto p = s.parents[i];
        if (p == animation::InvalidBone) {
            t.position = w.position;
            t.rotation = w.rotation;
        } else {
            const auto &parent = world[boneOrder[p]];
            auto inv = math::Conjugate(parent.rotation);
            t.position = math::Rotate(inv, w.position - parent.position);
            t.rotation = unit(inv * w.rotation);
        }
        if (changed[i] & 1)
            t.position = edits.pose().local[i].position;
        if (changed[i] & 2)
            t.rotation = edits.pose().local[i].rotation;
    }
    animation::update_model_matrices(s, pose);
    if (applied == take.original)
        return;
    for (size_t i = 0; i < boneOrder.size(); ++i) {
        auto &w = world[boneOrder[i]];
        w.position = math::TransformPoint(pose.model[i], {});
        auto parent = s.parents[i];
        w.rotation = parent == animation::InvalidBone
                         ? pose.local[i].rotation
                         : unit(world[boneOrder[parent]].rotation * pose.local[i].rotation);
    }
}

float MotionPlayer::duration() const {
    return impl_ ? static_cast<float>(impl_->lastFrame / 30.0) : 0.f;
}

bool MotionPlayer::set_physics_enabled(bool enabled) {
    if (!impl_) return false;
    if (!enabled) {
        impl_->dynamics.reset();
        impl_->cloth.reset();
    } else if (!impl_->dynamics && (!impl_->model->rigidBodies.empty() || impl_->cloth.active())) {
        auto rig = std::make_unique<Dynamics>();
        if (!rig->bind(*impl_->model)) return false;
        impl_->dynamics = std::move(rig);
    }
    return true;
}

void MotionPlayer::set_cloth_enabled(bool enabled) noexcept {
    if (!impl_ || impl_->clothEnabled==enabled) return;
    impl_->clothEnabled=enabled;
    impl_->cloth.reset();
    if (impl_->dynamics) {
        impl_->dynamics->stats.clothCcd = {};
        impl_->dynamics->stats.clothLayers = {};
    }
}

void MotionPlayer::set_cloth_contact_refinement_enabled(bool enabled, unsigned passes,
                                                         float tolerance) noexcept {
    if (!impl_)
        return;
    impl_->cloth.set_contact_refinement_enabled(enabled, passes, tolerance);
    if (impl_->dynamics)
        impl_->dynamics->stats.clothLayers = {};
}

void MotionPlayer::set_cloth_continuous_collision_enabled(bool enabled) noexcept {
    if (!impl_ || !impl_->cloth.set_continuous_collision_enabled(enabled))
        return;
    if (impl_->dynamics) {
        impl_->dynamics->stats.clothCcd = {};
        impl_->dynamics->stats.clothLayers = {};
    }
}

void MotionPlayer::set_cloth_self_collision_enabled(bool enabled, bool includeEdges) noexcept {
    if (!impl_ || !impl_->cloth.set_self_collision_enabled(enabled, enabled && includeEdges))
        return;
    if (impl_->dynamics) {
        auto &stats = impl_->dynamics->stats;
        stats.clothCcd = {};
        stats.clothLayers = {};
        stats.clothSelfCandidates = stats.clothSelfContacts = 0;
        stats.clothSelfDepth = 0;
        stats.clothSelfEdgeCandidates = stats.clothSelfEdgeContacts = 0;
        stats.clothSelfEdgeDepth = 0;
    }
}

MotionPhysicsStats MotionPlayer::physics_stats() const noexcept {
    if (!impl_ || !impl_->dynamics) return {};
    auto stats=impl_->dynamics->stats;
    if (impl_->clothEnabled) impl_->cloth.describe(stats);
    else {
        stats.clothMilliseconds=0;
        stats.clothInsideBefore=stats.clothInsideAfter=stats.clothContacts=0;
        stats.clothSelfCandidates = stats.clothSelfContacts = 0;
        stats.clothSelfDepth = 0;
        stats.clothSelfEdgeCandidates = stats.clothSelfEdgeContacts = 0;
        stats.clothSelfEdgeDepth = 0;
        stats.penetrationBefore=stats.penetrationAfter=0;
    }
    return stats;
}

void MotionPlayer::set_skirt_collision(bool enabled) noexcept {
    skirtCollision_ = enabled;
}

void MotionPlayer::sample(float seconds, std::vector<render::PbrMeshVertex> &output) {
    sample(seconds,output,nullptr);
}

void MotionPlayer::sample(float seconds, std::vector<render::PbrMeshVertex> &output,
                          jobs::JobSystem *workers) {
    if (!impl_) {
        output.clear();
        return;
    }
    const double frame = !math::IsFinite(seconds) || seconds <= 0 ? 0 :
                         seconds >= duration() ? impl_->lastFrame : seconds * 30.0;
    impl_->animate(frame,skirtCollision_);
    skin_mesh(frame / 30., output, workers);
}

void MotionPlayer::skin_mesh(double seconds, std::vector<render::PbrMeshVertex> &output,
                             jobs::JobSystem *workers) {
    output.resize(impl_->model->vertices.size());
    // Snapshot the pose-dependent part once. The independent point contacts
    // run on the same ranges as skinning, before the shared cloth solve.
    const auto frame = skirtCollision_ ? impl_->thigh_frame() : Impl::ThighFrame{};
    const auto range = [&](std::size_t first, std::size_t end) {
        impl_->deform(output, first, end);
        impl_->clear_thighs(frame, output, first, end);
    };
    // Short ranges keep the final worker from holding up a frame when a
    // region has more influences, nonlinear deformation or contacts.
    constexpr std::size_t chunk = 512;
    if (workers && output.size() >= 24 * 1024) {
        workers->parallel_for((output.size() + chunk - 1) / chunk, 1, [&](std::size_t block) {
            range(block * chunk, std::min(output.size(), (block + 1) * chunk));
        });
    } else {
        range(0, output.size());
    }
    impl_->solve_cloth(seconds, output);
}

bool MotionPlayer::bone_position(const char *utf8Name, Vec3 &result) const noexcept {
    if (!impl_ || !utf8Name)
        return false;
    for (std::size_t i = 0; i < impl_->world.size(); ++i)
        if (impl_->model->bones[i].name == utf8Name) {
            result = impl_->world[i].position;
            return true;
        }
    return false;
}

bool MotionPlayer::bone_rotation(const char *utf8Name, Quat &result) const noexcept {
    if (!impl_ || !utf8Name)
        return false;
    for (std::size_t i = 0; i < impl_->world.size(); ++i)
        if (impl_->model->bones[i].name == utf8Name) {
            result = impl_->world[i].rotation;
            return true;
        }
    return false;
}

} // namespace shinkou::mmd
