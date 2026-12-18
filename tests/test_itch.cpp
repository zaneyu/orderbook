// Tests for the ITCH 5.0 stack: parser (synthetic binary fixtures through the real
// Reader), book builder (state + validation counters), and the queue-position
// simulator (hand-computed scenarios for every fill/expiry rule).
#include <cstdint>
#include <cstdio>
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

int main() { return tf::run(); }
