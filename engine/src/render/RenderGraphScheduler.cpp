#include "shinkou/render/RenderGraphScheduler.h"
#include "RenderWorkerPool.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <exception>

namespace shinkou::render {
namespace {

bool is_write_usage(ResourceUsage usage) {
    return usage == ResourceUsage::ShaderWrite || usage == ResourceUsage::StorageWrite ||
           (usage >= ResourceUsage::ColorAttachment0 && usage <= ResourceUsage::ColorAttachment7) ||
           usage == ResourceUsage::DepthStencil || usage == ResourceUsage::CopyDestination;
}

CommandResourceAccessMode default_policy(ResourceHandle, ResourceUsage usage) {
    return is_write_usage(usage) ? CommandResourceAccessMode::Exclusive
                                 : CommandResourceAccessMode::SharedRead;
}

using render_detail::default_concurrency;
using render_detail::run_group;

void set_plan_error(CommandRecordingPlan &plan, std::string *error, std::string message) {
    plan.valid = false;
    plan.error = std::move(message);
    if (error)
        *error = plan.error;
}

// Live edges arrive in producer topological order. Include callback-only passes
// in the level calculation even when they have no worker recording task.
std::vector<std::size_t> dependency_levels(
    std::size_t passCount, const std::vector<RenderGraph::PassDependency> &dependencies) {
    std::vector<std::size_t> level(passCount);
    for (const auto &edge : dependencies)
        level[edge.consumer] = std::max(level[edge.consumer], level[edge.producer] + 1);
    return level;
}

} // namespace

const CommandRecordingTask *
CommandRecordingPlan::task_for_pass(std::size_t passIndex) const noexcept {
    const auto found =
        std::find_if(tasks.begin(), tasks.end(), [passIndex](const CommandRecordingTask &task) {
            return task.passIndex == passIndex;
        });
    return found == tasks.end() ? nullptr : &*found;
}

const CommandRecordingResult *
CommandRecordingPlan::result_for_pass(std::size_t passIndex) const noexcept {
    const auto task = task_for_pass(passIndex);
    if (!task || task->recordingOrder >= results.size())
        return nullptr;
    return &results[task->recordingOrder];
}

CommandRecordingPlan RenderGraphScheduler::build(const RenderGraph &graph,
                                                 std::string *error) const {
    CommandRecordingPlan plan;
    if (error)
        error->clear();

    const auto &passes = graph.passes();
    const auto &executionOrder = graph.execution_order();
    const auto &graphBatches = graph.queue_batches();
    const std::size_t count = executionOrder.size();
    if (!passes.empty() && !graph.compiled_) {
        set_plan_error(plan, error,
                       "render graph scheduler requires a successfully compiled render graph");
        return plan;
    }
    std::vector<std::uint32_t> passToBatch(passes.size(), UINT32_MAX);
    plan.batches.reserve(graphBatches.size());
    plan.submissionOrder.reserve(count);
    for (const auto &batch : graphBatches) {
        for (const auto passIndex : batch.passIndices) {
            if (passIndex >= passes.size() || passToBatch[passIndex] != UINT32_MAX) {
                set_plan_error(plan, error,
                               "render graph scheduler received inconsistent queue batches");
                return plan;
            }
            passToBatch[passIndex] = batch.index;
            plan.submissionOrder.push_back(passIndex);
        }
        plan.batches.push_back(batch);
    }
    if (plan.submissionOrder != executionOrder) {
        set_plan_error(plan, error,
                       "render graph scheduler could not map every pass to a queue batch");
        return plan;
    }

    const auto level = dependency_levels(passes.size(), graph.compiledDependencies_);
    plan.dependencies.reserve(graph.compiledDependencies_.size());
    for (const auto &edge : graph.compiledDependencies_)
        plan.dependencies.push_back({edge.producer, edge.consumer});
    std::size_t levelCount = 0;
    for (const auto passIndex : executionOrder)
        levelCount = std::max(levelCount, level[passIndex] + 1);
    plan.levels.resize(levelCount);
    for (std::size_t index = 0; index < levelCount; ++index)
        plan.levels[index].index = static_cast<std::uint32_t>(index);

    plan.tasks.reserve(count);
    for (std::size_t order = 0; order < executionOrder.size(); ++order) {
        const auto passIndex = executionOrder[order];
        const auto &pass = passes[passIndex];
        CommandRecordingTask task;
        task.passIndex = passIndex;
        task.recordingOrder = order;
        task.dependencyLevel = static_cast<std::uint32_t>(level[passIndex]);
        task.queueBatch = passToBatch[passIndex];
        task.queue = pass.queue;
        task.passName = pass.name;
        task.reads = pass.reads;
        task.writes = pass.writes;
        task.accesses = pass.accesses;
        task.resourceLocks.reserve(pass.accesses.size());
        for (const auto access : pass.accesses) {
            task.resourceLocks.push_back(
                {access.resource, access.usage, default_policy(access.resource, access.usage)});
        }
        plan.tasks.push_back(std::move(task));
        plan.levels[level[passIndex]].passIndices.push_back(passIndex);
    }
    plan.results.resize(plan.tasks.size());
    plan.valid = true;
    return plan;
}

CommandRecordingPlan RenderGraphScheduler::prepare(const RenderGraph &graph,
                                                   ICommandRecordingExecutor &executor) const {
    return prepare(graph, executor, Options{});
}

CommandRecordingPlan RenderGraphScheduler::record_tasks(const RenderGraph &graph,
                                                        CommandRecordingPlan plan,
                                                        ICommandRecordingExecutor &executor,
                                                        const Options &options) {
    if (!plan.valid || plan.tasks.empty())
        return plan;

    const auto maxConcurrency = std::min(
        plan.tasks.size(), options.maxConcurrency ? options.maxConcurrency : default_concurrency());
    const auto record = [&](std::size_t taskIndex) {
        const auto &task = plan.tasks[taskIndex];
        auto &result = plan.results[taskIndex];
        try {
            result = executor.record(task);
            if (result.status == CommandRecordingStatus::Pending) {
                result.status = CommandRecordingStatus::Failed;
                result.diagnostic = "recording executor returned Pending";
            }
        } catch (const std::exception &exception) {
            result = {CommandRecordingStatus::Failed,
                      std::string("recording executor threw: ") + exception.what(), {}};
        } catch (...) {
            result = {CommandRecordingStatus::Failed,
                      "recording executor threw an unknown exception", {}};
        }
    };

    std::vector<std::size_t> taskByPass(graph.passes().size());
    for (std::size_t index = 0; index < plan.tasks.size(); ++index)
        taskByPass[plan.tasks[index].passIndex] = index;

    // Compiled levels already serialize write hazards. Only a custom exclusive
    // read can add a conflict. Split those groups before dispatch so no job
    // holds a mutex while executing a callback or helping a nested wait.
    struct Claim {
        std::size_t group{};
        bool exclusive{};
    };
    std::vector<Claim> claims;
    std::size_t group = 0;
    bool stop = false;
    for (const auto &level : plan.levels) {
        if (stop)
            break;
        const auto &pending = level.passIndices;
        bool exclusiveReads = false;
        if (options.resourcePolicy) {
            for (const auto passIndex : pending) {
                const auto taskIndex = taskByPass[passIndex];
                auto &result = plan.results[taskIndex];
                try {
                    for (auto &lock : plan.tasks[taskIndex].resourceLocks) {
                        lock.mode = options.resourcePolicy(lock.resource, lock.usage);
                        if (lock.mode == CommandResourceAccessMode::MainThreadOnly) {
                            result = {CommandRecordingStatus::Fallback,
                                      "resource policy requires main-thread recording", {}};
                            break;
                        }
                        if (lock.mode == CommandResourceAccessMode::Exclusive &&
                            !is_write_usage(lock.usage))
                            exclusiveReads = true;
                    }
                } catch (const std::exception &exception) {
                    result = {CommandRecordingStatus::Failed,
                              std::string("resource policy threw: ") + exception.what(), {}};
                } catch (...) {
                    result = {CommandRecordingStatus::Failed,
                              "resource policy threw an unknown exception", {}};
                }
                if (result.status != CommandRecordingStatus::Pending) {
                    plan.usedFallback = true;
                    stop = true;
                    break;
                }
            }
        }

        const auto record_at = [&](std::size_t i) { record(taskByPass[pending[i]]); };
        for (std::size_t offset = 0; offset < pending.size() && !stop; offset += maxConcurrency) {
            const auto end = std::min(pending.size(), offset + maxConcurrency);
            if (!exclusiveReads || end - offset == 1) {
                run_group(options.jobs, offset, end, record_at);
            } else {
                if (claims.empty())
                    claims.resize(graph.resources_.size());
                const auto compatible = [&](std::size_t i) {
                    // Pass accesses are unique. On conflict even the partial
                    // claims expire when the next group starts.
                    for (const auto &lock : plan.tasks[taskByPass[pending[i]]].resourceLocks) {
                        auto &claim = claims[graph.resourceIndices_.at(lock.resource.id)];
                        const bool exclusive = lock.mode == CommandResourceAccessMode::Exclusive;
                        if (claim.group == group && (exclusive || claim.exclusive))
                            return false;
                        claim = {group, exclusive};
                    }
                    return true;
                };
                for (auto first = offset; first < end;) {
                    ++group;
                    auto last = first;
                    while (last < end && compatible(last))
                        ++last;
                    run_group(options.jobs, first, last, record_at);
                    first = last;
                }
            }
            for (std::size_t i = offset; i < end; ++i) {
                const auto &result = plan.results[taskByPass[pending[i]]];
                if (result.status != CommandRecordingStatus::Recorded) {
                    plan.usedFallback = true;
                    stop = true;
                }
            }
        }
    }

    if (stop) {
        for (std::size_t index = 0; index < plan.results.size(); ++index) {
            if (plan.results[index].status == CommandRecordingStatus::Pending) {
                plan.results[index] = {CommandRecordingStatus::Fallback,
                                       "not dispatched after an earlier recording failure",
                                       {}};
            }
        }
    }
    for (std::size_t index = 0; index < plan.results.size(); ++index) {
        if (plan.results[index].status == CommandRecordingStatus::Failed ||
            plan.results[index].status == CommandRecordingStatus::Fallback) {
            plan.fallbackPassIndices.push_back(plan.tasks[index].passIndex);
        }
    }
    return plan;
}

CommandRecordingPlan RenderGraphScheduler::prepare(const RenderGraph &graph,
                                                   ICommandRecordingExecutor &executor,
                                                   const Options &options) const {
    return record_tasks(graph, build(graph), executor, options);
}

bool RenderGraphScheduler::prepare_recorders(RenderGraph &graph,
                                              std::vector<RecordedPass> &recorded,
                                              jobs::JobSystem *recordingJobs) {
    // The graph owns all metadata until replay. A compact permutation is
    // enough to record by dependency level and replay in submission order.
    const auto &order = graph.executionOrder_;
    const auto &passes = graph.passes_;
    const auto active = [&](std::size_t index) { return bool(passes[index].recordCommands); };
    const auto count = static_cast<std::size_t>(std::count_if(order.begin(), order.end(), active));
    if (!count) return true;
    recorded.resize(count);
    auto &diagnostics = graph.diagnostics_;
    struct Work {
        std::size_t pass, slot;
    };
    const auto invoke = [&](Work work, std::string &failure) {
        const auto &pass = passes[work.pass];
        const RenderPassContext context{pass.name, pass.reads, pass.writes, pass.accesses, pass.queue};
        auto &result = recorded[work.slot];
        result.index = work.pass;
        auto &commands = result.commands;
        try {
            pass.recordCommands(commands, context);
            if (!commands.validate(context, failure, &graph) && failure.empty())
                failure = "invalid recorded commands";
        } catch (const std::exception &exception) {
            failure = std::string("recording executor threw: ") + exception.what();
        } catch (...) {
            failure = "recording executor threw an unknown exception";
        }
    };
    const auto finish = [&](Work work, const std::string &failure) {
        if (failure.empty()) {
            ++diagnostics.recordedPassCount;
            diagnostics.recordedCommandCount += recorded[work.slot].commands.size();
        } else if (!diagnostics.executionFailed) {
            diagnostics.executionFailed = true;
            diagnostics.failedPassIndex = work.pass;
            diagnostics.lastError = "render pass '" + passes[work.pass].name +
                                    "' recording failed: " + failure;
        }
    };
    if (count == 1) {
        const Work work{*std::find_if(order.begin(), order.end(), active), 0};
        std::string failure;
        invoke(work, failure);
        finish(work, failure);
        return !diagnostics.executionFailed;
    }

    // Include callback-only passes when propagating levels. A stable counting
    // sort avoids one allocation per level, even on long serial chains.
    const auto level = dependency_levels(passes.size(), graph.compiledDependencies_);
    std::vector<std::size_t> start(order.size() + 1);
    std::size_t levels = 0;
    for (const auto index : order) {
        if (!active(index)) continue;
        ++start[level[index]];
        levels = std::max(levels, level[index] + 1);
    }
    for (std::size_t i = 1; i <= levels; ++i)
        start[i] += start[i - 1];
    std::vector<Work> work(count);
    auto slot = count;
    for (auto i = order.rbegin(); i != order.rend(); ++i)
        if (active(*i))
            work[--start[level[*i]]] = {*i, --slot};

    std::array<std::string, 8> failures;
    const auto width = std::min(default_concurrency(), failures.size());
    for (std::size_t i = 0; i < levels; ++i) {
        for (auto first = start[i]; first < start[i + 1]; first += width) {
            const auto end = std::min(first + width, start[i + 1]);
            run_group(recordingJobs, first, end, [&](std::size_t j) {
                invoke(work[j], failures[j - first]);
            });
            // Account for all completed peers, then cancel remaining groups.
            for (auto j = first; j < end; ++j)
                finish(work[j], failures[j - first]);
            if (diagnostics.executionFailed) return false;
        }
    }
    return true;
}

} // namespace shinkou::render
