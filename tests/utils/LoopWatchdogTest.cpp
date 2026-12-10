#include "quark/utils/LoopWatchdog.h"
#include "quark/net/EventLoop.h"
#include "quark/utils/RdtscClock.h"
#include "ThreadNames.h"
#include "gtest/gtest.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace quark;
using namespace std::chrono_literals;

namespace {

struct Reports {
    std::mutex mu;
    std::vector<LoopStall> all;
    std::vector<std::string> names;
    LoopWatchdog::Handler handler() {
        return [this](const LoopStall& s) {
            std::lock_guard lock(mu);
            all.push_back(s);
            names.emplace_back(s.name);
        };
    }
    std::size_t size() {
        std::lock_guard lock(mu);
        return all.size();
    }
    LoopStall at(std::size_t i) {
        std::lock_guard lock(mu);
        return all.at(i);
    }
};

/// Beats `hb` every ~1 ms for `d`.
void beat_for(LoopHeartbeat& hb, std::chrono::milliseconds d) {
    const auto end = std::chrono::steady_clock::now() + d;
    while (std::chrono::steady_clock::now() < end) {
        hb.beat(RdtscClock::steady_ns());
        std::this_thread::sleep_for(1ms);
    }
}

constexpr LoopWatchdogOptions kFast{.stall_ns = 20'000'000, .check_interval_ns = 2'000'000};

}  // namespace

TEST(TestLoopWatchdog, ABeatingLoopIsNeverReported) {
    LoopHeartbeat hb;
    Reports r;
    LoopWatchdog w(kFast, r.handler());
    w.watch("md", hb);
    w.start();
    beat_for(hb, 150ms);
    w.stop();
    EXPECT_EQ(r.size(), 0u);
    EXPECT_EQ(w.stalls(), 0u);
}

// A step running past stall_ns is reported once while it runs, then once when the loop moves on,
// with the whole duration.
TEST(TestLoopWatchdog, AStuckStepIsReportedThenItsEnd) {
    LoopHeartbeat hb;
    Reports r;
    LoopWatchdog w(kFast, r.handler());
    w.watch("trade", hb);
    w.start();
    beat_for(hb, 20ms);
    hb.beat(RdtscClock::steady_ns());
    std::this_thread::sleep_for(80ms);  // the stuck step
    beat_for(hb, 30ms);
    w.stop();
    ASSERT_EQ(r.size(), 2u);
    EXPECT_FALSE(r.at(0).over);
    EXPECT_GE(r.at(0).stalled_ns, 20'000'000);
    EXPECT_LT(r.at(0).stalled_ns, 60'000'000);  // reported while it lasted, not at its end
    EXPECT_TRUE(r.at(1).over);
    EXPECT_GE(r.at(1).stalled_ns, 75'000'000);
    EXPECT_EQ(r.names[0], "trade");
    EXPECT_EQ(w.stalls(), 1u);
}

// Blocking in a wait on purpose (an idle Poller-mode loop), or not running, isn't a stall.
TEST(TestLoopWatchdog, AWaitingLoopIsNotStalled) {
    LoopHeartbeat hb;
    Reports r;
    LoopWatchdog w(kFast, r.handler());
    w.watch("idle", hb);
    w.start();
    hb.beat(RdtscClock::steady_ns());
    hb.waiting();
    std::this_thread::sleep_for(80ms);
    w.stop();
    EXPECT_EQ(r.size(), 0u);
}

// Several loops: each judged by its own heartbeat.
TEST(TestLoopWatchdog, OnlyTheStuckLoopIsReported) {
    LoopHeartbeat a, b;
    Reports r;
    LoopWatchdog w(kFast, r.handler());
    w.watch("a", a);
    w.watch("b", b);
    w.start();
    std::thread ta([&] { beat_for(a, 120ms); });
    b.beat(RdtscClock::steady_ns());
    std::this_thread::sleep_for(60ms);
    b.waiting();
    ta.join();
    w.stop();
    ASSERT_EQ(r.size(), 2u);  // b's stall and its end (it went on to wait)
    EXPECT_EQ(r.names[0], "b");
    EXPECT_EQ(r.names[1], "b");
    EXPECT_TRUE(r.at(1).over);
}

// The EventLoop publishes its heartbeat: a timer callback that blocks is a stall; an idle loop
// blocked in epoll_wait isn't; neither is a loop whose run() returned.
TEST(TestLoopWatchdog, EventLoopPublishesItsHeartbeat) {
    Reports r;
    {
        net::EventLoop loop({.busy_poll = false, .poll_timeout_ns = 200'000'000});
        LoopWatchdog w(kFast, r.handler());
        w.watch("loop", loop.heartbeat());
        w.start();
        loop.timers().add_task("stuck", [] {
            std::this_thread::sleep_for(60ms);
            return false;
        }, loop.now_ns() + 30'000'000);
        loop.timers().add_task("stop", [&] {
            loop.stop();
            return false;
        }, RdtscClock::steady_ns() + 400'000'000);  // after the stuck one, with idle waits around it
        loop.run();
        std::this_thread::sleep_for(60ms);  // run() returned: no more steps, not a stall
        w.stop();
    }
    ASSERT_EQ(r.size(), 2u);
    EXPECT_FALSE(r.at(0).over);
    EXPECT_TRUE(r.at(1).over);
    EXPECT_GE(r.at(1).stalled_ns, 55'000'000);
}

TEST(TestLoopWatchdog, StopIsIdempotentAndTheDestructorStops) {
    LoopHeartbeat hb;
    LoopWatchdog w(kFast);
    w.watch("x", hb);
    w.start();
    w.stop();
    w.stop();
    LoopWatchdog never_started(kFast);
}

// Its thread shows in top / ps / gdb by name: loop_watchdog unless the options name it.
TEST(TestLoopWatchdog, ItsThreadIsNamed) {
    LoopWatchdog unnamed(kFast);
    unnamed.start();
    EXPECT_TRUE(test::has_thread_named("loop_watchdog"));
    unnamed.stop();
    LoopWatchdogOptions opts = kFast;
    opts.thread_name = "md_watchdog";
    LoopWatchdog named(opts);
    named.start();
    EXPECT_TRUE(test::has_thread_named("md_watchdog"));
}
