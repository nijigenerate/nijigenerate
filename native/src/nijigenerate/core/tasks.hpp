#pragma once

#include <nijigenerate/compat/slice.hpp>
#include <nijigenerate/compat/retained_string_slice.hpp>
#include <nijigenerate/compat/shared_delegate.hpp>
#include <nijigenerate/compat/out_of_memory_error.hpp>
#include <compat/object_metadata.hpp>
#include <atomic>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <cstddef>
#include <memory>
#include <new>
#include <optional>
#include <source_location>
#include <stdexcept>
#include <string>
#include <utility>

namespace nijigenerate::core::tasks {

using TaskString = std::optional<std::string>;
using TaskWorker = compat::SharedDelegate<void()>;

namespace detail {
inline compat::RetainedString retainNativeTaskString(TaskString value) {
    if (!value) return {};
    try {
        return compat::RetainedString(std::move(*value));
    } catch (const std::bad_alloc&) {
        throw compat::ngStaticError<compat::OutOfMemoryError>(std::source_location::current());
    } catch (const std::length_error&) {
        throw compat::ngStaticError<compat::OutOfMemoryError>(std::source_location::current());
    }
}
inline TaskString copyNativeTaskString(compat::RetainedString value) {
    if (value.isNull()) return {};
    try {
        return TaskString{std::string(value.view())};
    } catch (const std::bad_alloc&) {
        throw compat::ngStaticError<compat::OutOfMemoryError>(std::source_location::current());
    } catch (const std::length_error&) {
        throw compat::ngStaticError<compat::OutOfMemoryError>(std::source_location::current());
    }
}
}

struct Task {
    compat::RetainedString name;
    TaskWorker worker;
    TaskWorker prepare;
    TaskWorker apply;
};

// The UI owns update and shutdown. Workers may publish progress and enqueue follow-up work.
class TaskScheduler {
public:
    void add(TaskString name, std::function<void()> worker);
    void addSource(compat::RetainedString name, TaskWorker worker, TaskWorker prepare = {}, TaskWorker apply = {});
    void status(TaskString value) {
        statusSource(detail::retainNativeTaskString(std::move(value)));
    }
    TaskString status() const { return detail::copyNativeTaskString(statusSource()); }
    void statusSource(compat::RetainedString value) {
        std::lock_guard lock(mutex_);
        status_ = std::move(value);
    }
    compat::RetainedString statusSource() const {
        std::lock_guard lock(mutex_);
        return status_;
    }
    void progress(float value) { progress_ = value; }
    float progress() const { return progress_; }
    std::size_t length() const {
        std::lock_guard lock(mutex_);
        return tasks_.size();
    }
    void update();
    void requestCancel();
    void cancelAll();
private:
    void removeFront();
    mutable std::mutex mutex_;
    std::deque<Task> tasks_;
    compat::RetainedString status_ = compat::RetainedString::fromStaticLiteral("No pending tasks...");
    std::atomic<float> progress_{-1};
    std::exception_ptr failure_;
    std::atomic<bool> finished_{false};
    // Destruction requests stop and joins before any state used by the worker is released.
    std::jthread worker_;
};

void ngTaskAdd(TaskString name, std::function<void()> worker);
void ngTaskAddSource(compat::RetainedString name, TaskWorker worker, TaskWorker prepare = {}, TaskWorker apply = {});
void ngTaskStatus(TaskString status);
TaskString ngTaskGetStatus();
void ngTaskStatusSource(compat::RetainedString status);
compat::RetainedString ngTaskGetStatusSource();
float ngTaskGetProgress();
void ngTaskProgress(float progress);
std::size_t ngTaskLength();
void ngTaskRequestCancel();
void ngTaskCancelAll();
void ngTaskUpdate();

inline constexpr double statusTimeSet = 15.0;
// Notification definitions require the native M307/ImGui implementation.
void ngHoverStatus(TaskString status);
void ngSetStatus(TaskString status);
void ngHoverStatus(compat::RetainedStringSlice status);
void ngSetStatus(compat::RetainedStringSlice status);
compat::RetainedStringSlice ngGetStatus();
void ngStatusUpdate();

} // namespace nijigenerate::core::tasks

namespace nicxlive::core::d_runtime {
template<> struct SourceTypeSpellings<::nijigenerate::core::tasks::Task> {
    inline static constexpr bool isNativeObject = false;
    static SourceTypeSpellingNames get() {
        return {RetainedString::fromStaticLiteral("(nijigenerate.core.tasks.Task)"),
            RetainedString::fromStaticLiteral("(Task)"),
            RetainedString::fromStaticLiteral("nijigenerate.core.tasks.Task"),
            RetainedString::fromStaticLiteral("Task")};
    }
};
} // namespace nicxlive::core::d_runtime
