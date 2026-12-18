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

    // Leave one connection waiting in the I/O driver while two peers throw.
    workers.start(std::make_shared<RequestTask>(), [&, marker] {
        auto& task = RequestTask::current();
        asio::steady_timer timer(task.context(), 1h);
        task.await([&](auto done) {
            timer.async_wait(std::move(done));
            pending.set_value();
        });
    });
    if (waiting.wait_for(5s) != std::future_status::ready) return 1;
    workers.start(std::make_shared<RequestTask>(), [marker] { throw std::runtime_error("worker test"); });
    workers.start(std::make_shared<RequestTask>(), [marker] { throw 42; });
    workers.start(std::make_shared<RequestTask>(), [&, marker] {
        auto& task = RequestTask::current();
        if (nijigenerate::core::thread_context::ngIsMainThread()) return;
        for (int i = 0; i < 3; ++i) {
            asio::steady_timer timer(task.context(), 1ms);
            task.await([&](auto done) { timer.async_wait(std::move(done)); });
        }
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
