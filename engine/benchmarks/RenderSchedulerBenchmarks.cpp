#include "shinkou/render/RenderGraphScheduler.h"
#include "shinkou/render/Renderer.h"
#include <algorithm>
#include <chrono>
#include <iomanip>
#include <iostream>

namespace {
using namespace shinkou::render;
using Clock = std::chrono::steady_clock;

// Compile once and time only planning + software recording. A chain tests the
// inline path. Wide levels exercise worker dispatch and dependency barriers.
bool measure(std::size_t width, std::size_t levels) {
    RenderGraph graph;
    const auto count = width * levels;
    const auto input = graph.create_buffer({256});
    for (std::size_t i = 0; i < count; ++i) {
        graph.add_pass("draw_" + std::to_string(i), {{input, ResourceUsage::UniformBuffer}},
                       [](auto &, const auto &) {});
        if (i >= width)
            graph.add_dependency(i - width, i);
    }
    std::string error;
    if (!graph.compile(&error)) {
        std::cerr << error << '\n';
        return false;
    }

    constexpr std::size_t packets = 16;
    std::vector<std::size_t> sizes(count);
    FunctionCommandRecordingExecutor executor([&](const CommandRecordingTask &task) {
        RenderCommandList commands;
        for (std::size_t n = 0; n < packets; ++n)
            commands.set_viewport(static_cast<float>(n), 0, 512, 512);
        sizes[task.passIndex] = commands.size();
        return CommandRecordingResult{CommandRecordingStatus::Recorded, {}, {}};
    });
    RenderGraphScheduler scheduler;
    RenderGraphScheduler::Options options;
    options.maxConcurrency = 8;
    constexpr int warmup = 8;
    constexpr int samples = 120;
    std::vector<double> times;
    times.reserve(samples);
    for (int frame = -warmup; frame < samples; ++frame) {
        std::fill(sizes.begin(), sizes.end(), 0);
        const auto begin = Clock::now();
        const auto plan = scheduler.prepare(graph, executor, options);
        const auto elapsed = Clock::now() - begin;
        if (!plan.valid || plan.usedFallback || plan.levels.size() != levels ||
            !std::all_of(sizes.begin(), sizes.end(), [](auto n) { return n == packets; }))
            return false;
        if (frame >= 0)
            times.push_back(std::chrono::duration<double, std::micro>(elapsed).count());
    }
    std::sort(times.begin(), times.end());
    std::cout << std::fixed << std::setprecision(2) << "width=" << width
              << " levels=" << levels << " commands=" << count * packets
              << " median_us=" << times[samples / 2] << " p95_us=" << times[samples * 95 / 100]
              << '\n';
    return true;
}

// Null submission preserves command validation, resource transitions and the
// renderer write tracker. Compare a compiled graph with explicitly recompiling
// the same declarations, without window creation, GPU work or resource uploads.
bool submit(std::size_t passes, std::size_t resources, bool record, bool recompile) {
    Renderer renderer(BackendApi::Null);
    if (!renderer.initialize()) return false;
    RenderGraph graph;
    BufferDesc buffer{256,16};
    buffer.uniformBuffer = true;
    std::vector<ResourceAccess> accesses;
    TextureDesc texture{16,16,1,1,"rgba8",true};
    const auto target = renderer.create_texture(texture);
    graph.import_texture(target,texture);
    accesses.push_back({target,ResourceUsage::ColorAttachment});
    for (std::size_t i=0; i<resources; ++i) {
        const auto handle = renderer.create_buffer(buffer);
        if (!handle) return false;
        graph.import_resource(handle,buffer);
        accesses.push_back({handle,ResourceUsage::UniformBuffer});
    }
    for (std::size_t i=0; i<passes; ++i) {
        const auto index = graph.add_pass("forward_opaque_layer_" + std::to_string(i),accesses,{});
        if (record) graph.set_command_recorder(index, [](auto &list,const auto &context) {
            list.reserve(context.reads.size());
            for (auto handle : context.reads) list.bind_uniform_buffer(handle,0);
        });
    }
    std::string error;
    if (!graph.compile(&error)) return false;
    constexpr unsigned samples = 101;
    std::vector<double> times;
    times.reserve(samples);
    for (int i=-12; i<int(samples); ++i) {
        const auto previous = renderer.last_gpu_write(target);
        const auto begin = Clock::now();
        if ((recompile && !graph.compile(&error)) || !renderer.execute_graph(graph,&error)) {
            std::cerr << error << '\n';
            return false;
        }
        const auto elapsed = Clock::now() - begin;
        const auto &stats = graph.diagnostics();
        if (stats.executedPassCount != passes || stats.recordedPassCount != (record ? passes : 0) ||
            stats.recordedCommandCount != (record ? passes*resources : 0) ||
            renderer.last_gpu_write(target) == previous)
            return false;
        if (i>=0) times.push_back(std::chrono::duration<double,std::micro>(elapsed).count());
    }
    std::sort(times.begin(),times.end());
    std::cout << std::fixed << std::setprecision(2) << "null passes=" << passes
              << " reads=" << resources << " record=" << record << " compile=" << recompile
              << " median_us=" << times[samples/2] << " p95_us=" << times[samples*95/100] << '\n';
    return true;
}
} // namespace

int main() {
    if (!measure(1, 64) || !measure(8, 8) || !measure(64, 1)) return 1;
    for (bool recompile : {false,true})
        for (bool record : {false,true})
            if (!submit(32,8,record,recompile) || !submit(256,4,record,recompile) ||
                !submit(8,2048,record,recompile)) return 1;
    return 0;
}
