#include "shinkou/animation/Avatar.h"
#include "AnimationInternal.h"
#include "PoseMatrix.h"
#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <unordered_set>
namespace shinkou::animation {
namespace detail {
AvatarHints infer_humanoid(const Skeleton &, const Avatar &);
}
namespace {
using namespace math;
std::string key(std::string_view name) {
    auto slash = name.find_last_of(":|/\\");
    if (slash != name.npos)
        name.remove_prefix(slash + 1);
    std::string s;
    for (unsigned char c : name) {
        if (c >= 'A' && c <= 'Z')
            c += 32;
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c >= 128)
            s += char(c);
    }
    auto unprefixed = s;
    for (auto p :
         {"valvebiped", "mixamorig", "armature", "bip001", "bip01", "jbip", "bip", "def", "ccbase"})
        if (s.rfind(p, 0) == 0)
            s.erase(0, std::char_traits<char>::length(p));
    return s.empty() ? unprefixed : s;
}
struct Rule {
    std::string slot, parent;
    bool essential;
    std::vector<std::string> names;
};
const auto &rules() {
    static const auto list = [] {
        std::vector<Rule> r;
        auto spine = [&](std::string slot, std::string parent, bool req,
                         std::vector<std::string> names) {
            names.push_back("c" + key(slot));
            r.push_back({slot, parent, req, std::move(names)});
        };
        spine("hips", "", true, {"pelvis", "hip", "腰", "下半身"});
        spine("spine", "hips", true, {"spine01", "spine0", "abdomen", "上半身"});
        spine("chest", "spine", false, {"spine1", "spine02", "上半身2", "上半身２"});
        spine("upperChest", "chest", false, {"spine2", "spine03", "上半身3", "上半身３"});
        spine("neck", "upperChest", false, {"neck1", "neck01", "首"});
        spine("head", "neck", true, {"head1", "頭"});
        spine("jaw", "head", false, {"あご"});
        for (int k = 0; k < 2; ++k) {
            std::string s = k ? "right" : "left", p = k ? "r" : "l", jp = k ? "右" : "左";
            auto limb = [&](std::string slot, std::string parent, bool req, std::string japanese,
                            std::vector<std::string> aliases) {
                std::vector<std::string> names{jp + japanese};
                if (slot == "LowerArm")
                    names.push_back(jp + "肘");
                if (slot == "LowerLeg")
                    names.push_back(jp + "膝");
                if (slot == "UpperLeg")
                    names.push_back(jp + "脚");
                if (japanese.size() >= 3)
                    for (int d = 0; d < 4; ++d) {
                        std::string digit[] = {"０", "１", "２", "３"};
                        if (japanese.compare(japanese.size() - 3, 3, digit[d]) == 0)
                            names.push_back(jp + japanese.substr(0, japanese.size() - 3) +
                                            std::to_string(d));
                    }
                aliases.push_back(key(slot));
                for (auto &a : aliases)
                    for (auto n : {s + a, p + a, a + p, a + s})
                        names.push_back(n);
                r.push_back({s + slot, parent, req, std::move(names)});
            };
            limb("Eye", "head", false, "目", {"eyeball"});
            limb("Shoulder", "upperChest", false, "肩", {"clavicle", "collar"});
            limb("UpperArm", s + "Shoulder", true, "腕", {"arm", "uparm", "armupper"});
            limb("LowerArm", s + "UpperArm", true, "ひじ", {"forearm", "elbow", "肘", "armlower"});
            limb("Hand", s + "LowerArm", true, "手首", {"wrist"});
            limb("UpperLeg", "hips", true, "足", {"thigh", "upleg", "legupper"});
            limb("LowerLeg", s + "UpperLeg", true, "ひざ",
                 {"shin", "leg", "knee", "calf", "leglower"});
            limb("Foot", s + "LowerLeg", true, "足首", {"ankle"});
            limb("Toes", s + "Foot", false, "つま先", {"toe", "toebase", "toe0", "ball"});
            const char *fingers[] = {"Thumb", "Index", "Middle", "Ring", "Little"};
            const char *japanese[] = {"親指", "人指", "中指", "薬指", "小指"};
            const char *digit[] = {"０", "１", "２", "３"};
            for (int f = 0; f < 5; ++f) {
                auto parent = s + "Hand";
                for (int j = 0; j < 3; ++j) {
                    std::string joint = f == 0 ? (j == 0   ? "Metacarpal"
                                                  : j == 1 ? "Proximal"
                                                           : "Distal")
                                               : (j == 0   ? "Proximal"
                                                  : j == 1 ? "Intermediate"
                                                           : "Distal");
                    std::string slot = fingers[f] + joint, num = std::to_string(j + 1),
                                finger = key(fingers[f]);
                    std::vector<std::string> aliases = {
                        "hand" + finger + num, finger + num, finger + "0" + num,
                        "finger" + std::to_string(f) + (j ? std::to_string(j) : "")};
                    if (f == 4) {
                        aliases.push_back("handpinky" + num);
                        aliases.push_back("pinky0" + num);
                    }
                    limb(slot, parent, false, std::string(japanese[f]) + digit[f ? j + 1 : j],
                         aliases);
                    parent = s + slot;
                }
            }
        }
        return r;
    }();
    return list;
}
bool below(const Skeleton &s, BoneIndex b, BoneIndex parent) {
    while (b != InvalidBone && b > parent)
        b = s.parents[b];
    return b == parent;
}
Vec3 point(const Pose &p, BoneIndex i) {
    return TransformPoint(p.model[i], {});
}
bool frame(const Avatar &a, const Pose &p, Quat &q, float &size) {
    const auto hips = point(p, a.bone("hips"));
    auto up = point(p, a.bone("head")) - hips;
    auto right = point(p, a.bone("rightUpperLeg")) - point(p, a.bone("leftUpperLeg"));
    auto norm = [](Vec3 n) {
        auto l = Length(n);
        return l > 0 ? n * (1.f / l) : Vec3{};
    };
    up = norm(up);
    right = norm(right);
    auto front = Normalize(Cross(right, up));
    if (LengthSquared(front) < .9f)
        return false;
    right = Cross(up, front);
    Mat4 basis = Mat4::Identity();
    for (int i = 0; i < 3; ++i) {
        basis(i, 0) = right[i];
        basis(i, 1) = up[i];
        basis(i, 2) = front[i];
    }
    Transform t;
    if (!Decompose(basis, t))
        return false;
    q = t.rotation;
    size = 0;
    for (std::string side : {"left", "right"}) {
        auto knee = point(p, a.bone(side + "LowerLeg"));
        size += Length(point(p, a.bone(side + "UpperLeg")) - knee) +
                Length(point(p, a.bone(side + "Foot")) - knee);
    }
    return size > 0 && std::isfinite(size);
}
// Factor each orthogonal frame into a proper rotation and a possible X reflection.
// This preserves motion handedness through a negative-scale FBX conversion root.
std::vector<unsigned char> mirrors(const Skeleton &s) {
    std::vector<unsigned char> m(s.bone_count());
    for (size_t i = 0; i < m.size(); ++i) {
        auto v = s.bindPose.empty() ? Vec3{1, 1, 1} : s.bindPose[i].scale;
        m[i] =
            (s.parents[i] == InvalidBone ? 0 : m[s.parents[i]]) ^ (v.x < 0) ^ (v.y < 0) ^ (v.z < 0);
    }
    return m;
}
Quat reflect(Quat q, bool mirror) {
    return mirror ? Quat{q.x, -q.y, -q.z, q.w} : q;
}
Quat flip(Vec3 scale) {
    if (scale.y < 0)
        return scale.z < 0 ? Quat{1, 0, 0, 0} : Quat{0, 0, 1, 0};
    return scale.z < 0 ? Quat{0, 1, 0, 0} : Quat{};
}
void rotations(const Skeleton &s, const Pose &p, std::vector<Quat> &out,
               const std::vector<unsigned char> &m) {
    for (size_t i = 0; i < out.size(); ++i) {
        auto parent = s.parents[i];
        out[i] = Normalize((parent == InvalidBone ? Quat{} : out[parent]) *
                           reflect(p.local[i].rotation, parent != InvalidBone && m[parent]) *
                           flip(p.local[i].scale));
    }
}
} // namespace
BoneIndex Avatar::bone(std::string_view slot) const noexcept {
    for (auto &j : joints)
        if (j.slot == slot)
            return j.bone;
    return InvalidBone;
}
const AvatarJoint *Avatar::joint(BoneIndex b) const noexcept {
    if (b != InvalidBone)
        for (auto &j : joints)
            if (j.bone == b)
                return &j;
    return nullptr;
}
Avatar Avatar::detect(const Skeleton &s, const AvatarHints &metadata, const AvatarHints &manual,
                      AvatarKind kind) {
    Avatar a;
    if (!s.valid())
        return a;
    std::unordered_map<std::string, std::vector<BoneIndex>> byName;
    for (size_t i = 0; i < s.names.size(); ++i) {
        auto n = key(s.names[i]);
        if (!n.empty())
            byName[n].push_back(BoneIndex(i));
    }
    std::unordered_map<std::string, BoneIndex> declared;
    for (auto &[name, id] : metadata)
        if (!declared.emplace(name, id).second)
            declared[name] = InvalidBone;
    std::unordered_set<std::string> edits;
    for (auto &[name, id] : manual) {
        edits.insert(name);
        declared[name] = id;
    }
    std::unordered_set<BoneIndex> used;
    for (auto &r : rules()) {
        AvatarJoint j{r.slot, InvalidBone, BoneEvidence::Missing, r.essential};
        if (auto it = declared.find(r.slot); it != declared.end()) {
            const auto id = it->second;
            if (id < s.bone_count() && used.insert(id).second) {
                j.bone = id;
                j.evidence = edits.count(r.slot) ? BoneEvidence::Manual : BoneEvidence::Declared;
            } else
                j.evidence = BoneEvidence::Invalid;
        }
        a.joints.push_back(j);
    }
    for (size_t k = 0; k < a.joints.size(); ++k) {
        auto &j = a.joints[k];
        auto &r = rules()[k];
        auto parent = r.parent;
        while (!parent.empty() && a.bone(parent) == InvalidBone) {
            auto it = std::find_if(rules().begin(), rules().end(),
                                   [&](auto &x) { return x.slot == parent; });
            if (it == rules().end())
                break;
            parent = it->parent;
        }
        auto ancestor = a.bone(parent);
        // Split torso rigs attach the upper and lower body to a common waist.
        // The common parent must be an actual joint.
        auto allowed = [&](BoneIndex id) {
            if (ancestor == InvalidBone || below(s, id, ancestor))
                return true;
            return r.slot == "spine" && s.parents[ancestor] != InvalidBone &&
                   s.parents[id] == s.parents[ancestor];
        };
        if (j.evidence == BoneEvidence::Missing) {
            auto match = [&](const std::string &name) {
                auto it = byName.find(name);
                if (it == byName.end())
                    return false;
                for (auto id : it->second) {
                    if (used.count(id) || !allowed(id))
                        continue;
                    if (j.bone != InvalidBone) {
                        // Bip001LCalf and Bip001_L_Calf can form a single chain.
                        // The child is a helper. Unrelated duplicates remain ambiguous.
                        if (below(s, id, j.bone))
                            continue;
                        j.bone = InvalidBone;
                        j.evidence = BoneEvidence::Ambiguous;
                        return true;
                    }
                    j.bone = id;
                    j.evidence =
                        it->second.size() == 1 ? BoneEvidence::Alias : BoneEvidence::Hierarchy;
                }
                return j.bone != InvalidBone;
            };
            if (!match(key(j.slot)))
                for (auto &name : r.names)
                    if (match(name))
                        break;
            if (j.bone != InvalidBone)
                used.insert(j.bone);
        } else if (j.bone != InvalidBone && !allowed(j.bone)) {
            j.bone = InvalidBone;
            j.evidence = BoneEvidence::Invalid;
        }
        if (j.bone != InvalidBone)
            ++a.mapped;
        else if (j.required)
            ++a.missingRequired;
    }
    // A single unnamed joint between two known, adjacent landmarks is
    // identifiable. Never guess between several twist bones or across branches.
    for (auto &j : a.joints) {
        if (j.evidence != BoneEvidence::Missing)
            continue;
        const auto &slot = j.slot;
        const auto side = slot.rfind("left", 0) == 0 ? std::string("left") : std::string("right");
        std::string parent, child;
        if (slot == side + "LowerArm") {
            parent = side + "UpperArm";
            child = side + "Hand";
        } else if (slot == side + "LowerLeg") {
            parent = side + "UpperLeg";
            child = side + "Foot";
        } else if (slot == "spine") {
            parent = "hips";
            child = "chest";
        } else
            continue;
        auto root = a.bone(parent), tip = a.bone(child);
        if (root == InvalidBone || tip == InvalidBone)
            continue;
        auto mid = s.parents[tip];
        if (mid == InvalidBone || s.parents[mid] != root || !used.insert(mid).second)
            continue;
        j.bone = mid;
        j.evidence = BoneEvidence::Hierarchy;
        ++a.mapped;
        --a.missingRequired;
    }
    // Only use the complete body pattern on rigs where naming has largely failed.
    // Preserve partial named rigs, ambiguous aliases and deliberately invalid declarations.
    if (kind != AvatarKind::Generic && a.missingRequired >= 8) {
        auto candidates = detail::infer_humanoid(s, a);
        for (auto &[name, id] : candidates)
            for (auto &j : a.joints)
                if (j.slot == name && j.evidence == BoneEvidence::Missing &&
                    used.insert(id).second) {
                    j.bone = id;
                    j.evidence = BoneEvidence::Geometry;
                    ++a.mapped;
                    if (j.required)
                        --a.missingRequired;
                }
    }
    if (kind == AvatarKind::Humanoid ||
        (kind == AvatarKind::Automatic && (!metadata.empty() || a.missingRequired <= 8))) {
        a.kind = AvatarKind::Humanoid;
        return a;
    }
    a = {};
    for (size_t i = 0; i < s.names.size(); ++i) {
        auto name = key(s.names[i]);
        if (name.empty())
            continue;
        const bool single = byName[name].size() == 1;
        if (!single)
            continue;
        a.joints.push_back({name, BoneIndex(i), BoneEvidence::Alias, false});
        ++a.mapped;
    }
    for (auto &[slot, id] : manual)
        if (id < s.bone_count()) {
            for (auto &j : a.joints)
                if (j.bone != InvalidBone && (j.slot == slot || j.bone == id)) {
                    j.bone = InvalidBone;
                    --a.mapped;
                }
            a.joints.insert(a.joints.begin(), {slot, id, BoneEvidence::Manual, false});
            ++a.mapped;
        }
    return a;
}
void AvatarScratch::resize(const Skeleton &a, const Skeleton &b) {
    sourceRotations.resize(a.bone_count());
    targetRotations.resize(b.bone_count());
}
bool AvatarTransfer::bind(const Skeleton &src, const Avatar &from, const Skeleton &dst,
                          const Avatar &to, bool correct) {
    if (!src.valid() || !dst.valid() || !from.ready() || !to.ready() || from.kind != to.kind)
        return false;
    AvatarTransfer next;
    next.source_ = &src;
    next.target_ = &dst;
    std::unordered_map<std::string, BoneIndex> names;
    std::unordered_set<BoneIndex> assigned;
    for (auto &j : from.joints)
        if (j.bone != InvalidBone) {
            if (j.bone >= src.bone_count() || !names.emplace(j.slot, j.bone).second ||
                !assigned.insert(j.bone).second)
                return false;
        }
    std::vector<BoneIndex> map(dst.bone_count(), InvalidBone);
    std::unordered_set<std::string> targets;
    for (auto &j : to.joints)
        if (j.bone != InvalidBone) {
            if (!targets.insert(j.slot).second)
                return false;
            if (j.bone >= map.size() || map[j.bone] != InvalidBone)
                return false;
            auto it = names.find(j.slot);
            if (it != names.end()) {
                map[j.bone] = it->second;
                ++next.count_;
            }
        }
    if (!next.count_)
        return false;
    next.limits_ = to.limits;
    std::sort(next.limits_.begin(), next.limits_.end(),
              [](auto &x, auto &y) { return x.bone < y.bone; });
    BoneIndex last = InvalidBone;
    for (auto &l : next.limits_) {
        if (l.bone >= dst.bone_count() || last == l.bone)
            return false;
        last = l.bone;
        for (int i = 0; i < 3; ++i)
            if (!(l.minimum[i] >= -Pi && l.maximum[i] <= Pi && l.minimum[i] <= l.maximum[i]))
                return false;
    }
    if (from.kind == AvatarKind::Generic) {
        if (!next.generic_.bind(src, dst, {map.data(), map.size()}))
            return false;
        *this = std::move(next);
        return true;
    }
    for (auto &r : rules())
        if (r.essential &&
            (from.bone(r.slot) >= src.bone_count() || to.bone(r.slot) >= dst.bone_count()))
            return false;
    Pose x, y;
    x.reset_to_bind_pose(src);
    y.reset_to_bind_pose(dst);
    auto calibrate = [](const Skeleton &s, Pose &pose, const Avatar &a) {
        if (a.reference.empty())
            return true;
        if (a.reference.size() != s.bone_count())
            return false;
        for (size_t i = 0; i < a.reference.size(); ++i) {
            auto q = a.reference[i];
            if (!(std::abs(LengthSquared(q) - 1) < 1.e-3f))
                return false;
            pose.local[i].rotation = Normalize(q);
        }
        return update_model_matrices(s, pose);
    };
    if (!calibrate(src, x, from) || !calibrate(dst, y, to))
        return false;
    next.reference_ = to.reference;
    AvatarScratch temp;
    temp.resize(src, dst);
    next.sourceMirror_ = mirrors(src);
    next.targetMirror_ = mirrors(dst);
    rotations(src, x, temp.sourceRotations, next.sourceMirror_);
    rotations(dst, y, temp.targetRotations, next.targetMirror_);
    Quat a, b;
    float h1, h2;
    if (!frame(from, x, a, h1) || !frame(to, y, b, h2) || !IsFinite(h2 / h1))
        return false;
    next.basis_ = Normalize(b * Conjugate(a));
    next.ratio_ = h2 / h1;
    next.hips_ = to.bone("hips");
    next.sourceOrigin_ = point(x, from.bone("hips"));
    next.targetOrigin_ = point(y, next.hips_);
    std::vector<Quat> adjust(map.size());
    // Align actual segment directions in model space. Helpers between semantic
    // joints need not match; their rotations are folded into the sampled world frame.
    if (correct)
        for (std::string side : {"left", "right"}) {
            for (auto path : {std::array<const char *, 3>{"UpperArm", "LowerArm", "Hand"},
                              std::array<const char *, 3>{"UpperLeg", "LowerLeg", "Foot"}}) {
                for (int k = 0; k < 2; ++k) {
                    const auto i = to.bone(side + path[k]), j = to.bone(side + path[k + 1]);
                    auto u = point(y, j) - point(y, i),
                         v = Rotate(next.basis_, point(x, map[j]) - point(x, map[i]));
                    if (Length(u) < h2 * 1e-6f || Length(v) < h1 * 1e-6f)
                        return false;
                    u = u * (1.f / Length(u));
                    v = v * (1.f / Length(v));
                    auto axis = Cross(u, v);
                    const auto dot = std::clamp(Dot(u, v), -1.f, 1.f);
                    if (dot < -.99999f)
                        adjust[i] =
                            FromAxisAngle(Normalize(Cross(u, std::abs(u.x) < .8f ? Vec3{1, 0, 0}
                                                                                 : Vec3{0, 1, 0})),
                                          Pi);
                    else
                        adjust[i] = Normalize(Quat{axis.x, axis.y, axis.z, 1 + dot});
                    if (k == 1 && path[2] == std::string_view("Hand")) {
                        adjust[j] = adjust[i];
                        for (auto &child : to.joints)
                            if (child.bone != InvalidBone && below(dst, child.bone, j))
                                adjust[child.bone] = adjust[i];
                    }
                }
            }
        }
    next.links_.resize(map.size());
    for (size_t i = 0; i < map.size(); ++i)
        if (map[i] != InvalidBone)
            next.links_[i] = {map[i], Conjugate(temp.sourceRotations[map[i]]) *
                                          Conjugate(next.basis_) * adjust[i] *
                                          temp.targetRotations[i]};
    // Project axial rotation onto collinear intermediate helpers. Reconstruct the
    // following mapped joint in model space so its orientation remains unchanged.
    for (std::string side : {"left", "right"})
        for (auto segment : {std::pair{"UpperArm", "LowerArm"}, std::pair{"LowerArm", "Hand"},
                             std::pair{"UpperLeg", "LowerLeg"}, std::pair{"LowerLeg", "Foot"}}) {
            auto root = to.bone(side + segment.first), end = to.bone(side + segment.second);
            if (!below(dst, end, root))
                continue;
            auto axis = point(y, end) - point(y, root);
            float span = Length(axis);
            if (!(span > h2 * 1.e-6f))
                continue;
            axis = axis * (1.f / span);
            unsigned remaining = 1;
            for (auto i = dst.parents[end]; i != root; i = dst.parents[i]) {
                auto d = point(y, i) - point(y, root);
                auto along = Dot(d, axis);
                if (map[i] != InvalidBone || next.targetMirror_[i] || along < 0 || along > span ||
                    Length(d - axis * along) > span * .001f)
                    break;
                if (next.twists_.empty())
                    next.twists_.resize(map.size());
                auto &twist = next.twists_[i];
                twist.end = end;
                twist.endToHelper = Conjugate(temp.targetRotations[end]) * temp.targetRotations[i];
                twist.axis = Rotate(Conjugate(temp.targetRotations[i]), axis);
                twist.share = 1.f / float(++remaining);
            }
        }
    *this = std::move(next);
    return true;
}
bool AvatarTransfer::apply(const Pose &in, Pose &out, AvatarScratch &work) const noexcept {
    if (!source_ || &in == &out || !in.compatible(*source_) || !out.compatible(*target_))
        return false;
    if (hips_ == InvalidBone) {
        if (!generic_.apply(in, *target_, out))
            return false;
        for (auto &l : limits_) {
            auto rest = target_->bindPose.empty() ? Quat{} : target_->bindPose[l.bone].rotation;
            auto &q = out.local[l.bone].rotation;
            q = detail::clamp_rotation(rest, q, l);
        }
        if (!limits_.empty())
            detail::build_models(*target_, out);
        return true;
    }
    if (work.sourceRotations.size() != in.local.size() ||
        work.targetRotations.size() != out.local.size())
        return false;
    for (auto &t : in.local)
        if (!IsFinite(LengthSquared(t.rotation)) || LengthSquared(t.rotation) < Epsilon * Epsilon ||
            !IsFinite(LengthSquared(t.position)) || !IsFinite(LengthSquared(t.scale)))
            return false;
    rotations(*source_, in, work.sourceRotations, sourceMirror_);
    size_t limit = 0;
    for (size_t i = 0; i < links_.size(); ++i) {
        auto p = target_->parents[i];
        const auto parent = p == InvalidBone ? Quat{} : work.targetRotations[p];
        auto &t = out.local[i];
        t = target_->bindPose.empty() ? Transform{} : target_->bindPose[i];
        const auto rest = t.rotation;
        if (!reference_.empty())
            t.rotation = reference_[i];
        const auto &link = links_[i];
        if (link.source != InvalidBone) {
            t.rotation = Normalize(Conjugate(parent) * basis_ * work.sourceRotations[link.source] *
                                   link.post);
            t.rotation = reflect(t.rotation * Conjugate(flip(t.scale)),
                                 p != InvalidBone && targetMirror_[p]);
            if (i == hips_) {
                auto delta = point(in, link.source) - sourceOrigin_;
                t.position = targetOrigin_ + Rotate(basis_, delta) * ratio_;
                if (p != InvalidBone) {
                    Mat4 inv;
                    if (!InverseAffine(out.model[p], inv))
                        return false;
                    t.position = TransformPoint(inv, t.position);
                }
                if (!IsFinite(LengthSquared(t.position)))
                    return false;
            }
        }
        if (!twists_.empty() && twists_[i].end != InvalidBone) {
            auto &twist = twists_[i];
            auto &end = links_[twist.end];
            auto desired = basis_ * work.sourceRotations[end.source] * end.post * twist.endToHelper;
            auto current =
                parent * reflect(t.rotation, p != InvalidBone && targetMirror_[p]) * flip(t.scale);
            auto delta = Conjugate(current) * desired;
            auto v = twist.axis * Dot(twist.axis, Vec3{delta.x, delta.y, delta.z});
            Quat axial{v.x, v.y, v.z, delta.w};
            if (LengthSquared(axial) > Epsilon * Epsilon) {
                auto q = Conjugate(parent) * current * Slerp({}, Normalize(axial), twist.share);
                t.rotation =
                    reflect(q * Conjugate(flip(t.scale)), p != InvalidBone && targetMirror_[p]);
            }
        }
        if (limit < limits_.size() && limits_[limit].bone == i)
            t.rotation = detail::clamp_rotation(rest, t.rotation, limits_[limit++]);
        work.targetRotations[i] = Normalize(
            parent * reflect(t.rotation, p != InvalidBone && targetMirror_[p]) * flip(t.scale));
        out.model[i] = detail::pose_matrix(t, p == InvalidBone ? nullptr : &out.model[p]);
    }
    return true;
}
bool AvatarTransfer::bake(const AnimationClip &clip, AnimationClip &output, unsigned rate) const {
    return bake(clip, output, rate, {});
}
bool AvatarTransfer::bake(const AnimationClip &clip, AnimationClip &output, unsigned rate,
                          const PoseFilter &filter, const PoseSampler &sampler) const {
    if (!source_ || !rate || rate > 240 || !clip.valid_for(*source_) || clip.duration() > 3600)
        return false;
    size_t n = detail::sample_intervals(clip.duration(), rate);
    std::size_t channels = count_;
    if (links_.empty() || !reference_.empty() || !limits_.empty())
        channels = target_->bone_count();
    else
        for (const auto &twist : twists_)
            channels += twist.end != InvalidBone;
    if (channels > 3000000 / (n + 1))
        return false;
    Animator player;
    if (!sampler && (!player.set_skeleton(*source_) || !player.set_clip(&clip)))
        return false;
    player.set_playback_mode(PlaybackMode::Once);
    AvatarScratch w;
    w.resize(*source_, *target_);
    Pose result;
    result.resize(target_->bone_count());
    AnimationClip baked(target_->bone_count());
    baked.set_duration(clip.duration());
    baked.set_name(std::string(clip.name()));
    baked.events = clip.events;
    baked.curves = clip.curves;
    for (size_t k = 0; k <= n; ++k) {
        const float time = k == n ? clip.duration() : float(double(k) / rate);
        const Pose *raw = nullptr;
        if (sampler)
            raw = sampler(time);
        else {
            player.seek(time);
            raw = &player.pose();
        }
        if (!raw || !apply(*raw, result, w) ||
            (filter &&
             (!filter(*raw, result, time) || result.local.size() != target_->bone_count() ||
              result.model.size() != result.local.size())))
            return false;
        for (size_t i = 0; i < result.local.size(); ++i) {
            if (!links_.empty() && links_[i].source == InvalidBone && reference_.empty() &&
                limits_.empty() && (twists_.empty() || twists_[i].end == InvalidBone))
                continue;
            auto &track = baked.track(i);
            auto q = result.local[i].rotation;
            if (!track.rotations.empty() && Dot(track.rotations.back().value, q) < 0)
                q = q * (-1.f);
            track.rotations.push_back({time, q});
            if (i == hips_ || hips_ == InvalidBone)
                track.positions.push_back({time, result.local[i].position});
        }
    }
    baked.compact_constant_keys();
    if (!baked.valid_for(*target_))
        return false;
    output = std::move(baked);
    return true;
}
} // namespace shinkou::animation
