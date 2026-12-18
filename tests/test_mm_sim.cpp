// Tests for the market-making backtester (itch/mm_sim.hpp): queue-position fills,
// latency (in-flight cancels, delayed posts), loss of priority on re-post, post-only
// rejects, inventory caps, end-of-day flattening, fee/rebate math, mark-outs, batch
// decisions, and a randomized differential test against QueueSim's fill rules.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <vector>

#include "framework.hpp"
#include "itch/book_builder.hpp"
#include "itch/itch.hpp"
#include "itch/mm_sim.hpp"
#include "itch/queue_sim.hpp"

using namespace itch;
using namespace itch::mm;

namespace {

// ---- binary fixture helpers (same wire format as test_itch.cpp) ------------------
struct Wire {
    std::vector<std::uint8_t> bytes;
    void u8(std::uint8_t v) { bytes.push_back(v); }
    void u16(std::uint16_t v) { u8(v >> 8); u8(v & 0xFF); }
    void u32(std::uint32_t v) { u16(v >> 16); u16(v & 0xFFFF); }
    void u48(std::uint64_t v) { u16((v >> 32) & 0xFFFF); u32(v & 0xFFFFFFFF); }
    void u64(std::uint64_t v) { u32(v >> 32); u32(v & 0xFFFFFFFF); }
    void str8(const char* s) {
        std::size_t i = 0;
        for (; s[i] && i < 8; ++i) u8(static_cast<std::uint8_t>(s[i]));
        for (; i < 8; ++i) u8(' ');
    }
};

struct Stream {
    std::vector<std::uint8_t> bytes;
    void put(const Wire& m) {
        bytes.push_back(static_cast<std::uint8_t>(m.bytes.size() >> 8));
        bytes.push_back(static_cast<std::uint8_t>(m.bytes.size() & 0xFF));
        bytes.insert(bytes.end(), m.bytes.begin(), m.bytes.end());
    }
    void sys(std::uint64_t ts, char code) {
        Wire m; m.u8('S'); m.u16(0); m.u16(0); m.u48(ts); m.u8(code); put(m);
    }
    void dir(std::uint16_t locate, const char* stock) {
        Wire m; m.u8('R'); m.u16(locate); m.u16(0); m.u48(0); m.str8(stock);
        while (m.bytes.size() < 39) m.u8(0);
        put(m);
    }
    void add(std::uint64_t ts, std::uint64_t ref, char side, std::uint32_t shares, std::uint32_t price4) {
        Wire m; m.u8('A'); m.u16(7); m.u16(0); m.u48(ts); m.u64(ref);
        m.u8(static_cast<std::uint8_t>(side)); m.u32(shares); m.str8("AAPL"); m.u32(price4);
        put(m);
    }
    void exec(std::uint64_t ts, std::uint64_t ref, std::uint32_t shares) {
        Wire m; m.u8('E'); m.u16(7); m.u16(0); m.u48(ts); m.u64(ref); m.u32(shares); m.u64(777);
        put(m);
    }
    void cancel(std::uint64_t ts, std::uint64_t ref, std::uint32_t shares) {
        Wire m; m.u8('X'); m.u16(7); m.u16(0); m.u48(ts); m.u64(ref); m.u32(shares);
        put(m);
    }
    void del(std::uint64_t ts, std::uint64_t ref) {
        Wire m; m.u8('D'); m.u16(7); m.u16(0); m.u48(ts); m.u64(ref);
        put(m);
    }
    void replace(std::uint64_t ts, std::uint64_t orig, std::uint64_t nref, std::uint32_t shares,
                 std::uint32_t price4) {
        Wire m; m.u8('U'); m.u16(7); m.u16(0); m.u48(ts); m.u64(orig); m.u64(nref);
        m.u32(shares); m.u32(price4);
        put(m);
    }
};

constexpr std::uint64_t SEC = 1'000'000'000ull;
constexpr std::uint64_t US = 1'000ull;
constexpr std::uint32_t P100 = 1000000;  // $100.00 in price4
constexpr ob::Price T100 = 10000;        // $100.00 in ticks
constexpr std::uint32_t c(int cents) { return P100 + static_cast<std::uint32_t>(cents * 100); }  // $100 + cents

BookBuilder::Config one_symbol() {
    BookBuilder::Config cf;
    cf.symbols = {"AAPL"};
    cf.reserve_orders = 1 << 12;
    return cf;
}

SimConfig test_cfg() {
    SimConfig cf;
    cf.t_start = 0;
    cf.t_stop = 1000 * SEC;
    cf.t_close = 2000 * SEC;
    return cf;
}

struct Scripted : Strategy {
    std::function<Quote(const View&)> f;
    explicit Scripted(std::function<Quote(const View&)> fn) : f(std::move(fn)) {}
    Quote decide(const View& v) override { return f(v); }
};

Quote bid_at(ob::Price p) {
    Quote q;
    q.px[0] = p;
    return q;
}

struct Rig {
    BookBuilder builder;
    MmSim sim;
    std::vector<std::unique_ptr<Runner>> runners;
    explicit Rig(SimConfig cf = test_cfg()) : builder(one_symbol()), sim(cf, &builder) { builder.set_sink(&sim); }
    Runner& add(std::function<Quote(const View&)> f, std::uint64_t lat_ns = 0, std::int64_t cap = 1000) {
        auto r = std::make_unique<Runner>();
        r->name = "t";
        r->strat = std::make_unique<Scripted>(std::move(f));
        r->latency_ns = lat_ns;
        r->cap = cap;
        sim.add_runner(r.get());
        runners.push_back(std::move(r));
        return *runners.back();
    }
    void feed(const Stream& s) {
        std::FILE* f = fmemopen(const_cast<std::uint8_t*>(s.bytes.data()), s.bytes.size(), "rb");
        Reader r(f);
        MsgView m;
        while (r.next(m)) {
            sim.before_message(m);
            builder.apply(m);
        }
        sim.finish();
        std::fclose(f);
    }
    const MmSim::Agent& agent(std::size_t i = 0) const { return sim.agents()[i]; }
};

// AAPL open; bid queue [ref1 100, ref2 50] @ $100.00; ask 80 @ $100.01 (all at 11s).
void setup(Stream& s) {
    s.dir(7, "AAPL");
    s.sys(10 * SEC, 'Q');
    s.add(11 * SEC, 1, 'B', 100, P100);
    s.add(11 * SEC, 2, 'B', 50, P100);
    s.add(11 * SEC, 3, 'S', 80, c(1));
}

// Post one bid at `px` at the first decision, keep it while it works, never re-post.
std::function<Quote(const View&)> post_once(ob::Price px) {
    auto posted = std::make_shared<bool>(false);
    return [posted, px](const View& v) {
        if (!*posted) {
            *posted = true;
            return bid_at(px);
        }
        return v.w[0].any ? bid_at(v.w[0].price) : Quote{};
    };
}

bool near(double a, double b) { return std::fabs(a - b) < 1e-9; }

}  // namespace

// ------------------------------------------------------------------ queue fills

TEST(mm_fills_exactly_after_queue_ahead_drains) {
    Stream s;
    setup(s);
    s.exec(18 * SEC, 1, 100);
    s.del(19 * SEC, 2);  // ahead now 0: our phantom is alone at $100.00
    s.add(20 * SEC, 5, 'B', 200, P100);
    s.exec(21 * SEC, 5, 60);  // behind us: ours
    s.exec(22 * SEC, 5, 40);
    s.exec(23 * SEC, 5, 30);  // our 100 are done; this one is not ours
    Rig rig;
    rig.add(post_once(T100));
    rig.feed(s);
    const auto& a = rig.agent();
    if (a.fills.size() < 3) { CHECK(a.fills.size() >= 3); return; }
    CHECK_EQ(a.fills.size(), std::size_t{2 + 1});  // two passive fills + the EOD take
    CHECK_EQ(a.fills[0].ts, 21 * SEC);
    CHECK_EQ(a.fills[0].qty, 60u);
    CHECK_EQ(a.fills[0].ahead0, std::uint64_t{150});
    CHECK_EQ(a.fills[1].ts, 22 * SEC);
    CHECK_EQ(a.fills[1].qty, 40u);
    CHECK(a.fills[0].passive && a.fills[0].how == 0);
    CHECK(!a.fills[2].passive);
    CHECK_EQ(a.sum.buy_sh, std::uint64_t{100});
    CHECK_EQ(a.sum.anomalies, std::uint64_t{0});
}

TEST(mm_no_fill_while_queue_ahead_remains) {
    Stream s;
    setup(s);
    s.exec(18 * SEC, 1, 100);  // ref2 (50) still ahead
    s.add(20 * SEC, 5, 'B', 200, P100);
    s.exec(21 * SEC, 5, 60);   // behind us while 50 ahead: anomaly, not a fill
    s.cancel(22 * SEC, 2, 50); // X drains the rest of ahead, but trades nothing
    Rig rig;
    rig.add([](const View&) { return bid_at(T100); });
    rig.feed(s);
    const auto& a = rig.agent();
    CHECK_EQ(a.sum.buy_sh, std::uint64_t{0});
    CHECK_EQ(a.sum.anomalies, std::uint64_t{1});
}

TEST(mm_trade_through_fills_the_remainder) {
    Stream s;
    setup(s);
    s.add(12 * SEC, 4, 'B', 10, c(-1));
    s.exec(18 * SEC, 4, 5);  // display execution at $99.99, through our $100.00
    Rig rig;
    rig.add(post_once(T100));
    rig.feed(s);
    const auto& a = rig.agent();
    if (a.fills.size() < 1) { CHECK(a.fills.size() >= 1); return; }
    CHECK_EQ(a.fills[0].qty, 100u);
    CHECK_EQ(a.fills[0].price, T100);
    CHECK_EQ(a.fills[0].how, std::uint8_t{1});
    CHECK_EQ(a.fills[0].ts, 18 * SEC);
}

TEST(mm_resting_crossing_add_fills_lone_phantom) {
    Stream s;
    setup(s);
    s.del(13 * SEC, 1);
    s.del(14 * SEC, 2);              // real $100.00 bids gone; our phantom remains
    s.add(15 * SEC, 8, 'S', 30, P100);  // a resting ask AT our bid: it would have hit us
    Rig rig;
    rig.add(post_once(T100));
    rig.feed(s);
    const auto& a = rig.agent();
    if (a.fills.size() < 1) { CHECK(a.fills.size() >= 1); return; }
    CHECK_EQ(a.fills[0].qty, 30u);
    CHECK_EQ(a.fills[0].how, std::uint8_t{2});
    CHECK_EQ(a.sum.buy_sh, std::uint64_t{30});
}

TEST(mm_post_only_rejects_crossing_order) {
    Stream s;
    setup(s);
    s.add(12 * SEC, 4, 'B', 10, c(-1));
    Rig rig;
    bool posted = false;
    rig.add([&](const View&) {
        if (posted) return Quote{};
        posted = true;
        return bid_at(T100 + 1);  // at the ask
    });
    rig.feed(s);
    CHECK_EQ(rig.agent().sum.n_new, std::uint64_t{1});
    CHECK_EQ(rig.agent().sum.n_reject, std::uint64_t{1});
    CHECK_EQ(rig.agent().fills.size(), std::size_t{0});
}

// ------------------------------------------------------------------ latency

namespace {
// Post at 11s; ahead drains by 12s; at 20s an L1 change makes the strategy cancel.
// Then an order behind us executes at 20s + exec_after.
Stream cancel_race(std::uint64_t exec_after) {
    Stream s;
    setup(s);
    s.exec(12 * SEC, 1, 100);
    s.del(12 * SEC + 1, 2);
    s.add(13 * SEC, 5, 'B', 200, P100);    // behind us
    s.add(20 * SEC, 6, 'S', 20, c(1));     // L1 ask size change -> decide -> cancel
    s.exec(20 * SEC + exec_after, 5, 100); // races the cancel
    return s;
}
}  // namespace

TEST(mm_cancel_in_flight_does_not_prevent_fill) {
    Rig rig;
    rig.add([](const View& v) { return v.ts < 20 * SEC ? bid_at(T100) : Quote{}; }, 50 * US);
    rig.feed(cancel_race(20 * US));  // exec 20us after the decision: cancel lands at 50us
    const auto& a = rig.agent();
    if (a.fills.size() < 1) { CHECK(a.fills.size() >= 1); return; }
    CHECK_EQ(a.sum.n_cancel >= 1, true);
    CHECK_EQ(a.sum.buy_sh, std::uint64_t{100});
    CHECK_EQ(a.fills[0].ts, 20 * SEC + 20 * US);
}

TEST(mm_cancel_that_landed_prevents_fill) {
    Rig rig;
    rig.add([](const View& v) { return v.ts < 20 * SEC ? bid_at(T100) : Quote{}; }, 50 * US);
    rig.feed(cancel_race(60 * US));  // exec after the cancel landed
    CHECK_EQ(rig.agent().sum.buy_sh, std::uint64_t{0});
}

TEST(mm_zero_latency_lands_before_next_timestamp) {
    Rig rig;
    rig.add([](const View& v) { return v.ts < 20 * SEC ? bid_at(T100) : Quote{}; }, 0);
    rig.feed(cancel_race(1));  // even 1ns later: the cancel is already in
    CHECK_EQ(rig.agent().sum.buy_sh, std::uint64_t{0});
}

TEST(mm_post_latency_puts_later_arrivals_ahead) {
    Stream s;
    setup(s);
    s.add(11 * SEC + 10 * US, 9, 'B', 70, P100);  // arrives while our post is in flight
    s.add(11 * SEC + 80 * US, 10, 'B', 30, P100); // arrives after our post landed (50us)
    s.del(12 * SEC, 1);
    s.del(12 * SEC + 1, 2);
    s.exec(13 * SEC, 9, 70);   // the last order ahead of us
    s.exec(14 * SEC, 10, 30);  // behind us: ours
    Rig rig;
    rig.add(post_once(T100), 50 * US);
    rig.feed(s);
    const auto& a = rig.agent();
    if (a.fills.size() < 1) { CHECK(a.fills.size() >= 1); return; }
    CHECK_EQ(a.fills[0].ahead0, std::uint64_t{220});
    CHECK_EQ(a.fills[0].ts, 14 * SEC);
    CHECK_EQ(a.fills[0].qty, 30u);
    CHECK_EQ(a.fills[0].t_live, 11 * SEC + 50 * US);
}

// ------------------------------------------------------------------ priority

TEST(mm_repost_joins_back_of_queue) {
    Stream s;
    setup(s);
    s.add(13 * SEC, 5, 'B', 70, P100);  // behind our first order
    s.add(15 * SEC, 6, 'S', 10, c(1));  // L1 change: strategy pulls
    s.add(16 * SEC, 7, 'S', 10, c(1));  // L1 change: strategy re-posts
    s.exec(17 * SEC, 1, 100);
    s.exec(18 * SEC, 2, 50);
    s.exec(19 * SEC, 5, 70);  // first order would have been filled here; the re-post is behind it
    s.add(20 * SEC, 8, 'B', 100, P100);
    s.exec(21 * SEC, 8, 100);  // ours
    Rig rig;
    rig.add([](const View& v) {
        if (v.ts == 15 * SEC) return Quote{};
        if (v.w[0].any && v.ts > 16 * SEC) return bid_at(T100);
        return v.ts <= 16 * SEC ? bid_at(T100) : Quote{};
    });
    rig.feed(s);
    const auto& a = rig.agent();
    if (a.fills.size() < 1) { CHECK(a.fills.size() >= 1); return; }
    CHECK_EQ(a.sum.n_new >= 2, true);
    CHECK_EQ(a.fills[0].ahead0, std::uint64_t{220});
    CHECK_EQ(a.fills[0].ts, 21 * SEC);
    CHECK_EQ(a.fills[0].qty, 100u);
}

TEST(mm_replace_inside_one_timestamp_causes_no_churn) {
    // 'U' = delete + add with the same timestamp; between the halves the bid level is
    // empty. Decisions happen at the end of the timestamp batch, so a join-the-best
    // strategy keeps its order (and its priority).
    Stream s;
    setup(s);
    s.add(12 * SEC, 4, 'B', 10, c(-1));
    s.del(13 * SEC, 2);
    s.replace(14 * SEC, 1, 11, 100, P100);  // the only real $100.00 bid, re-added behind us
    s.add(15 * SEC, 12, 'B', 40, P100);
    s.exec(16 * SEC, 11, 60);               // behind us, nobody ahead: ours
    Rig rig;
    rig.add([](const View& v) { return bid_at(v.mkt.bid); });
    rig.feed(s);
    const auto& a = rig.agent();
    if (a.fills.size() < 1) { CHECK(a.fills.size() >= 1); return; }
    CHECK_EQ(a.sum.n_cancel, std::uint64_t{1});  // only the end-of-day cancel
    CHECK_EQ(a.fills[0].qty, 60u);
    CHECK_EQ(a.fills[0].ts, 16 * SEC);
}

// ------------------------------------------------------------------ inventory

TEST(mm_inventory_cap_blocks_new_orders) {
    Stream s;
    setup(s);
    s.exec(12 * SEC, 1, 100);
    s.del(12 * SEC + 1, 2);
    s.add(13 * SEC, 5, 'B', 500, P100);
    s.exec(14 * SEC, 5, 100);  // we fill 100: at the cap
    s.add(15 * SEC, 6, 'S', 10, c(1));
    s.exec(16 * SEC, 5, 100);  // would be ours if we had re-posted
    Rig rig;
    rig.add([](const View&) { return bid_at(T100); }, 0, /*cap=*/100);
    rig.feed(s);
    const auto& a = rig.agent();
    CHECK_EQ(a.sum.n_new, std::uint64_t{1});
    CHECK_EQ(a.sum.buy_sh, std::uint64_t{100});
    CHECK_EQ(a.sum.max_inv, std::int64_t{100});
}

TEST(mm_flatten_accounting_markouts_fees_and_rebate) {
    // Buy 100 @ $100.00 passively at 15s (mid $100.005), mid path afterwards:
    // 15.0s -> 100.000, 15.5s -> 100.005, 20s -> 100.015. Flatten at t_stop = 30s by
    // selling into bids 50 @ 100.00, 10 @ 99.99, 40 @ 99.98 (mid 100.015).
    Stream s;
    s.dir(7, "AAPL");
    s.sys(10 * SEC, 'Q');
    s.add(11 * SEC, 1, 'B', 100, P100);
    s.add(11 * SEC, 3, 'S', 80, c(1));
    s.add(12 * SEC, 4, 'B', 10, c(-1));
    s.add(12 * SEC, 9, 'S', 100, c(3));
    s.exec(13 * SEC, 1, 100);            // ahead 0; real best bid now 99.99
    s.add(14 * SEC, 5, 'B', 100, P100);  // behind us
    s.exec(15 * SEC, 5, 100);            // ours: 100 @ 100.00
    s.add(15 * SEC + SEC / 2, 8, 'B', 50, P100);
    s.add(16 * SEC, 6, 'B', 200, c(-2));
    s.del(20 * SEC, 3);                  // ask -> 100.03
    s.add(31 * SEC, 10, 'S', 10, c(5));  // past t_stop: triggers the flatten
    SimConfig cf = test_cfg();
    cf.t_stop = 30 * SEC;
    cf.rebate = 0.0025;
    cf.take_fee = 0.0030;
    Rig rig(cf);
    rig.add(post_once(T100));
    rig.feed(s);
    const auto& a = rig.agent();
    const auto& S = a.sum;
    CHECK_EQ(a.inv, std::int64_t{0});
    CHECK_EQ(S.buy_sh, std::uint64_t{100});
    CHECK_EQ(S.take_sh, std::uint64_t{100});
    CHECK(near(S.spread, 0.50));             // 100 * 0.5 tick
    CHECK(near(S.rebate, 0.25));             // 100 * $0.0025
    CHECK(near(S.take_fee, 0.30));           // 100 * $0.0030
    CHECK(near(S.take_cost, -2.40));         // -(50*1.5 + 10*2.5 + 40*3.5) ticks
    CHECK(near(S.as[1], -0.50));             // +100ms: mid 100.000
    CHECK(near(S.as[2], 0.0));               // +1s:    mid 100.005
    CHECK(near(S.as[3], 1.00));              // +10s:   mid 100.015
    CHECK(near(S.as[4], 1.00));              // +60s
    // cash: -100*100.00 + 50*100.00 + 10*99.99 + 40*99.98 = -$0.90
    CHECK(near(S.net, -0.90 + 0.25 - 0.30));
    CHECK(near(S.inv_pnl, 1.00));            // 100 sh * (100.015 - 100.005)
    CHECK(near(S.spread + S.rebate - S.take_fee + S.take_cost + S.inv_pnl, S.net));
    CHECK(near(S.sell_notional, 50 * 100.00 + 10 * 99.99 + 40 * 99.98));
}

TEST(mm_flatten_waits_for_inflight_cancel_and_counts_late_fill) {
    // At t_stop the agent's bid is live with nobody ahead. The cancel takes 50us; an
    // execution behind us lands first, so the flatten must cover that late fill too.
    Stream s;
    setup(s);
    s.exec(12 * SEC, 1, 100);
    s.del(12 * SEC + 1, 2);
    s.add(13 * SEC, 5, 'B', 300, P100);
    s.add(13 * SEC, 4, 'B', 500, c(-1));
    s.add(30 * SEC, 6, 'S', 10, c(5));       // first message past t_stop: cancel sent
    s.exec(30 * SEC + 10 * US, 5, 100);      // fills us before the cancel lands
    s.add(30 * SEC + 100 * US, 7, 'S', 10, c(5));
    SimConfig cf = test_cfg();
    cf.t_stop = 30 * SEC;
    Rig rig(cf);
    rig.add([](const View&) { return bid_at(T100); }, 50 * US);
    rig.feed(s);
    const auto& a = rig.agent();
    CHECK_EQ(a.sum.buy_sh, std::uint64_t{100});
    CHECK_EQ(a.sum.take_sh, std::uint64_t{100});
    CHECK_EQ(a.inv, std::int64_t{0});
}

// ------------------------------------------------------------------ strategy family

TEST(param_strategy_qi_filter_and_join_limits) {
    Stream s;
    setup(s);  // bid 150 vs ask 80: QI = +0.304
    s.add(12 * SEC, 4, 'S', 10, c(2));
    Params p;
    p.qi_pull = 0.2;  // QI > 0.2: pull the ask, keep the bid
    ParamStrategy st(p);
    Rig rig;
    Runner& r = rig.add([&](const View& v) { return st.decide(v); });
    (void)r;
    rig.feed(s);
    const auto& a = rig.agent();
    CHECK_EQ(a.sum.n_new, std::uint64_t{1});  // bid only

    Params p2;
    p2.join_max = 100;  // bid queue 150 > 100: don't join; ask queue 80: join
    ParamStrategy st2(p2);
    Rig rig2;
    rig2.add([&](const View& v) { return st2.decide(v); });
    Stream s2;
    setup(s2);
    s2.add(12 * SEC, 4, 'S', 10, c(2));
    rig2.feed(s2);
    CHECK_EQ(rig2.agent().sum.n_new, std::uint64_t{1});
    CHECK_EQ(rig2.agent().orders[0].size() + rig2.agent().orders[1].size(), std::size_t{0});
}

TEST(param_strategy_qi_hysteresis_keeps_but_does_not_rejoin) {
    // Ask side only. pull at QI > 0.5, join only at QI <= 0.2.
    Stream s;
    s.dir(7, "AAPL");
    s.sys(10 * SEC, 'Q');
    s.add(11 * SEC, 1, 'B', 50, P100);
    s.add(11 * SEC, 3, 'S', 80, c(1));   // QI = -0.23: join the ask
    s.add(12 * SEC, 2, 'B', 100, P100);  // QI = +0.30: keep (have an order)
    s.add(13 * SEC, 4, 'B', 150, P100);  // QI = +0.58: pull
    s.del(14 * SEC, 4);                  // QI = +0.30: no re-join
    s.add(15 * SEC, 5, 'S', 10, c(2));   // (L1 unchanged; no decision)
    Params p;
    p.qi_pull = 0.5;
    p.qi_join = 0.2;
    ParamStrategy st(p);
    Rig rig;
    rig.add([&](const View& v) {
        Quote q = st.decide(v);
        q.px[0] = kNoPrice;
        return q;
    });
    rig.feed(s);
    CHECK_EQ(rig.agent().sum.n_new, std::uint64_t{1});
    CHECK_EQ(rig.agent().sum.n_cancel, std::uint64_t{1});
}

TEST(param_strategy_qi_reduce_relaxes_inventory_reducing_side) {
    // A sweep through our bid leaves us long 100 with QI = +0.33. qi_pull = 0.2 would pull
    // the ask; qi_reduce = 0.5 keeps the inventory-reducing ask quoted.
    auto run_with = [](double qi_reduce) {
        Stream s;
        s.dir(7, "AAPL");
        s.sys(10 * SEC, 'Q');
        s.add(11 * SEC, 1, 'B', 100, P100);
        s.add(11 * SEC, 4, 'B', 10, c(-1));
        s.add(11 * SEC, 5, 'B', 200, c(-2));
        s.add(11 * SEC, 3, 'S', 100, c(1));  // QI = 0: quote both sides
        s.exec(12 * SEC, 1, 100);
        s.exec(12 * SEC, 4, 10);             // through our $100.00 bid: filled 100
        s.add(13 * SEC, 6, 'S', 10, c(5));
        Params p;
        p.qi_pull = 0.2;
        p.qi_reduce = qi_reduce;
        auto st = std::make_shared<ParamStrategy>(p);
        Rig rig;
        rig.add([st](const View& v) { return st->decide(v); }, 0, /*cap=*/100);
        rig.feed(s);
        return rig.agent().sum;
    };
    const Summary with = run_with(0.5), without = run_with(NAN);
    CHECK_EQ(with.buy_sh, std::uint64_t{100});
    CHECK(with.live_s[1] > 500);    // ask kept until the end-of-day cancel
    CHECK(without.live_s[1] < 5);   // ask pulled at the 12s decision
}

TEST(param_strategy_min_queue_and_window) {
    Stream s;
    setup(s);  // bid 150, ask 80
    s.add(12 * SEC, 4, 'S', 10, c(2));
    Params p;
    p.min_q = 100;  // ask queue 80 < 100: no ask
    p.t_from = 11 * SEC;
    ParamStrategy st(p);
    Rig rig;
    rig.add([&](const View& v) { return st.decide(v); });
    rig.feed(s);
    CHECK_EQ(rig.agent().sum.n_new, std::uint64_t{1});
    Params p2;
    p2.t_to = 11 * SEC;  // window closed before the first decision
    ParamStrategy st2(p2);
    Rig rig2;
    rig2.add([&](const View& v) { return st2.decide(v); });
    Stream s2;
    setup(s2);
    rig2.feed(s2);
    CHECK_EQ(rig2.agent().sum.n_new, std::uint64_t{0});
}

// ------------------------------------------------------------------ differential vs QueueSim

namespace {
struct LiveOrder {
    char side;
    std::uint32_t price4;
    std::uint32_t qty;
};

// Random single-symbol stream that never crosses itself: adds, partial cancels,
// deletes, executions (mostly at the front of the best level), unique timestamps.
Stream random_stream(std::uint32_t seed, int n) {
    std::mt19937 rng(seed);
    auto R = [&](int k) { return static_cast<int>(rng() % static_cast<unsigned>(k)); };
    Stream s;
    s.dir(7, "AAPL");
    s.sys(10 * SEC, 'Q');
    std::map<std::uint64_t, LiveOrder> live;
    std::uint64_t ref = 1, ts = 11 * SEC;
    auto best = [&](char side) {
        std::int64_t b = side == 'B' ? -1 : (1ll << 40);
        for (const auto& [r, o] : live)
            if (o.side == side) b = side == 'B' ? std::max<std::int64_t>(b, o.price4) : std::min<std::int64_t>(b, o.price4);
        return b;
    };
    auto add = [&](char side, std::uint32_t px) {
        const std::uint32_t q = 1 + static_cast<std::uint32_t>(R(300));
        s.add(ts, ref, side, q, px);
        live[ref++] = {side, px, q};
    };
    for (int i = 0; i < 6; ++i) {
        add('B', c(-R(3)));
        add('S', c(1 + R(3)));
    }
    for (int i = 0; i < n; ++i) {
        ts += 1 + static_cast<std::uint64_t>(R(100'000'000));
        const int r = R(100);
        if (r < 45 || live.size() < 4) {
            const char side = R(2) ? 'B' : 'S';
            const std::int64_t bb = best('B'), ba = best('S');
            std::int64_t px;
            if (side == 'B') px = (ba < (1ll << 40) ? ba - 1 : static_cast<std::int64_t>(P100)) - 100 * R(4);
            else px = (bb >= 0 ? bb + 100 : static_cast<std::int64_t>(c(1))) + 100 * R(4);
            if (side == 'B' && ba < (1ll << 40) && px >= ba) px = ba - 100;
            if (side == 'S' && bb >= 0 && px <= bb) px = bb + 100;
            add(side, static_cast<std::uint32_t>((px / 100) * 100));
            continue;
        }
        auto it = live.begin();
        std::advance(it, R(static_cast<int>(live.size())));
        if (r < 60) {
            if (it->second.qty > 1) {
                const std::uint32_t k = 1 + static_cast<std::uint32_t>(R(static_cast<int>(it->second.qty - 1)));
                s.cancel(ts, it->first, k);
                it->second.qty -= k;
            }
        } else if (r < 75) {
            s.del(ts, it->first);
            live.erase(it);
        } else {
            if (R(10) < 7) {  // front of a best level
                const char side = R(2) ? 'B' : 'S';
                const std::int64_t b = best(side);
                for (auto j = live.begin(); j != live.end(); ++j)
                    if (j->second.side == side && j->second.price4 == b) { it = j; break; }
            }
            const std::uint32_t k = 1 + static_cast<std::uint32_t>(R(static_cast<int>(it->second.qty)));
            s.exec(ts, it->first, k);
            it->second.qty -= k;
            if (it->second.qty == 0) live.erase(it);
        }
    }
    return s;
}

void run_builder(const Stream& s, BookBuilder& b) {
    std::FILE* f = fmemopen(const_cast<std::uint8_t*>(s.bytes.data()), s.bytes.size(), "rb");
    Reader r(f);
    MsgView m;
    while (r.next(m)) b.apply(m);
    std::fclose(f);
}
}  // namespace

TEST(mm_phantom_fills_match_queue_sim_on_random_streams) {
    int compared = 0, with_fills = 0;
    for (std::uint32_t seed = 1; seed <= 300; ++seed) {
        const Stream s = random_stream(seed, 600);
        // QueueSim: first trial joins the best bid; huge horizon.
        BookBuilder qb(one_symbol());
        QueueSim qs(QueueSim::Config{100, 5 * SEC, 100000 * SEC, ob::Side::Buy}, &qb);
        qb.set_sink(&qs);
        run_builder(s, qb);
        qs.flush(qb.last_ts());
        if (qs.trials().empty()) continue;
        const auto& t = qs.trials()[0];

        SimConfig cf = test_cfg();
        cf.fill_on_crossing_add = false;  // QueueSim has no such rule
        cf.decide_every_batch = true;     // QueueSim samples on any event
        cf.t_stop = 100000 * SEC;
        cf.t_close = 100001 * SEC;
        Rig rig(cf);
        ob::Price px = kNoPrice;
        rig.add([&](const View& v) {
            if (v.ts == t.t0 && px == kNoPrice) px = v.mkt.bid;
            if (px != kNoPrice && (v.w[0].any || v.ts == t.t0)) return bid_at(px);
            return Quote{};
        });
        rig.feed(s);
        const auto& a = rig.agent();
        std::uint32_t filled = 0;
        std::uint64_t first = 0;
        for (const auto& f : a.fills)
            if (f.passive) {
                filled += f.qty;
                if (!first) first = f.ts;
            }
        ++compared;
        with_fills += filled > 0;
        CHECK_EQ(px, t.price);
        CHECK_EQ(filled, 100u - t.remaining);
        CHECK_EQ(first, t.t_first);
        CHECK_EQ(a.sum.anomalies, std::uint64_t{t.anomalies});
        if (filled != 100u - t.remaining || first != t.t_first) {
            std::printf("  seed %u: mm filled %u first %llu, queue_sim filled %u first %llu\n", seed,
                        filled, static_cast<unsigned long long>(first), 100u - t.remaining,
                        static_cast<unsigned long long>(t.t_first));
            break;
        }
    }
    CHECK(compared >= 250);
    CHECK(with_fills >= 50);
    std::printf("  differential: %d streams compared, %d with fills\n", compared, with_fills);
}

int main() { return tf::run(); }
