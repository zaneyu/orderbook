// Tests for the ITCH 5.0 stack: parser (synthetic binary fixtures through the real
// Reader), book builder (state + validation counters), and the queue-position
// simulator (hand-computed scenarios for every fill/expiry rule).
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "framework.hpp"
#include "itch/book_builder.hpp"
#include "itch/itch.hpp"
#include "itch/queue_sim.hpp"

using namespace itch;

namespace {

// ---- binary fixture helpers --------------------------------------------------------
struct Wire {
    std::vector<std::uint8_t> bytes;

    void u8(std::uint8_t v) { bytes.push_back(v); }
    void u16(std::uint16_t v) { u8(v >> 8); u8(v & 0xFF); }
    void u32(std::uint32_t v) { u16(v >> 16); u16(v & 0xFFFF); }
    void u48(std::uint64_t v) { u16((v >> 32) & 0xFFFF); u32(v & 0xFFFFFFFF); }
    void u64(std::uint64_t v) { u32(v >> 32); u32(v & 0xFFFFFFFF); }
    void str8(const char* s) {  // 8 chars, space-padded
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
        while (m.bytes.size() < 39) m.u8(0);  // fields we don't decode
        put(m);
    }
    void add(std::uint16_t locate, std::uint64_t ts, std::uint64_t ref, char side,
             std::uint32_t shares, const char* stock, std::uint32_t price4) {
        Wire m; m.u8('A'); m.u16(locate); m.u16(0); m.u48(ts); m.u64(ref);
        m.u8(static_cast<std::uint8_t>(side)); m.u32(shares); m.str8(stock); m.u32(price4);
        put(m);
    }
    void exec(std::uint16_t locate, std::uint64_t ts, std::uint64_t ref, std::uint32_t shares,
              std::uint64_t match = 777) {
        Wire m; m.u8('E'); m.u16(locate); m.u16(0); m.u48(ts); m.u64(ref);
        m.u32(shares); m.u64(match);
        put(m);
    }
    void cancel(std::uint16_t locate, std::uint64_t ts, std::uint64_t ref, std::uint32_t shares) {
        Wire m; m.u8('X'); m.u16(locate); m.u16(0); m.u48(ts); m.u64(ref); m.u32(shares);
        put(m);
    }
    void del(std::uint16_t locate, std::uint64_t ts, std::uint64_t ref) {
        Wire m; m.u8('D'); m.u16(locate); m.u16(0); m.u48(ts); m.u64(ref);
        put(m);
    }
    // 'C': executed at a price other than the display price
    void exec_c(std::uint16_t locate, std::uint64_t ts, std::uint64_t ref,
                std::uint32_t shares, std::uint32_t exec_price4) {
        Wire m; m.u8('C'); m.u16(locate); m.u16(0); m.u48(ts); m.u64(ref);
        m.u32(shares); m.u64(777); m.u8('Y'); m.u32(exec_price4);
        put(m);
    }
    void replace(std::uint16_t locate, std::uint64_t ts, std::uint64_t orig,
                 std::uint64_t nref, std::uint32_t shares, std::uint32_t price4) {
        Wire m; m.u8('U'); m.u16(locate); m.u16(0); m.u48(ts); m.u64(orig); m.u64(nref);
        m.u32(shares); m.u32(price4);
        put(m);
    }
};

// Feed a byte stream through the real Reader into the builder.
void run(const Stream& s, BookBuilder& b) {
    std::FILE* f = fmemopen(const_cast<std::uint8_t*>(s.bytes.data()), s.bytes.size(), "rb");
    Reader r(f);
    MsgView m;
    while (r.next(m)) b.apply(m);
    b.finish();
    std::fclose(f);
}

constexpr std::uint64_t SEC = 1'000'000'000ull;

BookBuilder::Config one_symbol() {
    BookBuilder::Config c;
    c.symbols = {"AAPL"};
    c.num_ticks = 1 << 18;
    c.reserve_orders = 1 << 12;
    return c;
}

}  // namespace

// -------------------------------------------------------------- parser round-trips

TEST(itch_reader_parses_length_prefixed_stream) {
    Stream s;
    s.sys(1 * SEC, 'Q');
    s.add(7, 2 * SEC, 42, 'B', 100, "AAPL", 1000000);  // $100.0000
    std::FILE* f = fmemopen(s.bytes.data(), s.bytes.size(), "rb");
    Reader r(f);
    MsgView m;
    CHECK(r.next(m));
    CHECK_EQ(m.type(), 'S');
    const auto sys = decode_system(m.p);
    CHECK_EQ(sys.ts, 1 * SEC);
    CHECK_EQ(sys.code, 'Q');
    CHECK(r.next(m));
    CHECK_EQ(m.type(), 'A');
    const auto a = decode_add(m.p);
    CHECK_EQ(a.locate, std::uint16_t{7});
    CHECK_EQ(a.ts, 2 * SEC);
    CHECK_EQ(a.ref, std::uint64_t{42});
    CHECK_EQ(a.side, 'B');
    CHECK_EQ(a.shares, std::uint32_t{100});
    CHECK_EQ(a.price4, std::uint32_t{1000000});
    CHECK(!r.next(m));       // clean EOF
    CHECK(!r.truncated());
    CHECK_EQ(r.count(), std::uint64_t{2});
    std::fclose(f);
}

TEST(itch_reader_flags_truncated_stream) {
    Stream s;
    s.add(7, 1, 42, 'B', 100, "AAPL", 1000000);
    s.add(7, 2, 43, 'S', 100, "AAPL", 1000100);
    std::vector<std::uint8_t> cut(s.bytes.begin(), s.bytes.end() - 5);  // mid-record
    std::FILE* f = fmemopen(cut.data(), cut.size(), "rb");
    Reader r(f);
    MsgView m;
    CHECK(r.next(m));   // first message intact
    CHECK(!r.next(m));  // second is cut
    CHECK(r.truncated());
    CHECK_EQ(r.count(), std::uint64_t{1});
    std::fclose(f);
}

TEST(itch_reader_flags_stream_cut_inside_length_prefix) {
    Stream s;
    s.add(7, 1, 42, 'B', 100, "AAPL", 1000000);
    std::vector<std::uint8_t> cut = s.bytes;
    cut.push_back(0x00);  // one dangling byte of the NEXT record's length prefix
    std::FILE* f = fmemopen(cut.data(), cut.size(), "rb");
    Reader r(f);
    MsgView m;
    CHECK(r.next(m));
    CHECK(!r.next(m));
    CHECK(r.truncated());  // used to read as a clean, complete stream
    std::fclose(f);
}

// -------------------------------------------------------------- book building

TEST(builder_builds_and_validates_book_state) {
    Stream s;
    s.dir(7, "AAPL");
    s.dir(8, "MSFT");  // untracked locate: everything on it must be skipped
    s.sys(1 * SEC, 'Q');
    s.add(7, 2 * SEC, 1, 'B', 100, "AAPL", 1000000);   // bid 100.00
    s.add(7, 2 * SEC, 2, 'B', 50, "AAPL", 1000000);    // queued behind
    s.add(7, 2 * SEC, 3, 'S', 80, "AAPL", 1000100);    // ask 100.01
    s.add(8, 2 * SEC, 9, 'B', 10, "MSFT", 500000);     // untracked
    s.exec(7, 3 * SEC, 1, 40);                          // partial exec at the head
    s.cancel(7, 3 * SEC, 2, 10);                        // partial cancel keeps priority
    s.replace(7, 4 * SEC, 3, 4, 90, 1000200);           // ask moves to 100.02
    s.del(7, 5 * SEC, 4);
    BookBuilder b(one_symbol());
    run(s, b);

    const auto& bk = b.book(0);
    CHECK_EQ(bk.qty_at(ob::Side::Buy, 10000), std::uint64_t{100});  // 60 + 40
    CHECK(!bk.has_ask());                                            // replaced then deleted
    ob::OrderId head = 0;
    CHECK(bk.front_order(ob::Side::Buy, 10000, head));
    CHECK_EQ(head, ob::OrderId{1});  // partial exec + partial cancel both keep priority

    const auto& st = b.stats();
    CHECK_EQ(st.adds, std::uint64_t{4});  // 3 direct + 1 via replace
    CHECK_EQ(st.execs, std::uint64_t{1});
    CHECK_EQ(st.cancels, std::uint64_t{1});
    CHECK_EQ(st.replaces, std::uint64_t{1});
    CHECK_EQ(st.deletes, std::uint64_t{2});  // the U's delete half + the explicit D
    CHECK_EQ(st.unknown_ref, std::uint64_t{0});
    CHECK_EQ(st.rest_rejected, std::uint64_t{0});
    CHECK_EQ(st.qty_underflow, std::uint64_t{0});
    // front-of-queue fidelity: the one RTH exec hit the head of our best bid
    CHECK_EQ(st.e_rth, std::uint64_t{1});
    CHECK_EQ(st.e_front_best, std::uint64_t{1});
}

TEST(builder_counts_crossing_adds_only_in_market_hours) {
    Stream s;
    s.dir(7, "AAPL");
    s.add(7, 1 * SEC, 1, 'S', 100, "AAPL", 1000000);  // pre-open ask 100.00
    s.add(7, 2 * SEC, 2, 'B', 100, "AAPL", 1000100);  // pre-open bid 100.01: CROSSED, legal
    s.sys(3 * SEC, 'Q');
    s.add(7, 4 * SEC, 3, 'B', 10, "AAPL", 1000200);   // crossing add during market hours
    BookBuilder b(one_symbol());
    run(s, b);
    CHECK_EQ(b.stats().crossing_adds_rth, std::uint64_t{1});  // only the RTH one
    CHECK_EQ(b.stats().rest_rejected, std::uint64_t{0});      // crossed rests fine
    CHECK_EQ(b.book(0).best_bid(), ob::Price{10002});
    CHECK_EQ(b.book(0).best_ask(), ob::Price{10000});        // crossed book preserved
}

TEST(builder_ignores_subpenny_orders_and_their_later_events) {
    Stream s;
    s.dir(7, "AAPL");
    s.sys(1 * SEC, 'Q');
    s.add(7, 2 * SEC, 1, 'B', 100, "AAPL", 9990050);  // $999.0050: sub-penny -> skipped
    s.exec(7, 3 * SEC, 1, 40);                         // event on a skipped order
    s.replace(7, 4 * SEC, 1, 2, 50, 1000000);          // replacement chains the skip
    s.del(7, 5 * SEC, 2);
    BookBuilder b(one_symbol());
    run(s, b);
    const auto& st = b.stats();
    CHECK_EQ(st.subpenny_skipped, std::uint64_t{1});
    CHECK_EQ(st.ignored_events, std::uint64_t{3});  // E + U + D on the skipped chain
    CHECK_EQ(st.unknown_ref, std::uint64_t{0});     // NOT misread as feed anomalies
    CHECK_EQ(b.book(0).resting_orders(), std::size_t{0});
}

TEST(builder_c_executions_update_book_but_not_fidelity) {
    Stream s;
    s.dir(7, "AAPL");
    s.sys(1 * SEC, 'Q');
    s.add(7, 2 * SEC, 1, 'B', 100, "AAPL", 1000000);
    // 'C': the head executes 40sh at a NON-display price (price-improved path).
    s.exec_c(7, 3 * SEC, 1, 40, 1000050);
    BookBuilder b(one_symbol());
    run(s, b);
    const auto& st = b.stats();
    CHECK_EQ(st.execs, std::uint64_t{1});
    CHECK_EQ(st.c_execs, std::uint64_t{1});
    CHECK_EQ(st.e_rth, std::uint64_t{0});  // fidelity metric is display-price 'E' only
    CHECK_EQ(b.book(0).qty_at(ob::Side::Buy, 10000), std::uint64_t{60});  // book updated
}

TEST(builder_counts_genuine_unknown_refs) {
    Stream s;
    s.dir(7, "AAPL");
    s.exec(7, 1 * SEC, 999, 10);  // never added
    BookBuilder b(one_symbol());
    run(s, b);
    CHECK_EQ(b.stats().unknown_ref, std::uint64_t{1});
}

// -------------------------------------------------------------- matching-path mode

namespace {

BookBuilder::Config match_cfg() {
    auto c = one_symbol();
    c.match_mode = true;
    return c;
}

// Asks: 100.01 [ref1 100, ref2 50], 100.02 [ref3 200]; a bid at 99.99 keeps it uncrossed.
// Market opened long enough ago that groups are "steady" (and no released orders: clean).
void setup_asks(Stream& s) {
    s.dir(7, "AAPL");
    s.sys(1 * SEC, 'Q');
    s.add(7, 2 * SEC, 1, 'S', 100, "AAPL", 1000100);
    s.add(7, 2 * SEC, 2, 'S', 50, "AAPL", 1000100);
    s.add(7, 2 * SEC, 3, 'S', 200, "AAPL", 1000200);
    s.add(7, 2 * SEC, 4, 'B', 100, "AAPL", 999900);
}

constexpr std::uint64_t LATE = 600 * SEC;  // past the 5-minute open window

// The per-order FIFO at one level, for state comparisons.
std::vector<std::pair<ob::OrderId, ob::Qty>> fifo(const ob::OrderBook& b, ob::Side s, ob::Price p) {
    std::vector<std::pair<ob::OrderId, ob::Qty>> v;
    b.for_orders(s, p, [&](ob::OrderId id, ob::Qty q) { v.emplace_back(id, q); });
    return v;
}

}  // namespace

TEST(match_mode_multi_level_sweep_matches_venue) {
    Stream s;
    setup_asks(s);
    // One buyer sweeps 100.01 entirely and 30 of ref3 at 100.02 (partial fill of the
    // last maker): three E's, same ts, consecutive match numbers.
    s.exec(7, LATE, 1, 100, 10);
    s.exec(7, LATE, 2, 50, 11);
    s.exec(7, LATE, 3, 30, 12);
    BookBuilder b(match_cfg());
    run(s, b);
    const auto& st = b.stats();
    CHECK_EQ(st.m_groups, std::uint64_t{1});
    CHECK_EQ(st.m_validated, std::uint64_t{1});
    CHECK_EQ(st.m_multi, std::uint64_t{1});
    CHECK_EQ(st.m_fills, std::uint64_t{3});
    CHECK_EQ(st.m_exact, std::uint64_t{1});
    CHECK_EQ(st.m_clean, std::uint64_t{1});
    CHECK_EQ(st.m_clean_exact, std::uint64_t{1});
    CHECK_EQ(st.m_state_mismatch, std::uint64_t{0});
    CHECK_EQ(st.m_resyncs, std::uint64_t{0});
    CHECK_EQ(st.execs, std::uint64_t{3});
    const auto& bk = b.book(0);
    CHECK_EQ(bk.best_ask(), ob::Price{10002});
    CHECK(fifo(bk, ob::Side::Sell, 10002) == (std::vector<std::pair<ob::OrderId, ob::Qty>>{{3, 170}}));
    CHECK_EQ(bk.resting_orders(), std::size_t{2});
}

TEST(match_mode_partial_fill_of_last_maker_at_one_level) {
    Stream s;
    setup_asks(s);
    s.exec(7, LATE, 1, 100, 10);
    s.exec(7, LATE, 2, 20, 11);  // ref2 keeps 30 and its place at the head
    BookBuilder b(match_cfg());
    run(s, b);
    CHECK_EQ(b.stats().m_exact, std::uint64_t{1});
    CHECK_EQ(b.stats().m_resyncs, std::uint64_t{0});
    CHECK(fifo(b.book(0), ob::Side::Sell, 10001) ==
          (std::vector<std::pair<ob::OrderId, ob::Qty>>{{2, 30}}));
}

TEST(match_mode_flags_wrong_priority_and_resyncs) {
    // Positive control: the venue fills ref2 BEFORE ref1 at the same price — not what
    // price-time priority over our book gives. The check must fail, then resync so the
    // next aggressor is validated against venue truth (no cascade).
    Stream s;
    setup_asks(s);
    s.exec(7, LATE, 2, 50, 10);
    s.exec(7, LATE, 1, 40, 11);
    s.exec(7, LATE + SEC, 1, 60, 12);  // next aggressor: ref1 is genuinely at the head now
    BookBuilder b(match_cfg());
    run(s, b);
    const auto& st = b.stats();
    CHECK_EQ(st.m_validated, std::uint64_t{2});
    CHECK_EQ(st.m_wrong_maker, std::uint64_t{1});
    CHECK_EQ(st.m_exact, std::uint64_t{1});  // the second group, after resync
    CHECK_EQ(st.m_resyncs, std::uint64_t{1});
    const auto& bk = b.book(0);
    CHECK_EQ(bk.qty_at(ob::Side::Sell, 10001), std::uint64_t{0});
    CHECK_EQ(bk.best_ask(), ob::Price{10002});
}

TEST(match_mode_flags_wrong_qty) {
    // Venue takes 60 of ref1 then 10 of ref2: impossible under FIFO (ref1 had 100).
    Stream s;
    setup_asks(s);
    s.exec(7, LATE, 1, 60, 10);
    s.exec(7, LATE, 2, 10, 11);
    BookBuilder b(match_cfg());
    run(s, b);
    CHECK_EQ(b.stats().m_wrong_qty, std::uint64_t{1});
    CHECK_EQ(b.stats().m_exact, std::uint64_t{0});
    // resynced to venue truth: ref1 40, ref2 40, FIFO order kept
    CHECK(fifo(b.book(0), ob::Side::Sell, 10001) ==
          (std::vector<std::pair<ob::OrderId, ob::Qty>>{{1, 40}, {2, 40}}));
}

TEST(match_mode_flags_skipped_level) {
    // Venue hits ref3 at 100.02 while 100.01 still holds liquidity: a trade-through
    // our engine would never do. First divergence is the maker.
    Stream s;
    setup_asks(s);
    s.exec(7, LATE, 3, 50, 10);
    BookBuilder b(match_cfg());
    run(s, b);
    CHECK_EQ(b.stats().m_wrong_maker, std::uint64_t{1});
    CHECK_EQ(b.book(0).qty_at(ob::Side::Sell, 10001), std::uint64_t{150});  // restored
    CHECK_EQ(b.book(0).qty_at(ob::Side::Sell, 10002), std::uint64_t{150});
}

TEST(match_mode_groups_break_on_c_interleave_ts_and_match_gap) {
    Stream s;
    setup_asks(s);
    s.add(7, 2 * SEC, 5, 'S', 100, "AAPL", 1000300);
    s.add(7, 2 * SEC, 6, 'S', 100, "AAPL", 1000300);
    s.exec(7, LATE, 1, 10, 10);
    s.exec_c(7, LATE, 1, 10, 1000050);       // 'C' ends the group, applied as decrease
    s.exec(7, LATE, 1, 10, 13);              // new group
    s.add(7, LATE, 9, 'B', 10, "AAPL", 999800);  // interleaved message
    s.exec(7, LATE, 1, 10, 14);              // new group despite match +1 and same ts
    s.exec(7, LATE + 1, 1, 10, 15);          // new group: different ts
    s.exec(7, LATE + 1, 1, 10, 17);          // new group: match number gap
    s.exec(7, LATE + 1, 5, 10, 18);          // continues the previous group
    BookBuilder b(match_cfg());
    run(s, b);
    const auto& st = b.stats();
    CHECK_EQ(st.c_execs, std::uint64_t{1});
    // groups: [1] [1] [1] [1] [1, 5]. The last is one aggressor that left ref1's other
    // 30 and jumped to ref5 at 100.03: our engine fills 20 from ref1 -> flagged (qty).
    CHECK_EQ(st.m_groups, std::uint64_t{5});
    CHECK_EQ(st.m_exact, std::uint64_t{4});
    CHECK_EQ(st.m_wrong_qty, std::uint64_t{1});
}

TEST(match_mode_preopen_execs_use_decrease_path) {
    Stream s;
    s.dir(7, "AAPL");
    s.add(7, 1 * SEC, 1, 'S', 100, "AAPL", 1000100);
    s.exec(7, 2 * SEC, 1, 40, 10);  // before 'Q': not a continuous-trading aggressor
    BookBuilder b(match_cfg());
    run(s, b);
    CHECK_EQ(b.stats().m_groups, std::uint64_t{0});
    CHECK_EQ(b.stats().execs, std::uint64_t{1});
    CHECK_EQ(b.book(0).qty_at(ob::Side::Sell, 10001), std::uint64_t{60});
}

TEST(match_mode_final_state_equals_decrease_path) {
    // Mixed flow incl. a mismatching group: both modes must end in the same book.
    Stream s;
    setup_asks(s);
    s.add(7, 3 * SEC, 5, 'S', 70, "AAPL", 1000100);
    s.exec(7, LATE, 1, 100, 10);
    s.exec(7, LATE, 2, 25, 11);
    s.cancel(7, LATE, 5, 20);
    s.exec(7, LATE + 1, 5, 10, 12);  // skips ref2: mismatch + resync
    s.exec(7, LATE + 2, 4, 30, 13);  // a seller hits the bid
    s.replace(7, LATE + 3, 3, 8, 120, 1000100);
    s.exec(7, LATE + 4, 2, 25, 14);
    s.exec(7, LATE + 4, 5, 40, 15);
    s.exec(7, LATE + 4, 8, 5, 16);
    BookBuilder dec(one_symbol()), mat(match_cfg());
    run(s, dec);
    run(s, mat);
    CHECK_EQ(mat.stats().m_validated, std::uint64_t{4});
    CHECK_EQ(mat.stats().m_wrong_maker, std::uint64_t{1});
    CHECK_EQ(mat.stats().m_exact, std::uint64_t{3});
    for (ob::Price p = 9998; p <= 10003; ++p)
        for (auto side : {ob::Side::Buy, ob::Side::Sell})
            CHECK(fifo(dec.book(0), side, p) == fifo(mat.book(0), side, p));
    CHECK_EQ(dec.book(0).resting_orders(), mat.book(0).resting_orders());
    CHECK_EQ(dec.stats().execs, mat.stats().execs);
}

// -------------------------------------------------------------- queue simulator

namespace {

// Standard scenario scaffold: AAPL open, bid queue [ref1: 100, ref2: 50] @ $100.00,
// ask 80 @ $100.01. QueueSim samples every 5s with a 60s horizon and 100sh phantoms.
struct SimRig {
    BookBuilder builder;
    QueueSim sim;
    SimRig(std::uint64_t horizon_s = 60)
        : builder(one_symbol()),
          sim(QueueSim::Config{100, 5 * SEC, horizon_s * SEC, ob::Side::Buy}, &builder) {
        builder.set_sink(&sim);
    }
    void feed(const Stream& s) { run(s, builder); }
};

void setup_queue(Stream& s) {
    s.dir(7, "AAPL");
    s.sys(10 * SEC, 'Q');
    s.add(7, 11 * SEC, 1, 'B', 100, "AAPL", 1000000);
    s.add(7, 11 * SEC, 2, 'B', 50, "AAPL", 1000000);
    s.add(7, 11 * SEC, 3, 'S', 80, "AAPL", 1000100);
    // sampling clock arms at the first market-open event (11s): first trial at >=16s
    s.add(7, 17 * SEC, 4, 'B', 10, "AAPL", 999900);  // any event past 16s opens the trial
}

}  // namespace

TEST(queue_sim_fills_after_queue_ahead_drains) {
    Stream s;
    setup_queue(s);
    // Drain the queue ahead: exec the head, delete the second.
    s.exec(7, 18 * SEC, 1, 100);
    s.del(7, 19 * SEC, 2);
    // A later order at our price executes: that volume is ours (we were in front).
    s.add(7, 20 * SEC, 5, 'B', 200, "AAPL", 1000000);
    s.exec(7, 21 * SEC, 5, 60);
    s.exec(7, 22 * SEC, 5, 40);
    SimRig rig;
    rig.feed(s);
    // Two trials: the 5s cadence samples again at the 21s exec. Sampling sees the book
    // AFTER that event applied (the builder notifies post-application), so the second
    // trial's queue is ref5's 200sh minus the 60 just executed. The one under test is
    // the first.
    CHECK_EQ(rig.sim.trials().size(), std::size_t{2});
    CHECK_EQ(rig.sim.trials()[1].ahead0, std::uint64_t{140});
    const auto& t = rig.sim.trials()[0];
    CHECK_EQ(t.ahead0, std::uint64_t{150});
    CHECK_EQ(t.norders0, std::uint32_t{2});
    CHECK_EQ(t.spread0, ob::Price{1});
    CHECK_EQ(t.remaining, std::uint32_t{0});   // 60 + 40 filled the 100sh phantom
    CHECK_EQ(t.t_first, 21 * SEC);
    CHECK_EQ(t.t_done, 22 * SEC);
    CHECK(!t.traded_through);
    CHECK_EQ(t.anomalies, std::uint32_t{0});
    CHECK(!t.open);
}

TEST(queue_sim_does_not_fill_while_queue_ahead_remains) {
    Stream s;
    setup_queue(s);
    s.exec(7, 18 * SEC, 1, 100);  // head gone, but ref2 (50sh) still ahead
    s.add(7, 20 * SEC, 5, 'B', 200, "AAPL", 1000000);
    s.exec(7, 21 * SEC, 5, 60);   // executes BEHIND us while 50sh ahead: anomaly, not a fill
    SimRig rig;
    rig.feed(s);
    const auto& t = rig.sim.trials()[0];
    CHECK_EQ(t.remaining, std::uint32_t{100});
    CHECK_EQ(t.anomalies, std::uint32_t{1});
}

TEST(queue_sim_partial_cancels_reduce_ahead_but_do_not_fill) {
    Stream s;
    setup_queue(s);
    s.cancel(7, 18 * SEC, 1, 100);  // X: full size off via partial cancel
    s.del(7, 19 * SEC, 2);
    SimRig rig;
    rig.feed(s);
    const auto& t = rig.sim.trials()[0];
    CHECK_EQ(t.ahead, std::uint64_t{0});      // queue drained...
    CHECK_EQ(t.remaining, std::uint32_t{100});  // ...but cancels trade nothing
    CHECK_EQ(t.t_first, std::uint64_t{0});
}

TEST(queue_sim_trade_through_fills_the_remainder) {
    Stream s;
    setup_queue(s);
    // An execution strictly below our price: the market traded through our level.
    s.exec(7, 18 * SEC, 4, 5);  // ref4 rests at 99.99 < our 100.00
    SimRig rig;
    rig.feed(s);
    const auto& t = rig.sim.trials()[0];
    CHECK(t.traded_through);
    CHECK_EQ(t.remaining, std::uint32_t{0});
    CHECK_EQ(t.t_first, 18 * SEC);
    CHECK(!t.open);
}

TEST(queue_sim_opening_event_is_not_double_counted) {
    // A trial opened BY an execution event snapshots the post-application book; that
    // same event must not also step the new trial (it double-counted the reduction,
    // biasing P(fill) optimistic ~3% on real data).
    Stream s;
    s.dir(7, "AAPL");
    s.sys(10 * SEC, 'Q');
    s.add(7, 11 * SEC, 1, 'B', 150, "AAPL", 1000000);
    s.add(7, 11 * SEC, 3, 'S', 80, "AAPL", 1000100);
    // this exec lands past the first sample tick, so IT opens the trial:
    s.exec(7, 17 * SEC, 1, 50);   // ref1: 150 -> 100 applied, THEN trial opens
    s.exec(7, 18 * SEC, 1, 50);   // ahead 100 -> 50
    s.add(7, 19 * SEC, 5, 'B', 200, "AAPL", 1000000);
    s.exec(7, 20 * SEC, 5, 60);   // 50sh still genuinely ahead: anomaly, NOT a fill
    SimRig rig;
    rig.feed(s);
    const auto& t = rig.sim.trials()[0];
    CHECK_EQ(t.ahead0, std::uint64_t{100});    // post-application snapshot
    CHECK_EQ(t.ahead, std::uint64_t{50});      // exactly one 50sh decrement
    CHECK_EQ(t.remaining, std::uint32_t{100}); // no phantom fill
    CHECK_EQ(t.anomalies, std::uint32_t{1});
}

TEST(queue_sim_opposite_side_exec_through_price_is_not_trade_through) {
    Stream s;
    setup_queue(s);
    // A stale ASK below our bid executes (locked/crossed remnant): says nothing about
    // OUR bid queue — must not fill the phantom.
    s.add(7, 17 * SEC + 1, 6, 'S', 30, "AAPL", 999800);  // ask 99.98 < our 100.00
    s.exec(7, 18 * SEC, 6, 30);
    SimRig rig;
    rig.feed(s);
    const auto& t = rig.sim.trials()[0];
    CHECK(!t.traded_through);
    CHECK_EQ(t.remaining, std::uint32_t{100});
}

TEST(queue_sim_c_exec_behind_us_does_not_fill) {
    Stream s;
    setup_queue(s);
    s.exec(7, 18 * SEC, 1, 100);  // drain the queue ahead
    s.del(7, 19 * SEC, 2);
    s.add(7, 20 * SEC, 5, 'B', 200, "AAPL", 1000000);
    // 'C' behind us traded at some OTHER price: reduces that order, but is not
    // display-price volume at our level — must not fill the phantom.
    s.exec_c(7, 21 * SEC, 5, 60, 1000050);
    SimRig rig;
    rig.feed(s);
    const auto& t = rig.sim.trials()[0];
    CHECK_EQ(t.remaining, std::uint32_t{100});
    CHECK_EQ(t.t_first, std::uint64_t{0});
}

TEST(queue_sim_reanchors_sampling_after_event_gaps) {
    Stream s;
    s.dir(7, "AAPL");
    s.sys(10 * SEC, 'Q');
    s.add(7, 11 * SEC, 1, 'B', 100, "AAPL", 1000000);   // arms sampling at 16s
    s.add(7, 11 * SEC, 3, 'S', 80, "AAPL", 1000100);
    s.add(7, 60 * SEC, 5, 'B', 10, "AAPL", 999900);     // 44s quiet gap -> ONE trial
    s.add(7, 61 * SEC, 6, 'B', 10, "AAPL", 999800);     // within the re-anchored window
    SimRig rig;
    rig.feed(s);
    // without re-anchoring, the 44s gap would burst-open ~9 make-up trials
    CHECK_EQ(rig.sim.trials().size(), std::size_t{1});
}

TEST(queue_sim_flush_clamps_expired_trials_to_horizon) {
    Stream s;
    setup_queue(s);  // trial opens at 17s; nothing else happens
    SimRig rig(/*horizon_s=*/10);
    rig.feed(s);
    rig.sim.flush(500 * SEC);  // end of stream long after expiry
    const auto& t = rig.sim.trials()[0];
    CHECK(!t.open);
    CHECK_EQ(t.t_done, 27 * SEC);  // t0 + horizon, not the flush timestamp
}

TEST(queue_sim_expires_at_horizon_without_late_fills) {
    Stream s;
    setup_queue(s);
    s.exec(7, 18 * SEC, 1, 100);
    s.del(7, 19 * SEC, 2);
    // Queue is empty, but the next execution at our price arrives AFTER the horizon:
    // the phantom was already cancelled and must NOT fill.
    s.add(7, 20 * SEC, 5, 'B', 200, "AAPL", 1000000);
    s.exec(7, 90 * SEC, 5, 60);  // trial opened at 17s, 10s horizon -> expired at 27s
    SimRig rig(/*horizon_s=*/10);
    rig.feed(s);
    const auto& t = rig.sim.trials()[0];
    CHECK_EQ(t.remaining, std::uint32_t{100});
    CHECK_EQ(t.t_done, 27 * SEC);  // t0 (17s) + horizon (10s)
    CHECK(!t.open);
}

// -------------------------------------------------------------- malformed input
// Fuzz over Reader + BookBuilder: a mostly valid random feed, then damaged messages,
// length prefixes and stream ends. Fixed seed, so any failure replays. The real checks
// are the sanitizers (CI builds this file with ASan + UBSan).

namespace {

using Msg = std::vector<std::uint8_t>;  // one message without its length prefix

struct FeedGen {
    struct Live {
        std::uint16_t locate;
        std::uint64_t ref;
        char side;
        std::uint32_t qty, price4;
    };
    std::mt19937_64& rng;
    std::vector<Msg> msgs;
    std::vector<Live> live;  // in arrival order
    std::uint64_t ts = 1 * SEC, next_ref = 1, match = 1;

    std::uint64_t pick(std::uint64_t n) { return rng() % n; }
    void take(const Stream& s) { msgs.emplace_back(s.bytes.begin() + 2, s.bytes.end()); }
    // bids and asks mostly sit either side of $100, sometimes through each other
    std::uint32_t price(char side) {
        const std::uint32_t tick = (side == 'B' ? 9990 : 10001) + static_cast<std::uint32_t>(pick(10));
        return (pick(40) == 0 ? 20001 - tick : tick) * 100;
    }

    void add() {
        const auto locate = static_cast<std::uint16_t>(1 + pick(3));  // 3 = untracked
        const char side = pick(2) ? 'B' : 'S';
        const Live o{locate, next_ref++, side, static_cast<std::uint32_t>(1 + pick(500)), price(side)};
        Stream s;
        s.add(o.locate, ts, o.ref, o.side, o.qty, "X", o.price4);
        take(s);
        if (pick(10) == 0) {  // 'F': same layout plus a 4-byte MPID
            msgs.back()[0] = 'F';
            msgs.back().resize(40, ' ');
        }
        live.push_back(o);
    }

    // One aggressor: fills in price-time order against one side of one book.
    void sweep() {
        const Live pivot = live[pick(live.size())];
        for (std::uint64_t k = 1 + pick(4); k > 0; --k) {
            std::size_t best = live.size();
            for (std::size_t i = 0; i < live.size(); ++i) {
                const Live& o = live[i];
                if (o.locate != pivot.locate || o.side != pivot.side) continue;
                if (best == live.size() ||
                    (o.side == 'B' ? o.price4 > live[best].price4 : o.price4 < live[best].price4))
                    best = i;
            }
            if (best == live.size()) return;
            if (pick(5) == 0) best = pick(live.size());  // out of priority
            Live& o = live[best];
            const std::uint32_t n = pick(3) ? o.qty : static_cast<std::uint32_t>(1 + pick(o.qty));
            Stream s;
            s.exec(o.locate, ts, o.ref, n, match++);
            take(s);
            o.qty -= n;
            if (o.qty == 0) live.erase(live.begin() + static_cast<std::ptrdiff_t>(best));
        }
    }

    void step() {
        ts += pick(4) ? 1000 : 0;
        if (pick(200) == 0) ts += 400 * SEC;  // past the open window
        if (live.empty() || pick(100) < 45) return add();
        const std::size_t i = pick(live.size());
        const Live o = live[i];
        Stream s;
        switch (pick(7)) {
            case 0: return sweep();
            case 1: s.exec_c(o.locate, ts, o.ref, 1, price(o.side)); break;
            case 2: s.cancel(o.locate, ts, o.ref, static_cast<std::uint32_t>(1 + pick(o.qty))); break;
            case 3:
                s.del(o.locate, ts, o.ref);
                live.erase(live.begin() + static_cast<std::ptrdiff_t>(i));
                break;
            case 4: {
                const Live r{o.locate, next_ref++, o.side, static_cast<std::uint32_t>(1 + pick(500)), price(o.side)};
                s.replace(o.locate, ts, o.ref, r.ref, r.qty, r.price4);
                live.erase(live.begin() + static_cast<std::ptrdiff_t>(i));
                live.push_back(r);
                break;
            }
            case 5: {  // 'P': hidden execution
                Wire w; w.u8('P'); w.u16(o.locate); w.u16(0); w.u48(ts); w.u64(0); w.u8('B');
                w.u32(o.qty); w.str8("X"); w.u32(o.price4); w.u64(match++);
                s.put(w);
                break;
            }
            default: return add();
        }
        take(s);
    }

    void build(std::size_t n) {
        Stream head;
        head.dir(1, "AAPL");
        head.dir(2, "MSFT");
        head.dir(3, "ZZZZ");
        head.sys(ts, 'Q');
        std::size_t at = 0;
        while (at < head.bytes.size()) {
            const std::size_t len = (std::size_t{head.bytes[at]} << 8) | head.bytes[at + 1];
            const auto from = head.bytes.begin() + static_cast<std::ptrdiff_t>(at + 2);
            msgs.emplace_back(from, from + static_cast<std::ptrdiff_t>(len));
            at += 2 + len;
        }
        while (msgs.size() < n) step();
    }

    // Damage one message; its length prefix is written from the damaged size.
    void mutate(Msg& m) {
        static const char kTypes[] = "SRHAFECXDUPQ";
        switch (pick(6)) {
            case 0:  // random bytes, type byte included
                for (std::uint64_t k = 1 + pick(4); k > 0; --k)
                    m[pick(m.size())] = static_cast<std::uint8_t>(rng());
                break;
            case 1: m.resize(1 + pick(m.size())); break;  // short
            case 2:                                       // long
                for (std::uint64_t k = 1 + pick(32); k > 0; --k) m.push_back(static_cast<std::uint8_t>(rng()));
                break;
            case 3: {  // another type at its correct length: garbage reaches the decoder
                const char t = kTypes[pick(sizeof(kTypes) - 1)];
                m.resize(expected_len(t), static_cast<std::uint8_t>(rng()));
                m[0] = static_cast<std::uint8_t>(t);
                break;
            }
            case 4: {  // saturate or zero a field
                const std::size_t from = pick(m.size());
                const auto v = static_cast<std::uint8_t>(pick(2) ? 0xFF : 0x00);
                for (std::size_t i = from; i < m.size() && i < from + 1 + pick(8); ++i)
                    if (i > 0) m[i] = v;
                break;
            }
            default: {  // reuse another message's order ref (duplicates, cross-symbol)
                const Msg& other = msgs[pick(msgs.size())];
                if (m.size() >= 19 && other.size() >= 19)
                    std::copy(other.begin() + 11, other.begin() + 19, m.begin() + 11);
                break;
            }
        }
    }

    // Frame the messages, then damage the framing.
    std::vector<std::uint8_t> bytes() {
        std::vector<std::uint8_t> out;
        std::vector<std::size_t> prefix_at;
        for (const Msg& m : msgs) {
            prefix_at.push_back(out.size());
            out.push_back(static_cast<std::uint8_t>(m.size() >> 8));
            out.push_back(static_cast<std::uint8_t>(m.size() & 0xFF));
            out.insert(out.end(), m.begin(), m.end());
        }
        if (pick(3) == 0) {  // wrong length prefix: zero, huge, or slightly off
            const std::size_t at = prefix_at[pick(prefix_at.size())];
            const std::uint64_t len = pick(4) == 0 ? 0 : pick(3) == 0 ? 0xFFFF : pick(64);
            out[at] = static_cast<std::uint8_t>(len >> 8);
            out[at + 1] = static_cast<std::uint8_t>(len & 0xFF);
        }
        if (pick(3) == 0) out.resize(1 + pick(out.size()));  // cut anywhere
        return out;
    }
};

// Every level's FIFO must still add up, and every order the builder tracks must be in
// a book.
void check_books(const BookBuilder& b) {
    std::size_t resting = 0;
    for (std::size_t i = 0; i < b.num_books(); ++i) {
        const ob::OrderBook& bk = b.book(i);
        std::size_t walked = 0;
        for (const ob::Side side : {ob::Side::Buy, ob::Side::Sell})
            bk.for_levels(side, bk.num_ticks(), [&](ob::Price p, std::uint64_t total) {
                std::uint64_t sum = 0;
                bk.for_orders(side, p, [&](ob::OrderId, ob::Qty q) { sum += q, ++walked; });
                CHECK_EQ(sum, total);
            });
        CHECK_EQ(walked, bk.resting_orders());
        resting += walked;
    }
    CHECK(resting >= b.tracked_orders());
}

}  // namespace

TEST(fuzz_reader_and_builder_on_malformed_input) {
    std::mt19937_64 rng(0x17C4'5EEDull);
    BookBuilder::Stats sum;
    std::uint64_t truncated = 0;
    for (int it = 0; it < 1500; ++it) {
        const int before = tf::failures();
        std::vector<std::uint8_t> in;
        if (it % 50 == 0) {  // noise, larger than the Reader's buffer
            in.resize(300'000);
            for (auto& byte : in) byte = static_cast<std::uint8_t>(rng());
        } else {
            FeedGen gen{rng, {}, {}};
            gen.build(50 + rng() % 250);
            const std::uint64_t rate = it % 3 == 0 ? 0 : 1 + rng() % 15;  // % of messages hit
            for (Msg& m : gen.msgs)
                if (rng() % 100 < rate) gen.mutate(m);
            if (it % 50 == 1)  // big skippable records, so later ones straddle a refill
                for (int k = 0; k < 6; ++k)
                    gen.msgs.insert(gen.msgs.begin() + static_cast<std::ptrdiff_t>(rng() % gen.msgs.size()),
                                    Msg(40'000 + rng() % 25'535, std::uint8_t{'z'}));
            in = gen.bytes();
        }

        BookBuilder::Config cfg;
        cfg.symbols = {"AAPL", "MSFT"};
        cfg.num_ticks = 1 << 14;
        cfg.reserve_orders = 16;  // small, so the pool and id map grow
        cfg.match_mode = it % 2 == 1;
        BookBuilder b(cfg);
        std::FILE* f = fmemopen(in.data(), in.size(), "rb");
        Reader r(f);
        MsgView m;
        while (r.next(m)) {
            // exact-size heap copy, so ASan catches a decoder reading past the message
            const Msg exact(m.p, m.p + m.len);
            b.apply({exact.data(), exact.size()});
        }
        b.finish();
        std::fclose(f);

        const auto& s = b.stats();
        CHECK_EQ(s.msgs, r.count());
        check_books(b);
        truncated += r.truncated();
        sum.malformed += s.malformed, sum.unknown_ref += s.unknown_ref;
        sum.rest_rejected += s.rest_rejected, sum.qty_underflow += s.qty_underflow;
        sum.subpenny_skipped += s.subpenny_skipped, sum.out_of_band += s.out_of_band;
        sum.execs += s.execs, sum.cancels += s.cancels, sum.deletes += s.deletes;
        sum.replaces += s.replaces, sum.hidden_trades += s.hidden_trades;
        sum.m_exact += s.m_exact, sum.m_resyncs += s.m_resyncs;
        if (tf::failures() != before) {
            std::printf("    fuzz iteration %d\n", it);
            break;
        }
    }
    // the input must actually have reached these paths
    CHECK(truncated > 0);
    CHECK(sum.malformed > 0 && sum.unknown_ref > 0 && sum.rest_rejected > 0 && sum.qty_underflow > 0);
    CHECK(sum.subpenny_skipped > 0 && sum.out_of_band > 0 && sum.hidden_trades > 0);
    CHECK(sum.execs > 0 && sum.cancels > 0 && sum.deletes > 0 && sum.replaces > 0);
    CHECK(sum.m_exact > 0 && sum.m_resyncs > 0);
}

int main() { return tf::run(); }
