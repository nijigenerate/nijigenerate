#include "task.hpp"

#include <exception>
#include <mutex>
#include <utility>
#include <vector>

namespace nijigenerate::api::mcp::task {
namespace {
struct MainThreadQueue {
    std::mutex mutex;
    std::condition_variable ready;
    std::vector<Action> pending;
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

void ngMcpWaitAndProcessQueue(std::chrono::milliseconds timeout, QueueFailureHandler onFailure) {
    auto& queue = mainQueue();
    std::vector<Action> items;
    {
        std::unique_lock lock(queue.mutex);
        if (timeout > std::chrono::milliseconds::zero()) {
            queue.ready.wait_for(lock, timeout, [&] { return !queue.pending.empty(); });
        }
        items.swap(queue.pending);
    }
    // Never let a failing fire-and-forget callback strand later synchronous callers.
    std::exception_ptr failure;
    for (const auto& action : items) {
        try {
            if (action) action();
        } catch (...) {
            if (onFailure) onFailure(std::current_exception());
            else if (!failure) failure = std::current_exception();
        }
    }
    if (failure) std::rethrow_exception(failure);
}

} // namespace nijigenerate::api::mcp::task
