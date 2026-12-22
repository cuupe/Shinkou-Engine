#include "shinkou/render/RenderGraphScheduler.h"
#include <algorithm>
#include <exception>
#include <limits>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>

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

std::size_t default_concurrency() {
    const auto hardware = std::thread::hardware_concurrency();
    return hardware == 0 ? 1u : std::min<std::size_t>(8, hardware);
}

void set_plan_error(CommandRecordingPlan &plan, std::string *error, std::string message) {
    plan.valid = false;
    plan.error = std::move(message);
    if (error)
        *error = plan.error;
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
        plan.batches.push_back({batch.index, batch.queue, batch.passIndices, batch.waitBatches});
    }
    if (plan.submissionOrder != executionOrder) {
        set_plan_error(plan, error,
                       "render graph scheduler could not map every pass to a queue batch");
        return plan;
    }

    // The compiler emits live edges in producer topological order. This keeps
    // recording hazards and explicit stage boundaries identical to submission.
    std::vector<std::size_t> level(passes.size(), 0);
    plan.dependencies.reserve(graph.compiledDependencies_.size());
    for (const auto &edge : graph.compiledDependencies_) {
        level[edge.consumer] = std::max(level[edge.consumer], level[edge.producer] + 1);
        plan.dependencies.push_back({edge.producer, edge.consumer});
    }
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

CommandRecordingPlan RenderGraphScheduler::prepare(const RenderGraph &graph,
                                                   ICommandRecordingExecutor &executor,
                                                   const Options &options) const {
    CommandRecordingPlan plan = build(graph);
    if (!plan.valid || plan.tasks.empty())
        return plan;

    const auto maxConcurrency = std::min(
        plan.tasks.size(), options.maxConcurrency ? options.maxConcurrency : default_concurrency());
    // By construction the only simultaneous accesses to one resource within
    // a level are reads. Only a custom policy can require stronger locking.
    std::unordered_map<std::uint32_t, std::shared_mutex> resourceMutexes;
    const auto record = [&](std::size_t taskIndex, bool lockResources) {
        const auto &task = plan.tasks[taskIndex];
        auto &result = plan.results[taskIndex];
        try {
            if (lockResources) {
                auto locks = task.resourceLocks;
                // The graph validates unique IDs per pass. A stable lock order
                // prevents deadlock when a policy makes shared reads exclusive.
                std::sort(locks.begin(), locks.end(), [](const auto &left, const auto &right) {
                    return left.resource.id < right.resource.id;
                });
                std::vector<std::shared_lock<std::shared_mutex>> shared;
                std::vector<std::unique_lock<std::shared_mutex>> exclusive;
                for (const auto &lock : locks) {
                    auto &mutex = resourceMutexes.at(lock.resource.id);
                    if (lock.mode == CommandResourceAccessMode::Exclusive)
                        exclusive.emplace_back(mutex);
                    else
                        shared.emplace_back(mutex);
                }
                result = executor.record(task);
            } else {
                result = executor.record(task);
            }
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

    std::vector<std::size_t> taskByPass(graph.passes().size(),
                                        std::numeric_limits<std::size_t>::max());
    for (std::size_t index = 0; index < plan.tasks.size(); ++index)
        taskByPass[plan.tasks[index].passIndex] = index;

    std::vector<std::thread> workers;
    bool stop = false;
    for (const auto &level : plan.levels) {
        if (stop)
            break;
        const auto &pending = level.passIndices;
        const bool lockResources =
            options.resourcePolicy && maxConcurrency > 1 && pending.size() > 1;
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
                        if (lockResources)
                            resourceMutexes.try_emplace(lock.resource.id);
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

        for (std::size_t offset = 0; offset < pending.size() && !stop; offset += maxConcurrency) {
            const auto end = std::min(pending.size(), offset + maxConcurrency);
            workers.clear();
            const bool parallel = end - offset > 1;
            if (parallel)
                workers.reserve(end - offset);
            std::size_t position = offset;
            // Parallel groups normally record entirely on workers. If a thread
            // cannot be started, complete only undispatched tasks inline and
            // still join each worker that was started successfully.
            for (; parallel && position < end; ++position) {
                try {
                    workers.emplace_back(record, taskByPass[pending[position]], lockResources);
                } catch (...) {
                    break;
                }
            }
            for (; position < end; ++position)
                record(taskByPass[pending[position]], lockResources);
            for (auto &worker : workers)
                worker.join();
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

} // namespace shinkou::render
