#pragma once

#include "quark/Attributes.h"
#include "quark/QuarkLog.h"
#include "quark/utils/FixedString.h"
#include "quark/utils/InplaceFunction.h"
#include "quark/utils/LoopHeartbeat.h"
#include "quark/utils/RdtscClock.h"
#include "quark/utils/System.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

QUARK_BEGIN_NAMESPACE

struct LoopWatchdogOptions {
    int64_t stall_ns = 50'000'000;          ///< a step running this long is a stall
    int64_t check_interval_ns = 5'000'000;  ///< how often the heartbeats are read (the report's resolution)
    FixedString<15> thread_name{"loop_watchdog"};  ///< as top / ps / gdb show it
};

/// A loop's step ran too long (over = false, once, while it still runs), or the loop moved on after
/// one (over = true, with the whole duration, to within check_interval_ns).
struct LoopStall {
    std::string_view name;
    int64_t stalled_ns = 0;
    bool over = false;
};

/// Detects stuck loops: a monitor thread reads each watched LoopHeartbeat every check_interval_ns and
/// reports a step that has run past stall_ns, and again when the loop moves on. With busy-poll loops a
/// callback stuck in a syscall, a lock or a long computation is otherwise invisible: nothing else runs
/// on that thread to notice. A loop that waits on purpose (LoopHeartbeat::waiting(), e.g. EventLoop in
/// Poller mode blocking for events, or after run() returned) isn't stalled.
///
/// The handler runs on the watchdog's thread: it must be thread-safe (logging is). The default logs an
/// error, then a warning when the loop moves on. Pin the watchdog away from isolated cores: it sleeps
/// between checks, but it is a thread of its own.
class LoopWatchdog {
public:
    using Handler = InplaceFunction<void(const LoopStall&), 64>;

    explicit LoopWatchdog(const LoopWatchdogOptions& options = {}, Handler handler = {})
        : opts_{options}, handler_{handler ? std::move(handler) : Handler{log_stall}} {}
    ~LoopWatchdog() { stop(); }

    LoopWatchdog(const LoopWatchdog&) = delete;
    LoopWatchdog& operator=(const LoopWatchdog&) = delete;

    /// Watches `heartbeat` (it must outlive the watchdog's run) under `name` (truncated to 31
    /// characters). Before start().
    void watch(std::string_view name, const LoopHeartbeat& heartbeat) {
        Watched w{.name = {}, .heartbeat = &heartbeat, .stalled_step_ns = 0};
        (void)w.name.assign(name.substr(0, decltype(w.name)::capacity()));
        watched_.push_back(w);
    }

    void start() {
        if (thread_.joinable()) return;
        stopping_ = false;
        thread_ = std::thread([this] { run(); });
    }
    /// Stops and joins the thread; a stall still open isn't reported as over.
    void stop() {
        {
            std::lock_guard lock(mu_);
            stopping_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

    /// Stalls reported so far (each counted once, when found).
    [[nodiscard]] uint64_t stalls() const noexcept { return stalls_.load(std::memory_order_relaxed); }

private:
    struct Watched {
        FixedString<31> name;
        const LoopHeartbeat* heartbeat = nullptr;
        int64_t stalled_step_ns = 0;  ///< the step reported as stalled (0: none)
    };

    LoopWatchdogOptions opts_;
    Handler handler_;
    std::vector<Watched> watched_;
    std::atomic<uint64_t> stalls_{0};
    std::mutex mu_;
    std::condition_variable cv_;
    bool stopping_ = false;
    std::thread thread_;  // last: run() uses the members above

    static void log_stall(const LoopStall& s) {
        if (!s.over) {
            QUARK_LOG_ERROR("loop {}: stalled, one step running for {} ms", s.name, s.stalled_ns / 1'000'000);
        } else {
            QUARK_LOG_WARN("loop {}: moving again after a {} ms step", s.name, s.stalled_ns / 1'000'000);
        }
    }

    void run() {
        (void)set_thread_name(opts_.thread_name.view());
        std::unique_lock lock(mu_);
        while (!cv_.wait_for(lock, std::chrono::nanoseconds(opts_.check_interval_ns), [this] { return stopping_; })) {
            lock.unlock();
            check(RdtscClock::steady_ns());
            lock.lock();
        }
    }

    void check(int64_t now) {
        for (Watched& w : watched_) {
            const int64_t step = w.heartbeat->step_ns();
            if (w.stalled_step_ns != 0) {
                if (step == w.stalled_step_ns) continue;  // still in it
                // it moved on: to a new step (which started then), or to a wait (some time before now)
                const int64_t end = step != LoopHeartbeat::kWaiting ? step : now;
                handler_(LoopStall{.name = w.name.view(), .stalled_ns = end - w.stalled_step_ns, .over = true});
                w.stalled_step_ns = 0;
            }
            if (step != LoopHeartbeat::kWaiting && now - step >= opts_.stall_ns) {
                w.stalled_step_ns = step;
                stalls_.fetch_add(1, std::memory_order_relaxed);
                handler_(LoopStall{.name = w.name.view(), .stalled_ns = now - step, .over = false});
            }
        }
    }
};

QUARK_END_NAMESPACE
