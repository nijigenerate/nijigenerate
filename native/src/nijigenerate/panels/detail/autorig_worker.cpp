#include <texture_binding.hpp>
#include "autorig_worker.hpp"
#include <nijigenerate/panels/autorig.hpp>
#include <nijigenerate/core/thread_context.hpp>
#include <nijigenerate/api/mcp/task/task.hpp>
#include <stdexcept>
#include <utility>

namespace nijigenerate::panels::autorig::detail {

AutoRigWorker::AutoRigWorker(compat::SharedDelegate<void()> action) : action_(std::move(action)) {}

void AutoRigWorker::start() {
    if (worker_.joinable()) throw std::logic_error("AutoRig worker already started");
    nicxlive::core::inBeginConcurrentModelAccess();
    running_.store(true, std::memory_order_release);
    try {
        worker_ = std::jthread([this] {
            try {
                core::thread_context::ManagedThreadScope managed;
                ngInitializeAutoRigPanelModule();
                nicxlive::core::inDispatchRenderTarget = [](nicxlive::core::RenderTargetAction action) {
                    api::mcp::task::ngRunInMainThread<void>(api::mcp::task::Action{
                        [action = std::move(action)] { action(); }});
                };
                action_();
            } catch (...) {
                failure_ = std::current_exception();
            }
            running_.store(false, std::memory_order_release);
        });
    } catch (...) {
        nicxlive::core::inEndConcurrentModelAccess();
        running_.store(false, std::memory_order_release);
        throw;
    }
}

bool AutoRigWorker::isRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
}

void AutoRigWorker::join() {
    if (worker_.joinable()) {
        worker_.join();
        nicxlive::core::inEndConcurrentModelAccess();
    }
    action_ = {};
    if (failure_) std::rethrow_exception(std::exchange(failure_, {}));
}

} // namespace nijigenerate::panels::autorig::detail
