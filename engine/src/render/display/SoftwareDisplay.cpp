#include "shinkou/renderlib/SoftwareDisplay.h"
#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <new>

namespace shinkou::renderlib {
namespace {

struct PixelBounds {
    int left{};
    int top{};
    int right{};
    int bottom{};
};

PixelBounds clipped_bounds(Rect rect, Size size) {
    if (size.width == 0 || size.height == 0 || !std::isfinite(rect.x) ||
        !std::isfinite(rect.y) || !std::isfinite(rect.width) || !std::isfinite(rect.height) ||
        rect.width <= 0 || rect.height <= 0)
        return {};
    const double left = rect.x;
    const double top = rect.y;
    const auto clip = [](double value, std::uint32_t extent) {
        return static_cast<int>(std::clamp(value, 0.0, static_cast<double>(extent)));
    };
    return {clip(std::floor(left), size.width), clip(std::floor(top), size.height),
            clip(std::ceil(left + rect.width), size.width),
            clip(std::ceil(top + rect.height), size.height)};
}

bool inside_rounded_rect(Rect rect, float radius, float px, float py) {
    const double left = rect.x;
    const double top = rect.y;
    const double right = left + rect.width;
    const double bottom = top + rect.height;
    const double corner = std::clamp(static_cast<double>(radius), 0.0,
                                     0.5 * std::min(rect.width, rect.height));
    const double dx = std::max({0.0, left + corner - px, px - (right - corner)});
    const double dy = std::max({0.0, top + corner - py, py - (bottom - corner)});
    return dx * dx + dy * dy <= corner * corner;
}

} // namespace

Color Color::from_rgba8(std::uint32_t value) {
    return {((value >> 24) & 0xff) / 255.0f, ((value >> 16) & 0xff) / 255.0f,
            ((value >> 8) & 0xff) / 255.0f, (value & 0xff) / 255.0f};
}
std::uint32_t Color::to_rgba8() const {
    return (static_cast<std::uint32_t>(to_byte(r)) << 24) |
           (static_cast<std::uint32_t>(to_byte(g)) << 16) |
           (static_cast<std::uint32_t>(to_byte(b)) << 8) | to_byte(a);
}

bool SoftwareDisplayBackend::initialize(const RendererConfig &config) {
    if (!set_size(config.size))
        return false;
    m_initialized = true;
    return true;
}
void SoftwareDisplayBackend::shutdown() {
    m_pixels.clear();
    m_size = {};
    m_initialized = false;
}
bool SoftwareDisplayBackend::resize(Size size) {
    return m_initialized && set_size(size);
}
bool SoftwareDisplayBackend::set_size(Size size) {
    const auto maxCoordinate = static_cast<std::uint32_t>(std::numeric_limits<int>::max());
    if (size.width > maxCoordinate || size.height > maxCoordinate ||
        (size.width != 0 && size.height > m_pixels.max_size() / 4 / size.width)) {
        m_error = "display dimensions exceed the supported size";
        return false;
    }
    try {
        m_pixels.assign(static_cast<std::size_t>(size.width) * size.height * 4, 0);
    } catch (const std::bad_alloc &) {
        m_error = "unable to allocate the display pixel buffer";
        return false;
    }
    m_size = size;
    m_error.clear();
    return true;
}
void SoftwareDisplayBackend::begin_frame(Color clear) {
    if (!m_initialized)
        return;
    for (std::size_t i = 0; i < m_pixels.size(); i += 4) {
        m_pixels[i] = to_byte(clear.r);
        m_pixels[i + 1] = to_byte(clear.g);
        m_pixels[i + 2] = to_byte(clear.b);
        m_pixels[i + 3] = to_byte(clear.a);
    }
}
void SoftwareDisplayBackend::blend_pixel(int x, int y, Color color) {
    if (x < 0 || y < 0 || static_cast<std::uint32_t>(x) >= m_size.width ||
        static_cast<std::uint32_t>(y) >= m_size.height)
        return;
    const std::size_t index =
        (static_cast<std::size_t>(y) * m_size.width + static_cast<std::size_t>(x)) * 4;
    const float sourceAlpha = std::clamp(color.a, 0.0f, 1.0f);
    if (!(sourceAlpha > 0.0f))
        return;
    const float destinationWeight = m_pixels[index + 3] / 255.0f * (1.0f - sourceAlpha);
    const float outputAlpha = sourceAlpha + destinationWeight;
    const auto composite = [&](float source, std::size_t channel) {
        const float destination = m_pixels[index + channel] / 255.0f;
        return to_byte((source * sourceAlpha + destination * destinationWeight) / outputAlpha);
    };
    m_pixels[index] = composite(color.r, 0);
    m_pixels[index + 1] = composite(color.g, 1);
    m_pixels[index + 2] = composite(color.b, 2);
    m_pixels[index + 3] = to_byte(outputAlpha);
}
void SoftwareDisplayBackend::fill_rect(Rect rect, Color color) {
    const auto bounds = clipped_bounds(rect, m_size);
    for (int y = bounds.top; y < bounds.bottom; ++y)
        for (int x = bounds.left; x < bounds.right; ++x)
            blend_pixel(x, y, color);
}
void SoftwareDisplayBackend::fill_rounded_rect(Rect rect, Color color, float radius) {
    const auto bounds = clipped_bounds(rect, m_size);
    for (int y = bounds.top; y < bounds.bottom; ++y)
        for (int x = bounds.left; x < bounds.right; ++x)
            if (inside_rounded_rect(rect, radius, x + 0.5f, y + 0.5f))
                blend_pixel(x, y, color);
}
void SoftwareDisplayBackend::draw_border(Rect rect, Color color, float thickness, float radius) {
    if (!std::isfinite(thickness) || thickness <= 0.0f)
        return;
    const auto bounds = clipped_bounds(rect, m_size);
    const Rect inner{rect.x + thickness, rect.y + thickness, rect.width - 2.0f * thickness,
                     rect.height - 2.0f * thickness};
    const bool hasInner = inner.width > 0.0f && inner.height > 0.0f;
    for (int y = bounds.top; y < bounds.bottom; ++y) {
        for (int x = bounds.left; x < bounds.right; ++x) {
            const float centerX = x + 0.5f;
            const float centerY = y + 0.5f;
            if (inside_rounded_rect(rect, radius, centerX, centerY) &&
                (!hasInner || !inside_rounded_rect(inner, radius - thickness, centerX, centerY)))
                blend_pixel(x, y, color);
        }
    }
}
void SoftwareDisplayBackend::draw_line(Point from, Point to, Color color, float thickness) {
    const int steps =
        std::max(1, static_cast<int>(std::max(std::abs(to.x - from.x), std::abs(to.y - from.y))));
    const float radius = std::max(0.5f, thickness * 0.5f);
    for (int i = 0; i <= steps; ++i) {
        const float t = static_cast<float>(i) / steps;
        fill_rect({from.x + (to.x - from.x) * t - radius, from.y + (to.y - from.y) * t - radius,
                   radius * 2, radius * 2},
                  color);
    }
}
void SoftwareDisplayBackend::draw_gradient(Rect rect, Color start, Color end) {
    const auto bounds = clipped_bounds(rect, m_size);
    if (bounds.left == bounds.right)
        return;
    for (int y = bounds.top; y < bounds.bottom; ++y) {
        const float t = std::clamp((static_cast<float>(y) - rect.y) / rect.height, 0.0f, 1.0f);
        const Color color{start.r + (end.r - start.r) * t, start.g + (end.g - start.g) * t,
                          start.b + (end.b - start.b) * t, start.a + (end.a - start.a) * t};
        for (int x = bounds.left; x < bounds.right; ++x)
            blend_pixel(x, y, color);
    }
}
void SoftwareDisplayBackend::submit(const DisplayList &list) {
    if (!m_initialized)
        return;
    for (const DisplayCommand &command : list.commands()) {
        switch (command.type) {
        case DisplayCommandType::Clear:
            begin_frame(command.color);
            break;
        case DisplayCommandType::Rect:
            fill_rounded_rect(command.rect, command.color, command.radius);
            break;
        case DisplayCommandType::Border:
            draw_border(command.rect, command.color, command.thickness, command.radius);
            break;
        case DisplayCommandType::Line:
            draw_line(command.from, command.to, command.color, command.thickness);
            break;
        case DisplayCommandType::Gradient:
            draw_gradient(command.rect, command.color, command.secondary);
            break;
        }
        ++m_stats.commands;
        ++m_stats.drawCalls;
    }
}
bool SoftwareDisplayBackend::end_frame() {
    if (!m_initialized)
        return false;
    ++m_stats.frames;
    ++m_stats.presents;
    return true;
}
RendererCapabilities SoftwareDisplayBackend::capabilities() const {
    return {m_initialized, true, true, PixelFormat::RGBA8Unorm};
}
Color SoftwareDisplayBackend::pixel(std::uint32_t x, std::uint32_t y) const {
    if (x >= m_size.width || y >= m_size.height)
        return {};
    const std::size_t index = (static_cast<std::size_t>(y) * m_size.width + x) * 4;
    return Color::from_rgba8((static_cast<std::uint32_t>(m_pixels[index]) << 24) |
                             (static_cast<std::uint32_t>(m_pixels[index + 1]) << 16) |
                             (static_cast<std::uint32_t>(m_pixels[index + 2]) << 8) |
                             m_pixels[index + 3]);
}
bool SoftwareDisplayBackend::save_ppm(const std::string &path) const {
    std::ofstream output(path, std::ios::binary);
    if (!output)
        return false;
    output << "P6\n" << m_size.width << ' ' << m_size.height << "\n255\n";
    for (std::size_t i = 0; i < m_pixels.size(); i += 4) {
        output.put(static_cast<char>(m_pixels[i]));
        output.put(static_cast<char>(m_pixels[i + 1]));
        output.put(static_cast<char>(m_pixels[i + 2]));
    }
    return static_cast<bool>(output);
}
std::unique_ptr<SoftwareDisplayBackend> create_software_backend() {
    return std::make_unique<SoftwareDisplayBackend>();
}

} // namespace shinkou::renderlib
