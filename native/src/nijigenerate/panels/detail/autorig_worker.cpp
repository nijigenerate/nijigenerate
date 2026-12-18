#include "autorig_worker.hpp"
#include <nijigenerate/panels/autorig.hpp>
#include <nijigenerate/core/thread_context.hpp>
#include <stdexcept>
#include <utility>

namespace nijigenerate::panels::autorig::detail {

AutoRigWorker::AutoRigWorker(compat::SharedDelegate<void()> action) : action_(std::move(action)) {}

void AutoRigWorker::start() {
    if (worker_.joinable()) throw std::logic_error("AutoRig worker already started");
    running_.store(true, std::memory_order_release);
    try {
        worker_ = std::jthread([this] {
            try {
                core::thread_context::ManagedThreadScope managed;
                ngInitializeAutoRigPanelModule();
                action_();
            } catch (...) {
                failure_ = std::current_exception();
            }
            running_.store(false, std::memory_order_release);
        });
    } catch (...) {
        running_.store(false, std::memory_order_release);
        throw;
    }
}

bool AutoRigWorker::isRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
}

void AutoRigWorker::join() {
    if (worker_.joinable()) worker_.join();
    action_ = {};
    if (failure_) std::rethrow_exception(std::exchange(failure_, {}));
}

} // namespace nijigenerate::panels::autorig::detail
