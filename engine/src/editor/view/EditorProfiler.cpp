#include "EditorView.h"
#include <cstdio>
#include <numeric>
#include <sstream>

namespace shinkou::editor {
namespace {
std::string fixed_ms(double v, int precision = 2) {
    char buffer[48];
    std::snprintf(buffer, sizeof buffer, "%.*f", precision, v);
    return buffer;
}
std::string csv_field(const std::string &s) {
    std::string result(1, '"');
    for (char ch : s) {
        result += ch;
        if (ch == '"')
            result += ch;
    }
    return result + '"';
}
} // namespace
void EditorView::profiler_window(Box bounds) {
    auto &p = *profiler;
    const float w = bounds.width, h = bounds.height;
    const float line = 1 / scale;
    const float pad = w < 640 ? 12 : 20;
    const float width = w - 2 * pad;
    const auto end = ui::TextAlign::End, mid = ui::TextAlign::Center;
    const bool dense = w < 690;
    const float bar = row + 18;
    canvas.rect({0, 0, w, bar}, c.raised);
    canvas.rect({0, bar - line, w, line}, c.line);
    canvas.rect({pad, bar * .5f - 4, 8, 8}, p.held ? c.warning : c.success, 4);
    text({pad + 16, 0, 80, bar}, p.held ? label("Paused", "已暂停") : label("Recording", "记录中"),
         c.fg);
    button(
        {pad + 96, 9, 78, row}, "profiler.hold",
        p.held ? label("Resume", "继续记录") : label("Pause", "暂停记录"),
        [this](World &) { profiler->toggle(); }, p.held);
    if (width > 390)
        button({pad + 182, 9, 62, row}, "profiler.clear", tr("Clear"), [this](World &) {
            auto &p = *profiler;
            p.count = p.head = p.selection = 0;
            p.held = false;
            p.exportStatus.clear();
        });
    if (width > 465)
        button(
            {w - pad - 224, 9, 102, row}, "profiler.export", label("Export CSV", "导出 CSV"),
            [this](World &) {
                const auto &p = *profiler;
                std::ostringstream out;
                out << "frame,interval_ms,pass_cpu_ms,pass_gpu_ms,draws,ui_bytes,pass,pass_draws,"
                       "cpu_ns,gpu_ns,barriers,reads,writes\n";
                for (size_t i = 0; i < p.count; ++i) {
                    const auto &s = p.at(i);
                    for (size_t j = 0; j < std::max(size_t(1), s.passes.size()); ++j) {
                        out << s.frame << ',' << s.interval << ',' << s.cpuMs << ',';
                        if (s.gpuMs > 0)
                            out << s.gpuMs;
                        out << ',' << s.draws << ',' << s.bytes << ',';
                        if (j < s.passes.size()) {
                            const auto &t = s.passes[j];
                            out << csv_field(t.name) << ',' << t.drawCalls << ','
                                << t.cpuNanoseconds << ',';
                            if (t.gpuNanoseconds)
                                out << t.gpuNanoseconds;
                            out << ',' << t.barriers << ',' << t.resourceReads << ','
                                << t.resourceWrites;
                        } else
                            out << ",,,,,,";
                        out << '\n';
                    }
                }
                const std::string path =
                    "Saved/Editor/Profiles/frames-" +
                    std::to_string(std::chrono::system_clock::now().time_since_epoch().count()) +
                    ".csv";
                std::string error;
                profiler->exportStatus =
                    e.fileSystem_.write_text_atomic(path, out.str(), &error) ? path : error;
            },
            false, p.count > 0);
    if (width > 310)
        button({w - pad - 114, 9, 114, row}, "profiler.budget",
               label("Target ", "目标 ") + std::to_string(p.targetHz) + " FPS", [this](World &) {
                   auto &target = profiler->targetHz;
                   target = target == 60 ? 120 : target == 120 ? 30 : 60;
               });
    timeline = {};
    p.mark_displayed();
    if (!p.count) {
        text({0, bar, w, h - bar}, label("Waiting for a completed frame", "等待渲染帧"), c.dim,
             mid);
        return;
    }
    const auto &s = p.at(p.selection);
    const float budget = 1000.f / p.targetHz;
    float peak = 0;
    for (size_t i = 0; i < p.count; ++i)
        peak = std::max(peak, p.at(i).interval);
    auto gpu = [](float v) { return v > 0 ? fixed_ms(v, 3) : std::string("—"); };
    const int columns = dense ? (width < 430 ? 3 : 4) : 6;
    const auto col = width / columns;
    const float metrics = 64;
    auto metric = [&](int i, std::string key, std::string value, Color ink) {
        if (i >= columns)
            return;
        float x = pad + i * col;
        if (i)
            canvas.rect({x - 9, bar + 13, line, 40}, c.line);
        text({x, bar + 7, col - 10, 20}, key, c.dim, ui::TextAlign::Start, 12);
        text({x, bar + 26, col - 8, 31}, value, ink, ui::TextAlign::Start, dense ? 17 : 19);
    };
    metric(0, label("Frame  ·  ms", "帧间隔  ·  ms"), fixed_ms(s.interval), c.fg);
    metric(1, "FPS", s.interval > .01f ? fixed_ms(1000.f / s.interval, 1) : "—", c.fg);
    metric(2, "P95  ·  ms", fixed_ms(p.percentile(95)), c.fg);
    metric(3, label("Peak  ·  ms", "峰值  ·  ms"), fixed_ms(peak),
           peak > budget * 1.1f ? c.warning : c.fg);
    metric(4, label("Pass CPU  ·  ms", "通道 CPU  ·  ms"), fixed_ms(s.cpuMs, 3), c.fg);
    metric(5, label("Pass GPU  ·  ms", "通道 GPU  ·  ms"), gpu(s.gpuMs), c.fg);

    const float y0 = bar + metrics;
    const float chartH = std::clamp(h * .29f, 84.f, 300.f);
    const float maxMs = std::max(budget * 1.5f, std::ceil(peak * 1.1f / 5.f) * 5);
    const float plotL = pad + 47, plotR = w - pad - 6;
    const float top = y0 + 36, bottom = top + chartH;
    canvas.rect({0, y0, w, chartH + 64}, c.window);
    text({pad, y0, 170, 30},
         label("Frame history", "帧时间历史") + "   ·   " + std::to_string(p.count), c.fg);
    if (width > 470)
        text({pad + 174, y0, width - 344, 30},
             label("Select a frame to inspect", "点击曲线选帧，左右键逐帧查看"), c.dim, mid, 12);
    text({w - pad - 150, y0, 150, 30}, label("Budget   ", "目标   ") + fixed_ms(budget) + " ms",
         c.warning, end, 12);
    auto py = [&](float t) { return bottom - chartH * std::clamp(t / maxMs, 0.f, 1.f); };
    for (int i = 0; i <= 4; ++i) {
        auto value = i * maxMs / 4;
        const auto y = py(value);
        text({pad, y - 9, 37, 18}, fixed_ms(value, 1), c.dim, end, 11);
        canvas.rect({plotL, y, plotR - plotL, line}, c.line);
    }
    for (float x = plotL; x < plotR; x += 9)
        canvas.rect({x, py(budget), std::min(5.f, plotR - x), line}, c.warning);
    auto px = [&](size_t i) {
        return plotL + (plotR - plotL) * i / std::max(size_t(1), p.count - 1);
    };
    for (size_t i = 1; i < p.count; ++i) {
        auto ms = p.at(i).interval;
        canvas.line({px(i - 1), py(p.at(i - 1).interval)}, {px(i), py(ms)},
                    ms > budget * 1.1f ? c.warning : c.accent, 1.6f);
    }
    timeline = {plotL, top, plotR - plotL, chartH};
    control(timeline, "profiler.timeline", {});
    const float mark = px(p.selection);
    canvas.rect({mark, top, line, chartH}, c.fg);
    canvas.rect({mark - 3, py(s.interval) - 3, 6, 6}, c.fg, 3);
    if (timeline.contains(mouse)) {
        const auto idx = size_t(std::round((mouse.x - plotL) / (plotR - plotL) * (p.count - 1)));
        const auto &sample = p.at(std::min(idx, p.count - 1));
        const auto x = std::clamp(mouse.x + 6, plotL, plotR - 168);
        canvas.rect({mouse.x, top, line, chartH}, c.dim);
        canvas.rect({x, top + 3, 168, 26}, c.raised, 3);
        text({x, top + 3, 168, 26},
             "#" + std::to_string(sample.frame) + "     " + fixed_ms(sample.interval) + " ms", c.fg,
             mid);
    }
    text({plotL, bottom, 96, 24}, "#" + std::to_string(p.at(0).frame), c.dim, ui::TextAlign::Start,
         11);
    text({plotR - 100, bottom, 100, 24}, "#" + std::to_string(p.at(p.count - 1).frame), c.dim, end,
         11);
    text({plotL + 98, bottom, plotR - plotL - 200, 24},
         label("Selected   #", "选中帧   #") + std::to_string(s.frame), c.fg, mid, 12);

    const float tabY = bottom + 34;
    button(
        {pad, tabY, 104, row}, "profiler.passes", label("Render passes", "渲染通道"),
        [this](World &) { profiler->stages = false; }, !p.stages);
    button(
        {pad + 110, tabY, 102, row}, "profiler.stages", label("CPU stages", "CPU 阶段"),
        [this](World &) { profiler->stages = true; }, p.stages);
    if (!p.stages && width > 410)
        field(
            {w - pad - 176, tabY, 176, row}, "profiler.filter", p.filter,
            [this](std::string q) {
                profiler->filter = std::move(q);
                scroll["passes"].offset = 0;
                return true;
            },
            true, label("Filter passes", "筛选渲染通道"));
    const float titleY = tabY + row + 6, tableTop = titleY + row;
    float footer = h - 32;
    canvas.rect({0, footer, w, 32}, c.raised);
    auto status = label("Draw calls  ", "绘制调用  ") + std::to_string(s.draws) + "       " +
                  label("Instances  ", "实例  ") + std::to_string(s.instances) + "       UI  " +
                  fixed_ms(s.bytes / 1024., 1) + " KiB";
    if (!dense)
        status += "       " + label("Hierarchy  ", "层级  ") +
                  std::to_string(s.hierarchySubmitted) + " / " + std::to_string(s.hierarchyRows);
    if (s.passesTotal > s.passes.size())
        status += "      " + label("First 512 passes", "仅列前 512 个通道");
    else if (!dense && !s.gpuMs)
        status += "       " + label("No GPU timestamps", "GPU 时间戳不可用");
    text({pad, footer, width, 32}, p.exportStatus.empty() ? status : p.exportStatus, c.dim,
         ui::TextAlign::Start, 12);
    if (!p.exportStatus.empty())
        control({0, footer, w, 32}, "profiler.dismiss",
                [this](World &) { profiler->exportStatus.clear(); });
    if (footer < tableTop + 12)
        return;
    canvas.rect({0, titleY, w, row}, c.raised);
    Box table{0, tableTop, w, footer - tableTop};
    auto barCell = [&](float x, float y, float span, float fraction) {
        canvas.rect({x, y + row * .5f - 3, span, 6}, c.window, 1);
        if (fraction > 0)
            canvas.rect({x, y + row * .5f - 3, span * std::clamp(fraction, 0.f, 1.f), 6}, c.accent,
                        1);
    };
    if (p.stages) {
        using S = ui::UiStage;
        const struct {
            const char *en, *zh;
            S stage;
        } rows[] = {{"Submit (incl. present)", "渲染提交（含呈现）", S::Submit},
                    {"    Present wait", "    呈现等待", S::Present},
                    {"Input", "输入", S::Input},
                    {"Editor model", "编辑器数据同步", S::Model},
                    {"Object indexing", "对象索引", S::Index},
                    {"Layout", "布局", S::Layout},
                    {"Paint commands", "绘制命令", S::Paint},
                    {"Raster", "栅格化", S::Raster},
                    {"Texture upload", "纹理上传", S::Upload},
                    {"Composite setup", "合成准备", S::Composite},
                    {"Scene", "场景构建", S::Scene}};
        text({pad, titleY, width * .4f, row}, label("Stage", "阶段"), c.dim);
        text({pad + width * .4f, titleY, width * .15f, row}, "ms", c.dim, end);
        text({pad + width * .6f, titleY, width * .4f, row},
             label("Relative to frame budget", "相对目标帧耗时"), c.dim);
        float y = tableTop - scrolling("stages", table, row * std::size(rows));
        canvas.begin_clip(table);
        for (auto &entry : rows) {
            float time = s.stages[size_t(entry.stage)];
            text({pad, y, width * .4f, row}, label(entry.en, entry.zh), c.fg);
            text({pad + width * .4f, y, width * .15f, row}, fixed_ms(time, 3), c.fg, end);
            barCell(pad + width * .6f, y, width * .39f, time / budget);
            y += row;
        }
        canvas.end_clip();
        return;
    }
    const float tracks = dense ? 0 : width * .26f;
    const float grid = width - tracks;
    const float nameWidth = grid * .42f, cell = (grid - nameWidth) / 3;
    const std::string headers[] = {label("Pass", "通道"), label("Draws", "绘制"), "CPU (ms)",
                                   "GPU (ms)"};
    for (unsigned i = 0; i < 4; ++i) {
        Box b{i ? pad + nameWidth + cell * (i - 1) : pad, titleY, i ? cell : nameWidth, row};
        auto title = headers[i] + (p.sortColumn == i && i ? (p.descending ? "  ↓" : "  ↑") : "");
        text(b, title, b.contains(mouse) ? c.fg : c.dim, i ? end : ui::TextAlign::Start, 12);
        control(b, "profiler.sort:" + std::to_string(i), [this, i](World &) {
            auto &p = *profiler;
            p.descending = p.sortColumn == i ? !p.descending : true;
            p.sortColumn = i;
        });
    }
    if (tracks)
        text({pad + grid + 24, titleY, tracks - 24, row}, label("CPU share", "CPU 占比"), c.dim,
             ui::TextAlign::Start, 12);
    std::vector<size_t> order;
    for (size_t i = 0; i < s.passes.size(); ++i)
        if (s.passes[i].name.find(p.filter) != std::string::npos)
            order.push_back(i);
    if (p.sortColumn) {
        const auto value = [&](size_t i) {
            auto &v = s.passes[i];
            return p.sortColumn == 1   ? v.drawCalls
                   : p.sortColumn == 2 ? v.cpuNanoseconds
                                       : v.gpuNanoseconds;
        };
        std::stable_sort(order.begin(), order.end(), [&](auto a, auto b) {
            return p.descending ? value(a) > value(b) : value(a) < value(b);
        });
    }
    auto offset = scrolling("passes", table, row * order.size());
    auto range = ui::visible_range(order.size(), row, offset, table.height, 0);
    canvas.begin_clip(table);
    for (size_t i = range.first; i < range.last && i < order.size(); ++i) {
        auto &t = s.passes[order[i]];
        const auto y = tableTop + i * row - offset;
        if (i % 2 || Box{0, y, w, row}.contains(mouse))
            canvas.rect({0, y, w, row}, c.raised);
        text({pad, y, nameWidth - 4, row}, t.name, c.fg);
        const float right = pad + nameWidth;
        text({right, y, cell, row}, std::to_string(t.drawCalls), c.fg, end);
        text({right + cell, y, cell, row}, fixed_ms(t.cpuNanoseconds / 1e6, 3), c.fg, end);
        text({right + cell * 2, y, cell, row}, gpu(t.gpuNanoseconds / 1e6f), c.fg, end);
        if (tracks)
            barCell(pad + grid + 24, y, tracks - 24,
                    s.cpuMs > 0 ? t.cpuNanoseconds / (s.cpuMs * 1e6f) : 0);
    }
    if (order.empty())
        text(table, label("No matching pass", "没有匹配的通道"), c.dim, mid);
    canvas.end_clip();
}
} // namespace shinkou::editor
