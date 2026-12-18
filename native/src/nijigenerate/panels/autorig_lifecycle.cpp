#include <nijigenerate/autorig/worker_model.hpp>
#include <nijigenerate/api/mcp/resource_listing.hpp>
#include <nijigenerate/compat/scope_exit.hpp>
// Original panels/autorig.d worker lifecycle; BSD-2-Clause.
#include "autorig.hpp"
#include "detail/autorig_worker.hpp"
#include <nijigenerate/api/mcp/task.hpp>
#include <nijigenerate/compat/native_access_fault.hpp>
#include <nijigenerate/core/background_failure.hpp>
#include <chrono>
#include <nijigenerate/project.hpp>
#include <nijigenerate/autorig/deterministic/native.hpp>
#include <nijigenerate/utils/crashdump.hpp>
#include <compat/source_allocator.hpp>

namespace nijigenerate::panels::autorig {

void AutoRigPanel::releaseWorker(std::exception_ptr failure) {
    if (failure) {
        failedWorkerRun = activeRun;
        workerError = core::ngReportBackgroundFailure("AutoRig", failure);
        lastError = workerError;
    }
    worker.reset();
    activeRun.reset();
    ::nijigenerate::autorig::modelOnWorker = false;
    api::mcp::resource_listing::ngClearRigResources();
    api::mcp::task::ngMcpSetExternalCommandsBlocked(false);
    restoreDriverState();
}

void AutoRigPanel::finishWorker() {
    [[maybe_unused]] const auto owner = weak_from_this().lock();
    if (!worker || worker->isRunning()) return;
    std::exception_ptr failure;
    try {
        worker->join();
    } catch (...) {
        failure = std::current_exception();
    }
    releaseWorker(failure);
}

bool AutoRigPanel::startRun(
        std::shared_ptr<::nijigenerate::autorig::workflow::AutoRigWorkflowRun> run,
        compat::RetainedStringSlice stepId, bool force,
        std::optional<::nijigenerate::autorig::framework::AutoRigScopedPlan> scopedPlan,
        ::nijigenerate::autorig::framework::Text taskId) {
    const auto owner = shared_from_this();
    finishWorker();
    if (worker) return false;
    lastError.reset();
    if (failedWorkerRun.lock() == run) {
        failedWorkerRun.reset();
        workerError.reset();
    }
    activeRun = run;
    try {
        const auto puppet = project::incActivePuppet();
        controlledRoot = puppet ? compat::ngRequireObject(puppet->root)->getUUID() : 0;
        previousDriversEnabled = puppet && puppet->enableDrivers;
        if (puppet) puppet->enableDrivers = false;
        using WorkerAllocator = nicxlive::core::d_runtime::SourceAllocator<detail::AutoRigWorker>;
        worker = std::allocate_shared<detail::AutoRigWorker>(WorkerAllocator{},
            [owner, run, stepId, force, scopedPlan = std::move(scopedPlan), taskId = std::move(taskId)] {
                utils::crashdump::installNativeCrashDumpThreadHandler();
                ::nijigenerate::autorig::rigWorker = true;
                compat::ngRunWithScopeExit([&] {
                    if (scopedPlan) {
                        auto report = run->execute(*scopedPlan);
                        const std::lock_guard lock(owner->stateMonitor);
                        owner->scopedResultRun = run->id();
                        owner->scopedResult = std::move(report);
                    } else if (!taskId.empty()) run->session()->execute(taskId, force);
                    else if (!stepId.empty()) run->executeStep(stepId.retainedString(), true);
                    else run->execute(force);
                }, [] { ::nijigenerate::autorig::ngFinishRigEdit(); });
            });
        api::mcp::task::ngMcpSetExternalCommandsBlocked(true);
        worker->start();
        return true;
    } catch (...) {
        releaseWorker(std::current_exception());
        return false;
    }
}

void AutoRigPanel::stop() {
    [[maybe_unused]] const auto owner = weak_from_this().lock();
    if (worker) {
        try {
            if (activeRun) activeRun->cancel();
        } catch (...) {
            core::ngReportBackgroundFailure("AutoRig cancellation", std::current_exception());
        }
        // A queued status request may itself observe completion and release the worker.
        while (worker && worker->isRunning()) {
            api::mcp::task::ngMcpWaitAndProcessQueue(std::chrono::milliseconds(5),
                [](std::exception_ptr error) noexcept { core::ngReportBackgroundFailure("UI action", error); });
        }
        finishWorker();
    }
    try {
        if (workflows) workflows->disposeAll();
    } catch (...) {
        core::ngReportBackgroundFailure("AutoRig workflow disposal", std::current_exception());
    }
    ::nijigenerate::autorig::deterministic::native::ngRigForgetNativeSession();
    failedWorkerRun.reset();
    workerError.reset();
    runs = {};
    inputDrafts = {};
    inputObserved = {};
    inputTextCache = {};
    contextDrafts = {};
    materialDrafts = {};
    reviewDrafts = {};
    evidenceTrees = {};
    evidenceNodeIndex.reset();
    resourceSummaries = {};
    handoffTargets = {};
    workflowOptionsDrafts = {};
}

} // namespace nijigenerate::panels::autorig
