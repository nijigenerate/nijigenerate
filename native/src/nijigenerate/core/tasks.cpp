#include <nijigenerate/core/tasks.hpp>
#include <nijigenerate/core/processing_checkpoint.hpp>
#include <nijigenerate/core/background_failure.hpp>
#include <nijigenerate/core/thread_context.hpp>

namespace nijigenerate::core::tasks {

void TaskScheduler::add(TaskString name, std::function<void()> worker) {
    addSource(detail::retainNativeTaskString(std::move(name)), std::move(worker));
}

void TaskScheduler::addSource(compat::RetainedString name, TaskWorker worker, TaskWorker prepare, TaskWorker apply) {
    std::lock_guard lock(mutex_);
    tasks_.push_back(Task{std::move(name), std::move(worker), std::move(prepare), std::move(apply)});
    if (tasks_.size() == 1) status_ = tasks_.front().name;
}

void TaskScheduler::removeFront() {
    Task discarded;
    {
        std::lock_guard lock(mutex_);
        if (tasks_.empty()) return;
        discarded = tasks_.front();
        tasks_.pop_front();
        progress_ = -1;
        status_ = tasks_.empty() ? compat::RetainedString::fromStaticLiteral("No pending tasks...")
                                 : tasks_.front().name;
    }
}

void TaskScheduler::update() {
    if (worker_.joinable() && !finished_.load(std::memory_order_acquire)) return;
    Task task;
    {
        std::lock_guard lock(mutex_);
        if (tasks_.empty()) return;
        task = tasks_.front();
    }
    if (worker_.joinable()) {
        const bool canceled = worker_.get_stop_token().stop_requested();
        worker_.join();
        removeFront();
        if (failure_) std::rethrow_exception(std::exchange(failure_, {}));
        if (!canceled && task.apply) task.apply();
        return;
    }

    try {
        if (task.prepare) task.prepare();
        finished_.store(false, std::memory_order_relaxed);
        worker_ = std::jthread([this, work = task.worker](std::stop_token stop) {
            try {
                thread_context::ManagedThreadScope managed;
                processing::CancellationScope cancel([stop] { return stop.stop_requested(); });
                processing::ngCheckpoint();
                work();
            } catch (const processing::Canceled&) {
                if (!stop.stop_requested()) failure_ = std::current_exception();
            } catch (...) {
                failure_ = std::current_exception();
            }
            finished_.store(true, std::memory_order_release);
        });
    } catch (...) {
        removeFront();
        throw;
    }
}

void TaskScheduler::requestCancel() {
    if (worker_.joinable()) worker_.request_stop();
    else removeFront();
}

void TaskScheduler::cancelAll() {
    if (worker_.joinable()) {
        worker_.request_stop();
        worker_.join();
    }
    if (failure_) ngReportBackgroundFailure("Editor task shutdown", std::exchange(failure_, {}));
    std::deque<Task> discarded;
    {
        std::lock_guard lock(mutex_);
        discarded.swap(tasks_);
        progress_ = -1;
        status_ = compat::RetainedString::fromStaticLiteral("No pending tasks...");
    }
}

namespace {
TaskScheduler scheduler;
}
void ngTaskAdd(TaskString name, std::function<void()> worker) { scheduler.add(std::move(name), std::move(worker)); }
void ngTaskAddSource(compat::RetainedString name, TaskWorker worker, TaskWorker prepare, TaskWorker apply) {
    scheduler.addSource(std::move(name), std::move(worker), std::move(prepare), std::move(apply));
}
void ngTaskStatus(TaskString status) { scheduler.status(std::move(status)); }
TaskString ngTaskGetStatus() { return scheduler.status(); }
void ngTaskStatusSource(compat::RetainedString status) { scheduler.statusSource(std::move(status)); }
compat::RetainedString ngTaskGetStatusSource() { return scheduler.statusSource(); }
float ngTaskGetProgress() { return scheduler.progress(); }
void ngTaskProgress(float progress) { scheduler.progress(progress); }
std::size_t ngTaskLength() { return scheduler.length(); }
void ngTaskRequestCancel() { scheduler.requestCancel(); }
void ngTaskCancelAll() { scheduler.cancelAll(); }
void ngTaskUpdate() { scheduler.update(); }

} // namespace nijigenerate::core::tasks
