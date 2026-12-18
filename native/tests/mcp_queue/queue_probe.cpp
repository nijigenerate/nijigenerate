#include <nijigenerate/api/mcp/task.hpp>
#include <nijigenerate/core/thread_context.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

using namespace nijigenerate::api::mcp::task;
namespace threads = nijigenerate::core::thread_context;

int main() {
    threads::ngRegisterMainThread();
    ngMcpInitTask();
    static int errors = 0;
    bool continued = false;
    ngMcpEnqueueAction(Action([] { throw std::runtime_error("asynchronous callback"); }));
    ngMcpEnqueueAction(Action([] { throw 17; }));
    ngMcpEnqueueAction(Action([&] { continued = true; }));
    ngMcpWaitAndProcessQueue(std::chrono::milliseconds::zero(), [](std::exception_ptr error) noexcept {
        if (error) ++errors;
    });
    if (errors != 2 || !continued) {
        std::fputs("UI queue must report both callback failures and execute the next action\n", stderr);
        return 1;
    }
    int order = 0;
    for (int i = 0; i < 17; ++i) {
        ngMcpEnqueueAction(Action([&, i] { if (i == order) ++order; }));
    }
    ngMcpProcessFrame(nullptr);
    if (order < 1 || order > 8) return 2;
    ngMcpProcessQueue();
    if (order != 17) return 3;

    constexpr int workerCount = 8;
    constexpr int requests = 64;
    std::atomic<int> remaining{workerCount};
    std::atomic<int> failures{};
    int processed = 0;
    auto lifetime = std::make_shared<int>(42);
    std::weak_ptr<int> retained = lifetime;
    std::vector<std::jthread> workers;
    for (int i = 0; i < workerCount; ++i) {
        workers.emplace_back([&, i, lifetime] {
            try {
                for (int j = 0; j < requests; ++j) {
                    const int id = i * requests + j;
                    try {
                        int result = ngRunInMainThread<int>(MainThreadAction<int>([&, id, lifetime] {
                            if (!threads::ngIsMainThread()) throw std::logic_error("wrong thread");
                            ++processed;
                            if (id % 3 == 1) throw std::runtime_error("queued failure");
                            if (id % 3 == 2) throw id;
                            return ngRunInMainThread<int>(MainThreadAction<int>([id, lifetime] {
                                return id + *lifetime;
                            }));
                        }));
                        if (id % 3 != 0 || result != id + 42) ++failures;
                    } catch (const std::runtime_error& error) {
                        if (id % 3 != 1 || std::string_view(error.what()) != "queued failure") ++failures;
                    } catch (int error) {
                        if (id % 3 != 2 || error != id) ++failures;
                    }
                }
            } catch (...) {
                ++failures;
            }
            --remaining;
        });
    }
    lifetime.reset();
    while (remaining.load()) ngMcpWaitAndProcessQueue(std::chrono::milliseconds(10));
    for (auto& worker : workers) worker.join();
    if (failures.load() || processed != workerCount * requests || !retained.expired()) {
        std::fprintf(stderr, "MCP queue failures=%d processed=%d retained=%d\n",
                     failures.load(), processed, !retained.expired());
        return 1;
    }
    return 0;
}
