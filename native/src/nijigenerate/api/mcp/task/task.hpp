#pragma once

#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <type_traits>
#include <utility>
#include <nijigenerate/compat/shared_delegate.hpp>
#include <nijigenerate/core/thread_context.hpp>
#include <compat/source_allocator.hpp>

namespace nijigenerate::api::mcp::task {

// Copies retain callable identity and its closure environment. Reassigning the
// caller's descriptor must not replace a function already stored in the queue.
template<class T>
class MainThreadAction {
    compat::SharedDelegate<T()> callable_;
public:
    MainThreadAction() noexcept = default;
    MainThreadAction(std::nullptr_t) noexcept {}
    explicit MainThreadAction(std::function<T()> callable)
        : callable_(std::move(callable)) {}
    template<class Callable>
        requires (!std::is_same_v<std::remove_cvref_t<Callable>, MainThreadAction> &&
            !std::is_same_v<std::remove_cvref_t<Callable>, std::function<T()>> &&
            !std::is_same_v<std::remove_cvref_t<Callable>, compat::SharedDelegate<T()>> &&
            std::is_invocable_r_v<T, std::decay_t<Callable>&>)
    explicit MainThreadAction(Callable&& callable)
        : callable_(std::forward<Callable>(callable)) {}
    template<class Callable>
        requires(std::is_same_v<std::remove_cvref_t<Callable>, compat::SharedDelegate<T()>>)
    explicit MainThreadAction(Callable&& callable) : callable_(std::forward<Callable>(callable)) {}
    MainThreadAction(const MainThreadAction&) noexcept = default;
    MainThreadAction& operator=(const MainThreadAction&) noexcept = default;
    MainThreadAction(MainThreadAction&& other) noexcept : callable_(other.callable_) {}
    MainThreadAction& operator=(MainThreadAction&& other) noexcept {
        callable_ = other.callable_;
        return *this;
    }
    explicit operator bool() const noexcept { return static_cast<bool>(callable_); }
    void reset() noexcept { callable_ = {}; }
    T operator()() const { return callable_(); }
};
using Action = MainThreadAction<void>;

void ngMcpSetExternalCommandsBlocked(bool blocked);
bool ngMcpExternalCommandsBlocked();
void ngMcpInitTask();
void ngMcpEnqueueAction(Action action);
void ngMcpProcessQueue();
using QueueFailureHandler = void (*)(std::exception_ptr) noexcept;
void ngMcpProcessFrame(QueueFailureHandler onFailure);
void ngMcpWaitAndProcessQueue(std::chrono::milliseconds timeout, QueueFailureHandler onFailure = nullptr);

namespace detail {
template<class T> T initialValue() {
    if constexpr(std::is_void_v<T>) return;
    else if constexpr(std::is_floating_point_v<T>) return std::numeric_limits<T>::quiet_NaN();
    else if constexpr(std::is_same_v<T,char32_t>) return static_cast<T>(0xffffu);
    else if constexpr(std::is_same_v<T,char> || std::is_same_v<T,char16_t>)
        return static_cast<T>(~0u);
    else return T{};
}
template<class T> struct MainThreadResult { T result=initialValue<T>(); };
template<> struct MainThreadResult<void> {};
template<class T> struct MainThreadWait {
    std::mutex mutex;
    std::condition_variable condition;
    bool done = false;
    std::exception_ptr captured;
    MainThreadResult<T> value;
};
}

template<class T>
T ngRunInMainThread(MainThreadAction<T> action) {
    if (!action) return detail::initialValue<T>();
    // Nested dispatch from the UI must not wait for its own event loop.
    if (core::thread_context::ngIsMainThread()) return action();

    auto state = std::allocate_shared<detail::MainThreadWait<T>>(
        nicxlive::core::d_runtime::SourceAllocator<detail::MainThreadWait<T>>{});
    ngMcpEnqueueAction(Action([state, action] {
        try {
            if constexpr (std::is_void_v<T>) action();
            else state->value.result = action();
        } catch (...) {
            state->captured = std::current_exception();
        }
        // Publish either the value or the exception before waking the worker.
        {
            const std::lock_guard lock(state->mutex);
            state->done = true;
        }
        state->condition.notify_one();
    }));
    std::unique_lock lock(state->mutex);
    state->condition.wait(lock, [&] { return state->done; });
    if (state->captured) std::rethrow_exception(state->captured);
    if constexpr (!std::is_void_v<T>) return std::move(state->value.result);
}

} // namespace nijigenerate::api::mcp::task
