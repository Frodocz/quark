#pragma once

#include "quark/Attributes.h"
#include "quark/QuarkLog.h"
#include "quark/net/Endpoint.h"
#include "quark/net/WsSession.h"
#include "quark/utils/InplaceFunction.h"
#include "quark/utils/TimeScopedDedup.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string_view>
#include <vector>

QUARK_BEGIN_NAMESPACE

namespace net {

struct WsGroupOptions {
    std::size_t sessions = 2;
    WsSessionOptions session{};          ///< every session's (liveness presets included)
    bool dedup = true;                   ///< deliver only the first copy of a message
    int64_t dedup_window_ns = 10'000'000'000;
    std::size_t dedup_capacity = 1 << 16;
    /// How often the slowest session (by its delay behind the first copies) moves to an address
    /// no session uses; 0: never. Only with dedup, and only once every session has warmed up.
    int64_t rotate_interval_ns = 60'000'000'000;
    int64_t warmup_ns = 30'000'000'000;  ///< a session's delay counts after it has been open this long
    double delay_ema_alpha = 0.01;
    /// Dedup key of a message (e.g. a hash of its stream and update id), instead of hashing its whole
    /// text (~0.4 cycles/byte, before the first copy is delivered). Must tell different messages apart:
    /// two messages with one key are delivered once. 0: no key, the whole text is hashed.
    InplaceFunction<uint64_t(const WsMessage&), 32> dedup_key{};
    /// Reconnect each session before it has been open this long; 0: never. Venues close connections at a
    /// maximum age (Binance: 24 h), and a planned reconnect beats a forced one: one session at a time and,
    /// with several, only while all the others are open, so the group never loses every session at once.
    /// Session i's first deadline is at (i + 1) / sessions of the age, which keeps the reconnects apart.
    int64_t max_session_age_ns = 0;
    /// A session due to reconnect is first ranked last by send_best() for this long, so the answers to
    /// what was sent on it arrive before it goes (a venue answers on the connection it was asked on).
    int64_t recycle_drain_ns = 2'000'000'000;
    int64_t recycle_check_ns = 1'000'000'000;  ///< how often the ages are checked
    /// A session that opens isn't ready until set_ready(i, true), e.g. once the venue has answered a login
    /// on it (Binance's session.logon): send_best() skips it, and a planned reconnect waits for it as for a
    /// session that is down. A reconnect makes it not ready again. false: an open session is ready.
    bool session_ready_required = false;
};

/// N WebSocket sessions to one host, each on its own address where the host has enough of them.
/// - Market data (dedup): every session subscribes the same streams; each message is delivered
///   once, from whichever session got it first, and late copies measure each session's delay.
///   The slowest session is periodically reconnected elsewhere: first-arrival racing across IPs.
/// - Order entry (no dedup): send_best() uses the open session with the lowest ping RTT; every
///   session's messages are delivered.
/// - Either: sessions can be reconnected before a venue's maximum connection age (max_session_age_ns).
/// - Either: sessions can need a login before they're used (session_ready_required, set_ready()).
/// Everything runs on the EventLoop's thread.
template <Stream Transport>
class WsGroup {
public:
    using Session = WsSession<Transport>;
    using MessageHandler = InplaceFunction<void(const WsMessage&, std::size_t session), 64>;
    using SessionHandler = InplaceFunction<void(std::size_t session), 64>;
    /// The host's current addresses, e.g. [&dns, id] { return dns.endpoints(id); }.
    using Addresses = std::function<std::vector<Endpoint>()>;

    WsGroup(EventLoop& loop, BufferPool& recv_pool, BufferPool& send_pool, const WsGroupOptions& options)
        : loop_{loop}, opts_{options}, dedup_{options.dedup_window_ns, options.dedup_capacity} {
        for (std::size_t i = 0; i < std::max<std::size_t>(1, opts_.sessions); ++i) {
            auto& m = members_.emplace_back(std::make_unique<Member>(loop, recv_pool, send_pool, opts_.session));
            m->ws.on_message([this, i](const WsMessage& msg) { deliver(i, msg); });
            m->ws.on_state([this, i](WsState s) {
                Member& mem = *members_[i];
                mem.ready = false;  // a new connection: logged on again if that's required
                if (s == WsState::Open) {
                    mem.opened_ns = loop_.now_ns();
                    mem.delay_ns = 0;
                    mem.draining_since_ns = 0;
                    if (opts_.max_session_age_ns > 0) {
                        // the first deadlines spread over the age; later ones are the whole age
                        const int64_t age = mem.opens++ == 0 ? opts_.max_session_age_ns / static_cast<int64_t>(members_.size()) *
                                                                   static_cast<int64_t>(i + 1)
                                                             : opts_.max_session_age_ns;
                        mem.recycle_at_ns = mem.opened_ns + age;
                    }
                    if (on_open_) on_open_(i);
                } else if (s == WsState::Disconnected) {
                    mem.draining_since_ns = 0;
                    mem.recycle_at_ns = 0;
                    if (on_close_) on_close_(i);
                }
            });
            m->ws.set_endpoint_provider([this, i] { return address_for(i); });
        }
    }

    ~WsGroup() {
        cancel_rotation();
        cancel_recycling();
    }

    WsGroup(const WsGroup&) = delete;
    WsGroup& operator=(const WsGroup&) = delete;

    /// Applies `fn(Session&)` to every session, e.g. to set the TLS context.
    template <class Fn>
    void configure(Fn&& fn) {
        for (auto& m : members_) fn(m->ws);
    }
    void set_host(std::string_view h) { configure([&](Session& s) { s.set_host(h); }); }
    void set_target(std::string_view t) { configure([&](Session& s) { s.set_target(t); }); }
    void add_header(std::string_view n, std::string_view v) { configure([&](Session& s) { s.add_header(n, v); }); }

    void on_message(MessageHandler h) { on_message_ = std::move(h); }
    /// A session opened (send its subscriptions here) or dropped.
    void on_open(SessionHandler h) { on_open_ = std::move(h); }
    void on_close(SessionHandler h) { on_close_ = std::move(h); }

    /// Connects every session, spread over `addresses()`; reconnects ask it again.
    void connect(Addresses addresses) {
        addresses_ = std::move(addresses);
        const std::vector<Endpoint> eps = addresses_();
        for (std::size_t i = 0; i < members_.size(); ++i) {
            members_[i]->ep = eps.empty() ? Endpoint{} : eps[i % eps.size()];
            members_[i]->ws.connect(members_[i]->ep);
        }
        if (opts_.dedup && opts_.rotate_interval_ns > 0 && members_.size() > 1 && !rotate_timer_) {
            rotate_timer_ = loop_.timers().add_task("ws_group_rotate", [this] {
                rotate();
                return true;
            }, loop_.now_ns() + opts_.rotate_interval_ns, opts_.rotate_interval_ns);
        }
        if (opts_.max_session_age_ns > 0 && !recycle_timer_) {
            const int64_t every = std::max<int64_t>(1, opts_.recycle_check_ns);
            recycle_timer_ = loop_.timers().add_task("ws_group_recycle", [this] {
                recycle();
                return true;
            }, loop_.now_ns() + every, every);
        }
    }

    void close() {
        cancel_rotation();
        cancel_recycling();
        for (auto& m : members_) m->ws.close();
    }

    using SendStatus = WsSendStatus;
    SendStatus send(std::size_t session, std::string_view text) { return members_[session]->ws.send_text(text); }

    /// On the ready session with the lowest ping RTT (unmeasured ones last, then one draining before its
    /// planned reconnect); NotOpen if none is.
    /// If that session can't take the frame (WouldBlock: its queue is full, nothing was queued) the
    /// next one in RTT order is tried, and so on. Any other result is final: Dropped means the
    /// connection failed while the frame was being written, so the venue may have it, and sending
    /// it again elsewhere could duplicate the order.
    SendStatus send_best(std::string_view text) {
        constexpr std::size_t kMaxTried = 64;
        bool tried[kMaxTried] = {};
        bool any_would_block = false;
        for (;;) {
            Session* best = nullptr;
            std::size_t best_i = 0;
            bool best_draining = true;
            int64_t best_rtt = std::numeric_limits<int64_t>::max();
            for (std::size_t i = 0; i < members_.size(); ++i) {
                Session& ws = members_[i]->ws;
                if ((i < kMaxTried && tried[i]) || !ready(i)) continue;
                const bool draining = members_[i]->draining_since_ns != 0;
                const int64_t rtt = ws.last_rtt_ns() > 0 ? ws.last_rtt_ns() : std::numeric_limits<int64_t>::max() - 1;
                if (best == nullptr || (draining == best_draining ? rtt < best_rtt : !draining)) {
                    best = &ws;
                    best_i = i;
                    best_draining = draining;
                    best_rtt = rtt;
                }
            }
            if (best == nullptr) return any_would_block ? SendStatus::WouldBlock : SendStatus::NotOpen;
            const SendStatus r = best->send_text(text);
            if (r != SendStatus::WouldBlock || best_i >= kMaxTried) return r;
            tried[best_i] = true;
            any_would_block = true;
        }
    }

    [[nodiscard]] std::size_t size() const noexcept { return members_.size(); }
    [[nodiscard]] std::size_t open_count() const noexcept {
        return static_cast<std::size_t>(std::count_if(members_.begin(), members_.end(), [](const auto& m) { return m->ws.is_open(); }));
    }
    /// Marks an open session ready (or not) for send_best(), with session_ready_required. Ignored for a
    /// session that isn't open: it may have reconnected since the login was sent.
    void set_ready(std::size_t i, bool ready) noexcept {
        Member& m = *members_[i];
        m.ready = ready && m.ws.is_open();
    }
    /// Open and, with session_ready_required, marked ready.
    [[nodiscard]] bool ready(std::size_t i) const noexcept {
        const Member& m = *members_[i];
        return m.ws.is_open() && (m.ready || !opts_.session_ready_required);
    }
    [[nodiscard]] std::size_t ready_count() const noexcept {
        std::size_t n = 0;
        for (std::size_t i = 0; i < members_.size(); ++i) n += ready(i) ? 1 : 0;
        return n;
    }
    [[nodiscard]] Session& session(std::size_t i) { return members_[i]->ws; }
    [[nodiscard]] const Endpoint& address(std::size_t i) const { return members_[i]->ep; }
    /// Average delay of a session's copies behind the first ones (dedup only).
    [[nodiscard]] double delay_ns(std::size_t i) const { return members_[i]->delay_ns; }
    /// The session is draining before a planned reconnect (send_best() ranks it last).
    [[nodiscard]] bool draining(std::size_t i) const { return members_[i]->draining_since_ns != 0; }
    /// Planned reconnects so far (max_session_age_ns).
    [[nodiscard]] uint64_t recycles() const noexcept { return recycles_; }

private:
    struct Member {
        Session ws;
        Endpoint ep;
        int64_t opened_ns = 0;
        double delay_ns = 0;
        int64_t recycle_at_ns = 0;      ///< its planned reconnect is due (0: not open)
        int64_t draining_since_ns = 0;  ///< ranked last by send_best() since, before that reconnect
        uint64_t opens = 0;
        bool ready = false;             ///< set_ready() since it opened
        Member(EventLoop& l, BufferPool& r, BufferPool& s, const WsSessionOptions& o) : ws{l, r, s, o} {}
    };

    EventLoop& loop_;
    WsGroupOptions opts_;
    TimeScopedDedup dedup_;
    std::vector<std::unique_ptr<Member>> members_;  // sessions don't move: they're registered with the loop
    Addresses addresses_;
    MessageHandler on_message_;
    SessionHandler on_open_;
    SessionHandler on_close_;
    TimerId rotate_timer_{};
    TimerId recycle_timer_{};
    uint64_t recycles_ = 0;

    void deliver(std::size_t i, const WsMessage& m) {
        if (!opts_.dedup) {
            if (on_message_) on_message_(m, i);
            return;
        }
        uint64_t key = opts_.dedup_key ? opts_.dedup_key(m) : 0;
        if (key == 0) key = std::hash<std::string_view>{}(m.text());
        // the loop's clock (never jumps), not m.recv_ns (wall time): a system clock step would expire the
        // window at once (letting late copies through) or stretch it. Delays resolve to one loop step.
        const int64_t now = loop_.now_ns();
        const auto seen = dedup_.first(key, now);
        Member& mem = *members_[i];
        mem.delay_ns += opts_.delay_ema_alpha * (static_cast<double>(now - seen.first_ns) - mem.delay_ns);
        if (seen.first && on_message_) on_message_(m, i);
    }

    /// The session's address, kept across reconnects while the host still has it.
    Endpoint address_for(std::size_t i) {
        if (!addresses_) return {};
        const std::vector<Endpoint> eps = addresses_();
        Member& m = *members_[i];
        if (!eps.empty() && std::find(eps.begin(), eps.end(), m.ep) == eps.end()) m.ep = eps[i % eps.size()];
        return m.ep;
    }

    void rotate() {
        const int64_t now = loop_.now_ns();
        Member* slowest = nullptr;
        for (auto& m : members_) {
            if (!m->ws.is_open() || now - m->opened_ns < opts_.warmup_ns) return;  // judge only warmed-up groups
            if (slowest == nullptr || m->delay_ns > slowest->delay_ns) slowest = m.get();
        }
        if (slowest == nullptr || !addresses_) return;
        for (const Endpoint& ep : addresses_()) {
            const bool used = std::any_of(members_.begin(), members_.end(), [&](const auto& m) { return m->ep == ep; });
            if (used) continue;
            QUARK_LOG_INFO("ws group: moving the slowest session ({} us behind) from {} to {}",
                           static_cast<int64_t>(slowest->delay_ns / 1000), slowest->ep.to_string(), ep.to_string());
            slowest->ep = ep;
            slowest->ws.connect(ep);
            return;
        }
    }

    /// One planned reconnect at a time: a draining session goes once drained; otherwise the most overdue
    /// open session starts draining, if every other session is open.
    void recycle() {
        const int64_t now = loop_.now_ns();
        for (std::size_t i = 0; i < members_.size(); ++i) {
            Member& m = *members_[i];
            if (m.draining_since_ns == 0) continue;
            if (now - m.draining_since_ns < opts_.recycle_drain_ns) return;
            QUARK_LOG_INFO("ws group: session {} reconnects after {} s open (planned, before the venue's limit)", i,
                           (now - m.opened_ns) / 1'000'000'000);
            m.draining_since_ns = 0;
            m.recycle_at_ns = 0;
            ++recycles_;
            m.ws.connect(address_for(i));
            return;
        }
        Member* due = nullptr;
        for (std::size_t i = 0; i < members_.size(); ++i) {
            const auto& m = members_[i];
            if (!ready(i)) {
                if (members_.size() > 1) return;  // another one is down (or not logged on): wait until it's back
                continue;
            }
            if (m->recycle_at_ns != 0 && now >= m->recycle_at_ns && (due == nullptr || m->recycle_at_ns < due->recycle_at_ns)) {
                due = m.get();
            }
        }
        if (due != nullptr) due->draining_since_ns = std::max<int64_t>(now, 1);
    }

    void cancel_recycling() {
        if (recycle_timer_) loop_.timers().cancel(recycle_timer_);
        recycle_timer_ = kInvalidTimerId;
    }

    void cancel_rotation() {
        if (rotate_timer_) loop_.timers().cancel(rotate_timer_);
        rotate_timer_ = kInvalidTimerId;
    }
};

} // namespace net

QUARK_END_NAMESPACE
