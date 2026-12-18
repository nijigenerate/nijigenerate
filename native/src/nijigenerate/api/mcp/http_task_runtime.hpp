#pragma once
// A listener owns a bounded set of cancellable connection workers.
#include <stop_token>
#include <thread>
#include <nijigenerate/core/thread_context.hpp>
#include <nijigenerate/compat/assert_error.hpp>
#include <nijigenerate/compat/throwable.hpp>
#include <nijigenerate/compat/scope_exit.hpp>
#include <boost/asio.hpp>
#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <iterator>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace nijigenerate::api::mcp::http_transport::detail {
namespace asio = boost::asio;
using Error = boost::system::error_code;
class RequestTask;

enum class SourceLogLevel { trace, debugV, debug_, diagnostic, info, warn, error, critical, fatal, none };
enum class SourceLogFormat { plain, thread, threadTime };
void ngSetSourceLogLevel(SourceLogLevel level);
SourceLogLevel ngGetSourceLogLevel();
void ngSetSourceLogFormat(SourceLogFormat diagnostic, SourceLogFormat info = SourceLogFormat::plain);

// A synchronous borrowed writer; neither the logger nor the message may retain it.
class SourceLogSink {
    const void* context_;
    void (*put_)(const void*, std::string_view);
public:
    SourceLogSink(const void* context, void (*put)(const void*, std::string_view))
        : context_(context), put_(put) {}
    void operator()(std::string_view text) const { put_(context_, text); }
    void put(std::string_view text) const { (*this)(text); }
};

// Both callbacks finish before this call returns. Preparation is gated by the
// same default logger and precedes beginLine, matching the source log entry.
void ngSourceLogPrepared(SourceLogLevel level, void* context,
    void (*prepare)(void*), void (*emit)(void*, SourceLogSink));

template<class Prepare>
void ngSourceLog(SourceLogLevel level, Prepare&& prepare) {
    using Message = std::remove_cvref_t<std::invoke_result_t<Prepare&>>;
    struct State {
        Prepare& prepare;
        std::optional<Message> message;
    } state{prepare, std::nullopt};
    ngSourceLogPrepared(level, &state,
        [](void* context) {
            auto& state = *static_cast<State*>(context);
            state.message.emplace(std::invoke(state.prepare));
        },
        [](void* context, SourceLogSink sink) {
            auto& state = *static_cast<State*>(context);
            std::invoke(*state.message, sink);
        });
}
enum class SourceTaskExit { exited, outOfWaiters, idle, timeout };

// The selected driver's waiter count comes from actual registered operations.
// Callback ownership, completion and cancellation define each registration;
// suspended tasks and open descriptors alone are not native waiters.
struct SourceNativeWaitRegistry { std::atomic_size_t pending{0}; };
class SourceNativeWait {
    std::shared_ptr<SourceNativeWaitRegistry> registry_;
    std::atomic_bool active_{true};
public:
    explicit SourceNativeWait(std::shared_ptr<SourceNativeWaitRegistry> registry)
        : registry_(std::move(registry)) { ++registry_->pending; }
    ~SourceNativeWait() { complete(); }
    SourceNativeWait(const SourceNativeWait&) = delete;
    SourceNativeWait& operator=(const SourceNativeWait&) = delete;
    void complete() noexcept {
        if (active_.exchange(false)) --registry_->pending;
    }
};

class SourceTaskScheduler {
    struct Worker {
        std::shared_ptr<RequestTask> task;
        std::jthread thread;
    };
    asio::io_context& loop_;
    // Only the listener thread changes the worker list, including during shutdown.
    std::vector<std::unique_ptr<Worker>> workers_;
    bool exit_ = false;
    std::shared_ptr<SourceNativeWaitRegistry> nativeWaits_ = std::make_shared<SourceNativeWaitRegistry>();
    SourceTaskExit processEvents(bool block);
public:
    explicit SourceTaskScheduler(asio::io_context& loop) : loop_(loop) {}
    ~SourceTaskScheduler() { shutdown(); }
    SourceTaskScheduler(const SourceTaskScheduler&) = delete;
    SourceTaskScheduler& operator=(const SourceTaskScheduler&) = delete;
    void requestExit() noexcept { exit_ = true; }
    void clearExit() noexcept { exit_ = false; }
    void start(std::shared_ptr<RequestTask> task, std::function<void()> body);
    void reap();
    void shutdown() noexcept;
    SourceTaskExit process() { return processEvents(false); }
    SourceTaskExit waitAndProcess() { return processEvents(true); }
    std::shared_ptr<SourceNativeWait> beginNativeWait() {
        return std::make_shared<SourceNativeWait>(nativeWaits_);
    }
    template<class Handler> auto trackNativeCompletion(Handler&& handler) {
        return [registration = beginNativeWait(), handler = std::forward<Handler>(handler)]
            (auto&&... arguments) mutable {
                registration->complete();
                std::invoke(handler, std::forward<decltype(arguments)>(arguments)...);
            };
    }
};

bool sourceTaskGlobalExitRequested() noexcept;
bool sourceTaskDriverExitRequested() noexcept;

class SourceTaskInterrupt : public compat::ThrowableException {
public:
    SourceTaskInterrupt() : ThrowableException(
        compat::RetainedString::fromStaticLiteral("Task interrupted."),
        compat::RetainedString::fromStaticLiteral("vibe/core/task.d"), 291) {}
    std::string_view ngThrowableTypeName() const noexcept override { return "vibe.core.task.InterruptException"; }
};

// The socket and all of its asynchronous completions have one owning thread.
// A stop request wakes run_one even if the peer never supplies another byte.
class RequestTask final {
    friend class SourceTaskScheduler;
    asio::io_context loop_;
    std::stop_token stop_;
    std::atomic_bool finished_{false};
    inline static thread_local RequestTask* current_ = nullptr;
public:
    enum class AwaitKind { native, socketWrite };
    static RequestTask& current() {
        if (!current_) throw std::logic_error("HTTP operation outside a connection worker");
        return *current_;
    }
    static RequestTask* currentOrNull() noexcept { return current_; }
    std::stop_token stopToken() const noexcept { return stop_; }
    asio::io_context& context() noexcept { return loop_; }

    template<class Start> void await(Start&& start, AwaitKind kind = AwaitKind::native) {
        struct WaitState {
            Error completion;
            bool fired = false;
            asio::cancellation_signal cancellation;
        };
        if (loop_.stopped()) loop_.restart();
        if (stop_.stop_requested()) throw SourceTaskInterrupt();
        const auto state = std::make_shared<WaitState>();
        compat::ngRunWithScopeExit([&] {
            start(asio::bind_cancellation_slot(state->cancellation.slot(), [state](Error error) {
                state->completion = error;
                state->fired = true;
            }));
            while (!state->fired) {
                if (stop_.stop_requested() || !loop_.run_one()) throw SourceTaskInterrupt();
            }
            if (state->completion) failWait(state->completion, kind);
        }, [&] {
            if (!state->fired) state->cancellation.emit(asio::cancellation_type::all);
        });
    }
private:
    static void failWait(Error error, AwaitKind kind);
};
}
