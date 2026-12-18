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

int main() { return tf::run(); }
