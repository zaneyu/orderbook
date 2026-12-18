#pragma once
//
// Fixed-clock feature sampler for short-horizon predictability research.
//
// Rides the ITCH replay as a BookBuilder::Sink and emits one row per tracked book per
// grid point T (e.g. every 100 ms) inside a session window. Every field of the row at T
// is a function of events with ts <= T only:
//
//   - the book snapshot (top-k populated levels, prices and sizes) is taken BEFORE the
//     first message stamped after T is applied (advance_to());
//   - the flow fields accumulate over the half-open interval (T - grid, T] and are
//     reset after emission.
//
// OFI follows Cont, Kukanov & Stoikov (2014), "The price impact of order book events":
// for consecutive best-quote states n-1 -> n,
//
//   e_n =  1{Pb_n >= Pb_{n-1}} qb_n  - 1{Pb_n <= Pb_{n-1}} qb_{n-1}
//        - 1{Pa_n <= Pa_{n-1}} qa_n  + 1{Pa_n >= Pa_{n-1}} qa_{n-1}
//
// and OFI over an interval is the sum of e_n. A "state" is the book after one whole
// ITCH message (end_message()), so the delete+add halves of a 'U' replace count as one
// transition, not two. A side that is empty in either state contributes 0.
//
// Multi-level OFI (Xu, Gould & Howison 2018) applies the same e_n to the m-th populated
// level on each side, m = 1..5; level 1 equals the CKS OFI. A side whose m-th level is
// missing in either state contributes 0 at that level.
//
// Signed aggressive volume: an execution removes shares from a RESTING order, so the
// aggressor is on the opposite side — a resting sell executed means a buyer lifted it
// (+shares); a resting buy executed means a seller hit it (-shares).
//
// Touch flow decomposition, against the book as it stood BEFORE the message:
//   add_*  shares added at or inside the best price of that side (joins or improves);
//   can_*  shares cancelled/deleted at the best price (X, D, the delete half of U);
//   exe_*  shares executed at the best price.
// Side b = bid queue, a = ask queue.
//
// Aggressor runs (trade-sign persistence): consecutive executions on one book with the
// same timestamp and the same aggressor sign are one aggressor. n_aggr counts aggressors
// in the interval, n_aggr_same those whose sign equals the previous aggressor's.
//
// Hidden executions ('P'): no book effect, and the feed's side field is always 'B', so
// they are signed by the trade price against the NASDAQ mid at that moment: above mid
// buyer-initiated, below seller-initiated, at mid (or one-sided book) unsigned.
//
// Probes: optional snapshots of the same book at T + offset (offset > 0), taken under
// the same contract (all messages stamped <= T + offset, nothing later). A grid row is
// emitted once all its probes have fired. Used to price execution with latency.
//
// Event-time triggers (optional): after every message that touches a book, if the
// spread is one tick and |QI| >= min_bucket/10, the signed QI bucket
// s = sign(QI) * floor(10 |QI|) is compared with the book's previous state; a trigger
// row is emitted when s != 0 and either the previous state was 0, had the other sign,
// or a smaller |s|. So "QI crossed level k upward" is exactly the set of trigger rows
// with |s| >= k > |prev_s| (or a sign flip). Each trigger carries the book right after
// the message and probes at configured offsets (entry latency, exit horizons).
//
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <vector>

#include "book_builder.hpp"
#include "orderbook/order_book.hpp"

namespace itch {

class FeatureSampler : public BookBuilder::Sink {
public:
    static constexpr int kDepth = 5;
    static constexpr int kMaxProbes = 8;

    struct Config {
        std::uint64_t grid_ns = 100'000'000;               // 100 ms
        std::uint64_t start_ns = (9 * 3600 + 35 * 60) * 1'000'000'000ull;  // 09:35 ET
        std::uint64_t end_ns = 16 * 3600 * 1'000'000'000ull;               // 16:00 ET
    };

    // Top-k populated levels of one book. Missing levels: price -1, size 0.
    struct Snap {
        bool has_bid = false, has_ask = false;
        int nb = 0, na = 0;  // populated levels captured per side
        ob::Price bpx[kDepth] = {-1, -1, -1, -1, -1}, apx[kDepth] = {-1, -1, -1, -1, -1};
        std::uint64_t bsz[kDepth] = {}, asz[kDepth] = {};
    };

    struct Row {
        std::uint64_t ts;    // grid point T (ns since midnight ET)
        std::uint16_t book;
        bool has_bid, has_ask;
        ob::Price bid, ask;  // best prices (ticks); meaningful only if has_*
        std::uint64_t bsz[kDepth], asz[kDepth];  // aggregate qty at populated levels 1..k
        ob::Price bpx[kDepth], apx[kDepth];      // prices of those levels (-1 if absent)
        std::int64_t ofi;      // sum of e_n over (T-grid, T]
        std::int64_t mlofi[kDepth];  // multi-level OFI, level m = index m-1
        std::int64_t signed_vol;  // buyer-initiated minus seller-initiated shares
        std::uint64_t buy_vol, sell_vol;
        std::uint32_t n_trades;  // executions (fills against resting orders)
        std::uint32_t n_events;  // book-changing messages
        std::uint64_t add_b, add_a, can_b, can_a, exe_b, exe_a;  // touch flows
        std::uint64_t hid_buy, hid_sell, hid_mid;  // hidden executions by inferred side
        std::uint32_t n_hidden;
        std::uint32_t n_aggr, n_aggr_same;
        int n_probes;
        Snap probe[kMaxProbes];  // book at ts + probe offset k
    };

    struct Trigger {
        std::uint64_t ts;  // timestamp of the message after which the condition held
        std::uint16_t book;
        int s, prev_s;     // signed QI bucket now / before the message
        Snap now;          // book right after the message
        int n_probes;
        Snap probe[kMaxProbes];
    };

    struct TriggerConfig {
        int min_bucket = 6;                  // |QI| >= 0.6
        std::vector<std::uint64_t> offsets;  // ascending, >= 0
    };

    using Emit = std::function<void(const Row&)>;
    using EmitTrigger = std::function<void(const Trigger&)>;

    // `books[i]` must be the book the builder reports as index i in its events.
    FeatureSampler(Config cfg, std::vector<const ob::OrderBook*> books, Emit emit)
        : cfg_(cfg), books_(std::move(books)), emit_(std::move(emit)),
          acc_(books_.size()), prev_(books_.size()), dirty_flag_(books_.size(), 0),
          last_exec_ts_(books_.size(), 0), last_sign_(books_.size(), 0),
          trig_state_(books_.size(), 0) {
        for (std::size_t i = 0; i < books_.size(); ++i) prev_[i] = snap_of(i);
    }

    // Grid-row probes at T + offsets (each > 0, ascending, at most kMaxProbes). Set
    // before the first advance_to().
    void set_probes(std::vector<std::uint64_t> offsets) {
        grid_q_.offsets = std::move(offsets);
        grid_q_.cursor.assign(grid_q_.offsets.size(), 0);
    }

    void enable_triggers(TriggerConfig tc, EmitTrigger emit) {
        trig_min_bucket_ = tc.min_bucket;
        trig_q_.offsets = std::move(tc.offsets);
        trig_q_.cursor.assign(trig_q_.offsets.size(), 0);
        emit_trig_ = std::move(emit);
    }

    // Call with each message's timestamp BEFORE applying it: emits every grid point
    // T < ts (so a row at T contains all events stamped <= T and nothing later), and
    // fires every pending probe whose time is < ts.
    void advance_to(std::uint64_t ts) {
        if (!started_) {
            next_t_ = (ts / cfg_.grid_ns + 1) * cfg_.grid_ns;  // first grid point > ts
            started_ = true;
        }
        while (next_t_ < ts) {
            if (next_t_ > cfg_.start_ns && next_t_ <= cfg_.end_ns) {
                std::vector<Row> batch(books_.size());
                for (std::size_t i = 0; i < books_.size(); ++i) fill_row(i, next_t_, batch[i]);
                grid_q_.items.push_back({next_t_, std::move(batch)});
            }
            for (auto& a : acc_) a = Acc{};
            next_t_ += cfg_.grid_ns;
        }
        grid_q_.fire(ts, [&](GridBatch& g, std::size_t k) {
            for (Row& r : g.rows) r.probe[k] = snap_of(r.book);
        });
        grid_q_.drain([&](GridBatch& g) {
            for (Row& r : g.rows) emit_(r);
        });
        trig_q_.fire(ts, [&](Trigger& t, std::size_t k) { t.probe[k] = snap_of(t.book); });
        trig_q_.drain([&](Trigger& t) { emit_trig_(t); });
        cur_ts_ = ts;
    }

    // End of stream: emit the rest of the window, then fire every outstanding probe
    // against the final book (probes past the end of the feed see the last state).
    void flush() {
        if (!started_ || next_t_ <= cfg_.end_ns) advance_to(cfg_.end_ns + 1);
        const std::uint64_t inf = ~std::uint64_t{0} >> 1;
        grid_q_.fire(inf, [&](GridBatch& g, std::size_t k) {
            for (Row& r : g.rows) r.probe[k] = snap_of(r.book);
        });
        grid_q_.drain([&](GridBatch& g) {
            for (Row& r : g.rows) emit_(r);
        });
        trig_q_.fire(inf, [&](Trigger& t, std::size_t k) { t.probe[k] = snap_of(t.book); });
        trig_q_.drain([&](Trigger& t) { emit_trig_(t); });
    }

    // Book events for the current message (the builder calls this after it has updated
    // the book; prev_ still holds the book before the message).
    void on_event(const Event& e) override {
        Acc& a = acc_[e.book];
        const Snap& p = prev_[e.book];
        const bool buy = e.side == ob::Side::Buy;
        const bool at_touch = buy ? (p.has_bid && e.price == p.bpx[0])
                                  : (p.has_ask && e.price == p.apx[0]);
        switch (e.kind) {
            case Event::Add: {
                const bool joins = buy ? (!p.has_bid || e.price >= p.bpx[0])
                                       : (!p.has_ask || e.price <= p.apx[0]);
                if (joins) (buy ? a.add_b : a.add_a) += e.shares;
                break;
            }
            case Event::Exec: {
                ++a.n_trades;
                const int sign = buy ? -1 : +1;  // resting buy hit by a seller: -1
                if (sign > 0) {
                    a.buy_vol += e.shares;
                    a.signed_vol += e.shares;
                } else {
                    a.sell_vol += e.shares;
                    a.signed_vol -= static_cast<std::int64_t>(e.shares);
                }
                if (at_touch) (buy ? a.exe_b : a.exe_a) += e.shares;
                if (e.ts != last_exec_ts_[e.book] || sign != last_sign_[e.book]) {
                    ++a.n_aggr;
                    if (sign == last_sign_[e.book]) ++a.n_aggr_same;
                }
                last_exec_ts_[e.book] = e.ts;
                last_sign_[e.book] = sign;
                break;
            }
            case Event::Reduce:
            case Event::Remove:
                if (at_touch) (buy ? a.can_b : a.can_a) += e.shares;
                break;
        }
        if (!dirty_flag_[e.book]) {
            dirty_flag_[e.book] = 1;
            dirty_.push_back(e.book);
        }
    }

    void on_hidden_trade(std::uint16_t book, std::uint32_t shares, std::uint32_t price4,
                         std::uint64_t) override {
        Acc& a = acc_[book];
        ++a.n_hidden;
        const ob::OrderBook& bk = *books_[book];
        if (!bk.has_bid() || !bk.has_ask()) {
            a.hid_mid += shares;
            return;
        }
        // price4 is $1e-4, ticks are cents: compare 2*price (in $1e-4) with 100*(bid+ask).
        const std::int64_t p2 = 2 * static_cast<std::int64_t>(price4);
        const std::int64_t m2 = 100 * (static_cast<std::int64_t>(bk.best_bid()) + bk.best_ask());
        if (p2 > m2) a.hid_buy += shares;
        else if (p2 < m2) a.hid_sell += shares;
        else a.hid_mid += shares;
    }

    // Call after each message has been fully applied: one OFI state transition per
    // touched book (and the event-time trigger check, if enabled).
    void end_message() {
        for (const std::uint16_t b : dirty_) {
            const Snap cur = snap_of(b);
            Acc& a = acc_[b];
            a.ofi += ofi_increment(top_of(prev_[b]), top_of(cur));
            for (int m = 0; m < kDepth; ++m) a.mlofi[m] += mlofi_increment(prev_[b], cur, m);
            ++a.n_events;
            if (emit_trig_) check_trigger(b, cur);
            prev_[b] = cur;
            dirty_flag_[b] = 0;
        }
        dirty_.clear();
    }

    struct Top {
        bool has_bid = false, has_ask = false;
        ob::Price bid = 0, ask = 0;
        std::uint64_t qb = 0, qa = 0;
    };

    // CKS e_n for one best-quote transition (exposed for tests).
    static std::int64_t ofi_increment(const Top& p, const Top& c) {
        std::int64_t e = 0;
        if (p.has_bid && c.has_bid) {
            if (c.bid >= p.bid) e += static_cast<std::int64_t>(c.qb);
            if (c.bid <= p.bid) e -= static_cast<std::int64_t>(p.qb);
        }
        if (p.has_ask && c.has_ask) {
            if (c.ask <= p.ask) e -= static_cast<std::int64_t>(c.qa);
            if (c.ask >= p.ask) e += static_cast<std::int64_t>(p.qa);
        }
        return e;
    }

    // Xu-Gould-Howison e_n at populated level m (0-based) of each side.
    static std::int64_t mlofi_increment(const Snap& p, const Snap& c, int m) {
        std::int64_t e = 0;
        if (m < p.nb && m < c.nb) {
            if (c.bpx[m] >= p.bpx[m]) e += static_cast<std::int64_t>(c.bsz[m]);
            if (c.bpx[m] <= p.bpx[m]) e -= static_cast<std::int64_t>(p.bsz[m]);
        }
        if (m < p.na && m < c.na) {
            if (c.apx[m] <= p.apx[m]) e -= static_cast<std::int64_t>(c.asz[m]);
            if (c.apx[m] >= p.apx[m]) e += static_cast<std::int64_t>(p.asz[m]);
        }
        return e;
    }

    // Signed QI bucket used by the trigger stream (exposed for tests): 0 unless both
    // sides exist, the spread is exactly one tick and floor(10|QI|) >= min_bucket.
    static int qi_bucket(const Snap& s, int min_bucket) {
        if (!s.has_bid || !s.has_ask || s.apx[0] - s.bpx[0] != 1) return 0;
        const std::int64_t qb = static_cast<std::int64_t>(s.bsz[0]);
        const std::int64_t qa = static_cast<std::int64_t>(s.asz[0]);
        if (qb + qa == 0) return 0;
        // floor(10 |qb - qa| / (qb + qa)) in exact integer arithmetic
        const int k = static_cast<int>(10 * std::llabs(qb - qa) / (qb + qa));
        if (k < min_bucket) return 0;
        return qb > qa ? k : -k;
    }

private:
    struct Acc {
        std::int64_t ofi = 0, signed_vol = 0;
        std::int64_t mlofi[kDepth] = {};
        std::uint64_t buy_vol = 0, sell_vol = 0;
        std::uint32_t n_trades = 0, n_events = 0;
        std::uint64_t add_b = 0, add_a = 0, can_b = 0, can_a = 0, exe_b = 0, exe_a = 0;
        std::uint64_t hid_buy = 0, hid_sell = 0, hid_mid = 0;
        std::uint32_t n_hidden = 0, n_aggr = 0, n_aggr_same = 0;
    };

    struct GridBatch {
        std::uint64_t t;
        std::vector<Row> rows;
    };

    // FIFO of items whose probes fire at item.t + offsets[k]. Items arrive in
    // non-decreasing t, so for each k the items still waiting for probe k are a suffix:
    // cursor[k] = how many leading items have had probe k. An item is complete once
    // the largest offset has fired for it.
    template <typename Item>
    struct ProbeQueue {
        std::vector<std::uint64_t> offsets;
        std::vector<std::size_t> cursor;
        std::deque<Item> items;

        template <typename F>
        void fire(std::uint64_t ts, F&& f) {
            for (std::size_t k = 0; k < offsets.size(); ++k)
                while (cursor[k] < items.size() && item_t(items[cursor[k]]) + offsets[k] < ts)
                    f(items[cursor[k]++], k);
        }
        template <typename F>
        void drain(F&& f) {
            while (!items.empty()) {
                for (const std::size_t c : cursor)
                    if (c == 0) return;
                f(items.front());
                items.pop_front();
                for (std::size_t& c : cursor) --c;
            }
        }
        static std::uint64_t item_t(const GridBatch& g) { return g.t; }
        static std::uint64_t item_t(const Trigger& t) { return t.ts; }
    };

    static Top top_of(const Snap& s) {
        Top t;
        t.has_bid = s.has_bid;
        t.has_ask = s.has_ask;
        if (s.has_bid) { t.bid = s.bpx[0]; t.qb = s.bsz[0]; }
        if (s.has_ask) { t.ask = s.apx[0]; t.qa = s.asz[0]; }
        return t;
    }

    Snap snap_of(std::size_t i) const {
        const ob::OrderBook& bk = *books_[i];
        Snap s;
        s.has_bid = bk.has_bid();
        s.has_ask = bk.has_ask();
        bk.for_levels(ob::Side::Buy, kDepth, [&](ob::Price p, std::uint64_t q) {
            s.bpx[s.nb] = p;
            s.bsz[s.nb++] = q;
        });
        bk.for_levels(ob::Side::Sell, kDepth, [&](ob::Price p, std::uint64_t q) {
            s.apx[s.na] = p;
            s.asz[s.na++] = q;
        });
        return s;
    }

    void fill_row(std::size_t i, std::uint64_t t, Row& r) const {
        const Snap s = snap_of(i);
        r = Row{};
        r.ts = t;
        r.book = static_cast<std::uint16_t>(i);
        r.has_bid = s.has_bid;
        r.has_ask = s.has_ask;
        r.bid = s.has_bid ? s.bpx[0] : -1;
        r.ask = s.has_ask ? s.apx[0] : -1;
        for (int k = 0; k < kDepth; ++k) {
            r.bsz[k] = s.bsz[k];
            r.asz[k] = s.asz[k];
            r.bpx[k] = s.bpx[k];
            r.apx[k] = s.apx[k];
        }
        const Acc& a = acc_[i];
        r.ofi = a.ofi;
        for (int k = 0; k < kDepth; ++k) r.mlofi[k] = a.mlofi[k];
        r.signed_vol = a.signed_vol;
        r.buy_vol = a.buy_vol;
        r.sell_vol = a.sell_vol;
        r.n_trades = a.n_trades;
        r.n_events = a.n_events;
        r.add_b = a.add_b; r.add_a = a.add_a;
        r.can_b = a.can_b; r.can_a = a.can_a;
        r.exe_b = a.exe_b; r.exe_a = a.exe_a;
        r.hid_buy = a.hid_buy; r.hid_sell = a.hid_sell; r.hid_mid = a.hid_mid;
        r.n_hidden = a.n_hidden;
        r.n_aggr = a.n_aggr;
        r.n_aggr_same = a.n_aggr_same;
        r.n_probes = static_cast<int>(grid_q_.offsets.size());
    }

    void check_trigger(std::uint16_t b, const Snap& cur) {
        const int s = qi_bucket(cur, trig_min_bucket_);
        const int ps = trig_state_[b];
        trig_state_[b] = s;
        if (s == 0) return;
        const bool fresh = ps == 0 || (s > 0) != (ps > 0) || std::abs(s) > std::abs(ps);
        if (!fresh || cur_ts_ <= cfg_.start_ns || cur_ts_ > cfg_.end_ns) return;
        Trigger t{};
        t.ts = cur_ts_;
        t.book = b;
        t.s = s;
        t.prev_s = ps;
        t.now = cur;
        t.n_probes = static_cast<int>(trig_q_.offsets.size());
        trig_q_.items.push_back(t);
    }

    Config cfg_;
    std::vector<const ob::OrderBook*> books_;
    Emit emit_;
    std::vector<Acc> acc_;
    std::vector<Snap> prev_;
    std::vector<std::uint8_t> dirty_flag_;
    std::vector<std::uint16_t> dirty_;
    std::vector<std::uint64_t> last_exec_ts_;
    std::vector<int> last_sign_;
    std::vector<int> trig_state_;
    ProbeQueue<GridBatch> grid_q_;
    ProbeQueue<Trigger> trig_q_;
    EmitTrigger emit_trig_;
    int trig_min_bucket_ = 6;
    std::uint64_t next_t_ = 0;
    std::uint64_t cur_ts_ = 0;
    bool started_ = false;
};

// Every ITCH 5.0 message carries a 6-byte timestamp at offset 5.
inline bool message_ts(const MsgView& m, std::uint64_t& ts) {
    if (m.len < 11) return false;
    ts = be48(m.p + 5);
    return true;
}

}  // namespace itch
