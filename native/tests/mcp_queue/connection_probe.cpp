#include <nijigenerate/api/mcp/http_task_runtime.hpp>

#include <chrono>
#include <cstdio>
#include <future>
#include <stdexcept>

using namespace nijigenerate::api::mcp::http_transport::detail;
using namespace std::chrono_literals;

int main() {
    nijigenerate::core::thread_context::ngRegisterMainThread();
    asio::io_context listener;
    std::promise<void> pending, completed;
    auto waiting = pending.get_future();
    auto success = completed.get_future();
    auto marker = std::make_shared<int>(0);
    std::weak_ptr<int> lifetime = marker;
    SourceTaskScheduler workers(listener);

    // A session keeps its worker across requests, even when a request throws.
    // A second session must make progress while the first is blocked.
    std::promise<void> gate, parallel, finished;
    auto resume = gate.get_future().share();
    auto independent = parallel.get_future();
    auto drained = finished.get_future();
    std::thread::id sessionThread;
    int sequence = 0;
    workers.submit("one", [&] {
        sessionThread = std::this_thread::get_id();
        if (resume.wait_for(5s) != std::future_status::ready) return;
        ++sequence;
        throw 42;
    });
    workers.submit("two", [&] {
        parallel.set_value();
        RequestTask::current().retire();
    });
    for (int i = 1; i <= 32; ++i) {
        if (!workers.submit("one", [&, i] {
            if (sessionThread != std::this_thread::get_id() || sequence != i) return;
            ++sequence;
            if (i == 32) {
                RequestTask::current().retire();
                finished.set_value();
            }
        })) return 5;
    }
    if (independent.wait_for(5s) != std::future_status::ready) return 6;
    gate.set_value();
    if (drained.wait_for(5s) != std::future_status::ready) return 7;

    // Shutdown must wake an outstanding stop-aware subscription and release
    // its captured state. Neither exception class may affect other workers.
    workers.submit({}, [&, marker] {
        std::mutex mutex;
        std::condition_variable_any ready;
        std::unique_lock lock(mutex);
        pending.set_value();
        ready.wait(lock, RequestTask::current().stopToken(), [] { return false; });
    });
    if (waiting.wait_for(5s) != std::future_status::ready) return 1;
    workers.submit({}, [marker] { throw std::runtime_error("worker test"); });
    workers.submit({}, [marker] { throw 42; });
    workers.submit({}, [&, marker] {
        if (nijigenerate::core::thread_context::ngIsMainThread()) return;
        completed.set_value();
    });
    marker.reset();
    if (success.wait_for(5s) != std::future_status::ready) return 2;
    workers.reap();
    if (lifetime.expired()) return 3;
    workers.shutdown();
    if (!lifetime.expired()) return 4;
    std::puts("HTTP workers completed, interrupted and joined");
}
