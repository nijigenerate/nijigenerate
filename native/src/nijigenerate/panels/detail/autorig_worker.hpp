#pragma once

#include <nijigenerate/compat/shared_delegate.hpp>
#include <atomic>
#include <exception>
#include <thread>

namespace nijigenerate::panels::autorig::detail {

// Owned by the UI. The worker records its exception and the UI observes it at join.
class AutoRigWorker final {
    compat::SharedDelegate<void()> action_;
    std::exception_ptr failure_;
    std::atomic<bool> running_{false};
    std::jthread worker_;
public:
    explicit AutoRigWorker(compat::SharedDelegate<void()> action);
    AutoRigWorker(const AutoRigWorker&) = delete;
    AutoRigWorker& operator=(const AutoRigWorker&) = delete;
    void start();
    bool isRunning() const noexcept;
    void join();
};

} // namespace nijigenerate::panels::autorig::detail
