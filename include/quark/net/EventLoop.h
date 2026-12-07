#pragma once

#include "quark/Attributes.h"
#include "quark/QuarkError.h"
#include "quark/QuarkLog.h"
#include "quark/net/Poller.h"
#include "quark/utils/InplaceFunction.h"
#include "quark/utils/LoopHeartbeat.h"
#include "quark/utils/RdtscClock.h"
#include "quark/utils/TimerQueue.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <cstddef>
#include <cstdint>
#include <vector>

#if defined(QUARK_USE_FSTACK)
    #include "quark/net/FStack.h"

    #include <ff_api.h>
#endif

QUARK_BEGIN_NAMESPACE

namespace net {

/// Something the loop drives: a connection registers while it has an open socket.
class QUARK_API Pollable {
public:
    virtual ~Pollable() = default;
    [[nodiscard]] virtual int fd() const noexcept = 0;
    /// Busy-poll mode: called every step with flags 0, the callee tries its nonblocking I/O.
    /// Poller mode: called on readiness edges with ReadyFlags; the callee must drain its socket.
    virtual void on_ready(uint32_t flags) = 0;
};

struct EventLoopConfig {
    /// true: every step polls every registered connection (lowest latency, one recv() per
    /// connection per step on kernel sockets); false: one epoll_wait() per step reports the
    /// ready ones (cheaper with many mostly idle connections).
    bool busy_poll{true};
    /// Poller mode: ready connections handled per step, 1..Poller::kMaxEvents (1024). Those beyond
    /// the batch are handled in the next step (none are dropped). Larger: fewer epoll_wait() calls
    /// under load; smaller: the step hook and timers run sooner when many connections are busy.
    int max_events{64};
    /// Poller mode: how long a step may block, 0 == spin, < 0 == until an event. The wait never
    /// outlasts the next timer. Nothing wakes it early for work posted by other threads (e.g. a
    /// CommandQueue drained in the step hook): that waits up to this long.
    int64_t poll_timeout_ns{0};
    uint32_t max_timers{256};    ///< reserved TimerQueue capacity
};

/// Single-threaded reactor: one per core, nothing shared, no locks. Everything registered with
/// it, and every call into it, runs on the thread that calls step()/run().
///
/// Each step(): runs the step hook (e.g. drains a queue of work posted by other threads), drives
/// the connections, then fires due timers. With kernel sockets step() can also be called from an
/// existing loop instead of run().
///
/// F-Stack builds (QUARK_USE_FSTACK): packets are only processed inside F-Stack's own loop, so
/// run() is the entry point (it calls step() once per F-Stack iteration) and application work
/// belongs in the step hook. F-Stack tears DPDK down when that loop ends: run() works once per
/// process, on the thread that called init_fstack().
class EventLoop {
public:
    using StepHook = InplaceFunction<void(), 64>;

    explicit EventLoop(const EventLoopConfig& cfg = {}) : cfg_{cfg} {
        if (cfg_.max_events < 1 || cfg_.max_events > Poller::kMaxEvents) {
            QUARK_THROW(QuarkError{"EventLoop: max_events must be within 1..Poller::kMaxEvents"});
        }
        if (!cfg_.busy_poll && !poller_.valid()) {
            QUARK_THROW(QuarkError{"EventLoop: epoll_create1 failed"});
        }
        timers_.reserve(cfg_.max_timers);
        now_ns_ = RdtscClock::steady_ns();
    }

    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;

    /// Starts driving `p` (its fd must be open). Not a hot-path call.
    QUARK_ATTRIBUTE_COLD bool add(Pollable& p, bool want_write) {
        if (!cfg_.busy_poll && !poller_.add(p.fd(), &p, want_write)) return false;
        pollables_.push_back(&p);
        return true;
    }

    /// Stops driving `p`; call it before closing p's fd. Safe from inside p.on_ready().
    QUARK_ATTRIBUTE_COLD void remove(Pollable& p) noexcept {
        if (!cfg_.busy_poll) {
            poller_.remove(p.fd());
            // drop events of `p` still pending in the batch being dispatched
            for (int j = dispatch_idx_ + 1; j < dispatch_count_; ++j) {
                if (events_[j].token == &p) events_[j].token = nullptr;
            }
        }
        for (auto& q : pollables_) {
            if (q == &p) {
                q = nullptr;  // swept after the step, keeps dispatch indexes valid
                removed_ = true;
            }
        }
    }

    /// Poller mode: (un)subscribes `p` from writable edges. Callers track the current state
    /// and only call this when it changes. No-op in busy-poll mode.
    QUARK_ALWAYS_INLINE void set_write_interest(Pollable& p, bool want_write) noexcept {
        if (!cfg_.busy_poll) poller_.modify(p.fd(), &p, want_write);
    }

    /// Timers run on the loop thread at the end of each step, against now_ns().
    [[nodiscard]] TimerQueue& timers() noexcept { return timers_; }

    /// RdtscClock::steady_ns() taken at the start of the current step: cheap "now" for timeouts and
    /// timers. Nanoseconds since the epoch like the system clock, but it never jumps when the system
    /// clock is stepped (it catches up at most 0.5% faster or slower): deadlines stay right.
    [[nodiscard]] int64_t now_ns() const noexcept { return now_ns_; }

    void set_step_hook(StepHook hook) { step_hook_ = std::move(hook); }

    /// Tells the current step() it did work (e.g. a Pollable read bytes, a step hook drained a queue).
    QUARK_ALWAYS_INLINE void note_work() noexcept { worked_ = true; }

    /// Returns whether the step did any work: input read (note_work()), events dispatched
    /// (Poller mode) or timers fired. Idle steps can be spent on housekeeping.
    QUARK_ATTRIBUTE_HOT bool step() {
        now_ns_ = RdtscClock::steady_ns();
        heartbeat_.beat(now_ns_);
        worked_ = false;
        if (step_hook_) step_hook_();
        if (cfg_.busy_poll) {
            for (std::size_t i = 0; i < pollables_.size(); ++i) {  // may grow while iterating
                if (Pollable* p = pollables_[i]) p->on_ready(0);
            }
        } else {
            int64_t timeout = cfg_.poll_timeout_ns;
            if (timeout != 0) {
                // block no longer than the next timer
                const int64_t until_timer = std::max<int64_t>(timers_.next_expiry_ns() - now_ns_, 0);
                if (timeout < 0 || until_timer < timeout) timeout = until_timer;
            }
            if (timeout != 0) heartbeat_.waiting();  // blocking for events isn't a stall
            dispatch_count_ = poller_.wait(events_, cfg_.max_events, timeout);
            if (dispatch_count_ < 0) [[unlikely]] {
                on_wait_error();
                dispatch_count_ = 0;
            }
            if (timeout != 0) {  // the wait may have blocked
                now_ns_ = RdtscClock::steady_ns();
                heartbeat_.beat(now_ns_);
            }
            for (dispatch_idx_ = 0; dispatch_idx_ < dispatch_count_; ++dispatch_idx_) {
                if (auto* p = static_cast<Pollable*>(events_[dispatch_idx_].token)) p->on_ready(events_[dispatch_idx_].flags);
            }
            worked_ |= dispatch_count_ > 0;
            dispatch_idx_ = -1;
            dispatch_count_ = 0;
        }
        if (removed_) [[unlikely]] {
            std::erase(pollables_, nullptr);
            removed_ = false;
        }
        worked_ |= timers_.poll(now_ns_) > 0;  // busy-poll: at most one step late, saves a clock read per step
        return worked_;
    }

    /// Calls step() until stop().
    void run() {
        running_.store(true, std::memory_order_relaxed);
#if defined(QUARK_USE_FSTACK)
        ::ff_run(&EventLoop::fstack_iteration, this);
        detail::set_fstack_active(false);  // DPDK is gone: sockets closed from now on skip F-Stack
#else
        while (running_.load(std::memory_order_relaxed)) step();
#endif
        heartbeat_.waiting();  // not running: not stalled
    }

    /// Makes run() return after the current step. Callable from any thread.
    void stop() noexcept { running_.store(false, std::memory_order_relaxed); }

    [[nodiscard]] bool busy_poll() const noexcept { return cfg_.busy_poll; }
    /// The start time of the current step, for a LoopWatchdog on another thread (waiting while a
    /// Poller-mode step blocks for events, and once run() returned).
    [[nodiscard]] const LoopHeartbeat& heartbeat() const noexcept { return heartbeat_; }
    [[nodiscard]] std::size_t size() const noexcept {
        return static_cast<std::size_t>(std::count_if(pollables_.begin(), pollables_.end(), [](auto* p) { return p != nullptr; }));
    }

private:
    QUARK_NOINLINE QUARK_ATTRIBUTE_COLD void on_wait_error() noexcept {
        // a broken epoll fd fails every step: report it once, not at the spin rate
        if (!wait_error_logged_) {
            wait_error_logged_ = true;
            QUARK_LOG_ERROR("EventLoop: epoll_wait failed: {}", std::strerror(errno));
        }
    }

#if defined(QUARK_USE_FSTACK)
    static int fstack_iteration(void* arg) {
        auto* self = static_cast<EventLoop*>(arg);
        if (!self->running_.load(std::memory_order_relaxed)) {
            ::ff_stop_run();
            return 0;
        }
        self->step();
        return 0;
    }
#endif

    EventLoopConfig cfg_;
    Poller poller_;
    std::vector<Pollable*> pollables_;
    ReadyEvent events_[Poller::kMaxEvents];
    int dispatch_idx_{-1};
    int dispatch_count_{0};
    bool worked_{false};
    TimerQueue timers_;
    StepHook step_hook_;
    int64_t now_ns_{0};
    LoopHeartbeat heartbeat_;
    bool removed_{false};
    bool wait_error_logged_{false};
    std::atomic<bool> running_{false};
};

} // namespace net

QUARK_END_NAMESPACE
