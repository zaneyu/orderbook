// Multi-venue replay: the k-way merge (order, ties, regressions), the combined view
// (BBO attribution, merged levels, cross-venue locks, IOC reach), and the event-time
// study (stale-quote windows, the race at each latency, QI triggers) on synthesized
// multi-venue ITCH streams fed through the real Reader and BookBuilder.
#include <cstdint>
#include <cstdio>
#include <vector>

#include "framework.hpp"
#include "itch/book_builder.hpp"
#include "itch/itch.hpp"
#include "itch/multi_venue.hpp"
#include "itch/mv_study.hpp"

using namespace itch;

namespace {

struct Wire {
    std::vector<std::uint8_t> bytes;
    void u8(std::uint8_t v) { bytes.push_back(v); }
    void u16(std::uint16_t v) { u8(static_cast<std::uint8_t>(v >> 8)); u8(v & 0xFF); }
    void u32(std::uint32_t v) { u16(static_cast<std::uint16_t>(v >> 16)); u16(v & 0xFFFF); }
    void u48(std::uint64_t v) { u16((v >> 32) & 0xFFFF); u32(v & 0xFFFFFFFF); }
    void u64(std::uint64_t v) { u32(static_cast<std::uint32_t>(v >> 32)); u32(v & 0xFFFFFFFF); }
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
        Wire m; m.u8('S'); m.u16(0); m.u16(0); m.u48(ts); m.u8(static_cast<std::uint8_t>(code)); put(m);
    }
    void dir(std::uint16_t locate, const char* stock) {
        Wire m; m.u8('R'); m.u16(locate); m.u16(0); m.u48(0); m.str8(stock);
        while (m.bytes.size() < 39) m.u8(0);
        put(m);
    }
    void add(std::uint64_t ts, std::uint64_t ref, char side, std::uint32_t shares, std::uint32_t tick,
             std::uint16_t locate = 1) {
        Wire m; m.u8('A'); m.u16(locate); m.u16(0); m.u48(ts); m.u64(ref);
        m.u8(static_cast<std::uint8_t>(side)); m.u32(shares); m.str8("AAPL"); m.u32(tick * 100);
        put(m);
    }
    void exec(std::uint64_t ts, std::uint64_t ref, std::uint32_t shares, std::uint16_t locate = 1) {
        Wire m; m.u8('E'); m.u16(locate); m.u16(0); m.u48(ts); m.u64(ref); m.u32(shares); m.u64(1);
        put(m);
    }
    void del(std::uint64_t ts, std::uint64_t ref, std::uint16_t locate = 1) {
        Wire m; m.u8('D'); m.u16(locate); m.u16(0); m.u48(ts); m.u64(ref);
        put(m);
    }
    // a venue preamble: directory + start of market hours at t
    static Stream open(std::uint64_t t) {
        Stream s;
        s.dir(1, "AAPL");
        s.sys(t, 'Q');
        return s;
    }
};

struct Mem {  // a Stream behind a FILE*, as the real Reader reads it
    std::FILE* f;
    Reader r;
    // fmemopen refuses a zero-length buffer: an empty venue reads /dev/null instead
    explicit Mem(Stream& s)
        : f(s.bytes.empty() ? std::fopen("/dev/null", "rb")
                            : fmemopen(s.bytes.data(), s.bytes.size(), "rb")),
          r(f) {}
    ~Mem() { std::fclose(f); }
};

constexpr std::uint64_t SEC = 1'000'000'000ull;
constexpr std::uint64_t T = 10 * 3600 * SEC;  // 10:00, inside the trigger window

BookBuilder::Config cfg1() {
    BookBuilder::Config c;
    c.symbols = {"AAPL"};
    c.reserve_orders = 1 << 10;
    return c;
}

struct Venues {  // three builders + combined view over one symbol
    BookBuilder b0{cfg1()}, b1{cfg1()}, b2{cfg1()};
    std::vector<BookBuilder*> ptrs{&b0, &b1, &b2};
    CombinedView view{{&b0, &b1, &b2}};
};

std::uint64_t ts_of(const MsgView& m) { return msg_ts(m); }

}  // namespace

// ------------------------------------------------------------------ merge

TEST(merge_orders_by_timestamp_across_venues) {
    Stream a, b, c;
    a.sys(10, 'O'); a.sys(40, 'O'); a.sys(70, 'O');
    b.sys(20, 'O'); b.sys(30, 'O'); b.sys(80, 'O');
    c.sys(5, 'O'); c.sys(50, 'O');
    Mem ma(a), mb(b), mc(c);
    MergedReader in({&ma.r, &mb.r, &mc.r});
    MsgView m;
    int v = -1;
    std::vector<std::pair<int, std::uint64_t>> got;
    while (in.next(m, v)) got.emplace_back(v, ts_of(m));
    const std::vector<std::pair<int, std::uint64_t>> want = {
        {2, 5}, {0, 10}, {1, 20}, {1, 30}, {0, 40}, {2, 50}, {0, 70}, {1, 80}};
    CHECK(got == want);
    CHECK_EQ(in.count(0), 3u);
    CHECK_EQ(in.count(2), 2u);
}

TEST(merge_ties_go_to_lower_venue_and_keep_file_order) {
    Stream a, b;
    b.sys(100, 'A'); b.sys(100, 'B');
    a.sys(100, 'C'); a.sys(100, 'D');
    Mem ma(a), mb(b);
    MergedReader in({&ma.r, &mb.r});
    MsgView m;
    int v = -1;
    std::vector<char> codes;
    std::vector<int> ven;
    while (in.next(m, v)) { codes.push_back(static_cast<char>(m.p[11])); ven.push_back(v); }
    CHECK(codes == (std::vector<char>{'C', 'D', 'A', 'B'}));
    CHECK(ven == (std::vector<int>{0, 0, 1, 1}));
}

TEST(merge_counts_regressions_but_never_reorders_a_venue) {
    Stream a, b;
    a.sys(50, 'A'); a.sys(10, 'B'); a.sys(60, 'C');  // B goes back in time
    b.sys(20, 'D');
    Mem ma(a), mb(b);
    MergedReader in({&ma.r, &mb.r});
    MsgView m;
    int v = -1;
    std::vector<char> codes;
    while (in.next(m, v)) codes.push_back(static_cast<char>(m.p[11]));
    // D (20) waits behind A (50); B is yielded after A even though it is stamped 10.
    CHECK(codes == (std::vector<char>{'D', 'A', 'B', 'C'}));
    CHECK_EQ(in.ts_regressions(0), 1u);
    CHECK_EQ(in.ts_regressions(1), 0u);
}

TEST(merge_handles_an_empty_venue) {
    Stream a, empty;
    a.sys(1, 'A');
    Mem ma(a), me(empty);
    MergedReader in({&me.r, &ma.r});
    MsgView m;
    int v = -1;
    CHECK(in.next(m, v));
    CHECK_EQ(v, 1);
    CHECK(!in.next(m, v));
}

// ------------------------------------------------------------------ combined view

TEST(combined_l1_sums_venues_at_the_best_with_attribution) {
    Venues vs;
    Stream s0 = Stream::open(T), s1 = Stream::open(T), s2 = Stream::open(T);
    s0.add(T + 1, 1, 'B', 300, 100); s0.add(T + 1, 2, 'S', 100, 102);
    s1.add(T + 2, 1, 'B', 200, 100); s1.add(T + 2, 2, 'S', 400, 101);
    s2.add(T + 3, 1, 'B', 500, 99);  s2.add(T + 3, 2, 'S', 50, 101);
    Mem m0(s0), m1(s1), m2(s2);
    MergedReader in({&m0.r, &m1.r, &m2.r});
    replay_merged(in, vs.ptrs, nullptr);
    const auto c = vs.view.l1(0);
    CHECK(c.has_bid && c.has_ask);
    CHECK_EQ(c.bid, 100); CHECK_EQ(c.bsz, 500u);
    CHECK_EQ(c.vbsz[0], 300u); CHECK_EQ(c.vbsz[1], 200u); CHECK_EQ(c.vbsz[2], 0u);
    CHECK_EQ(c.bid_mask, 0b011);
    CHECK_EQ(c.ask, 101); CHECK_EQ(c.asz, 450u);
    CHECK_EQ(c.ask_mask, 0b110);
    CHECK(!c.locked() && !c.crossed());
    const auto v2 = vs.view.venue_l1(2, 0);
    CHECK_EQ(v2.bid, 99); CHECK_EQ(v2.asz, 50u);
}

TEST(combined_levels_merge_venue_ladders) {
    Venues vs;
    Stream s0 = Stream::open(T), s1 = Stream::open(T), s2 = Stream::open(T);
    s0.add(T + 1, 1, 'S', 100, 101); s0.add(T + 1, 2, 'S', 100, 103);
    s1.add(T + 1, 1, 'S', 10, 102);  s1.add(T + 1, 2, 'S', 20, 103);
    s2.add(T + 1, 1, 'S', 7, 101);   s2.add(T + 1, 2, 'S', 9, 105);
    Mem m0(s0), m1(s1), m2(s2);
    MergedReader in({&m0.r, &m1.r, &m2.r});
    replay_merged(in, vs.ptrs, nullptr);
    std::vector<ob::Price> px;
    std::vector<std::uint64_t> tot, nas;
    vs.view.for_levels(0, ob::Side::Sell, 3, [&](ob::Price p, std::uint64_t q, const auto& per) {
        px.push_back(p); tot.push_back(q); nas.push_back(per[0]);
    });
    CHECK(px == (std::vector<ob::Price>{101, 102, 103}));
    CHECK(tot == (std::vector<std::uint64_t>{107, 10, 120}));
    CHECK(nas == (std::vector<std::uint64_t>{100, 0, 100}));
}

TEST(combined_view_reports_cross_venue_lock_and_cross) {
    Venues vs;
    Stream s0 = Stream::open(T), s1 = Stream::open(T), s2 = Stream::open(T);
    s0.add(T + 1, 1, 'B', 100, 100);
    s1.add(T + 1, 1, 'S', 100, 100);  // BX ask locks the Nasdaq bid
    Mem m0(s0), m1(s1), m2(s2);
    MergedReader in({&m0.r, &m1.r, &m2.r});
    replay_merged(in, vs.ptrs, nullptr);
    auto c = vs.view.l1(0);
    CHECK(c.locked());
    CHECK(!c.crossed());
    CHECK_EQ(c.bid_mask, 0b001);
    CHECK_EQ(c.ask_mask, 0b010);
}

TEST(take_walks_one_venue_within_limit_and_displayed_size) {
    Venues vs;
    Stream s0 = Stream::open(T), s1 = Stream::open(T), s2 = Stream::open(T);
    s1.add(T + 1, 1, 'S', 60, 101); s1.add(T + 1, 2, 'S', 30, 102); s1.add(T + 1, 3, 'S', 500, 103);
    Mem m0(s0), m1(s1), m2(s2);
    MergedReader in({&m0.r, &m1.r, &m2.r});
    replay_merged(in, vs.ptrs, nullptr);
    std::uint64_t notional = 0, avail = 0;
    CHECK_EQ(vs.view.take(1, 0, ob::Side::Sell, 102, 100, notional, &avail), 90u);  // no fill beyond display
    CHECK_EQ(notional, 60u * 101 + 30u * 102);
    CHECK_EQ(avail, 90u);
    CHECK_EQ(vs.view.take(1, 0, ob::Side::Sell, 101, 50, notional, &avail), 50u);
    CHECK_EQ(notional, 50u * 101);
    CHECK_EQ(vs.view.take(0, 0, ob::Side::Sell, 200, 50, notional), 0u);  // empty venue
}

// ------------------------------------------------------------------ study

namespace {
MvStudy::Config study_cfg() {
    MvStudy::Config c;
    c.lat_ns = {0, 50'000, 1'000'000};
    c.mark_ns = {100'000'000, 1 * SEC};
    c.stale_cap_ns = 2 * SEC;
    c.qi = false;
    return c;
}
}  // namespace

// Nasdaq ask at 101 is swept; BX (300 sh in two orders) and PSX (100 sh) still offer 101.
// Someone takes 100 sh of BX 20 us later, BX cancels the rest at +5 ms. PSX stays until
// Nasdaq comes back to 101 at +1.5 s.
TEST(stale_quote_window_race_and_fill_at_each_latency) {
    Venues vs;
    Stream s0 = Stream::open(T), s1 = Stream::open(T), s2 = Stream::open(T);
    const std::uint64_t t0 = T + SEC;
    s0.add(T + 10, 1, 'B', 500, 100); s0.add(T + 10, 2, 'S', 200, 101); s0.add(T + 10, 3, 'S', 400, 102);
    s1.add(T + 20, 11, 'S', 100, 101); s1.add(T + 21, 12, 'S', 200, 101);
    s2.add(T + 30, 21, 'S', 100, 101);
    s0.exec(t0, 2, 200);                      // Nasdaq ask 101 -> 102, by execution
    s1.exec(t0 + 20'000, 11, 100);            // taken by someone else after 20 us
    s1.del(t0 + 5'000'000, 12);               // rest cancelled at +5 ms
    s0.add(t0 + 1'500'000'000, 4, 'S', 100, 101);  // Nasdaq back at 101
    s0.sys(t0 + 3 * SEC, 'O');                // keeps the clock running past the cap
    Mem m0(s0), m1(s1), m2(s2);
    MergedReader in({&m0.r, &m1.r, &m2.r});
    MvStudy st(study_cfg(), vs.view, 1);
    std::vector<MvStudy::VenueSink> sinks(3);
    for (int v = 0; v < 3; ++v) { sinks[v].s = &st; sinks[v].venue = v; vs.ptrs[v]->set_sink(&sinks[v]); }
    std::vector<MvStudy::Stale> rows;
    st.on_stale = [&](const MvStudy::Stale& s) { rows.push_back(s); };
    replay_merged(in, vs.ptrs, &st);
    CHECK_EQ(rows.size(), 2u);
    if (rows.size() != 2) return;
    const auto& bx = rows[0].venue == 1 ? rows[0] : rows[1];
    const auto& psx = rows[0].venue == 1 ? rows[1] : rows[0];
    CHECK_EQ(bx.t0, t0);
    CHECK_EQ(bx.dir, +1);
    CHECK_EQ(bx.old_px, 101); CHECK_EQ(bx.new_px, 102);
    CHECK(bx.by_exec);
    CHECK_EQ(bx.stale0, 300u); CHECK_EQ(bx.n_orders0, 2u);
    // race: at 0 nothing gone; at 50 us 100 taken by others; at 1 ms the same
    CHECK_EQ(bx.taken[0], 0u); CHECK_EQ(bx.taken[1], 100u); CHECK_EQ(bx.taken[2], 100u);
    CHECK_EQ(bx.fill[0], 100u); CHECK_EQ(bx.notional[0], 100u * 101); CHECK_EQ(bx.avail[0], 300u);
    CHECK_EQ(bx.fill[1], 100u); CHECK_EQ(bx.avail[1], 200u);
    CHECK_EQ(bx.exec_others, 100u); CHECK_EQ(bx.cancelled, 200u);
    CHECK_EQ(bx.end_reason, 1);
    CHECK_EQ(bx.t_end - bx.t0, 5'000'000u);
    CHECK_EQ(bx.t_first_exec - bx.t0, 20'000u);
    // marks: Nasdaq ask 102 at +100 ms, back to 101 at +1 s? no: +1 s < +1.5 s -> still 102
    CHECK_EQ(bx.marks[0].v[0].ask, 102);
    CHECK_EQ(bx.marks[1].v[0].ask, 102);
    CHECK_EQ(bx.marks[1].v[1].has_ask, false);  // BX ask gone by +1 s
    CHECK_EQ(psx.end_reason, 2);                // Nasdaq reverted
    CHECK_EQ(psx.t_end - psx.t0, 1'500'000'000u);
    CHECK_EQ(psx.taken[2], 0u);
    CHECK_EQ(psx.fill[2], 100u);
}

TEST(stale_window_caps_and_down_moves_track_bids) {
    Venues vs;
    Stream s0 = Stream::open(T), s1 = Stream::open(T), s2 = Stream::open(T);
    const std::uint64_t t0 = T + SEC;
    s0.add(T + 10, 1, 'B', 500, 100); s0.add(T + 10, 2, 'B', 500, 99); s0.add(T + 10, 3, 'S', 100, 101);
    s2.add(T + 30, 21, 'B', 70, 100);
    s0.del(t0, 1);                         // Nasdaq bid 100 -> 99 by cancel
    s0.sys(t0 + 4 * SEC, 'O');
    Mem m0(s0), m1(s1), m2(s2);
    MergedReader in({&m0.r, &m1.r, &m2.r});
    MvStudy st(study_cfg(), vs.view, 1);
    std::vector<MvStudy::VenueSink> sinks(3);
    for (int v = 0; v < 3; ++v) { sinks[v].s = &st; sinks[v].venue = v; vs.ptrs[v]->set_sink(&sinks[v]); }
    std::vector<MvStudy::Stale> rows;
    st.on_stale = [&](const MvStudy::Stale& s) { rows.push_back(s); };
    replay_merged(in, vs.ptrs, &st);
    CHECK_EQ(rows.size(), 1u);
    if (rows.empty()) return;
    CHECK_EQ(rows[0].venue, 2);
    CHECK_EQ(rows[0].dir, -1);
    CHECK(!rows[0].by_exec);
    CHECK_EQ(rows[0].end_reason, 3);
    CHECK_EQ(rows[0].t_end - rows[0].t0, 2 * SEC);
    CHECK_EQ(rows[0].fill[1], 70u);  // only the displayed 70 sh, never more
    CHECK_EQ(rows[0].notional[1], 70u * 100);
}

TEST(stale_trigger_ignores_moves_outside_window_and_same_batch_execs_count) {
    Venues vs;
    Stream s0 = Stream::open(T), s1 = Stream::open(T), s2 = Stream::open(T);
    const std::uint64_t early = 9 * 3600 * SEC;  // 09:00, before the window
    s0.add(early, 1, 'B', 500, 100); s0.add(early, 2, 'S', 100, 101); s0.add(early, 3, 'S', 100, 102);
    s1.add(early + 1, 11, 'S', 100, 101); s1.add(early + 1, 12, 'S', 100, 102);
    s0.exec(early + 5, 2, 100);                // out of window: no trigger
    s0.add(T, 4, 'S', 100, 101);               // Nasdaq back at 101 (BX still 101)
    s0.exec(T + 100, 4, 100);                  // swept again at 10:00
    s1.exec(T + 100, 11, 100);                 // same ns on BX: gone before we can act
    s0.sys(T + 20 * SEC, 'O');
    Mem m0(s0), m1(s1), m2(s2);
    MergedReader in({&m0.r, &m1.r, &m2.r});
    MvStudy st(study_cfg(), vs.view, 1);
    std::vector<MvStudy::VenueSink> sinks(3);
    for (int v = 0; v < 3; ++v) { sinks[v].s = &st; sinks[v].venue = v; vs.ptrs[v]->set_sink(&sinks[v]); }
    std::vector<MvStudy::Stale> rows;
    st.on_stale = [&](const MvStudy::Stale& s) { rows.push_back(s); };
    replay_merged(in, vs.ptrs, &st);
    // Nasdaq ask 101 -> 102 at T+100; BX's 101 was executed in the same batch, so the
    // stale set at decision time is empty (its 102 is not at or better than the old price).
    CHECK_EQ(rows.size(), 0u);
}

TEST(qi_trigger_needs_the_minimum_bucket) {
    Venues vs;
    Stream s0 = Stream::open(T), s1 = Stream::open(T), s2 = Stream::open(T);
    // Nasdaq alone: 300 / 200 -> QI 0.2. Combined after BX adds 600 on the bid:
    // 900 / 350 -> QI 0.44, bucket 4 < 6. Neither source fires.
    s0.add(T + 10, 1, 'B', 300, 100); s0.add(T + 10, 2, 'S', 200, 101);
    s1.add(T + 20, 11, 'S', 150, 101);
    s1.add(T + SEC, 12, 'B', 600, 100);
    s0.sys(T + 5 * SEC, 'O');
    Mem m0(s0), m1(s1), m2(s2);
    MergedReader in({&m0.r, &m1.r, &m2.r});
    auto cfg = study_cfg();
    cfg.qi = true;
    cfg.stale = false;
    MvStudy st(cfg, vs.view, 1);
    std::vector<MvStudy::VenueSink> sinks(3);
    for (int v = 0; v < 3; ++v) { sinks[v].s = &st; sinks[v].venue = v; vs.ptrs[v]->set_sink(&sinks[v]); }
    std::vector<MvStudy::Qi> rows;
    st.on_qi = [&](const MvStudy::Qi& q) { rows.push_back(q); };
    replay_merged(in, vs.ptrs, &st);
    CHECK_EQ(rows.size(), 0u);
}

TEST(qi_trigger_fires_on_upward_bucket_crossing) {
    Venues vs;
    Stream s0 = Stream::open(T), s1 = Stream::open(T), s2 = Stream::open(T);
    s0.add(T + 10, 1, 'B', 300, 100); s0.add(T + 10, 2, 'S', 200, 101);
    s1.add(T + 20, 11, 'S', 50, 101);           // combined ask 250
    s1.add(T + SEC, 12, 'B', 1000, 100);        // combined bid 1300: QI 0.678 -> s = 6
    s1.exec(T + SEC + 30'000, 11, 30);          // 30 of BX's 50 taken at +30 us
    s0.sys(T + 5 * SEC, 'O');
    Mem m0(s0), m1(s1), m2(s2);
    MergedReader in({&m0.r, &m1.r, &m2.r});
    auto cfg = study_cfg();
    cfg.qi = true;
    cfg.stale = false;
    MvStudy st(cfg, vs.view, 1);
    std::vector<MvStudy::VenueSink> sinks(3);
    for (int v = 0; v < 3; ++v) { sinks[v].s = &st; sinks[v].venue = v; vs.ptrs[v]->set_sink(&sinks[v]); }
    std::vector<MvStudy::Qi> rows;
    st.on_qi = [&](const MvStudy::Qi& q) { rows.push_back(q); };
    replay_merged(in, vs.ptrs, &st);
    // Nasdaq alone stays at QI 0.2: only the combined source fires, at +0 (bucket 6) and
    // again when the BX execution leaves 1300 / 220 (QI 0.71, bucket 7 > 6).
    CHECK_EQ(rows.size(), 2u);
    if (rows.size() != 2) return;
    CHECK_EQ(rows[1].s, 7);
    CHECK_EQ(rows[1].prev_s, 6);
    CHECK_EQ(rows[1].t0, T + SEC + 30'000);
    const auto& q = rows[0];
    CHECK_EQ(q.src, 1);
    CHECK_EQ(q.s, 6);
    CHECK_EQ(q.prev_s, 0);
    CHECK_EQ(q.dir, +1);
    CHECK_EQ(q.limit, 101);
    CHECK_EQ(q.ex0.asz, 50u);
    CHECK_EQ(q.ex_fill[0], 50u);                // BX shows 50: never more
    CHECK_EQ(q.ex_fill[1], 20u);                // 30 gone after 30 us < 50 us
    CHECK_EQ(q.mn_fill[1], 100u);               // Nasdaq baseline: 200 at 101
    CHECK_EQ(q.mn_notional[1], 100u * 101);
    CHECK_EQ(q.marks[0].v[1].asz, 20u);
}

TEST(clock_check_records_cross_venue_lock_episodes_and_exec_lags) {
    Venues vs;
    Stream s0 = Stream::open(T), s1 = Stream::open(T), s2 = Stream::open(T);
    s0.add(T + 10, 1, 'B', 100, 100); s0.add(T + 10, 2, 'S', 100, 102);
    s1.add(T + SEC, 11, 'S', 100, 100);         // locks Nasdaq's bid
    s1.del(T + SEC + 7'000, 11);                // resolved after 7 us
    s0.add(T + 2 * SEC, 3, 'S', 100, 101);
    s0.exec(T + 3 * SEC, 3, 100);               // a buyer on Nasdaq
    s2.add(T + 2 * SEC, 21, 'S', 100, 101);
    s2.exec(T + 3 * SEC + 4'000, 21, 100);      // a buyer on PSX 4 us later
    s0.sys(T + 4 * SEC, 'O');
    Mem m0(s0), m1(s1), m2(s2);
    MergedReader in({&m0.r, &m1.r, &m2.r});
    auto cfg = study_cfg();
    cfg.stale = false;
    MvStudy st(cfg, vs.view, 1);
    std::vector<MvStudy::VenueSink> sinks(3);
    for (int v = 0; v < 3; ++v) { sinks[v].s = &st; sinks[v].venue = v; vs.ptrs[v]->set_sink(&sinks[v]); }
    replay_merged(in, vs.ptrs, &st);
    CHECK_EQ(st.lock_episodes.size(), 1u);
    if (!st.lock_episodes.empty()) {
        CHECK_EQ(st.lock_episodes[0].dur, 7'000u);
        CHECK_EQ(st.lock_episodes[0].bid_v, 0);
        CHECK_EQ(st.lock_episodes[0].ask_v, 1);
        CHECK(!st.lock_episodes[0].crossed);
    }
    CHECK_EQ(st.lag_small_after_main.size(), 1u);
    if (!st.lag_small_after_main.empty()) CHECK_EQ(st.lag_small_after_main[0], 4'000);
    CHECK_EQ(st.lag_main_after_small.size(), 0u);
}

TEST(grid_points_see_only_messages_stamped_at_or_before_them) {
    Venues vs;
    Stream s0 = Stream::open(T), s1 = Stream::open(T), s2 = Stream::open(T);
    const std::uint64_t g = T + SEC;  // a grid point
    s0.add(g, 1, 'B', 100, 100);       // exactly at g: included
    s1.add(g + 1, 11, 'B', 50, 100);   // 1 ns later: not included
    s0.sys(g + SEC, 'O');
    Mem m0(s0), m1(s1), m2(s2);
    MergedReader in({&m0.r, &m1.r, &m2.r});
    auto cfg = study_cfg();
    cfg.stale = false;
    cfg.grid_ns = SEC;
    cfg.grid_start = g;
    cfg.grid_end = g;
    MvStudy st(cfg, vs.view, 1);
    std::vector<std::uint64_t> sizes;
    st.on_grid = [&](std::uint64_t ts, std::size_t b) {
        CHECK_EQ(ts, g);
        sizes.push_back(vs.view.l1(b).bsz);
    };
    replay_merged(in, vs.ptrs, &st);
    CHECK(sizes == (std::vector<std::uint64_t>{100}));
}

int main() { return tf::run(); }
