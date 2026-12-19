#pragma once
//
// Event-time measurements over a merged multi-venue replay (see multi_venue.hpp).
// Venue 0 is the reference ("main") book; the others are the small venues.
//
// The driver applies messages in merged order and calls, for each new timestamp ts,
//   end_batch(previous ts)   -- decisions on the state after every message <= that ts
//   advance_to(ts)           -- fires every probe/grid point due BEFORE ts
// so a probe at time T sees exactly the messages stamped <= T (the same contract as
// FeatureSampler). An action decided at t with latency L is evaluated on the state at
// t + L; L = 0 means "before the next distinct timestamp".
//
// STALE QUOTES (H3). At the end of a batch, if the main book's best ask rose from A0
// (or its best bid fell from B0), every small-venue order resting at or better than
// the old price (asks <= A0, bids >= B0) is "stale". For each small venue with stale
// size a Stale record follows those specific orders (by ref):
//   - window: until all of them are executed or cancelled (end 1), the main book comes
//     back to the old price (end 2), or the cap (end 3);
//   - who removed them: executions by others vs cancellations, and how much of each
//     had happened by t0 + L for every latency L (the race we would have lost);
//   - the IOC we would have sent at t0: limit = old price, `clip` shares, filled
//     against the venue's displayed book at t0 + L (any order within the limit, also
//     ones added after t0; never beyond the displayed size);
//   - mark-out snapshots (every venue's L1) at t0 + h.
// One-sided: our order changes nobody's behaviour and takes nothing from the book.
//
// QI TRIGGERS (H2). After each batch, queue imbalance QI = (qb - qa)/(qb + qa) on a
// one-tick book, for the main book alone (src 0) and for the combined book (src 1).
// Signed bucket s = sign(QI) * floor(10|QI|) if |QI| >= min_bucket/10, else 0 (also 0
// when the spread is not one tick, or the combined book is locked/crossed). A trigger
// fires when s != 0 and the previous bucket was 0, of the other sign, or smaller. It
// records the book at t0, what an IOC limited at the combined best would get on the
// execution venue and on the main venue at t0 + L, and mark-outs at t0 + h.
//
// CLOCK CHECKS. (a) Cross-venue locked/crossed combined books during the trigger
// window: start and duration of each episode (one venue's bid >= another's ask).
// (b) For the first fill of each aggressor run, the gap to the most recent fill of
// the same aggressor side in the same symbol on the other venue class (main vs small),
// within 1 ms, in both directions.
//
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <queue>
#include <utility>
#include <vector>

#include "book_builder.hpp"
#include "multi_venue.hpp"

namespace itch {

class MvStudy {
public:
    static constexpr int kLat = 4, kMark = 4, kVen = 3;

    struct Config {
        int main = 0;                      // reference venue
        int exec_venue = 1;                // H2: venue we take on (BX)
        std::uint64_t start_ns = (9 * 3600 + 35 * 60) * 1'000'000'000ull;  // trigger window
        std::uint64_t end_ns = (15 * 3600 + 55 * 60) * 1'000'000'000ull;
        std::vector<std::uint64_t> lat_ns = {0, 50'000, 1'000'000};
        std::vector<std::uint64_t> mark_ns = {100'000'000, 1'000'000'000, 10'000'000'000};
        std::uint64_t stale_cap_ns = 10'000'000'000;
        int qi_min_bucket = 6;
        std::uint32_t clip = 100;
        bool stale = true, qi = true;
        std::uint64_t grid_ns = 0;         // 0 = no grid
        std::uint64_t grid_start = (9 * 3600 + 35 * 60) * 1'000'000'000ull + 100'000'000;
        std::uint64_t grid_end = 16 * 3600 * 1'000'000'000ull;
        std::uint64_t lag_window_ns = 1'000'000;
    };

    struct Marks { VenueL1 v[kVen]; };

    struct Stale {
        std::uint64_t id = 0, t0 = 0;
        std::uint16_t book = 0;
        int venue = 0, dir = 0;            // dir +1: main ask rose, stale asks (we buy)
        ob::Price old_px = 0, new_px = 0;  // main stale-side best before / after
        VenueL1 main0, main1;              // main L1 before / after the batch
        bool by_exec = false;              // main old level lost shares to an execution
        ob::Price v_best = 0;              // venue's best on the stale side at t0
        std::uint64_t stale0 = 0;
        std::uint32_t n_orders0 = 0;
        std::vector<std::pair<ob::OrderId, std::uint32_t>> refs;
        std::uint64_t remaining = 0, exec_others = 0, cancelled = 0;
        std::uint64_t t_first_exec = 0, t_end = 0;
        int end_reason = 0;                // 1 gone, 2 main reverted, 3 cap
        std::uint64_t taken[kLat] = {}, canc[kLat] = {}, avail[kLat] = {};
        std::uint64_t fill[kLat] = {}, notional[kLat] = {};
        Marks marks[kMark];
        int pending = 0;
        bool open = true;
    };

    struct Qi {
        std::uint64_t id = 0, t0 = 0;
        std::uint16_t book = 0;
        int src = 0, s = 0, prev_s = 0, dir = 0;
        CombinedView::L1 c0;
        VenueL1 main0, ex0;
        ob::Price limit = 0;
        std::uint64_t ex_fill[kLat] = {}, ex_notional[kLat] = {}, ex_avail[kLat] = {};
        std::uint64_t mn_fill[kLat] = {}, mn_notional[kLat] = {}, mn_avail[kLat] = {};
        Marks marks[kMark];
        int pending = 0;
    };

    std::function<void(const Stale&)> on_stale;
    std::function<void(const Qi&)> on_qi;
    std::function<void(std::uint64_t ts, std::size_t book)> on_grid;

    // clock-check samples
    struct LockEp {
        std::uint64_t t0, dur;
        std::uint16_t book;
        std::uint8_t bid_v, ask_v;
        bool crossed;
        std::uint64_t bsz, asz;  // combined size at the locking bid / ask when it began
    };
    std::vector<LockEp> lock_episodes;
    std::vector<std::int64_t> lag_small_after_main, lag_main_after_small;  // ns, >= 0

    MvStudy(Config cfg, const CombinedView& view, std::size_t books)
        : cfg_(std::move(cfg)), view_(view), nb_(books), prev_main_(books), main_exec_ask_(books, 0),
          main_exec_bid_(books, 0), dirty_flag_(books, 0), prev_s_(2 * books, 0),
          lock_start_(books, 0), lock_info_(books), active_(kVen * books),
          last_exec_(2 * kVen * books, 0) {
        next_grid_ = cfg_.grid_start;
    }

    // Sink adapter: one per venue, attached to that venue's BookBuilder.
    struct VenueSink : BookBuilder::Sink {
        MvStudy* s = nullptr;
        int venue = 0;
        void on_event(const Event& e) override { s->on_event(venue, e); }
    };

    void on_event(int v, const Event& e) {
        if (!dirty_flag_[e.book]) { dirty_flag_[e.book] = 1; dirty_.push_back(e.book); }
        if (e.kind == Event::Exec) {
            if (v == cfg_.main) {
                const VenueL1& p = prev_main_[e.book];
                if (e.side == ob::Side::Sell && p.has_ask && e.price == p.ask) main_exec_ask_[e.book] = 1;
                if (e.side == ob::Side::Buy && p.has_bid && e.price == p.bid) main_exec_bid_[e.book] = 1;
            }
            clock_exec(v, e);
        }
        if (v == cfg_.main) return;
        auto& act = active_[static_cast<std::size_t>(v) * nb_ + e.book];
        if (act.empty() || e.kind == Event::Add) return;
        for (std::size_t i = 0; i < act.size();) {
            Stale* st = stale_by_id(act[i]);
            bool closed = false;
            if (st && st->open) {
                for (auto& [ref, q] : st->refs) {
                    if (ref != e.ref || q == 0) continue;
                    const std::uint32_t n = std::min<std::uint32_t>(q, e.shares);
                    q -= n;
                    st->remaining -= n;
                    if (e.kind == Event::Exec) {
                        st->exec_others += n;
                        if (!st->t_first_exec) st->t_first_exec = e.ts;
                    } else {
                        st->cancelled += n;
                    }
                    if (st->remaining == 0) {
                        close(*st, e.ts, 1);  // erases act[i]
                        closed = true;
                    }
                    break;
                }
            }
            if (!closed) ++i;
        }
    }

    void end_batch(std::uint64_t ts) {
        const bool in_window = ts >= cfg_.start_ns && ts <= cfg_.end_ns;
        for (const std::uint16_t b : dirty_) {
            dirty_flag_[b] = 0;
            const VenueL1 m = view_.venue_l1(static_cast<std::size_t>(cfg_.main), b);
            const VenueL1 p = prev_main_[b];
            revert_check(b, m, ts);
            if (in_window && cfg_.stale && p.has_bid && p.has_ask && m.has_bid && m.has_ask &&
                p.bid < p.ask && m.bid < m.ask) {
                if (m.ask > p.ask) new_stale(b, +1, p, m, ts);
                if (m.bid < p.bid) new_stale(b, -1, p, m, ts);
            }
            const CombinedView::L1 c = view_.l1(b);
            lock_check(b, c, ts, in_window);
            if (cfg_.qi) {
                qi_check(b, 0, m.has_bid && m.has_ask && m.ask - m.bid == 1, m.bsz, m.asz, c, m, ts, in_window);
                qi_check(b, 1, c.has_bid && c.has_ask && c.ask - c.bid == 1, c.bsz, c.asz, c, m, ts, in_window);
            }
            prev_main_[b] = m;
            main_exec_ask_[b] = main_exec_bid_[b] = 0;
        }
        dirty_.clear();
    }

    void advance_to(std::uint64_t ts) {
        while (true) {
            const bool probe = !pq_.empty() && pq_.top().due < ts;
            const bool grid = cfg_.grid_ns && next_grid_ < ts && next_grid_ <= cfg_.grid_end;
            if (!probe && !grid) break;
            if (grid && (!probe || next_grid_ <= pq_.top().due)) {
                if (on_grid)
                    for (std::size_t b = 0; b < nb_; ++b) on_grid(next_grid_, b);
                next_grid_ += cfg_.grid_ns;
                continue;
            }
            const Pending p = pq_.top();
            pq_.pop();
            fire(p);
        }
        emit_ready();
    }

    // End of stream: fire everything still pending on the final state.
    void finish(std::uint64_t ts) {
        end_batch(ts);
        while (!pq_.empty()) {
            const Pending p = pq_.top();
            pq_.pop();
            fire(p);
        }
        for (auto& s : stale_) if (s.open) close(s, ts, 3);
        emit_ready();
    }

    std::uint64_t stale_count() const { return n_stale_; }
    std::uint64_t qi_count() const { return n_qi_; }

private:
    enum Kind : std::uint8_t { StaleEntry, StaleMark, StaleCap, QiEntry, QiMark };
    struct Pending {
        std::uint64_t due, seq;
        Kind kind;
        std::uint64_t id;
        int slot;
        bool operator<(const Pending& o) const {  // min-heap on (due, seq)
            return due != o.due ? due > o.due : seq > o.seq;
        }
    };

    void push(std::uint64_t due, Kind k, std::uint64_t id, int slot) {
        pq_.push({due, seq_++, k, id, slot});
    }

    Stale* stale_by_id(std::uint64_t id) {
        if (id < stale_base_ || id - stale_base_ >= stale_.size()) return nullptr;
        return &stale_[id - stale_base_];
    }
    Qi* qi_by_id(std::uint64_t id) {
        if (id < qi_base_ || id - qi_base_ >= qi_.size()) return nullptr;
        return &qi_[id - qi_base_];
    }

    Marks snap_marks(std::size_t b) const {
        Marks m;
        for (std::size_t v = 0; v < view_.venues() && v < kVen; ++v) m.v[v] = view_.venue_l1(v, b);
        return m;
    }

    void new_stale(std::uint16_t b, int dir, const VenueL1& p, const VenueL1& m, std::uint64_t ts) {
        const ob::Price old_px = dir > 0 ? p.ask : p.bid;
        const ob::Side rest = dir > 0 ? ob::Side::Sell : ob::Side::Buy;
        for (int v = 0; v < static_cast<int>(view_.venues()); ++v) {
            if (v == cfg_.main) continue;
            const ob::OrderBook& bk = view_.book(static_cast<std::size_t>(v), b);
            Stale s;
            bool any = false;
            bk.for_levels(rest, CombinedView::kMaxDepth, [&](ob::Price px, std::uint64_t) {
                if (dir > 0 ? px > old_px : px < old_px) return;
                if (!any) { s.v_best = px; any = true; }
                bk.for_orders(rest, px, [&](ob::OrderId id, ob::Qty q) {
                    s.refs.emplace_back(id, q);
                    s.stale0 += q;
                });
            });
            if (!any) continue;
            s.id = stale_base_ + stale_.size();
            s.t0 = ts;
            s.book = b;
            s.venue = v;
            s.dir = dir;
            s.old_px = old_px;
            s.new_px = dir > 0 ? m.ask : m.bid;
            s.main0 = p;
            s.main1 = m;
            s.by_exec = dir > 0 ? main_exec_ask_[b] != 0 : main_exec_bid_[b] != 0;
            s.n_orders0 = static_cast<std::uint32_t>(s.refs.size());
            s.remaining = s.stale0;
            const int nl = static_cast<int>(std::min<std::size_t>(cfg_.lat_ns.size(), kLat));
            const int nm = static_cast<int>(std::min<std::size_t>(cfg_.mark_ns.size(), kMark));
            s.pending = nl + nm;
            for (int i = 0; i < nl; ++i) push(ts + cfg_.lat_ns[static_cast<std::size_t>(i)], StaleEntry, s.id, i);
            for (int i = 0; i < nm; ++i) push(ts + cfg_.mark_ns[static_cast<std::size_t>(i)], StaleMark, s.id, i);
            push(ts + cfg_.stale_cap_ns, StaleCap, s.id, 0);
            active_[static_cast<std::size_t>(v) * nb_ + b].push_back(s.id);
            stale_.push_back(std::move(s));
            ++n_stale_;
        }
    }

    void close(Stale& s, std::uint64_t ts, int reason) {
        if (!s.open) return;
        s.open = false;
        s.t_end = ts;
        s.end_reason = reason;
        auto& act = active_[static_cast<std::size_t>(s.venue) * nb_ + s.book];
        act.erase(std::remove(act.begin(), act.end(), s.id), act.end());
    }

    void revert_check(std::uint16_t b, const VenueL1& m, std::uint64_t ts) {
        for (int v = 0; v < static_cast<int>(view_.venues()); ++v) {
            if (v == cfg_.main) continue;
            auto& act = active_[static_cast<std::size_t>(v) * nb_ + b];
            for (std::size_t i = 0; i < act.size();) {
                Stale* s = stale_by_id(act[i]);
                const bool back = s && (s->dir > 0 ? (m.has_ask && m.ask <= s->old_px)
                                                   : (m.has_bid && m.bid >= s->old_px));
                if (back) close(*s, ts, 2);  // erases act[i]
                else ++i;
            }
        }
    }

    static int bucket(std::uint64_t qb, std::uint64_t qa, int min_bucket) {
        if (qb + qa == 0) return 0;
        const double qi = (static_cast<double>(qb) - static_cast<double>(qa)) / static_cast<double>(qb + qa);
        const int k = static_cast<int>(std::abs(qi) * 10.0);
        if (k < min_bucket) return 0;
        return qi > 0 ? k : -k;
    }

    void qi_check(std::uint16_t b, int src, bool one_tick, std::uint64_t qb, std::uint64_t qa,
                  const CombinedView::L1& c, const VenueL1& m, std::uint64_t ts, bool in_window) {
        const int s = one_tick ? bucket(qb, qa, cfg_.qi_min_bucket) : 0;
        int& prev = prev_s_[2 * b + static_cast<std::size_t>(src)];
        const bool fire = s != 0 && (prev == 0 || (prev > 0) != (s > 0) || std::abs(s) > std::abs(prev));
        if (fire && in_window && c.has_bid && c.has_ask && c.bid < c.ask) {
            Qi q;
            q.id = qi_base_ + qi_.size();
            q.t0 = ts;
            q.book = b;
            q.src = src;
            q.s = s;
            q.prev_s = prev;
            q.dir = s > 0 ? +1 : -1;
            q.c0 = c;
            q.main0 = m;
            q.ex0 = view_.venue_l1(static_cast<std::size_t>(cfg_.exec_venue), b);
            q.limit = q.dir > 0 ? c.ask : c.bid;
            const int nl = static_cast<int>(std::min<std::size_t>(cfg_.lat_ns.size(), kLat));
            const int nm = static_cast<int>(std::min<std::size_t>(cfg_.mark_ns.size(), kMark));
            q.pending = nl + nm;
            for (int i = 0; i < nl; ++i) push(ts + cfg_.lat_ns[static_cast<std::size_t>(i)], QiEntry, q.id, i);
            for (int i = 0; i < nm; ++i) push(ts + cfg_.mark_ns[static_cast<std::size_t>(i)], QiMark, q.id, i);
            qi_.push_back(q);
            ++n_qi_;
        }
        prev = s;
    }

    void lock_check(std::uint16_t b, const CombinedView::L1& c, std::uint64_t ts, bool in_window) {
        const bool bad = c.has_bid && c.has_ask && c.bid >= c.ask && (c.bid_mask & c.ask_mask) == 0;
        if (bad && !lock_start_[b] && in_window) {
            lock_start_[b] = ts;
            auto low = [](std::uint8_t mask) {
                for (std::uint8_t v = 0; v < 8; ++v) if (mask & (1u << v)) return v;
                return std::uint8_t{0};
            };
            lock_info_[b] = {ts, 0, b, low(c.bid_mask), low(c.ask_mask), c.bid > c.ask, c.bsz, c.asz};
        } else if (!bad && lock_start_[b]) {
            LockEp e = lock_info_[b];
            e.dur = ts - lock_start_[b];
            lock_episodes.push_back(e);
            lock_start_[b] = 0;
        }
    }

    void clock_exec(int v, const Event& e) {
        const int sign = e.side == ob::Side::Sell ? 0 : 1;  // resting side -> aggressor side
        std::uint64_t& last = last_exec_[(static_cast<std::size_t>(v) * nb_ + e.book) * 2 + static_cast<std::size_t>(sign)];
        if (last == e.ts) return;  // not the first fill of this run
        last = e.ts;
        if (e.ts < cfg_.start_ns || e.ts > cfg_.end_ns) return;
        const bool main = v == cfg_.main;
        std::uint64_t other = 0;  // most recent fill of the same side on the other class
        for (int u = 0; u < static_cast<int>(view_.venues()); ++u) {
            if ((u == cfg_.main) == main) continue;
            const std::uint64_t t = last_exec_[(static_cast<std::size_t>(u) * nb_ + e.book) * 2 + static_cast<std::size_t>(sign)];
            other = std::max(other, t);
        }
        if (other && e.ts - other <= cfg_.lag_window_ns)
            (main ? lag_main_after_small : lag_small_after_main).push_back(static_cast<std::int64_t>(e.ts - other));
    }

    void fire(const Pending& p) {
        if (p.kind == QiEntry || p.kind == QiMark) {
            Qi* q = qi_by_id(p.id);
            if (!q) return;
            if (p.kind == QiEntry) {
                const ob::Side rest = q->dir > 0 ? ob::Side::Sell : ob::Side::Buy;
                const auto i = static_cast<std::size_t>(p.slot);
                q->ex_fill[i] = view_.take(static_cast<std::size_t>(cfg_.exec_venue), q->book, rest, q->limit,
                                           cfg_.clip, q->ex_notional[i], &q->ex_avail[i]);
                q->mn_fill[i] = view_.take(static_cast<std::size_t>(cfg_.main), q->book, rest, q->limit,
                                           cfg_.clip, q->mn_notional[i], &q->mn_avail[i]);
            } else {
                q->marks[p.slot] = snap_marks(q->book);
            }
            --q->pending;
            return;
        }
        Stale* s = stale_by_id(p.id);
        if (!s) return;
        if (p.kind == StaleCap) {
            if (s->open) close(*s, p.due, 3);
            return;
        }
        if (p.kind == StaleEntry) {
            const auto i = static_cast<std::size_t>(p.slot);
            s->taken[i] = s->exec_others;
            s->canc[i] = s->cancelled;
            const ob::Side rest = s->dir > 0 ? ob::Side::Sell : ob::Side::Buy;
            s->fill[i] = view_.take(static_cast<std::size_t>(s->venue), s->book, rest, s->old_px, cfg_.clip,
                                    s->notional[i], &s->avail[i]);
        } else {
            s->marks[p.slot] = snap_marks(s->book);
        }
        --s->pending;
    }

    void emit_ready() {
        while (!stale_.empty() && stale_.front().pending == 0 && !stale_.front().open) {
            if (on_stale) on_stale(stale_.front());
            stale_.pop_front();
            ++stale_base_;
        }
        while (!qi_.empty() && qi_.front().pending == 0) {
            if (on_qi) on_qi(qi_.front());
            qi_.pop_front();
            ++qi_base_;
        }
    }

    Config cfg_;
    const CombinedView& view_;
    std::size_t nb_;
    std::vector<VenueL1> prev_main_;
    std::vector<char> main_exec_ask_, main_exec_bid_;
    std::vector<char> dirty_flag_;
    std::vector<std::uint16_t> dirty_;
    std::vector<int> prev_s_;
    std::vector<std::uint64_t> lock_start_;
    std::vector<LockEp> lock_info_;
    std::vector<std::vector<std::uint64_t>> active_;  // (venue, book) -> open stale ids
    std::vector<std::uint64_t> last_exec_;            // (venue, book, aggressor side)
    std::deque<Stale> stale_;
    std::deque<Qi> qi_;
    std::uint64_t stale_base_ = 0, qi_base_ = 0, seq_ = 0, n_stale_ = 0, n_qi_ = 0;
    std::priority_queue<Pending> pq_;
    std::uint64_t next_grid_ = 0;
};

// The driver loop shared by tools/mv_study.cpp and the tests: messages in merged
// order into their venue's builder, with the study's batch/probe calls in between.
// `study` may be null (plain multi-venue replay). Returns the last timestamp seen.
inline std::uint64_t replay_merged(MergedReader& in, std::vector<BookBuilder*>& builders,
                                   MvStudy* study) {
    MsgView m;
    int v = 0;
    std::uint64_t cur = 0;
    bool started = false;
    while (in.next(m, v)) {
        const std::uint64_t ts = msg_ts(m);
        if (study && (!started || ts > cur)) {
            if (started) study->end_batch(cur);
            study->advance_to(ts);
        }
        if (!started || ts > cur) cur = ts;
        started = true;
        builders[static_cast<std::size_t>(v)]->apply(m);
    }
    for (auto* b : builders) b->finish();
    if (study) study->finish(cur);
    return cur;
}

}  // namespace itch
