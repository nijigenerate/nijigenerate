#include "task.hpp"

#include <exception>
#include <mutex>
#include <utility>
#include <deque>

namespace nijigenerate::api::mcp::task {
namespace {
struct MainThreadQueue {
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<Action> pending;
};

MainThreadQueue& mainQueue() {
    static MainThreadQueue queue;
    return queue;
}

thread_local bool externalCommandsBlocked = false;
} // namespace

void ngMcpSetExternalCommandsBlocked(bool blocked) {
    externalCommandsBlocked = blocked;
}

bool ngMcpExternalCommandsBlocked() {
    return externalCommandsBlocked;
}

void ngMcpInitTask() {
    (void)mainQueue();
}

void ngMcpEnqueueAction(Action action) {
    auto& queue = mainQueue();
    {
        const std::lock_guard lock(queue.mutex);
        queue.pending.push_back(std::move(action));
    }
    queue.ready.notify_one();
}

void ngMcpProcessQueue() {
    ngMcpWaitAndProcessQueue(std::chrono::milliseconds::zero());
}

static void processQueue(std::chrono::milliseconds timeout, QueueFailureHandler onFailure, bool frame) {
    auto& queue = mainQueue();
    std::size_t remaining;
    {
        std::unique_lock lock(queue.mutex);
        if (timeout > std::chrono::milliseconds::zero()) {
            queue.ready.wait_for(lock, timeout, [&] { return !queue.pending.empty(); });
        }
        remaining = queue.pending.size();
    }
    // Never let a failing fire-and-forget callback strand later synchronous callers.
    std::exception_ptr failure;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
    if (frame && remaining > 8) remaining = 8;
    while (remaining) {
        Action action;
        {
            const std::lock_guard lock(queue.mutex);
            if (queue.pending.empty()) break;
            action = std::move(queue.pending.front());
            queue.pending.pop_front();
        }
        --remaining;
        try {
            if (action) action();
        } catch (...) {
            if (onFailure) onFailure(std::current_exception());
            else if (!failure) failure = std::current_exception();
        }
        if (frame && std::chrono::steady_clock::now() >= deadline) break;
    }
    if (failure) std::rethrow_exception(failure);
}

void ngMcpWaitAndProcessQueue(std::chrono::milliseconds timeout, QueueFailureHandler onFailure) {
    processQueue(timeout, onFailure, false);
}

void ngMcpProcessFrame(QueueFailureHandler onFailure) {
    processQueue(std::chrono::milliseconds::zero(), onFailure, true);
}

} // namespace nijigenerate::api::mcp::task
