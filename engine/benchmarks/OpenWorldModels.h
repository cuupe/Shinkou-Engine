#pragma once

#include "shinkou/render/PbrRenderPipeline.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace shinkou::render::bench {
struct WorldModel {
    std::vector<PbrMeshVertex> vertices;
    std::vector<std::uint32_t> indices;
};

inline WorldModel building(unsigned seed) {
    using math::Vec3;
    WorldModel out;
    out.vertices.reserve(6000);
    out.indices.reserve(9000);
    const auto random = [&]() {
        seed = seed * 1664525u + 1013904223u;
        return float(seed >> 8) * (1.f / 16777216.f);
    };
    const float offset = random();
    const float scale = .18f + .19f * random();
    // Full edge vectors. Winding follows the outward face normal.
    const auto quad = [&](Vec3 center, Vec3 u, Vec3 v) {
        const auto first = std::uint32_t(out.vertices.size());
        const auto p = center - (u + v) * .5f;
        const auto n = math::Normalize(math::Cross(u, v));
        const float s = math::Length(u) * scale, t = math::Length(v) * scale;
        out.vertices.push_back({p, {offset, t}, n});
        out.vertices.push_back({p + u, {offset+s, t}, n});
        out.vertices.push_back({p + u + v, {offset+s, 0}, n});
        out.vertices.push_back({p + v, {offset, 0}, n});
        out.indices.insert(out.indices.end(), {first,first+1,first+2,first,first+2,first+3});
    };
    const auto box = [&](Vec3 center, Vec3 size) {
        const Vec3 e[]{{size.x,0,0}, {0,size.y,0}, {0,0,size.z}};
        for (unsigned a = 0; a < 3; ++a) {
            const auto u = e[(a+1)%3], v = e[(a+2)%3];
            quad(center + e[a]*.5f, u, v);
            quad(center - e[a]*.5f, v, u);
        }
    };

    const float height = 8.f + 18.f * random();
    const unsigned floors = 3u + unsigned((height - 8.f) / 4.6f);
    const float rise = (height - 1.3f) / floors;
    const float opening = 1.65f + random() * .73f;
    const float setback = .4f + random() * 1.15f;
    const float roof = rise * floors;
    box({0,.11f,0}, {16,.22f,18});
    for (unsigned f = 0; f < floors; ++f) {
        const float y = (f+.5f)*rise;
        const float x = 7.35f - (f+1 == floors ? setback : 0.f);
        box({0,y,0}, {2*x,rise,17.3f});
        box({0,y+.45f*rise,0}, {2*x+.56f,.15f,17.9f});
        for (float side : {-1.f,1.f}) {
            for (int bay = -2; bay <= 2; ++bay) {
                const float z = bay * 3.25f;
                const float h = rise * .54f;
                // Panes, projecting sills, lintels and center mullions face both streets.
                quad({side*(x+.016f),y,z}, {0,0,-side*opening}, {0,h,0});
                box({side*(x+.18f),y-.5f*h,z}, {.44f,.13f,opening+.36f});
                box({side*(x+.10f),y+.5f*h,z}, {.28f,.16f,opening+.24f});
                box({side*(x+.05f),y,z}, {.11f,h,.08f});
            }
        }
    }
    for (float side : {-1.f,1.f}) {
        for (int bay = 0; bay < 6; ++bay)
            box({side*7.43f,(roof-rise)*.5f,(bay-2.5f)*3.25f}, {.23f,roof-rise,.21f});
        box({side*7.56f,1.10f,0}, {.45f,2.2f,1.9f});
        box({side*7.64f,2.22f,0}, {.72f,.14f,2.65f});
        box({side*(7.36f-setback),roof+.28f,0}, {.24f,.56f,17.76f});
        box({0,roof+.28f,side*8.78f}, {14.6f-2*setback,.56f,.20f});
    }
    box({0,roof,0}, {15.3f-2*setback,.16f,17.86f});
    for (int i=0; i<5; ++i) {
        const float h = i ? .42f + .7f*random() : 1.18f;
        const float x = random()*7.f-3.5f, z = float(i-2)*3.1f;
        box({x,roof+h*.5f,z}, {2.f,h,1.55f});
        box({x,roof+h+.06f,z}, {2.22f,.12f,1.78f});
    }
    return out;
}

inline WorldModel landmark(const std::filesystem::path &obj) {
    using math::Vec2;
    using math::Vec3;
    std::ifstream file(obj);
    if (!file) throw std::runtime_error("Cannot open benchmark OBJ " + obj.string());
    WorldModel out;
    std::vector<Vec3> positions, normals;
    std::vector<Vec2> texcoords;
    struct Corner { std::size_t p, uv, n; };
    constexpr auto absent = std::numeric_limits<std::size_t>::max();
    std::vector<Corner> polygon;
    std::string line, type, word;
    std::size_t number = 0;
    const auto fail = [&]() {
        throw std::runtime_error("Invalid benchmark OBJ " + obj.string() +
                                 " at line " + std::to_string(number));
    };
    const auto index = [&](std::string_view text, std::size_t count) -> std::size_t {
        std::int64_t value{};
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, value);
        if (parsed.ec != std::errc{} || parsed.ptr != end || !value) fail();
        const auto resolved = value < 0 ? std::int64_t(count) + value : value - 1;
        if (resolved < 0 || std::uint64_t(resolved) >= count) fail();
        return std::size_t(resolved);
    };
    while (std::getline(file, line)) {
        ++number;
        if (auto comment = line.find('#'); comment != std::string::npos) line.resize(comment);
        std::istringstream stream(line);
        stream.imbue(std::locale::classic());
        if (!(stream >> type)) continue;
        const auto scalar = [&]() {
            float value{};
            if (!(stream >> value) || !std::isfinite(value)) fail();
            return value;
        };
        if (type == "v") positions.push_back({scalar(),scalar(),scalar()});
        else if (type == "vn") normals.push_back(math::Normalize(Vec3{scalar(),scalar(),scalar()}));
        else if (type == "vt") {
            const float u = scalar();
            stream >> std::ws;
            texcoords.push_back({u,stream.eof() ? 0.f : scalar()});
        } else if (type == "f") {
            polygon.clear();
            while (stream >> word) {
                const std::string_view token(word);
                const auto a = token.find('/');
                Corner c{index(token.substr(0,a),positions.size()), absent, absent};
                if (a != token.npos) {
                    const auto b = token.find('/',a+1);
                    const auto uv = token.substr(a+1,b == token.npos ? b : b-a-1);
                    if (!uv.empty()) c.uv = index(uv,texcoords.size());
                    if (b != token.npos) c.n = index(token.substr(b+1),normals.size());
                }
                polygon.push_back(c);
            }
            if (polygon.size() < 3) fail();
            for (std::size_t i=2; i<polygon.size(); ++i) {
                const Corner tri[]{polygon.front(),polygon[i-1],polygon[i]};
                const auto origin = positions[tri[0].p];
                // Models can use very small units. Avoid the world-space
                // normalization epsilon when rejecting zero-area OBJ faces.
                const auto cross = math::Cross(positions[tri[1].p]-origin,
                                               positions[tri[2].p]-origin);
                const auto length = math::Length(cross);
                if (!std::isfinite(length)) fail();
                if (length == 0) continue;
                const Vec3 normal{cross.x/length,cross.y/length,cross.z/length};
                if (out.vertices.size() > UINT32_MAX - 3u) fail();
                for (const auto c : tri) {
                    const auto p = positions[c.p];
                    const auto n = c.n != absent && math::LengthSquared(normals[c.n])
                                       ? normals[c.n] : normal;
                    const auto uv = c.uv != absent ? texcoords[c.uv] :
                        std::abs(n.y) > .7f ? Vec2{p.x,p.z} :
                        std::abs(n.x) > .7f ? Vec2{p.z,p.y} : Vec2{p.x,p.y};
                    out.indices.push_back(std::uint32_t(out.vertices.size()));
                    out.vertices.push_back({p,uv,n});
                }
            }
        }
    }
    if (file.bad() || out.vertices.empty()) fail();
    auto lo = out.vertices.front().position, hi = lo;
    for (const auto &v : out.vertices)
        for (unsigned a=0; a<3; ++a) {
            lo[a] = std::min(lo[a],v.position[a]);
            hi[a] = std::max(hi[a],v.position[a]);
        }
    const auto width = std::max({double(hi.x)-lo.x,double(hi.y)-lo.y,double(hi.z)-lo.z});
    if (!std::isfinite(width) || !(width>0)) fail();
    const double x = (double(lo.x)+hi.x)*.5, z = (double(lo.z)+hi.z)*.5;
    const double scale = 5.0/width;
    for (auto &v : out.vertices)
        v.position = {float((v.position.x-x)*scale), float((double(v.position.y)-lo.y)*scale),
                      float((v.position.z-z)*scale)};
    return out;
}
} // namespace shinkou::render::bench
