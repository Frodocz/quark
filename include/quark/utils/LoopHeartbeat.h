#pragma once

#include "quark/Attributes.h"

#include <atomic>
#include <cstdint>

QUARK_BEGIN_NAMESPACE

/// A loop thread's sign of life, read by a LoopWatchdog on another thread: the start time of the
/// step it is in (RdtscClock::steady_ns()), or kWaiting while it blocks on purpose (an idle wait) or
/// doesn't run. One relaxed store per step, on a cache line of its own. EventLoop keeps one
/// (EventLoop::heartbeat()); a loop of another kind calls beat() / waiting() itself.
class alignas(64) LoopHeartbeat {
public:
    static constexpr int64_t kWaiting = 0;

    QUARK_ALWAYS_INLINE void beat(int64_t now_ns) noexcept { step_ns_.store(now_ns, std::memory_order_relaxed); }
    QUARK_ALWAYS_INLINE void waiting() noexcept { step_ns_.store(kWaiting, std::memory_order_relaxed); }
    [[nodiscard]] int64_t step_ns() const noexcept { return step_ns_.load(std::memory_order_relaxed); }

private:
    std::atomic<int64_t> step_ns_{kWaiting};
};

QUARK_END_NAMESPACE
