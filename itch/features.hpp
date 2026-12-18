#pragma once
//
// Fixed-clock feature sampler for short-horizon predictability research.
//
// Rides the ITCH replay as a BookBuilder::Sink and emits one row per tracked book per
// grid point T (e.g. every 100 ms) inside a session window. Every field of the row at T
// is a function of events with ts <= T only:
//
//   - the book snapshot (best bid/ask, aggregate size at the top-k populated levels)
//     is taken BEFORE the first message stamped after T is applied (advance_to());
//   - the flow fields (OFI, signed aggressive volume, trade/event counts) accumulate
//     over the half-open interval (T - grid, T] and are reset after emission.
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
// Signed aggressive volume: an execution removes shares from a RESTING order, so the
// aggressor is on the opposite side — a resting sell executed means a buyer lifted it
// (+shares); a resting buy executed means a seller hit it (-shares). Hidden ('P')
// executions are not delivered to sinks and are therefore not included.
//
#include <cstdint>
#include <functional>
#include <vector>

#include "book_builder.hpp"
#include "orderbook/order_book.hpp"

namespace itch {

class FeatureSampler : public BookBuilder::Sink {
public:
    static constexpr int kDepth = 5;

    struct Config {
        std::uint64_t grid_ns = 100'000'000;               // 100 ms
        std::uint64_t start_ns = (9 * 3600 + 35 * 60) * 1'000'000'000ull;  // 09:35 ET
        std::uint64_t end_ns = 16 * 3600 * 1'000'000'000ull;               // 16:00 ET
    };

    struct Row {
        std::uint64_t ts;    // grid point T (ns since midnight ET)
        std::uint16_t book;
        bool has_bid, has_ask;
        ob::Price bid, ask;  // best prices (ticks); meaningful only if has_*
        std::uint64_t bsz[kDepth], asz[kDepth];  // aggregate qty at populated levels 1..k
        std::int64_t ofi;      // sum of e_n over (T-grid, T]
        std::int64_t signed_vol;  // buyer-initiated minus seller-initiated shares
        std::uint64_t buy_vol, sell_vol;
        std::uint32_t n_trades;  // executions (fills against resting orders)
        std::uint32_t n_events;  // book-changing messages
    };

    using Emit = std::function<void(const Row&)>;

    // `books[i]` must be the book the builder reports as index i in its events.
    FeatureSampler(Config cfg, std::vector<const ob::OrderBook*> books, Emit emit)
        : cfg_(cfg), books_(std::move(books)), emit_(std::move(emit)),
          acc_(books_.size()), prev_(books_.size()), dirty_flag_(books_.size(), 0) {
        for (std::size_t i = 0; i < books_.size(); ++i) prev_[i] = top_of(i);
    }

    // Call with each message's timestamp BEFORE applying it: emits every grid point
    // T < ts (so a row at T contains all events stamped <= T and nothing later).
    void advance_to(std::uint64_t ts) {
        if (!started_) {
            next_t_ = (ts / cfg_.grid_ns + 1) * cfg_.grid_ns;  // first grid point > ts
            started_ = true;
        }
        while (next_t_ < ts) {
            if (next_t_ > cfg_.start_ns && next_t_ <= cfg_.end_ns)
                for (std::size_t i = 0; i < books_.size(); ++i) emit_row(i, next_t_);
            for (auto& a : acc_) a = Acc{};
            next_t_ += cfg_.grid_ns;
        }
    }

    // Book events for the current message (the builder calls this after it has updated
    // the book).
    void on_event(const Event& e) override {
        Acc& a = acc_[e.book];
        if (e.kind == Event::Exec) {
            ++a.n_trades;
            if (e.side == ob::Side::Sell) {  // resting ask lifted: buyer-initiated
                a.buy_vol += e.shares;
                a.signed_vol += e.shares;
            } else {
                a.sell_vol += e.shares;
                a.signed_vol -= static_cast<std::int64_t>(e.shares);
            }
        }
        if (!dirty_flag_[e.book]) {
            dirty_flag_[e.book] = 1;
            dirty_.push_back(e.book);
        }
    }

    // Call after each message has been fully applied: one OFI state transition per
    // touched book.
    void end_message() {
        for (const std::uint16_t b : dirty_) {
            const Top cur = top_of(b);
            acc_[b].ofi += ofi_increment(prev_[b], cur);
            ++acc_[b].n_events;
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

private:
    struct Acc {
        std::int64_t ofi = 0, signed_vol = 0;
        std::uint64_t buy_vol = 0, sell_vol = 0;
        std::uint32_t n_trades = 0, n_events = 0;
    };

    Top top_of(std::size_t i) const {
        const ob::OrderBook& bk = *books_[i];
        Top t;
        t.has_bid = bk.has_bid();
        t.has_ask = bk.has_ask();
        if (t.has_bid) { t.bid = bk.best_bid(); t.qb = bk.qty_at(ob::Side::Buy, t.bid); }
        if (t.has_ask) { t.ask = bk.best_ask(); t.qa = bk.qty_at(ob::Side::Sell, t.ask); }
        return t;
    }

    void emit_row(std::size_t i, std::uint64_t t) {
        const ob::OrderBook& bk = *books_[i];
        Row r{};
        r.ts = t;
        r.book = static_cast<std::uint16_t>(i);
        r.has_bid = bk.has_bid();
        r.has_ask = bk.has_ask();
        r.bid = r.has_bid ? bk.best_bid() : -1;
        r.ask = r.has_ask ? bk.best_ask() : -1;
        int k = 0;
        bk.for_levels(ob::Side::Buy, kDepth, [&](ob::Price, std::uint64_t q) { r.bsz[k++] = q; });
        k = 0;
        bk.for_levels(ob::Side::Sell, kDepth, [&](ob::Price, std::uint64_t q) { r.asz[k++] = q; });
        const Acc& a = acc_[i];
        r.ofi = a.ofi;
        r.signed_vol = a.signed_vol;
        r.buy_vol = a.buy_vol;
        r.sell_vol = a.sell_vol;
        r.n_trades = a.n_trades;
        r.n_events = a.n_events;
        emit_(r);
    }

    Config cfg_;
    std::vector<const ob::OrderBook*> books_;
    Emit emit_;
    std::vector<Acc> acc_;
    std::vector<Top> prev_;
    std::vector<std::uint8_t> dirty_flag_;
    std::vector<std::uint16_t> dirty_;
    std::uint64_t next_t_ = 0;
    bool started_ = false;
};

// Every ITCH 5.0 message carries a 6-byte timestamp at offset 5.
inline bool message_ts(const MsgView& m, std::uint64_t& ts) {
    if (m.len < 11) return false;
    ts = be48(m.p + 5);
    return true;
}

}  // namespace itch
