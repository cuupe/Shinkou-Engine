#include "AnimationBinary.h"

namespace shinkou::animation {
namespace detail::animation_stream {
bool encode_rig(Writer &w, const Skeleton &s) {
    w.word(static_cast<std::uint32_t>(s.bone_count()));
    w.word((s.names.empty() ? 0 : 1) | (s.bindPose.empty() ? 0 : 2));
    for (auto p : s.parents)
        w.word(p);
    for (auto &name : s.names)
        w.string(name);
    for (auto &t : s.bindPose) {
        w.put(t.position);
        w.put(t.rotation);
        w.put(t.scale);
    }
    for (auto &m : s.inverseBindMatrices)
        for (auto x : m.m)
            w.scalar(x);
    return w.valid;
}
bool decode_rig(Reader &r, Skeleton &s) {
    auto n = r.word(), flags = r.word();
    if (!n || n > InvalidBone || flags > 3 || !r.fits(n, 68))
        return false;
    s.parents.resize(n);
    for (auto &p : s.parents) {
        auto index = r.word();
        if (index > InvalidBone)
            return false;
        p = BoneIndex(index);
    }
    if (flags & 1) {
        s.names.resize(n);
        for (auto &name : s.names)
            name = r.string();
    }
    if (flags & 2) {
        s.bindPose.resize(n);
        for (auto &t : s.bindPose) {
            r.get(t.position);
            r.get(t.rotation);
            r.get(t.scale);
        }
    }
    s.inverseBindMatrices.resize(n);
    for (auto &m : s.inverseBindMatrices)
        for (auto &x : m.m)
            x = r.scalar();
    return r.valid && s.valid();
}
bool encode_profile(Writer &w, const AvatarProfile &p) {
    w.word(static_cast<std::uint32_t>(p.kind));
    for (auto list : {&p.declarations, &p.overrides}) {
        w.word(static_cast<std::uint32_t>(list->size()));
        for (auto &[name, id] : *list) {
            w.string(name);
            w.word(id);
        }
    }
    w.word(static_cast<std::uint32_t>(p.limits.size()));
    for (auto &l : p.limits) {
        w.word(l.bone);
        w.put(l.minimum);
        w.put(l.maximum);
    }
    w.word(static_cast<std::uint32_t>(p.reference.size()));
    for (auto q : p.reference)
        w.put(q);
    return w.valid;
}
bool decode_profile(Reader &r, const Skeleton &s, AvatarProfile &p) {
    auto kind = r.word();
    if (kind > static_cast<unsigned>(AvatarKind::Generic))
        return false;
    p.kind = AvatarKind(kind);
    for (auto list : {&p.declarations, &p.overrides}) {
        auto count = r.word();
        if (count > InvalidBone || !r.fits(count, 8))
            return false;
        list->resize(count);
        for (auto &[name, id] : *list) {
            name = r.string();
            auto i = r.word();
            if (i >= s.bone_count())
                return false;
            id = BoneIndex(i);
        }
    }
    auto count = r.word();
    if (count > s.bone_count() || !r.fits(count, 28))
        return false;
    p.limits.resize(count);
    for (auto &l : p.limits) {
        auto i = r.word();
        if (i >= s.bone_count())
            return false;
        l.bone = BoneIndex(i);
        r.get(l.minimum);
        r.get(l.maximum);
    }
    auto rotations = r.word();
    if ((rotations && rotations != s.bone_count()) || !r.fits(rotations, 16))
        return false;
    p.reference.resize(rotations);
    for (auto &q : p.reference)
        r.get(q);
    return r.valid && p.valid_for(s);
}
} // namespace detail::animation_stream
namespace {
using namespace detail::animation_stream;
constexpr std::uint32_t skeletonTag = 0x4c4b5353, avatarTag = 0x50564153;
bool emit(std::ostream &out, std::uint32_t tag, const Writer &body) try {
    Writer prefix;
    prefix.word(tag);
    prefix.word(1);
    prefix.word(static_cast<std::uint32_t>(body.data.size()));
    prefix.word(checksum(body.data));
    return prefix.write(out) && body.write(out);
} catch (const std::ios_base::failure &) {
    return false;
}
bool receive(std::istream &in, std::uint32_t tag, Reader &body) try {
    Reader prefix;
    if (!prefix.read(in, 16) || prefix.word() != tag || prefix.word() != 1)
        return false;
    return body.read(in, prefix.word()) && checksum(body.data) == prefix.word() &&
           in.rdbuf()->sgetc() == std::char_traits<char>::eof();
} catch (const std::ios_base::failure &) {
    return false;
}
} // namespace
bool write_skeleton(std::ostream &out, const Skeleton &s) {
    Writer body;
    return s.bone_count() && s.valid() && encode_rig(body, s) && emit(out, skeletonTag, body);
}
bool read_skeleton(std::istream &in, Skeleton &out) {
    Reader body;
    Skeleton s;
    if (!receive(in, skeletonTag, body) || !decode_rig(body, s) || !body.done())
        return false;
    out = std::move(s);
    return true;
}
bool write_avatar(std::ostream &out, const Skeleton &s, const AvatarProfile &p) {
    Writer body;
    std::uint32_t id;
    if (!p.valid_for(s) || !rig_signature(s, id))
        return false;
    body.word(id);
    return encode_profile(body, p) && emit(out, avatarTag, body);
}
bool read_avatar(std::istream &in, const Skeleton &s, AvatarProfile &out) {
    Reader body;
    AvatarProfile p;
    std::uint32_t id;
    if (!s.valid() || !rig_signature(s, id) || !receive(in, avatarTag, body) || id != body.word() ||
        !decode_profile(body, s, p) || !body.done())
        return false;
    out = std::move(p);
    return true;
}
} // namespace shinkou::animation
