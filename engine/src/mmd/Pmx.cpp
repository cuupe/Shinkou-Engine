#include "shinkou/mmd/Pmx.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <utility>

namespace shinkou::mmd {
namespace {

constexpr std::size_t MaxFileBytes = 256u << 20;
constexpr std::size_t MaxDecodedBytes = 384u << 20;
constexpr std::size_t MaxVertices = 2'000'000;
constexpr std::size_t MaxIndices = 12'000'000;
constexpr std::size_t MaxBones = 65'535;
constexpr std::size_t MaxEntries = 65'536;

// Counts are limited both by the bytes still present and by the size of the
// expanded arrays. The reader never follows a reference to an external file.
class Reader {
    const std::vector<std::uint8_t> &bytes_;
    std::size_t pos_{}, budget_{MaxDecodedBytes};
    const char *section_{"header"};
    bool utf8_{};
    unsigned extraUV_{}, vertexWidth_{}, textureWidth_{}, materialWidth_{};
    unsigned boneWidth_{}, morphWidth_{}, rigidWidth_{};
    PmxModel model_;

    [[noreturn]] void fail(const char *reason) const {
        throw std::runtime_error(std::string("PMX ") + section_ + " at byte " +
                                 std::to_string(pos_) + ": " + reason);
    }

    const std::uint8_t *take(std::size_t n) {
        if (n > bytes_.size() - pos_)
            fail("truncated data");
        const auto *result = bytes_.data() + pos_;
        pos_ += n;
        return result;
    }

    std::uint8_t byte() { return *take(1); }
    std::uint16_t u16() {
        const auto *p = take(2);
        return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
    }
    std::uint32_t u32() {
        const auto *p = take(4);
        return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) |
               (std::uint32_t(p[2]) << 16) | (std::uint32_t(p[3]) << 24);
    }
    int i32() {
        const auto u = u32();
        return u < 0x80000000u ? static_cast<int>(u) : -1 - static_cast<int>(~u);
    }
    float scalar() {
        const auto bits = u32();
        static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
        float value;
        std::memcpy(&value, &bits, sizeof(value));
        if (!std::isfinite(value))
            fail("non-finite floating point value");
        return value;
    }
    math::Vec3 vec3() { return {scalar(), scalar(), scalar()}; }
    math::Vec4 vec4() { return {scalar(), scalar(), scalar(), scalar()}; }
    bool flag() {
        const unsigned value = byte();
        if (value > 1)
            fail("invalid binary flag");
        return value != 0;
    }

    std::size_t count(std::size_t limit, std::size_t minimumBytes = 1) {
        const auto n = u32();
        if (n > limit || n > (bytes_.size() - pos_) / minimumBytes)
            fail("negative, excessive or truncated element count");
        return n;
    }
    void charge(std::size_t bytes) {
        if (bytes > budget_)
            fail("decoded model exceeds memory budget");
        budget_ -= bytes;
    }
    template <class T>
    void array(std::vector<T> &out, std::size_t limit, std::size_t minimumBytes) {
        const auto n = count(limit, minimumBytes);
        charge(n * sizeof(T));
        out.resize(n);
    }
    unsigned width() {
        const auto n = byte();
        if (n != 1 && n != 2 && n != 4)
            fail("invalid index width");
        return n;
    }
    // Vertex indices alone are unsigned for the narrow encodings.
    std::uint32_t vertex() {
        const auto index = vertexWidth_ == 1 ? byte() : vertexWidth_ == 2 ? u16() : u32();
        if (index >= model_.vertices.size())
            fail("vertex index out of range");
        return index;
    }
    int index(unsigned size) {
        if (size == 4)
            return i32();
        const int u = size == 1 ? byte() : u16();
        const int range = 1 << (8 * size);
        return u < range / 2 ? u : u - range;
    }
    int reference(unsigned size, std::size_t length, bool optional = false) {
        const int value = index(size);
        if (!(value == -1 && optional) && (value < 0 || static_cast<std::size_t>(value) >= length))
            fail("reference out of range");
        return value;
    }

    std::string string() {
        const auto length = count(4u << 20);
        const auto *p = take(length);
        const auto *end = p + length;
        if (utf8_) {
            while (p != end) {
                const auto lead = *p++;
                if (lead < 0x80)
                    continue;
                const unsigned n = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
                if (lead < 0xc2 || lead > 0xf4 || static_cast<std::size_t>(end - p) < n ||
                    (lead == 0xe0 && *p < 0xa0) || (lead == 0xed && *p >= 0xa0) ||
                    (lead == 0xf0 && *p < 0x90) || (lead == 0xf4 && *p >= 0x90))
                    fail("invalid UTF-8");
                for (unsigned i = 0; i < n; ++i)
                    if ((*p++ & 0xc0) != 0x80)
                        fail("invalid UTF-8 continuation");
            }
            charge(length);
            return {reinterpret_cast<const char *>(end - length), length};
        }
        if (length % 2)
            fail("odd UTF-16LE length");
        const auto unit = [&p]() {
            const auto u = std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8);
            p += 2;
            return u;
        };
        charge(length / 2 * 3);
        std::string result;
        result.reserve(length / 2 * 3);
        while (p != end) {
            auto c = unit();
            if (c >= 0xd800 && c <= 0xdbff) {
                if (p == end)
                    fail("missing UTF-16LE low surrogate");
                const auto low = unit();
                if (low < 0xdc00 || low > 0xdfff)
                    fail("invalid UTF-16LE low surrogate");
                c = 0x10000 + ((c - 0xd800) << 10) + low - 0xdc00;
            } else if (c >= 0xdc00 && c <= 0xdfff) {
                fail("unpaired UTF-16LE low surrogate");
            }
            if (c < 0x80) {
                result.push_back(static_cast<char>(c));
                continue;
            }
            if (c < 0x800) {
                result.push_back(static_cast<char>(0xc0 | (c >> 6)));
            } else {
                if (c < 0x10000) {
                    result.push_back(static_cast<char>(0xe0 | (c >> 12)));
                } else {
                    result.push_back(static_cast<char>(0xf0 | (c >> 18)));
                    result.push_back(static_cast<char>(0x80 | ((c >> 12) & 63)));
                }
                result.push_back(static_cast<char>(0x80 | ((c >> 6) & 63)));
            }
            result.push_back(static_cast<char>(0x80 | (c & 63)));
        }
        return result;
    }
    std::string name() {
        auto local = string();
        auto english = string();
        return local.empty() ? std::move(english) : std::move(local);
    }
    void skip_string() { take(count(4u << 20)); }

    void header() {
        if (std::memcmp(take(4), "PMX ", 4) != 0)
            fail("invalid signature");
        model_.version = scalar();
        if (model_.version != 2.f && model_.version != 2.1f)
            fail("expected version 2.0 or 2.1");
        const auto globals = byte();
        if (globals < 8)
            fail("missing global fields");
        utf8_ = flag();
        extraUV_ = byte();
        if (extraUV_ > 4)
            fail("invalid additional UV count");
        vertexWidth_ = width();
        textureWidth_ = width();
        materialWidth_ = width();
        boneWidth_ = width();
        morphWidth_ = width();
        rigidWidth_ = width();
        take(globals - 8);
        model_.name = name();
        skip_string();
        skip_string();
    }
    void geometry() {
        section_ = "vertices";
        array(model_.vertices, MaxVertices, 37 + boneWidth_ + 16 * extraUV_);
        for (auto &v : model_.vertices) {
            v.position = vec3();
            v.normal = vec3();
            v.uv = {scalar(), scalar()};
            take(16 * extraUV_);
            v.deform = byte();
            switch (v.deform) {
            case 0:
                v.bones[0] = index(boneWidth_);
                v.weights[0] = 1;
                break;
            case 1:
            case 3:
                v.bones[0] = index(boneWidth_);
                v.bones[1] = index(boneWidth_);
                v.weights[0] = scalar();
                v.weights[1] = 1.f - v.weights[0];
                if (v.deform == 3) {
                    v.sdefC = vec3();
                    v.sdefR0 = vec3();
                    v.sdefR1 = vec3();
                }
                break;
            case 2:
            case 4:
                for (auto &bone : v.bones)
                    bone = index(boneWidth_);
                for (auto &weight : v.weights)
                    weight = scalar();
                break;
            default:
                fail("unknown skinning mode");
            }
            v.edgeScale = scalar();
        }
        section_ = "triangles";
        array(model_.indices, MaxIndices, vertexWidth_);
        if (model_.indices.size() % 3)
            fail("incomplete triangle");
        for (auto &i : model_.indices)
            i = vertex();
    }

    void materials() {
        section_ = "textures";
        array(model_.textures, MaxEntries, 4);
        for (auto &texture : model_.textures) {
            texture = string();
            if (texture.find('\0') != std::string::npos)
                fail("texture path contains NUL");
        }
        section_ = "materials";
        array(model_.materials, MaxEntries, 84 + 2 * textureWidth_);
        std::size_t first = 0;
        for (auto &m : model_.materials) {
            m.name = name();
            m.diffuse = vec4();
            m.specular = vec3();
            m.shininess = scalar();
            m.ambient = vec3();
            m.flags = byte();
            m.doubleSided = (m.flags & 1) != 0;
            m.edgeColor = vec4();
            m.edgeSize = scalar();
            m.texture = reference(textureWidth_, model_.textures.size(), true);
            m.sphereTexture = reference(textureWidth_, model_.textures.size(), true);
            m.sphereMode = byte();
            m.sharedToon = flag();
            m.toonTexture = m.sharedToon ? byte() : reference(textureWidth_, model_.textures.size(), true);
            skip_string();
            m.firstIndex = static_cast<std::uint32_t>(first);
            m.indexCount = u32();
            if (m.indexCount % 3 || m.indexCount > model_.indices.size() - first)
                fail("invalid triangle range");
            first += m.indexCount;
        }
        if (first != model_.indices.size())
            fail("materials do not cover the index buffer");
    }

    void skeleton() {
        section_ = "bones";
        array(model_.bones, MaxBones, 26 + 2 * boneWidth_);
        const auto bone = [&](bool optional = false) {
            return reference(boneWidth_, model_.bones.size(), optional);
        };
        for (auto &b : model_.bones) {
            b.name = name();
            b.position = vec3();
            b.parent = bone(true);
            b.layer = i32();
            b.flags = u16();
            if (b.flags & 1)
                bone(true);
            else
                vec3();
            b.appendLocal = (b.flags & 0x0080) != 0;
            b.appendRotation = (b.flags & 0x0100) != 0;
            b.appendTranslation = (b.flags & 0x0200) != 0;
            if (b.appendRotation || b.appendTranslation) {
                b.appendParent = bone(true);
                b.appendWeight = scalar();
            }
            if (b.flags & 0x0400)
                b.fixedAxis = vec3();
            if (b.flags & 0x0800) {
                b.localAxisX = vec3();
                b.localAxisZ = vec3();
            }
            if (b.flags & 0x2000)
                i32(); // external transform key, always 32 bits
            if (b.flags & 0x0020) {
                b.ikTarget = bone();
                b.ikIterations = i32();
                b.ikAngleLimit = scalar();
                if (b.ikIterations < 0 || b.ikIterations > 65'535)
                    fail("invalid IK iteration count");
                array(b.ikLinks, 4096, boneWidth_ + 1);
                for (auto &link : b.ikLinks) {
                    link.bone = bone();
                    link.limited = flag();
                    if (link.limited) {
                        link.minAngle = vec3();
                        link.maxAngle = vec3();
                    }
                }
            }
        }
        section_ = "skin bindings";
        for (auto &v : model_.vertices) {
            double total = 0;
            for (std::size_t i = 0; i < 4; ++i) {
                auto &weight = v.weights[i];
                if (weight < -1e-5f)
                    fail("negative weight");
                if (v.bones[i] == -1 || weight <= 0) {
                    weight = 0;
                    v.bones[i] = -1;
                    continue;
                }
                if (v.bones[i] < 0 || static_cast<std::size_t>(v.bones[i]) >= model_.bones.size())
                    fail("weighted bone index out of range");
                total += weight;
            }
            if (total > 0)
                for (auto &weight : v.weights)
                    weight = static_cast<float>(weight / total);
        }
    }

    void morphs() {
        section_ = "morphs";
        array(model_.morphs, MaxEntries, 14);
        std::size_t remaining = 8'000'000;
        for (auto &m : model_.morphs) {
            m.name = name();
            m.panel = byte();
            m.type = byte();
            switch (m.type) {
            case 0: // group
            case 9: // flip, same layout but distinguished by type
                array(m.groups, remaining, morphWidth_ + 4);
                remaining -= m.groups.size();
                for (auto &e : m.groups) {
                    e.morph = reference(morphWidth_, model_.morphs.size());
                    e.weight = scalar();
                }
                break;
            case 1:
                array(m.vertices, remaining, vertexWidth_ + 12);
                remaining -= m.vertices.size();
                for (auto &e : m.vertices) {
                    e.vertex = vertex();
                    e.offset = vec3();
                }
                break;
            case 2:
                array(m.bones, remaining, boneWidth_ + 28);
                remaining -= m.bones.size();
                for (auto &e : m.bones) {
                    e.bone = reference(boneWidth_, model_.bones.size());
                    e.translation = vec3();
                    const auto q = vec4();
                    e.rotation = math::Normalize(math::Quat{q.x, q.y, q.z, q.w});
                }
                break;
            case 3: case 4: case 5: case 6: case 7: // UV and extended UV
            case 8: // material
            case 10: { // rigid body impulse
                const auto stride = m.type == 8 ? materialWidth_ + 113 :
                                    m.type == 10 ? rigidWidth_ + 25 : vertexWidth_ + 16;
                const auto n = count(remaining, stride);
                remaining -= n;
                take(n * stride);
                break;
            }
            default:
                fail("unknown morph type");
            }
        }
    }

    // Iterative topological validation avoids recursion on long or corrupt
    // parent chains. Append dependencies can point at a descendant in PMX,
    // so check their own graph separately from the spatial hierarchy.
    template <typename Edges>
    void acyclic(std::size_t n, Edges edges, const char *reason) {
        std::vector<std::size_t> incoming(n);
        std::vector<std::size_t> ready;
        ready.reserve(n);
        for (std::size_t i = 0; i < n; ++i)
            edges(i, [&](int target) { ++incoming[target]; });
        for (std::size_t i = 0; i < n; ++i)
            if (incoming[i] == 0)
                ready.push_back(i);
        for (std::size_t i = 0; i < ready.size(); ++i)
            edges(ready[i], [&](int target) {
                if (--incoming[target] == 0)
                    ready.push_back(static_cast<std::size_t>(target));
            });
        if (ready.size() != n)
            fail(reason);
    }
    void dependencies() {
        section_ = "dependencies";
        for (auto field : {&PmxBone::parent, &PmxBone::appendParent}) {
            acyclic(model_.bones.size(), [&](std::size_t i, const auto &edge) {
                const auto target = model_.bones[i].*field;
                if (target >= 0)
                    edge(target);
            }, "cyclic bone dependency");
        }
        acyclic(model_.morphs.size(), [&](std::size_t i, const auto &edge) {
            for (const auto &e : model_.morphs[i].groups)
                edge(e.morph);
        }, "cyclic group morph");
    }

    // Consume the remaining sections, including PMX 2.1 soft bodies, without
    // instantiating physics or allocating display metadata. A truncated tail
    // must not turn a partial download into an apparently complete model.
    void tail() {
        section_ = "display frames";
        const auto frames = count(MaxEntries, 13);
        for (std::size_t i = 0; i < frames; ++i) {
            skip_string();
            skip_string();
            flag();
            const auto entries = count(1'000'000, 2);
            for (std::size_t j = 0; j < entries; ++j)
                take(flag() ? morphWidth_ : boneWidth_);
        }
        section_ = "rigid bodies";
        array(model_.rigidBodies, MaxEntries, 69 + boneWidth_);
        for (auto &body : model_.rigidBodies) {
            body.name = name();
            body.bone = reference(boneWidth_, model_.bones.size(), true);
            body.group = byte();
            body.collisionMask = u16();
            body.shape = byte();
            body.size = vec3();
            body.position = vec3();
            body.rotation = vec3();
            body.mass = scalar();
            body.linearDamping = scalar();
            body.angularDamping = scalar();
            body.restitution = scalar();
            body.friction = scalar();
            body.mode = byte();
            if (body.group > 15 || body.shape > 2 || body.mode > 2 || body.mass < 0)
                fail("invalid rigid body settings");
        }
        section_ = "joints";
        array(model_.joints, MaxEntries, 105 + 2 * rigidWidth_);
        for (auto &joint : model_.joints) {
            joint.name = name();
            joint.type = byte();
            joint.a = reference(rigidWidth_, model_.rigidBodies.size(), true);
            joint.b = reference(rigidWidth_, model_.rigidBodies.size(), true);
            joint.position = vec3();
            joint.rotation = vec3();
            joint.linearMin = vec3();
            joint.linearMax = vec3();
            joint.angularMin = vec3();
            joint.angularMax = vec3();
            joint.linearSpring = vec3();
            joint.angularSpring = vec3();
        }
        if (model_.version >= 2.1f) {
            section_ = "soft bodies";
            array(model_.softBodies, MaxEntries, 141 + materialWidth_);
            model_.softBodyCount = model_.softBodies.size();
            for (auto &soft : model_.softBodies) {
                soft.name = name();
                soft.shape = byte();
                soft.material = reference(materialWidth_,model_.materials.size());
                soft.group = byte();
                soft.collisionMask = u16();
                soft.flags = byte();
                soft.linkDistance = i32();
                soft.clusters = i32();
                soft.mass = scalar();
                soft.margin = scalar();
                soft.aeroModel = i32();
                if (soft.shape > 1 || soft.group > 15 || soft.mass < 0 || soft.margin < 0)
                    fail("invalid soft body settings");
                for (auto &v : soft.config) v = scalar();
                for (auto &v : soft.cluster) v = scalar();
                for (auto &v : soft.iterations) v = i32();
                soft.stiffness = vec3();
                array(soft.anchors, MaxVertices, rigidWidth_ + vertexWidth_ + 1);
                for (auto &a : soft.anchors) {
                    a.rigidBody = reference(rigidWidth_,model_.rigidBodies.size());
                    a.vertex = vertex();
                    a.nearMode = flag();
                }
                array(soft.pins, MaxVertices, vertexWidth_);
                for (auto &pin : soft.pins) pin = vertex();
            }
        }
        if (pos_ != bytes_.size())
            fail("unrecognized trailing data");
    }

  public:
    explicit Reader(const std::vector<std::uint8_t> &bytes) : bytes_(bytes) {}
    PmxModel read() {
        header();
        geometry();
        materials();
        skeleton();
        morphs();
        dependencies();
        tail();
        return std::move(model_);
    }
};

} // namespace

bool load_pmx(const std::filesystem::path &path, PmxModel &model, std::string &error) {
    try {
        std::ifstream stream(path, std::ios::binary | std::ios::ate);
        if (!stream) {
            error = "PMX file could not be opened";
            return false;
        }
        const std::streamoff size = stream.tellg();
        if (size < 17 || size > static_cast<std::streamoff>(MaxFileBytes)) {
            error = "PMX file size outside limits";
            return false;
        }
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
        stream.seekg(0);
        if (!stream.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(size))) {
            error = "PMX file read failed";
            return false;
        }
        model = Reader(bytes).read();
        error.clear();
        return true;
    } catch (const std::exception &e) {
        error = e.what();
        return false;
    }
}

} // namespace shinkou::mmd
