// Logging adapted from vibe.core.log. Copyright 2012-2020 Sönke Ludwig.
// MIT; full license in port/licenses/mcp-http-transport.txt.
#include "http_task_runtime.hpp"
#include "auth_wait.hpp"
#include "http_auth_time.hpp"
#include <nijigenerate/compat/native_access_fault.hpp>
#include <nijigenerate/compat/switch_error.hpp>
#include <nijigenerate/compat/phobos_stdio.hpp>
#include <common/object_key_policy.hpp>
#include <boost/system/system_error.hpp>
#include <cstdio>
#include <cstdlib>
#include <bit>
#include <charconv>
#include <string>
#include <limits>
#include <utility>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace nijigenerate::api::mcp::http_transport::detail {
namespace {
struct SourceLogInfo {
    SourceLogLevel level;
    SourceSysTime time;
    std::shared_ptr<core::thread_context::Thread> thread;
    std::uint32_t threadID = 0;
    compat::RetainedString threadName;
};

// The selected default stdout/stderr FileLogger, with the actual File owners.
// This is the real log.d module global, not a logger-local Thread identity.
class SourceFileLoggerRuntime final {
    std::recursive_mutex monitor_;
    bool enabled_ = false;
    bool colors_ = false;
    std::atomic<SourceLogLevel> minimum_{SourceLogLevel::info};
    SourceLogFormat diagnosticFormat_ = SourceLogFormat::thread;
    SourceLogFormat infoFormat_ = SourceLogFormat::plain;
    providers::mcp::stdio::SharedFile info_, diagnostic_, current_;

    [[noreturn]] static void finalSwitch(std::size_t line) {
        throw compat::ngStaticError<compat::SwitchError>(
            compat::RetainedString::fromStaticLiteral("No appropriate switch clause found"),
            compat::RetainedString::fromStaticLiteral("vibe/core/log.d"), line);
    }
    static void writeDecimal(providers::mcp::stdio::FileTextWriter& writer,
            std::int64_t value, unsigned width = 0) {
        std::array<char, 32> text;
        const auto end = std::to_chars(text.data(), text.data() + text.size(), value).ptr;
        const auto count = static_cast<unsigned>(end - text.data());
        for (auto i = count; i < width; ++i) writer.put(static_cast<unsigned char>('0'));
        writer.put(std::string_view(text.data(), count));
    }
    static void writeTime(providers::mcp::stdio::FileTextWriter& writer, SourceSysTime time) {
        constexpr std::int64_t ticksPerDay = 864'000'000'000;
        auto day = time.stdTime() / ticksPerDay;
        auto within = time.stdTime() % ticksPerDay;
        if (within < 0) { --day; within += ticksPerDay; }
        const std::chrono::year_month_day date{
            std::chrono::sys_days{std::chrono::days{day - 719'162}}};
        writeDecimal(writer, static_cast<int>(date.year())); writer.put(static_cast<unsigned char>('-'));
        writeDecimal(writer, static_cast<unsigned>(date.month()), 2); writer.put(static_cast<unsigned char>('-'));
        writeDecimal(writer, static_cast<unsigned>(date.day()), 2); writer.put(static_cast<unsigned char>(' '));
        writeDecimal(writer, within / 36'000'000'000, 2); writer.put(static_cast<unsigned char>(':'));
        writeDecimal(writer, within / 600'000'000 % 60, 2); writer.put(static_cast<unsigned char>(':'));
        writeDecimal(writer, within / 10'000'000 % 60, 2); writer.put(static_cast<unsigned char>('.'));
        writeDecimal(writer, within % 10'000'000 / 10'000, 3); writer.put(static_cast<unsigned char>(' '));
    }
    void beginLine(const SourceLogInfo& info) {
        constexpr std::array<std::string_view, 9> labels{
            "trc", "dbv", "dbg", "dia", "INF", "WRN", "ERR", "CRITICAL", "FATAL"};
        const auto level = static_cast<unsigned>(info.level);
        if (level >= labels.size()) {
#ifndef NDEBUG
            if (info.level == SourceLogLevel::none) throw compat::ngStaticError<compat::AssertError>(
                compat::RetainedString::fromStaticLiteral("Assertion failure"),
                compat::RetainedString::fromStaticLiteral("vibe/core/log.d"), 402);
#endif
            finalSwitch(392);
        }
        const bool diagnostic = info.level != SourceLogLevel::info;
        current_ = diagnostic ? diagnostic_ : info_;
        const auto format = diagnostic ? diagnosticFormat_ : infoFormat_;
        current_.withTextWriter([&](providers::mcp::stdio::FileTextWriter& writer) {
#ifndef _WIN32
            if (colors_) {
                constexpr std::array<std::string_view, 9> colors{
                    "\x1b[49;38;5;243m", "\x1b[49;38;5;245m", "\x1b[49;38;5;180m",
                    "\x1b[49;38;5;143m", "\x1b[49;38;5;29m", "\x1b[49;38;5;220m",
                    "\x1b[49;38;5;9m", "\x1b[41;38;5;15m", "\x1b[48;5;9;30m"};
                writer.put(colors[level]);
            }
#endif
            switch (format) {
            case SourceLogFormat::plain: return;
            case SourceLogFormat::thread:
            case SourceLogFormat::threadTime: break;
            default: finalSwitch(426);
            }
            writer.put(static_cast<unsigned char>('['));
            if (format == SourceLogFormat::threadTime) writeTime(writer, info.time);
            if (!info.threadName.empty()) writer.put(info.threadName.view());
            else {
                constexpr std::string_view digits = "0123456789ABCDEF";
                std::array<char, 8> number;
                for (unsigned i = 0; i < number.size(); ++i)
                    number[i] = digits[(info.threadID >> ((7 - i) * 4)) & 15];
                writer.put(std::string_view(number.data(), number.size()));
            }
            writer.put(" "); writer.put(labels[level]); writer.put("] ");
        });
    }
    void endLine() {
#ifndef _WIN32
        if (colors_) current_.write("\x1b[0m");
#endif
        current_.writeln("");
        current_.flush();
    }
public:
    SourceFileLoggerRuntime() {
#ifdef _WIN32
        if (!GetStdHandle(STD_OUTPUT_HANDLE) || !GetStdHandle(STD_ERROR_HANDLE)) return;
#endif
        info_ = providers::mcp::stdio::standardOutput();
        diagnostic_ = providers::mcp::stdio::standardError();
#ifndef _WIN32
        colors_ = ::isatty(static_cast<int>(info_.nativeHandle())) != 0;
#endif
        enabled_ = true;
    }
    bool accepts(SourceLogLevel level) const noexcept { return enabled_ && level >= minimum_.load(); }
    void level(SourceLogLevel value) { const std::lock_guard lock(monitor_); if (enabled_) minimum_ = value; }
    SourceLogLevel level() { const std::lock_guard lock(monitor_); return enabled_ ? minimum_.load() : SourceLogLevel::none; }
    void format(SourceLogFormat diagnostic, SourceLogFormat info) {
        const std::lock_guard lock(monitor_);
        if (enabled_) { diagnosticFormat_ = diagnostic; infoFormat_ = info; }
    }
    template<class Emit> void line(SourceLogLevel level, Emit&& emit) {
        const std::lock_guard lock(monitor_);
        if (!accepts(level)) return;
        SourceLogInfo info{level, {}, {}, 0, {}};
        {
            try {
                info.time = SourceAuthClock::now();
                info.thread = core::thread_context::Thread::getThis();
                const auto address = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(info.thread.get()));
                info.threadID = static_cast<std::uint32_t>(address) ^ static_cast<std::uint32_t>(address >> 32);
                info.threadName = info.thread ? info.thread->name() : compat::RetainedString::fromStaticLiteral("");
            } catch (const compat::ThrowableException& error) {
                try {
                    const auto description = error.toString();
                    providers::mcp::stdio::standardOutput().withTextWriter([&](auto& writer) {
                        writer.put("Error during logging: "); writer.put(description.view());
                        writer.put(static_cast<unsigned char>('\n'));
                    });
                } catch (const compat::ThrowableException&) {}
#ifndef NDEBUG
                std::string message("Exception during logging: ");
                message.append(error.msg.view());
                throw compat::ngStaticError<compat::AssertError>(compat::RetainedString(std::move(message)),
                    compat::RetainedString::fromStaticLiteral("vibe/core/log.d"), 1124);
#endif
            }
            beginLine(info);
        }
        const auto put = [&](std::string_view text) {
            if (text.empty()) return;
            auto position = text.find('\n');
            current_.write(text.substr(0, position));
            while (position != std::string_view::npos) {
                text.remove_prefix(position + 1);
                endLine();
                beginLine(info);
                position = text.find('\n');
                current_.write(text.substr(0, position));
            }
        };
        std::invoke(emit, put);
        {
            endLine();
        }
    }
    // Object defaults, Digital Mars 2000-2011, BSL-1.0.
    // Complete notice: nicxlive/core/licenses/druntime-associative-array.txt.
    virtual ~SourceFileLoggerRuntime() = default;
    virtual compat::RetainedString toString() {
        prepareSourceClassInfo();
        return nicxlive::core::d_runtime::ngObjectClassName(typeid(*this));
    }
    virtual std::size_t toHash() noexcept {
        const auto address = reinterpret_cast<std::size_t>(dynamic_cast<const void*>(this));
        return address ^ (address >> 4);
    }
    virtual bool opEquals(SourceFileLoggerRuntime* other) {
        return other && dynamic_cast<const void*>(this) == dynamic_cast<const void*>(other);
    }
    virtual int opCmp(SourceFileLoggerRuntime*) {
        prepareSourceClassInfo();
        std::string message = "need opCmp for class ";
        message += nicxlive::core::d_runtime::ngObjectClassName(typeid(*this)).view();
        throw compat::ThrowableException(compat::RetainedString(std::move(message)),
            compat::RetainedString::fromStaticLiteral("object.d"), 195);
    }
private:
    static void prepareSourceClassInfo() {
        static const bool registered = [] {
            nicxlive::core::d_runtime::ngRegisterObjectClassName(typeid(SourceFileLoggerRuntime),
                compat::RetainedString::fromStaticLiteral("vibe.core.log.FileLogger"));
            return true;
        }();
        (void)registered;
    }
};
SourceFileLoggerRuntime sourceDefaultLogger;

template<class Prepare> void sourceLog(SourceLogLevel level, Prepare&& prepare) {
    try {
        if (!sourceDefaultLogger.accepts(level)) return;
        auto message = std::invoke(prepare);
        sourceDefaultLogger.line(level, message);
    } catch (const compat::ThrowableException& error) {
#ifndef NDEBUG
        throw compat::ngStaticError<compat::AssertError>(error.msg,
            compat::RetainedString::fromStaticLiteral("vibe/core/log.d"), 1085);
#else
        (void)error;
#endif
    }
}
void reportWorkerError(std::string_view message) noexcept {
    try {
        sourceLog(SourceLogLevel::error, [&] {
            return [message](auto put) { put("MCP request worker: "); put(message); };
        });
    } catch (...) {
        std::fputs("MCP request worker failed\n", stderr);
    }
}
}

void ngSetSourceLogLevel(SourceLogLevel level) { sourceDefaultLogger.level(level); }
SourceLogLevel ngGetSourceLogLevel() { return sourceDefaultLogger.level(); }
void ngSetSourceLogFormat(SourceLogFormat diagnostic, SourceLogFormat info) {
    sourceDefaultLogger.format(diagnostic, info);
}
void ngSourceLogPrepared(SourceLogLevel level, void* context,
        void (*prepare)(void*), void (*emit)(void*, SourceLogSink)) {
    sourceLog(level, [&] {
        prepare(context);
        return [=](const auto& put) {
            using Writer = std::remove_cvref_t<decltype(put)>;
            emit(context, SourceLogSink{std::addressof(put),
                [](const void* writer, std::string_view text) {
                    std::invoke(*static_cast<const Writer*>(writer), text);
                }});
        };
    });
}
void RequestTask::run(std::stop_token stop) {
    stop_ = stop;
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock lock(mutex_);
            if (pending_.empty() && !key_.empty() && !retiring_) {
                idle_ = true;
                ready_.wait_for(lock, stop, std::chrono::seconds(10), [&] {
                    return retiring_ || !pending_.empty();
                });
                idle_ = false;
            }
            if (stop.stop_requested() || pending_.empty()) {
                retiring_ = true;
                break;
            }
            job = std::move(pending_.front());
            pending_.pop_front();
        }
        try {
            job();
        } catch (const SourceTaskInterrupt&) {
            if (!stop.stop_requested()) reportWorkerError("unexpected interruption");
        } catch (const std::exception& error) {
            reportWorkerError(error.what());
        } catch (...) {
            reportWorkerError("unknown request exception");
        }
    }
}

bool SourceTaskScheduler::submit(std::string key, std::function<void()> body) {
    if (!key.empty()) {
        for (const auto& worker : workers_) {
            auto& task = *worker->task;
            const std::lock_guard lock(task.mutex_);
            if (task.retiring_ || task.finished_.load() || task.key_ != key) continue;
            task.pending_.push_back(std::move(body));
            task.ready_.notify_one();
            return true;
        }
    }
    auto task = std::make_shared<RequestTask>();
    task->key_ = std::move(key);
    return start(std::move(task), std::move(body));
}

bool SourceTaskScheduler::start(std::shared_ptr<RequestTask> task, std::function<void()> body) {
    reap();
    // Old njc clients omit DELETE. Reuse capacity immediately under pressure.
    if (workers_.size() >= 64) {
        const auto idle = std::find_if(workers_.begin(), workers_.end(), [](const auto& worker) {
            auto& task = *worker->task;
            const std::lock_guard lock(task.mutex_);
            if (!task.idle_ || !task.pending_.empty()) return false;
            task.retiring_ = true;
            return true;
        });
        if (idle == workers_.end()) return false;
        workers_.erase(idle);
    }
    try {
        auto worker = std::make_unique<Worker>();
        worker->task = task;
        task->pending_.push_back(std::move(body));
        worker->thread = std::jthread([task](std::stop_token stop) noexcept {
            try {
                core::thread_context::ManagedThreadScope managed;
                RequestTask::current_ = task.get();
                task->run(stop);
            } catch (const std::exception& error) {
                reportWorkerError(error.what());
            } catch (...) {
                reportWorkerError("unknown worker exception");
            }
            RequestTask::current_ = nullptr;
            task->finished_.store(true);
        });
        workers_.push_back(std::move(worker));
        return true;
    } catch (const std::exception& error) {
        reportWorkerError(error.what());
    } catch (...) {
        reportWorkerError("worker creation failed");
    }
    return false;
}
void SourceTaskScheduler::reap() {
    std::erase_if(workers_, [](const auto& worker) { return worker->task->finished_.load(); });
}
void SourceTaskScheduler::shutdown() noexcept {
    for (auto& worker : workers_) worker->thread.request_stop();
    workers_.clear(); // Each jthread joins before its request state is destroyed.
}

SourceTaskExit SourceTaskScheduler::processEvents(bool block) {
    if (exit_ || sourceTaskDriverExitRequested()) return SourceTaskExit::exited;
    if (block && !nativeWaits_->pending.load()) return SourceTaskExit::outOfWaiters;
    if (loop_.stopped()) loop_.restart();
    auto events = block ? loop_.run_one() : std::size_t{0};
    // Drain listener completions without polling idle request workers.
    if (!exit_ && !sourceTaskDriverExitRequested()) events += loop_.poll();
    if (exit_ || sourceTaskDriverExitRequested()) return SourceTaskExit::exited;
    if (!nativeWaits_->pending.load()) return SourceTaskExit::outOfWaiters;
    if (events) return SourceTaskExit::idle;
    return loop_.stopped() ? SourceTaskExit::outOfWaiters : SourceTaskExit::timeout;
}
}

namespace nijigenerate::api::mcp::http_transport {
std::stop_token ngRequestStopToken() noexcept {
    const auto task = detail::RequestTask::currentOrNull();
    return task ? task->stopToken() : std::stop_token{};
}
}
