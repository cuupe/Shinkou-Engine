#include "shinkou/renderlib/Render.h"
#include <cassert>
#include <limits>

using namespace shinkou::renderlib;

int main() {
    auto software = create_software_backend();
    SoftwareDisplayBackend* raw = software.get();
    DisplayRenderer renderer(std::move(software));
    assert(renderer.initialize({{64, 32}, 1.0f, false}));

    DisplayList list;
    list.reserve(4);
    list.rect({4, 4, 20, 10}, {1, 0, 0, 1});
    list.border({3, 3, 22, 12}, {0, 1, 0, 1}, 1.0f);
    list.line({0, 0}, {63, 31}, {0, 0, 1, 1}, 1.0f);
    assert(renderer.render(list, {0.1f, 0.1f, 0.1f, 1.0f}));
    assert(renderer.stats().frames == 1 && renderer.stats().commands == 3);
    assert(raw->pixel(10, 8).r > 0.8f);
    assert(raw->pixel(0, 0).b > 0.8f);
    assert(raw->pixel(50, 20).r > 0.05f);
    assert(renderer.resize({128, 64}));
    assert(raw->size().width == 128 && raw->size().height == 64);
    assert(!renderer.resize({std::numeric_limits<std::uint32_t>::max(), 64}));
    assert(raw->size().width == 128 && raw->pixels().size() == 128u * 64u * 4u);

    list.clear();
    list.rect({1, 1, 1, 1}, {1, 0, 0, 0});
    list.rect({3, 1, 1, 1}, {1, 0, 0, 0.5f});
    list.rect({3, 1, 1, 1}, {0, 0, 1, 0.5f});
    list.border({8, 8, 12, 12}, {1, 0, 0, 0.5f}, 2.0f, 4.0f);
    assert(renderer.render(list, {0, 0, 0, 0}));
    assert(raw->pixel(1, 1).a == 0.0f);
    const auto combined = raw->pixel(3, 1);
    assert(combined.r > 0.32f && combined.r < 0.34f && combined.b > 0.65f &&
           combined.b < 0.68f && combined.a > 0.74f && combined.a < 0.76f);
    assert(raw->pixel(8, 8).a == 0.0f);
    assert(raw->pixel(9, 9).a > 0.49f && raw->pixel(9, 9).a < 0.51f);
    assert(raw->pixel(13, 13).a == 0.0f);
    assert(renderer.capabilities().software && renderer.capabilities().present);
    renderer.shutdown();
    return 0;
}
