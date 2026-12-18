#pragma once

#include <functional>
#include <utility>

namespace nijigenerate::core::processing {

// Cancellation leaves the current computation through normal C++ unwinding.
// Job boundaries handle this separately from processor failures.
struct Canceled {};

class CancellationScope {
public:
    explicit CancellationScope(std::function<bool()> isCanceled)
        : isCanceled_(std::move(isCanceled)), previous_(std::exchange(active_, this)) {}
    ~CancellationScope() { active_ = previous_; }
    CancellationScope(const CancellationScope&) = delete;
    CancellationScope& operator=(const CancellationScope&) = delete;

private:
    friend void ngCheckpoint();
    std::function<bool()> isCanceled_;
    const CancellationScope* previous_;
    inline static thread_local const CancellationScope* active_ = nullptr;
};

inline void ngCheckpoint() {
    const auto* scope = CancellationScope::active_;
    if (scope && scope->isCanceled_()) throw Canceled{};
}

} // namespace nijigenerate::core::processing
