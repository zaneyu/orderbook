// Tests for the fixed-clock feature sampler (itch/features.hpp): hand-computed CKS OFI
// on synthesized best-quote transitions, aggressor-side signing, the clock-grid
// no-look-ahead contract, and an end-to-end pass through the real Reader + builder.
#include <cstdint>
#include <cstdio>
#include <vector>

#include "framework.hpp"
#include "itch/book_builder.hpp"
#include "itch/features.hpp"
#include "itch/itch.hpp"

using namespace itch;
using ob::Side;

namespace {

constexpr std::uint64_t MS = 1'000'000ull;
constexpr std::uint64_t SEC = 1'000 * MS;

using Top = FeatureSampler::Top;
Top top(ob::Price bid, std::uint64_t qb, ob::Price ask, std::uint64_t qa) {
    return Top{true, true, bid, ask, qb, qa};
}

// A sampler over one hand-driven book, 100 ms grid, window (0, 10 s].
struct Rig {
    ob::OrderBook book{1 << 12, 1 << 10};
    std::vector<FeatureSampler::Row> rows;
    FeatureSampler s;
    std::vector<ob::Trade> scratch;

    Rig()
        : s(FeatureSampler::Config{100 * MS, 0, 10 * SEC}, {&book},
            [this](const FeatureSampler::Row& r) { rows.push_back(r); }) {}

    // One "message": advance the clock, mutate the book, report the event, close it.
    void add(std::uint64_t ts, ob::OrderId id, Side side, ob::Price px, ob::Qty q) {
        s.advance_to(ts);
        book.rest_only(id, side, px, q);
        s.on_event({Event::Add, 0, side, px, id, q, ts});
        s.end_message();
    }
    void exec(std::uint64_t ts, ob::OrderId id, Side side, ob::Price px, ob::Qty q, ob::Qty left) {
        s.advance_to(ts);
        if (left == 0) book.cancel(id);
        else { book.modify(id, px, left, scratch); scratch.clear(); }
        s.on_event({Event::Exec, 0, side, px, id, q, ts});
        s.end_message();
    }
    void remove(std::uint64_t ts, ob::OrderId id, Side side, ob::Price px, ob::Qty q) {
        s.advance_to(ts);
        book.cancel(id);
        s.on_event({Event::Remove, 0, side, px, id, q, ts});
        s.end_message();
    }
};

// ---- binary fixture helpers (same wire layout as test_itch.cpp) --------------------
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
    void dir(std::uint16_t locate, const char* stock) {
        Wire m; m.u8('R'); m.u16(locate); m.u16(0); m.u48(0); m.str8(stock);
        while (m.bytes.size() < 39) m.u8(0);
        put(m);
    }
    void add(std::uint64_t ts, std::uint64_t ref, char side, std::uint32_t shares,
             std::uint32_t price4) {
        Wire m; m.u8('A'); m.u16(7); m.u16(0); m.u48(ts); m.u64(ref);
        m.u8(static_cast<std::uint8_t>(side)); m.u32(shares); m.str8("AAPL"); m.u32(price4);
        put(m);
    }
    void exec(std::uint64_t ts, std::uint64_t ref, std::uint32_t shares) {
        Wire m; m.u8('E'); m.u16(7); m.u16(0); m.u48(ts); m.u64(ref); m.u32(shares); m.u64(1);
        put(m);
    }
    void hidden(std::uint64_t ts, std::uint32_t shares, std::uint32_t price4) {
        Wire m; m.u8('P'); m.u16(7); m.u16(0); m.u48(ts); m.u64(0); m.u8('B'); m.u32(shares);
        m.str8("AAPL"); m.u32(price4); m.u64(2);
        put(m);
    }
    void replace(std::uint64_t ts, std::uint64_t orig, std::uint64_t nref,
                 std::uint32_t shares, std::uint32_t price4) {
        Wire m; m.u8('U'); m.u16(7); m.u16(0); m.u48(ts); m.u64(orig); m.u64(nref);
        m.u32(shares); m.u32(price4);
        put(m);
    }
};

}  // namespace

// ------------------------------------------------------------- CKS e_n by hand

TEST(ofi_increment_unchanged_prices_is_size_change) {
    // bid 100x500 -> 100x700 : +200 ; ask 101x300 -> 101x200 : +100 (ask shrank)
    CHECK_EQ(FeatureSampler::ofi_increment(top(100, 500, 101, 300), top(100, 700, 101, 200)),
             std::int64_t{300});
}

TEST(ofi_increment_bid_up_counts_new_queue) {
    // bid improves 100 -> 101 (new q 50): +50 ; ask unchanged 102x300 -> 102x300 : 0
    CHECK_EQ(FeatureSampler::ofi_increment(top(100, 500, 102, 300), top(101, 50, 102, 300)),
             std::int64_t{50});
}

TEST(ofi_increment_bid_down_removes_old_queue) {
    // bid falls 100 -> 99 (old q 500): -500
    CHECK_EQ(FeatureSampler::ofi_increment(top(100, 500, 101, 300), top(99, 900, 101, 300)),
             std::int64_t{-500});
}

TEST(ofi_increment_ask_moves) {
    // ask improves 102 -> 101 (new q 40): -40
    CHECK_EQ(FeatureSampler::ofi_increment(top(100, 500, 102, 300), top(100, 500, 101, 40)),
             std::int64_t{-40});
    // ask up 101 -> 102 (old q 300 consumed/cancelled): +300
    CHECK_EQ(FeatureSampler::ofi_increment(top(100, 500, 101, 300), top(100, 500, 102, 999)),
             std::int64_t{300});
}

TEST(ofi_increment_empty_side_contributes_zero) {
    Top p = top(100, 500, 101, 300), c = top(100, 800, 101, 300);
    c.has_ask = false;
    CHECK_EQ(FeatureSampler::ofi_increment(p, c), std::int64_t{300});
}

// ------------------------------------------------------------- sampler over a grid

TEST(sampler_accumulates_ofi_and_signed_volume_per_interval) {
    Rig r;
    // interval (0, 100ms]
    r.add(10 * MS, 1, Side::Buy, 100, 500);   // bid appears: no prior bid -> 0
    r.add(20 * MS, 2, Side::Sell, 101, 300);  // ask appears: no prior ask -> 0
    r.add(30 * MS, 3, Side::Buy, 100, 200);   // bid 500 -> 700: +200
    r.exec(40 * MS, 2, Side::Sell, 101, 100, 200);  // ask 300 -> 200: +100; buyer lifts 100
    // interval (100, 200ms]
    r.exec(150 * MS, 1, Side::Buy, 100, 500, 0);  // bid queue 700 -> 200 (same px): -500
                                                  // seller hits 500
    r.remove(160 * MS, 3, Side::Buy, 100, 200);   // bid side empties: 0 (CKS undefined)
    r.add(170 * MS, 4, Side::Buy, 99, 50);        // bid reappears from empty: 0
    r.add(250 * MS, 5, Side::Sell, 100, 10);      // ask improves 101 -> 100 (q 10): -10
    r.s.advance_to(301 * MS);

    CHECK_EQ(r.rows.size(), std::size_t{3});
    if (r.rows.size() != 3) return;
    const auto& a = r.rows[0];
    CHECK_EQ(a.ts, 100 * MS);
    CHECK_EQ(a.ofi, std::int64_t{300});
    CHECK_EQ(a.signed_vol, std::int64_t{100});
    CHECK_EQ(a.buy_vol, std::uint64_t{100});
    CHECK_EQ(a.n_trades, 1u);
    CHECK_EQ(a.n_events, 4u);
    CHECK_EQ(a.bid, 100);
    CHECK_EQ(a.ask, 101);
    CHECK_EQ(a.bsz[0], std::uint64_t{700});
    CHECK_EQ(a.asz[0], std::uint64_t{200});
    const auto& b = r.rows[1];
    CHECK_EQ(b.ts, 200 * MS);
    CHECK_EQ(b.ofi, std::int64_t{-500});
    CHECK_EQ(b.signed_vol, std::int64_t{-500});
    CHECK_EQ(b.sell_vol, std::uint64_t{500});
    CHECK_EQ(b.bid, 99);
    CHECK_EQ(b.bsz[0], std::uint64_t{50});
    const auto& c = r.rows[2];
    CHECK_EQ(c.ofi, std::int64_t{-10});
    CHECK_EQ(c.ask, 100);
    CHECK_EQ(c.asz[0], std::uint64_t{10});
    CHECK_EQ(c.asz[1], std::uint64_t{200});  // level 2 = old best 101
}

TEST(sampler_row_at_T_includes_event_at_T_but_not_after) {
    Rig r;
    r.add(50 * MS, 1, Side::Buy, 100, 100);
    r.add(50 * MS, 2, Side::Sell, 101, 100);
    r.add(100 * MS, 3, Side::Buy, 100, 40);   // exactly at T=100ms: belongs to row T
    r.add(100 * MS + 1, 4, Side::Buy, 100, 9);  // 1 ns later: must NOT leak into row T
    r.s.advance_to(201 * MS);
    CHECK(r.rows.size() >= 1);
    if (r.rows.empty()) return;
    CHECK_EQ(r.rows[0].ts, 100 * MS);
    CHECK_EQ(r.rows[0].bsz[0], std::uint64_t{140});
    CHECK_EQ(r.rows[0].ofi, std::int64_t{40});
    CHECK_EQ(r.rows[1].bsz[0], std::uint64_t{149});
    CHECK_EQ(r.rows[1].ofi, std::int64_t{9});
}

TEST(sampler_emits_quiet_intervals_and_respects_window) {
    ob::OrderBook book(1 << 12, 64);
    std::vector<FeatureSampler::Row> rows;
    FeatureSampler s({100 * MS, 200 * MS, 500 * MS}, {&book},
                     [&](const FeatureSampler::Row& r) { rows.push_back(r); });
    s.advance_to(1);
    s.advance_to(2 * SEC);
    CHECK_EQ(rows.size(), std::size_t{3});  // 300, 400, 500 ms: window is (start, end]
    if (rows.size() == 3) {
        CHECK_EQ(rows[0].ts, 300 * MS);
        CHECK_EQ(rows[2].ts, 500 * MS);
        CHECK(!rows[0].has_bid);
        CHECK_EQ(rows[0].n_events, 0u);
    }
}

// ------------------------------------------------------- end-to-end via the builder

TEST(sampler_end_to_end_replace_is_one_transition) {
    Stream st;
    st.dir(7, "AAPL");
    st.add(10 * MS, 1, 'B', 300, 1000000);  // bid $100.00 x300 (tick 10000)
    st.add(20 * MS, 2, 'S', 200, 1000100);  // ask $100.01 x200
    st.add(30 * MS, 3, 'B', 100, 990000);   // deeper bid $99.00 x100
    // U: order 1 moves 100.00 -> 99.00 (bid falls to 99.00, queue 100+300).
    // As one transition: bid down -> -300 (old queue). Split into delete+add it would
    // have been -300 (100.00 -> 99.00 x100) then +300 (99 x100 -> 99 x400) = 0.
    st.replace(40 * MS, 1, 4, 300, 990000);
    st.exec(60 * MS, 2, 50);                 // buyer lifts 50 at the ask: OFI +50
    st.add(150 * MS, 5, 'S', 1, 1000000);    // next interval: ask improves (-1)

    BookBuilder::Config cfg;
    cfg.symbols = {"AAPL"};
    cfg.reserve_orders = 1 << 10;
    BookBuilder b(cfg);
    std::vector<FeatureSampler::Row> rows;
    FeatureSampler s({100 * MS, 0, 200 * MS}, {&b.book(0)},
                     [&](const FeatureSampler::Row& r) { rows.push_back(r); });
    b.set_sink(&s);

    std::FILE* f = fmemopen(st.bytes.data(), st.bytes.size(), "rb");
    Reader rd(f);
    MsgView m;
    std::uint64_t ts = 0;
    while (rd.next(m)) {
        if (message_ts(m, ts)) s.advance_to(ts);
        b.apply(m);
        s.end_message();
    }
    std::fclose(f);
    s.advance_to(1 * SEC);

    CHECK_EQ(rows.size(), std::size_t{2});
    if (rows.size() != 2) return;
    CHECK_EQ(rows[0].ofi, std::int64_t{-300 + 50});
    CHECK_EQ(rows[0].bid, 9900);
    CHECK_EQ(rows[0].bsz[0], std::uint64_t{400});
    CHECK_EQ(rows[0].asz[0], std::uint64_t{150});
    CHECK_EQ(rows[0].signed_vol, std::int64_t{50});
    CHECK_EQ(rows[0].n_trades, 1u);
    CHECK_EQ(rows[0].n_events, 5u);  // 3 adds, 1 replace, 1 exec (directory: no book event)
    CHECK_EQ(rows[1].ofi, std::int64_t{-1});
    CHECK_EQ(rows[1].ask, 10000);
}

// ------------------------------------------------------- multi-level OFI (XGH)

using Snap = FeatureSampler::Snap;
Snap snap2(ob::Price b1, std::uint64_t qb1, ob::Price b2, std::uint64_t qb2, ob::Price a1,
           std::uint64_t qa1, ob::Price a2, std::uint64_t qa2) {
    Snap s;
    s.has_bid = s.has_ask = true;
    s.nb = s.na = 2;
    s.bpx[0] = b1; s.bsz[0] = qb1; s.bpx[1] = b2; s.bsz[1] = qb2;
    s.apx[0] = a1; s.asz[0] = qa1; s.apx[1] = a2; s.asz[1] = qa2;
    return s;
}

TEST(mlofi_level2_by_hand) {
    // level 2: bid 99x400 -> 99x250 (same px): +250-400 = -150;
    //          ask 103x100 -> 104x700 (ask level-2 price up): +100 (old queue gone)
    const Snap p = snap2(100, 500, 99, 400, 101, 300, 103, 100);
    const Snap c = snap2(100, 500, 99, 250, 101, 300, 104, 700);
    CHECK_EQ(FeatureSampler::mlofi_increment(p, c, 1), std::int64_t{-150 + 100});
    // level 1 unchanged -> 0; level 3 absent on both -> 0
    CHECK_EQ(FeatureSampler::mlofi_increment(p, c, 0), std::int64_t{0});
    CHECK_EQ(FeatureSampler::mlofi_increment(p, c, 2), std::int64_t{0});
    // level 2 bid price improves 99 -> 100 (old best 100 became level... any): +q_new
    const Snap c2 = snap2(101, 10, 100, 500, 102, 300, 103, 100);
    CHECK_EQ(FeatureSampler::mlofi_increment(p, c2, 1), std::int64_t{500 - 0});
    // level 1 on the same transition: bid up (+10), ask up 101 -> 102 (+300)
    CHECK_EQ(FeatureSampler::mlofi_increment(p, c2, 0), std::int64_t{10 + 300});
}

TEST(sampler_mlofi_level1_equals_cks_and_level2_tracks_depth) {
    Rig r;
    r.add(10 * MS, 1, Side::Buy, 100, 500);
    r.add(11 * MS, 2, Side::Buy, 99, 300);    // level 2 appears: no prior level 2 -> 0
    r.add(12 * MS, 3, Side::Sell, 101, 200);
    r.add(13 * MS, 4, Side::Buy, 99, 50);     // level 2: 300 -> 350 : +50
    r.exec(14 * MS, 1, Side::Buy, 100, 500, 0);  // bid 100 gone: L1 100x500 -> 99x350 : -500
                                                 // L2 99x350 -> absent : 0
    r.s.advance_to(101 * MS);
    CHECK_EQ(r.rows.size(), std::size_t{1});
    if (r.rows.empty()) return;
    CHECK_EQ(r.rows[0].mlofi[0], r.rows[0].ofi);
    CHECK_EQ(r.rows[0].ofi, std::int64_t{-500});
    CHECK_EQ(r.rows[0].mlofi[1], std::int64_t{50});
    CHECK_EQ(r.rows[0].bpx[0], 99);
    CHECK_EQ(r.rows[0].bpx[1], -1);
    CHECK_EQ(r.rows[0].apx[0], 101);
}

// ------------------------------------------------------- touch flows, aggressor runs

TEST(sampler_touch_flow_decomposition) {
    Rig r;
    r.add(1 * MS, 1, Side::Buy, 100, 500);   // first bid: no prior bid -> counts as touch add
    r.add(2 * MS, 2, Side::Sell, 102, 300);  // first ask: touch add 300
    r.add(3 * MS, 3, Side::Buy, 100, 200);   // joins best bid: add_b +200
    r.add(4 * MS, 4, Side::Buy, 99, 900);    // behind the touch: not counted
    r.add(5 * MS, 5, Side::Buy, 101, 50);    // improves the bid: add_b +50
    r.remove(6 * MS, 3, Side::Buy, 100, 200);  // 100 is no longer the best bid: not touch
    r.remove(7 * MS, 5, Side::Buy, 101, 50);   // cancel at the touch: can_b +50
    r.exec(8 * MS, 2, Side::Sell, 102, 100, 200);  // ask touch executed: exe_a +100
    r.exec(9 * MS, 1, Side::Buy, 100, 120, 380);   // bid touch executed: exe_b +120
    r.s.advance_to(101 * MS);
    CHECK_EQ(r.rows.size(), std::size_t{1});
    if (r.rows.empty()) return;
    const auto& a = r.rows[0];
    CHECK_EQ(a.add_b, std::uint64_t{500 + 200 + 50});
    CHECK_EQ(a.add_a, std::uint64_t{300});
    CHECK_EQ(a.can_b, std::uint64_t{50});
    CHECK_EQ(a.can_a, std::uint64_t{0});
    CHECK_EQ(a.exe_a, std::uint64_t{100});
    CHECK_EQ(a.exe_b, std::uint64_t{120});
}

TEST(sampler_aggressor_runs) {
    Rig r;
    r.add(1 * MS, 1, Side::Sell, 101, 1000);
    r.add(1 * MS, 2, Side::Buy, 100, 1000);
    r.exec(10 * MS, 1, Side::Sell, 101, 10, 990);  // buyer #1 (first: no predecessor)
    r.exec(10 * MS, 1, Side::Sell, 101, 10, 980);  // same ts, same sign: same aggressor
    r.exec(20 * MS, 1, Side::Sell, 101, 10, 970);  // buyer #2: same sign as previous
    r.exec(30 * MS, 2, Side::Buy, 100, 10, 990);   // seller: sign change
    r.exec(30 * MS, 1, Side::Sell, 101, 10, 960);  // same ts, sign change: new aggressor
    r.s.advance_to(101 * MS);
    CHECK_EQ(r.rows.size(), std::size_t{1});
    if (r.rows.empty()) return;
    CHECK_EQ(r.rows[0].n_aggr, 4u);
    CHECK_EQ(r.rows[0].n_aggr_same, 1u);
    CHECK_EQ(r.rows[0].n_trades, 5u);
}

TEST(sampler_hidden_trades_signed_against_mid) {
    Rig r;
    r.add(1 * MS, 1, Side::Buy, 100, 100);   // bid $1.00
    r.add(1 * MS, 2, Side::Sell, 101, 100);  // ask $1.01, mid $1.005
    r.s.on_hidden_trade(0, 7, 10100, 2 * MS);  // at the ask: buyer
    r.s.on_hidden_trade(0, 5, 10000, 3 * MS);  // at the bid: seller
    r.s.on_hidden_trade(0, 3, 10050, 4 * MS);  // midpoint: unsigned
    r.s.on_hidden_trade(0, 2, 10051, 5 * MS);  // above mid (sub-penny): buyer
    r.s.advance_to(101 * MS);
    CHECK_EQ(r.rows.size(), std::size_t{1});
    if (r.rows.empty()) return;
    CHECK_EQ(r.rows[0].hid_buy, std::uint64_t{9});
    CHECK_EQ(r.rows[0].hid_sell, std::uint64_t{5});
    CHECK_EQ(r.rows[0].hid_mid, std::uint64_t{3});
    CHECK_EQ(r.rows[0].n_hidden, 4u);
    CHECK_EQ(r.rows[0].n_trades, 0u);  // hidden fills are not displayed executions
}

TEST(builder_delivers_hidden_trades_to_sink) {
    Stream st;
    st.dir(7, "AAPL");
    st.add(10 * MS, 1, 'B', 300, 1000000);  // bid $100.00
    st.add(20 * MS, 2, 'S', 200, 1000200);  // ask $100.02, mid $100.01
    st.hidden(30 * MS, 40, 1000200);        // at the ask: buyer
    st.hidden(40 * MS, 60, 1000100);        // at the mid: unsigned

    BookBuilder::Config cfg;
    cfg.symbols = {"AAPL"};
    cfg.reserve_orders = 1 << 10;
    BookBuilder b(cfg);
    std::vector<FeatureSampler::Row> rows;
    FeatureSampler s({100 * MS, 0, 100 * MS}, {&b.book(0)},
                     [&](const FeatureSampler::Row& r) { rows.push_back(r); });
    b.set_sink(&s);
    std::FILE* f = fmemopen(st.bytes.data(), st.bytes.size(), "rb");
    Reader rd(f);
    MsgView m;
    std::uint64_t ts = 0;
    while (rd.next(m)) {
        if (message_ts(m, ts)) s.advance_to(ts);
        b.apply(m);
        s.end_message();
    }
    std::fclose(f);
    s.flush();
    CHECK_EQ(rows.size(), std::size_t{1});
    if (rows.empty()) return;
    CHECK_EQ(rows[0].hid_buy, std::uint64_t{40});
    CHECK_EQ(rows[0].hid_mid, std::uint64_t{60});
    CHECK_EQ(rows[0].n_hidden, 2u);
    CHECK_EQ(rows[0].n_events, 2u);  // P has no book effect
}

// ------------------------------------------------------- probes (latency snapshots)

TEST(grid_probe_sees_events_up_to_T_plus_offset_only) {
    constexpr std::uint64_t US = 1000;
    Rig r;
    r.s.set_probes({50 * US, 1000 * US});
    r.add(10 * MS, 1, Side::Buy, 100, 100);
    r.add(10 * MS, 2, Side::Sell, 101, 100);
    r.add(100 * MS + 30 * US, 3, Side::Buy, 100, 5);    // inside the 50 us probe
    r.add(100 * MS + 50 * US, 4, Side::Buy, 100, 7);    // exactly at T+50us: included
    CHECK_EQ(r.rows.size(), std::size_t{0});            // row waits for its probes
    r.add(100 * MS + 51 * US, 5, Side::Buy, 100, 11);   // after: only in the 1 ms probe
    r.add(100 * MS + 2000 * US, 6, Side::Buy, 100, 13); // after both probes
    CHECK_EQ(r.rows.size(), std::size_t{1});
    if (r.rows.empty()) return;
    const auto& a = r.rows[0];
    CHECK_EQ(a.ts, 100 * MS);
    CHECK_EQ(a.bsz[0], std::uint64_t{100});
    CHECK_EQ(a.n_probes, 2);
    CHECK_EQ(a.probe[0].bsz[0], std::uint64_t{112});
    CHECK_EQ(a.probe[1].bsz[0], std::uint64_t{123});
    CHECK_EQ(a.probe[1].apx[0], 101);
    CHECK_EQ(a.probe[1].bpx[0], 100);
}

// ------------------------------------------------------- event-time QI triggers

TEST(qi_bucket_by_hand) {
    Snap s = snap2(100, 800, 99, 1, 101, 200, 102, 1);  // QI = 0.6 exactly
    CHECK_EQ(FeatureSampler::qi_bucket(s, 6), 6);
    CHECK_EQ(FeatureSampler::qi_bucket(s, 7), 0);
    s.bsz[0] = 100; s.asz[0] = 900;                     // QI = -0.8
    CHECK_EQ(FeatureSampler::qi_bucket(s, 6), -8);
    s.asz[0] = 899;                                     // |QI| = 799/999 < 0.8
    CHECK_EQ(FeatureSampler::qi_bucket(s, 6), -7);
    s.apx[0] = 102;                                     // two-tick spread: never
    CHECK_EQ(FeatureSampler::qi_bucket(s, 6), 0);
}

TEST(triggers_fire_on_upward_crossings_with_probes) {
    Rig r;
    std::vector<FeatureSampler::Trigger> trig;
    FeatureSampler::TriggerConfig tc;
    tc.min_bucket = 6;
    tc.offsets = {0, 1 * MS};
    r.s.enable_triggers(tc, [&](const FeatureSampler::Trigger& t) { trig.push_back(t); });
    r.add(10 * MS, 1, Side::Buy, 100, 500);
    r.add(10 * MS, 2, Side::Sell, 101, 500);    // QI 0: nothing
    r.add(20 * MS, 3, Side::Buy, 100, 1500);    // 2000 vs 500: QI 0.6 -> trigger s=6
    r.add(20 * MS, 4, Side::Buy, 100, 1000);    // same ts: 3000 vs 500 = 0.714 -> s=7, fresh
    r.add(30 * MS, 5, Side::Buy, 100, 1);       // still bucket 7: no trigger
    r.remove(40 * MS, 4, Side::Buy, 100, 1000); // 2001 vs 500 -> 6: down, no trigger
    r.add(50 * MS, 6, Side::Buy, 100, 1999);    // 4000 vs 500 = 0.777 -> 7 again: trigger
    r.add(60 * MS, 7, Side::Sell, 101, 20000);  // QI -> -0.67: sign flip, s=-6
    r.add(70 * MS, 8, Side::Sell, 102, 5);      // depth behind the touch: bucket unchanged
    r.s.flush();
    CHECK_EQ(trig.size(), std::size_t{4});
    if (trig.size() != 4) return;
    CHECK_EQ(trig[0].s, 6);
    CHECK_EQ(trig[0].prev_s, 0);
    CHECK_EQ(trig[0].ts, 20 * MS);
    CHECK_EQ(trig[0].now.bsz[0], std::uint64_t{2000});
    // offset 0 fires at the first message stamped AFTER the trigger: it includes the
    // second same-timestamp add
    CHECK_EQ(trig[0].probe[0].bsz[0], std::uint64_t{3000});
    CHECK_EQ(trig[0].probe[1].bsz[0], std::uint64_t{3000});  // 21 ms: before the 30 ms add
    CHECK_EQ(trig[1].s, 7);
    CHECK_EQ(trig[1].prev_s, 6);
    CHECK_EQ(trig[2].s, 7);
    CHECK_EQ(trig[2].prev_s, 6);
    CHECK_EQ(trig[2].ts, 50 * MS);
    CHECK_EQ(trig[3].s, -6);
    CHECK_EQ(trig[3].prev_s, 7);
    CHECK_EQ(trig[3].probe[1].apx[1], -1);  // 61 ms probe: the 70 ms level-2 ask is later
    CHECK_EQ(trig[3].probe[1].asz[0], std::uint64_t{20500});
}

int main() { return tf::run(); }
