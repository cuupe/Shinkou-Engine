#pragma once
#include "shinkou/render/RenderGraph.h"
#include "shinkou/ui/Performance.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace shinkou::editor {
// Each sample owns its pass names. The render graph is reset before the next frame.
struct EditorProfiler {
    static constexpr std::size_t capacity = 240, maxPasses = 512;
    struct Sample {
        std::uint64_t frame{}, draws{}, instances{};
        float interval{}, cpuMs{}, gpuMs{};
        std::array<float, static_cast<size_t>(ui::UiStage::Count)> stages{};
        std::size_t bytes{}, passesTotal{}, hierarchySubmitted{}, hierarchyRows{};
        std::vector<render::RenderPassTiming> passes;
    };
    std::array<Sample, capacity> data{};
    std::size_t head{}, count{}, selection{}, displayedCount{}, sinceDisplay{};
    bool held{}, descending{true}, stages{};
    unsigned sortColumn{0}, targetHz{60};
    std::string filter, exportStatus;
    const Sample &at(std::size_t index) const {
        return data[(head + capacity - count + index) % capacity];
    }
    void push(std::uint64_t id, float dt, std::size_t bytes, std::size_t instances,
              const std::vector<render::RenderPassTiming> &passes, std::size_t submitted = 0,
              std::size_t rows = 0) {
        if (held || !std::isfinite(dt) || dt < 0)
            return;
        auto &s = data[head];
        s.frame = id;
        s.interval = dt;
        s.bytes = bytes;
        s.instances = instances;
        s.hierarchySubmitted = submitted;
        s.hierarchyRows = rows;
        ++sinceDisplay;
        s.draws = 0;
        s.cpuMs = s.gpuMs = 0;
        for (size_t i = 0; i < s.stages.size(); ++i)
            s.stages[i] = float(ui::ui_performance().current(ui::UiStage(i)));
        s.passesTotal = passes.size();
        s.passes.assign(passes.begin(), passes.begin() + std::min(maxPasses, passes.size()));
        for (auto &p : passes) {
            s.draws += p.drawCalls;
            s.cpuMs += float(p.cpuNanoseconds * 1e-6);
            s.gpuMs += float(p.gpuNanoseconds * 1e-6);
        }
        head = (head + 1) % capacity;
        count = std::min(capacity, count + 1);
        selection = count - 1;
    }
    void mark_displayed() {
        displayedCount = count;
        sinceDisplay = 0;
    }
    void select_displayed(float x) {
        if (!displayedCount)
            return;
        // Sampling continues between redraws. Clamp evicted samples to the oldest retained frame.
        const auto slot = std::size_t(std::round(std::clamp(x, 0.f, 1.f) * (displayedCount - 1)));
        const auto evicted = displayedCount + sinceDisplay - count;
        select(slot > evicted ? slot - evicted : 0);
    }
    void select(std::size_t i) {
        if (!count)
            return;
        held = true;
        selection = std::min(i, count - 1);
    }
    void move(int delta) {
        select(std::size_t(std::max(0, int(selection) + delta)));
    }
    void toggle() {
        held = !held;
        if (!held && count)
            selection = count - 1;
    }
    float percentile(std::size_t percent) const {
        if (!count)
            return 0;
        std::array<float, capacity> ordered;
        for (std::size_t i = 0; i < count; ++i)
            ordered[i] = at(i).interval;
        auto pos = ordered.begin() + (count * std::clamp<std::size_t>(percent, 1, 100) - 1) / 100;
        std::nth_element(ordered.begin(), pos, ordered.begin() + count);
        return *pos;
    }
};
} // namespace shinkou::editor
