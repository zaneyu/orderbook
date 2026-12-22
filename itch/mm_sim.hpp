#pragma once
//
// Event-driven passive market-making backtest on real L3 (TotalView-ITCH) flow.
//
// Many strategy instances ("runners": strategy + latency + size + inventory cap) run
// side by side in ONE replay; each gets an independent agent per tracked book. Market
// state that does not depend on the agent (L1, queue imbalance, microprice, recent
// level breaks, the mid history used for mark-outs, the arrival sequence of every real
// order) is computed once per event and shared.
//
// QUEUE MODEL — the same rules as QueueSim (itch/queue_sim.hpp), proven equal on random
// streams by a differential unit test. When our order lands at price P, every real
// order resting at P is ahead of us and `ahead` = their total size. Then, per event at
// (our side, P):
//   - exec / partial cancel / delete of an order that is ahead drains `ahead`
//   - once ahead == 0, display-price executions of orders behind us fill us instead
//     (an aggressor that traded with an order behind us would have hit us first)
//   - a 'C' execution of an order behind us (non-display price) fills nothing
//   - a display-price execution on our side STRICTLY through P fills the remainder
//   - [extra rule, not in QueueSim] an opposite-side order RESTING at or through P can
//     only exist if the real level at P is empty, so it would have executed against
//     our order: it fills us (up to its size). Pessimistic — these fills are toxic.
// "Ahead" is decided by arrival sequence instead of QueueSim's per-trial set of refs:
// an order is ahead iff it was added before our order landed (both sets contain
// exactly the orders resting at P at that moment), which makes each post O(1).
// ONE-SIDED ASSUMPTION: our orders never enter the real book; nobody reacts to them,
// our fills do not remove real liquidity, and our aggressive (flattening) orders walk
// the real book without consuming it.
//
// TIME AND LATENCY. The driver calls before_message(m) before the builder applies each
// message. Events sharing one timestamp form a batch (an aggressor's sweep, the two
// halves of a 'U'); strategies decide at the END of each batch, at the batch's
// timestamp t, and are only re-evaluated for books whose L1 (best prices or sizes)
// changed in the batch or whose agent's own order state changed. An action decided
// at t lands at t + L: before any message stamped > t + L (ties: after it, i.e. we
// are behind everything with the same timestamp). L = 0 therefore means "before the
// next distinct timestamp". Until a cancel lands the order stays live and can fill —
// a cancel in flight does not save us. A re-post is a new order at the BACK of the
// queue. New orders are post-only: one that would cross on arrival is rejected.
// Strategies see their own fills immediately (no fill-report delay).
//
// ACCOUNTING per agent (dollars, prices in 1-cent ticks):
//   spread  = sum over passive fills of s*q*(mid_before_fill - price)   (s = +1 buy)
//   rebate  = rebate * passive shares;  take_fee = take_fee * aggressive shares
//   take_cost = sum over aggressive fills of s*q*(mid - price)   (negative)
//   as_h    = sum over passive fills of s*q*(mid(t+h) - mid_before_fill)
//             (adverse selection at horizon h; mid(t+h) clamped to the close)
//   inv_pnl = net - spread - rebate + take_fee - take_cost   (all inventory P&L)
//   net     = cash after flattening + rebate - take_fee (+ residual mark, normally 0)
// Quoting runs [t_start, t_stop); at t_stop every agent cancels, waits for the cancels
// to land, then crosses the real book for its residual inventory (taker fee charged).
//
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "book_builder.hpp"
#include "itch.hpp"

namespace itch::mm {

constexpr std::uint64_t kUs = 1'000ull;
constexpr std::uint64_t kMs = 1'000'000ull;
constexpr std::uint64_t kSec = 1'000'000'000ull;
constexpr ob::Price kNoPrice = -1;
constexpr std::uint64_t hms(unsigned h, unsigned m, unsigned s = 0) {
    return ((std::uint64_t{h} * 60 + m) * 60 + s) * kSec;
}

// Mark-out horizons. Index 0 is the fill instant (= spread captured).
constexpr int kH = 5;
constexpr std::array<std::uint64_t, kH> kHorizons = {0, 100 * kMs, 1 * kSec, 10 * kSec, 60 * kSec};

inline int sx(ob::Side s) { return s == ob::Side::Buy ? 0 : 1; }
inline ob::Side side_of(int i) { return i == 0 ? ob::Side::Buy : ob::Side::Sell; }
inline std::int64_t sgn(int i) { return i == 0 ? 1 : -1; }

struct SimConfig {
    double rebate = 0.0020;    // $/share, passive fills
    double take_fee = 0.0030;  // $/share, aggressive fills
    std::uint64_t t_start = hms(9, 35);
    std::uint64_t t_stop = hms(15, 55);
    std::uint64_t t_close = hms(16, 0);  // mark-out targets are clamped here
    bool fill_on_crossing_add = true;    // see the extra rule above (off = QueueSim's rules)
    bool decide_every_batch = false;     // re-evaluate even when L1 and own state are unchanged
};

// Shared per-book market state, as of the last applied event.
struct Market {
    bool two_sided = false;
    ob::Price bid = kNoPrice, ask = kNoPrice;
    std::uint64_t bq = 0, aq = 0;  // L1 sizes
    double qi = 0;                 // (bq - aq) / (bq + aq)
    double micro = 0;              // microprice, ticks
    std::int64_t mid2 = -1;        // bid + ask (half-ticks); -1 until two-sided
    bool l1_changed = false;       // in the current batch
    // Last time a level on resting side s was emptied by an execution (a "break").
    std::array<std::uint64_t, 2> last_break = {0, 0};
    std::vector<std::pair<std::uint64_t, std::int64_t>> mids;  // (ts, mid2) on change
    std::uint64_t exec_sh = 0;     // venue executed shares (E/C) in [t_start, t_stop)
    std::int64_t close_mid2 = -1;  // mid and spread at the first message >= t_close
    ob::Price close_spread = 1;

    double mid() const { return mid2 / 2.0; }
    // mid2 in force at time t (last change at or before t); -1 if none.
    std::int64_t mid2_at(std::uint64_t t) const {
        auto it = std::upper_bound(mids.begin(), mids.end(), t,
                                   [](std::uint64_t v, const auto& e) { return v < e.first; });
        if (it == mids.begin()) return -1;
        return std::prev(it)->second;
    }
};

// What a strategy knows about its working order on one side (the latest one not
// being cancelled).
struct Working {
    bool any = false;
    bool live = false;  // false: still in flight
    ob::Price price = kNoPrice;
    std::uint32_t remaining = 0;
    std::uint64_t ahead = 0;   // shares ahead (estimate = level size while in flight)
    std::uint64_t behind = 0;  // real shares behind us at our level
};

struct View {
    std::uint64_t ts;
    const ob::OrderBook& book;
    const Market& mkt;
    std::int64_t inv;  // signed shares
    std::uint32_t qty;
    std::int64_t cap;
    std::array<Working, 2> w;  // [bid, ask]
};

struct Quote {
    std::array<ob::Price, 2> px = {kNoPrice, kNoPrice};  // desired bid / ask (kNoPrice: none)
    std::int64_t take = 0;  // signed shares to cross for now (inventory control)
};

class Strategy {
public:
    virtual ~Strategy() = default;
    virtual Quote decide(const View& v) = 0;
};

struct Runner {
    std::string name;
    std::unique_ptr<Strategy> strat;
    std::uint64_t latency_ns = 0;
    std::uint32_t qty = 100;
    std::int64_t cap = 500;  // |inventory + same-side working orders| limit
    bool keep_fills = false; // retain per-fill detail for CSV output
};

struct Fill {
    std::uint64_t ts;
    std::int64_t mid2;      // mid before the fill (half-ticks)
    double qi;              // QI before the fill
    std::uint64_t t_live;   // when the order landed (passive)
    std::uint64_t ahead0;   // queue ahead at landing (passive)
    ob::Price price;
    std::uint32_t qty;
    std::int8_t side;       // 0 buy, 1 sell
    bool passive;
    std::uint8_t how;       // passive: 0 queue, 1 trade-through, 2 crossing add
};

struct Summary {
    std::uint64_t n_new = 0, n_cancel = 0, n_reject = 0, n_fills = 0, anomalies = 0;
    std::uint64_t buy_sh = 0, sell_sh = 0, take_sh = 0;  // passive buy/sell, aggressive
    double spread = 0, rebate = 0, take_fee = 0, take_cost = 0;
    std::array<double, kH> as{};  // adverse selection by horizon (as[0] = 0)
    double inv_pnl = 0, residual = 0, net = 0;
    double sell_notional = 0;     // for SEC-fee sensitivity
    double live_s[2] = {0, 0};    // seconds with a live order, per side
    std::int64_t max_inv = 0;
};

class MmSim : public BookBuilder::Sink {
public:
    struct Order {
        std::uint64_t id;
        std::uint64_t seq = 0;  // real orders with seq <= this were ahead at landing
        std::uint64_t ahead = 0, ahead0 = 0;
        std::uint64_t t_live = 0;
        ob::Price price;
        std::uint32_t qty, remaining;
        bool live = false, cancel_sent = false, done = false;
    };
    struct Action {
        std::uint64_t land;
        enum Kind : std::uint8_t { New, Cancel, Take } kind;
        int side;
        std::uint64_t id;  // order id (New/Cancel)
        std::int64_t take; // signed shares (Take)
    };
    struct Agent {
        const Runner* run;
        std::uint16_t book;
        std::int64_t inv = 0;
        std::int64_t cash = 0;  // cents*shares
        std::array<std::vector<Order>, 2> orders;
        std::deque<Action> pending;
        std::vector<Fill> fills;
        Summary sum;
        std::uint64_t next_id = 1;
        bool dirty = false;      // own order state changed: re-decide
        bool stopping = false, finished = false;
        bool eod_take_sent = false;
        int takes_in_flight = 0;
    };

    MmSim(SimConfig cfg, const BookBuilder* builder) : cfg_(cfg), builder_(builder) {
        market_.resize(builder_->num_books());
        by_book_.resize(builder_->num_books());
        dirty_book_.assign(builder_->num_books(), 0);
        refs_.reserve(1 << 20);
    }

    // Runners must outlive the sim. Call before the replay starts.
    void add_runner(const Runner* r) {
        for (std::uint16_t b = 0; b < builder_->num_books(); ++b) {
            by_book_[b].push_back(agents_.size());
            agents_.push_back(Agent{});
            agents_.back().run = r;
            agents_.back().book = b;
        }
    }

    // Timestamp of any ITCH message (all types carry it at byte 5).
    static std::uint64_t msg_ts(const MsgView& m) { return m.len >= 11 ? be48(m.p + 5) : 0; }
    void before_message(const MsgView& m) {
        if (m.len >= 11) clock(msg_ts(m));
    }

    // Advance market time to T (call before applying a message stamped T).
    void clock(std::uint64_t T) {
        if (T <= now_) return;
        decide_dirty();
        if (min_land_ < T) land_due(T);
        if (now_ < cfg_.t_close && T >= cfg_.t_close) snapshot_close();
        if (T >= cfg_.t_stop && !all_finished_) stop_tick(T);
        now_ = T;
    }

    // End of stream: finish the last batch, land everything, flatten, compute summaries.
    void finish() {
        const std::uint64_t big = std::numeric_limits<std::uint64_t>::max() / 4;
        std::uint64_t T = std::max(now_, cfg_.t_stop) + 1;
        clock(T);
        for (int guard = 0; guard < 8 && !all_finished_; ++guard) {  // cancels, then takes
            T += 3600 * kSec;
            clock(std::min(T, big));
        }
        if (close_pending()) snapshot_close();
        for (auto& a : agents_) summarize(a);
    }

    void on_event(const Event& ev) override {
        // Arrival sequence of every real order (ahead/behind test), kept exact.
        std::uint64_t ev_seq = kBehind;
        if (ev.kind == Event::Add) {
            refs_[ev.ref] = RefInfo{++seq_, ev.shares};
        } else {
            auto it = refs_.find(ev.ref);
            if (it != refs_.end()) {
                ev_seq = it->second.seq;
                if (ev.kind == Event::Remove || ev.shares >= it->second.qty) refs_.erase(it);
                else it->second.qty -= ev.shares;
            }
        }
        Market& mk = market_[ev.book];
        for (const std::size_t ai : by_book_[ev.book]) {
            Agent& a = agents_[ai];
            if (a.orders[0].empty() && a.orders[1].empty()) continue;
            step_agent(a, mk, ev, ev_seq);
        }
        // Market update AFTER the agents so fills see the pre-event mid / QI.
        const ob::OrderBook& bk = builder_->book(ev.book);
        if (ev.kind == Event::Exec) {
            if (bk.qty_at(ev.side, ev.price) == 0) mk.last_break[sx(ev.side)] = ev.ts;
            if (ev.ts >= cfg_.t_start && ev.ts < cfg_.t_stop) mk.exec_sh += ev.shares;
        }
        refresh_l1(mk, bk, ev.ts);
        if (!dirty_book_[ev.book]) {
            dirty_book_[ev.book] = 1;
            dirty_list_.push_back(ev.book);
        }
    }

    const std::vector<Agent>& agents() const { return agents_; }
    const Market& market(std::size_t b) const { return market_[b]; }

private:
    struct RefInfo {
        std::uint64_t seq;
        std::uint32_t qty;
    };
    static constexpr std::uint64_t kBehind = std::numeric_limits<std::uint64_t>::max();

    // ---- market state ----------------------------------------------------------
    void refresh_l1(Market& mk, const ob::OrderBook& bk, std::uint64_t ts) {
        const bool two = bk.has_bid() && bk.has_ask();
        const ob::Price bid = bk.has_bid() ? bk.best_bid() : kNoPrice;
        const ob::Price ask = bk.has_ask() ? bk.best_ask() : kNoPrice;
        const std::uint64_t bq = bk.has_bid() ? bk.qty_at(ob::Side::Buy, bid) : 0;
        const std::uint64_t aq = bk.has_ask() ? bk.qty_at(ob::Side::Sell, ask) : 0;
        if (two == mk.two_sided && bid == mk.bid && ask == mk.ask && bq == mk.bq && aq == mk.aq) return;
        mk.l1_changed = true;
        mk.two_sided = two;
        mk.bid = bid;
        mk.ask = ask;
        mk.bq = bq;
        mk.aq = aq;
        if (two && bq + aq > 0) {
            mk.qi = (static_cast<double>(bq) - static_cast<double>(aq)) / static_cast<double>(bq + aq);
            mk.micro = (static_cast<double>(bid) * aq + static_cast<double>(ask) * bq) /
                       static_cast<double>(bq + aq);
            const std::int64_t m2 = std::int64_t{bid} + ask;
            if (m2 != mk.mid2) {
                mk.mid2 = m2;
                if (mk.mids.empty() || mk.mids.back().first != ts) mk.mids.emplace_back(ts, m2);
                else mk.mids.back().second = m2;  // same-ts update: keep the batch's final mid
            }
        }
    }

    bool close_pending() const {
        for (const auto& m : market_)
            if (m.close_mid2 < 0) return true;
        return false;
    }
    void snapshot_close() {
        for (auto& m : market_) {
            if (m.close_mid2 >= 0) continue;
            m.close_mid2 = m.mid2;
            m.close_spread = (m.two_sided && m.ask > m.bid) ? m.ask - m.bid : 1;
        }
    }

    // ---- per-event phantom stepping -----------------------------------------------
    void step_agent(Agent& a, const Market& mk, const Event& ev, std::uint64_t ev_seq) {
        for (int s = 0; s < 2; ++s) {
            const ob::Side side = side_of(s);
            for (Order& o : a.orders[s]) {
                if (!o.live || o.done) continue;
                const bool through = (s == 0) ? ev.price < o.price : ev.price > o.price;
                if (ev.kind == Event::Exec && ev.at_display && ev.side == side && through) {
                    fill(a, mk, s, o, o.remaining, ev.ts, 1);
                    continue;
                }
                if (cfg_.fill_on_crossing_add && ev.kind == Event::Add && ev.side != side &&
                    ((s == 0) ? ev.price <= o.price : ev.price >= o.price)) {
                    fill(a, mk, s, o, std::min(o.remaining, ev.shares), ev.ts, 2);
                    continue;
                }
                if (ev.side != side || ev.price != o.price) continue;
                const bool is_ahead = ev_seq <= o.seq;
                switch (ev.kind) {
                    case Event::Exec:
                        if (is_ahead) o.ahead -= std::min<std::uint64_t>(o.ahead, ev.shares);
                        else if (!ev.at_display) {
                        } else if (o.ahead == 0) fill(a, mk, s, o, std::min(o.remaining, ev.shares), ev.ts, 0);
                        else ++a.sum.anomalies;
                        break;
                    case Event::Reduce:
                    case Event::Remove:
                        if (is_ahead) o.ahead -= std::min<std::uint64_t>(o.ahead, ev.shares);
                        break;
                    case Event::Add:
                        break;
                }
            }
            compact(a, s);
        }
    }

    void fill(Agent& a, const Market& mk, int s, Order& o, std::uint32_t q, std::uint64_t ts, std::uint8_t how) {
        if (q == 0) return;
        o.remaining -= q;
        a.inv += sgn(s) * q;
        a.cash -= sgn(s) * static_cast<std::int64_t>(o.price) * q;
        a.sum.max_inv = std::max(a.sum.max_inv, a.inv < 0 ? -a.inv : a.inv);
        a.fills.push_back(Fill{ts, mk.mid2, mk.qi, o.t_live, o.ahead0, o.price, q,
                               static_cast<std::int8_t>(s), true, how});
        if (o.remaining == 0) close_order(a, s, o, ts);
        a.dirty = true;
    }

    void close_order(Agent& a, int s, Order& o, std::uint64_t ts) {
        if (o.done) return;
        o.done = true;
        if (o.live && ts > o.t_live) a.sum.live_s[s] += (ts - o.t_live) / 1e9;
    }

    static void compact(Agent& a, int s) {
        auto& v = a.orders[s];
        if (!v.empty() && std::any_of(v.begin(), v.end(), [](const Order& o) { return o.done; }))
            std::erase_if(v, [](const Order& o) { return o.done; });
    }

    // ---- decisions ------------------------------------------------------------------
    void decide_dirty() {
        if (dirty_list_.empty()) return;
        const bool in_window = now_ >= cfg_.t_start && now_ < cfg_.t_stop;
        for (const std::uint16_t b : dirty_list_) {
            Market& mk = market_[b];
            if (in_window) {
                const ob::OrderBook& bk = builder_->book(b);
                for (const std::size_t ai : by_book_[b]) {
                    Agent& a = agents_[ai];
                    if (!mk.l1_changed && !a.dirty && !cfg_.decide_every_batch) continue;
                    if (a.stopping) continue;
                    decide(a, mk, bk);
                }
            }
            mk.l1_changed = false;
            dirty_book_[b] = 0;
        }
        dirty_list_.clear();
    }

    void decide(Agent& a, const Market& mk, const ob::OrderBook& bk) {
        a.dirty = false;
        View v{now_, bk, mk, a.inv, a.run->qty, a.run->cap, {}};
        for (int s = 0; s < 2; ++s) {
            if (Order* w = intended(a, s)) {
                Working& wk = v.w[s];
                wk.any = true;
                wk.live = w->live;
                wk.price = w->price;
                wk.remaining = w->remaining;
                const std::uint64_t lvl = bk.qty_at(side_of(s), w->price);
                wk.ahead = w->live ? w->ahead : lvl;
                wk.behind = w->live && lvl > w->ahead ? lvl - w->ahead : 0;
            }
        }
        const Quote q = a.run->strat->decide(v);
        for (int s = 0; s < 2; ++s) {
            Order* w = intended(a, s);
            const ob::Price want = q.px[s];
            if (w && w->price == want) continue;
            if (w) send_cancel(a, s, *w, now_);
            if (want == kNoPrice) continue;
            std::int64_t outstanding = 0;
            for (const Order& o : a.orders[s])
                if (!o.done) outstanding += o.remaining;
            if (sgn(s) * a.inv + outstanding + a.run->qty > a.run->cap) continue;
            send_new(a, s, want, now_);
        }
        if (q.take != 0 && a.takes_in_flight == 0) send_take(a, q.take, now_);
    }

    static Order* intended(Agent& a, int s) {
        for (auto it = a.orders[s].rbegin(); it != a.orders[s].rend(); ++it)
            if (!it->done && !it->cancel_sent) return &*it;
        return nullptr;
    }

    void enqueue(Agent& a, const Action& act) {
        if (a.pending.empty()) pending_agents_.push_back(static_cast<std::size_t>(&a - agents_.data()));
        a.pending.push_back(act);
        min_land_ = std::min(min_land_, act.land);
    }
    void send_new(Agent& a, int s, ob::Price px, std::uint64_t t) {
        Order o{};
        o.id = a.next_id++;
        o.price = px;
        o.qty = o.remaining = a.run->qty;
        a.orders[s].push_back(o);
        ++a.sum.n_new;
        enqueue(a, Action{t + a.run->latency_ns, Action::New, s, o.id, 0});
    }
    void send_cancel(Agent& a, int s, Order& o, std::uint64_t t) {
        o.cancel_sent = true;
        ++a.sum.n_cancel;
        enqueue(a, Action{t + a.run->latency_ns, Action::Cancel, s, o.id, 0});
    }
    void send_take(Agent& a, std::int64_t q, std::uint64_t t) {
        ++a.takes_in_flight;
        enqueue(a, Action{t + a.run->latency_ns, Action::Take, q > 0 ? 0 : 1, 0, q});
    }

    // ---- landing ------------------------------------------------------------------------
    void land_due(std::uint64_t T) {
        std::uint64_t next_min = std::numeric_limits<std::uint64_t>::max();
        std::size_t keep = 0;
        for (std::size_t i = 0; i < pending_agents_.size(); ++i) {
            Agent& a = agents_[pending_agents_[i]];
            while (!a.pending.empty() && a.pending.front().land < T) {
                const Action act = a.pending.front();
                a.pending.pop_front();
                land(a, act);
            }
            if (!a.pending.empty()) {
                pending_agents_[keep++] = pending_agents_[i];
                next_min = std::min(next_min, a.pending.front().land);
            }
        }
        pending_agents_.resize(keep);
        min_land_ = next_min;
    }

    Order* find(Agent& a, int s, std::uint64_t id) {
        for (Order& o : a.orders[s])
            if (o.id == id) return &o;
        return nullptr;
    }

    void land(Agent& a, const Action& act) {
        const ob::OrderBook& bk = builder_->book(a.book);
        const int s = act.side;
        switch (act.kind) {
            case Action::New: {
                Order* o = find(a, s, act.id);
                if (!o || o->done) break;
                const bool crosses = (s == 0) ? (bk.has_ask() && o->price >= bk.best_ask())
                                              : (bk.has_bid() && o->price <= bk.best_bid());
                if (crosses) {  // post-only: rejected
                    ++a.sum.n_reject;
                    o->done = true;
                    a.dirty = true;
                    break;
                }
                o->live = true;
                o->t_live = act.land;
                o->seq = seq_;  // every real order added so far is ahead of us
                o->ahead = o->ahead0 = bk.qty_at(side_of(s), o->price);
                break;
            }
            case Action::Cancel: {
                Order* o = find(a, s, act.id);
                if (o && !o->done) close_order(a, s, *o, act.land);  // too late if already filled
                a.dirty = true;
                break;
            }
            case Action::Take:
                take(a, act.take, act.land);
                break;
        }
        compact(a, s);
    }

    // Cross the real book for |q| shares, walking levels (one-sided: not consumed).
    void take(Agent& a, std::int64_t q, std::uint64_t ts) {
        const ob::OrderBook& bk = builder_->book(a.book);
        const Market& mk = market_[a.book];
        const int s = q > 0 ? 0 : 1;  // our side
        std::uint64_t left = static_cast<std::uint64_t>(q > 0 ? q : -q);
        const ob::Side contra = q > 0 ? ob::Side::Sell : ob::Side::Buy;
        bk.for_levels(contra, 1 << 20, [&](ob::Price p, std::uint64_t avail) {
            if (left == 0) return;
            const std::uint32_t n = static_cast<std::uint32_t>(std::min(left, avail));
            left -= n;
            a.inv += sgn(s) * n;
            a.cash -= sgn(s) * static_cast<std::int64_t>(p) * n;
            a.fills.push_back(Fill{ts, mk.mid2, mk.qi, 0, 0, p, n, static_cast<std::int8_t>(s), false, 0});
        });
        a.sum.max_inv = std::max(a.sum.max_inv, a.inv < 0 ? -a.inv : a.inv);
        --a.takes_in_flight;
        a.dirty = true;
    }

    // ---- end of day ------------------------------------------------------------------
    void stop_tick(std::uint64_t T) {
        std::size_t unfinished = 0;
        for (auto& a : agents_) {
            if (a.finished) continue;
            if (!a.stopping) {
                a.stopping = true;
                for (int s = 0; s < 2; ++s)
                    for (Order& o : a.orders[s])
                        if (!o.done && !o.cancel_sent) send_cancel(a, s, o, T);
            }
            const bool idle = a.pending.empty() && a.orders[0].empty() && a.orders[1].empty();
            if (idle) {
                if (a.inv != 0 && !a.eod_take_sent) {
                    a.eod_take_sent = true;
                    send_take(a, -a.inv, T);
                }
                else a.finished = true;
            }
            unfinished += !a.finished;
        }
        all_finished_ = unfinished == 0;
    }

    void summarize(Agent& a) {
        Summary& S = a.sum;
        const Market& mk = market_[a.book];
        const double c = 0.01;  // $ per tick
        for (const Fill& f : a.fills) {
            const double sg = f.side == 0 ? 1.0 : -1.0;
            const double mid = f.mid2 / 2.0;
            if (f.passive) {
                ++S.n_fills;
                (f.side == 0 ? S.buy_sh : S.sell_sh) += f.qty;
                S.spread += sg * f.qty * (mid - f.price) * c;
                S.rebate += cfg_.rebate * f.qty;
                for (int h = 1; h < kH; ++h)
                    S.as[h] += sg * f.qty * (mid_at(mk, f.ts + kHorizons[h], f.mid2) / 2.0 - mid) * c;
            } else {
                S.take_sh += f.qty;
                S.take_fee += cfg_.take_fee * f.qty;
                S.take_cost += sg * f.qty * (mid - f.price) * c;
            }
            if (f.side == 1) S.sell_notional += f.qty * f.price * c;
        }
        double net = static_cast<double>(a.cash) * c + S.rebate - S.take_fee;
        if (a.inv != 0) {  // could not flatten: mark at the close mid minus half the spread
            const double m = (mk.close_mid2 >= 0 ? mk.close_mid2 : mk.mid2) / 2.0;
            const double px = m - (a.inv > 0 ? 1 : -1) * mk.close_spread / 2.0;
            S.residual = static_cast<double>(a.inv) * px * c;
            net += S.residual;
        }
        S.net = net;
        S.inv_pnl = net - S.spread - S.rebate + S.take_fee - S.take_cost;
    }

    std::int64_t mid_at(const Market& mk, std::uint64_t t, std::int64_t fallback) const {
        const std::int64_t m = mk.mid2_at(std::min(t, cfg_.t_close));
        return m < 0 ? fallback : m;
    }

    SimConfig cfg_;
    const BookBuilder* builder_;
    std::vector<Market> market_;
    std::vector<Agent> agents_;
    std::vector<std::vector<std::size_t>> by_book_;
    std::vector<std::uint8_t> dirty_book_;
    std::vector<std::uint16_t> dirty_list_;
    std::vector<std::size_t> pending_agents_;
    std::uint64_t min_land_ = std::numeric_limits<std::uint64_t>::max();
    std::unordered_map<ob::OrderId, RefInfo> refs_;
    std::uint64_t seq_ = 0;
    std::uint64_t now_ = 0;
    bool all_finished_ = false;
};

// ---- the parameterised strategy family ----------------------------------------------
//
// One rule set covers strategies 1-5 (see research/MM_HYPOTHESES.md); every filter is
// off by default, which is the naive "always join both touches" market maker.
struct Params {
    int offset = 0;               // 0: join the best bid/ask; 1: one tick behind
    int keep_behind = 0;          // keep an order up to this many ticks behind target
    double qi_pull = 2.0;         // no bid when QI < -qi_pull, no ask when QI > qi_pull
    double qi_join = NAN;         // hysteresis: a NEW order needs QI >= -qi_join (bid); NaN = qi_pull
    double qi_reduce = NAN;       // threshold for the side that reduces |inventory|; NaN = as above
    std::uint64_t min_q = 0;      // no quote on a side whose L1 queue is below min_q shares
    std::uint64_t t_from = 0, t_to = std::numeric_limits<std::uint64_t>::max();  // own window
    double edge_min = -1e9;       // ticks: require fair - bid (ask - fair) >= edge_min
    double skew = 0.0;            // fair shift in ticks per `qty` of inventory
    std::uint64_t join_max = std::numeric_limits<std::uint64_t>::max();  // max shares ahead to join
    double protect = 0.0;         // cancel when near the front and behind/(behind+opp) < protect
    std::uint64_t near = 0;       // "near the front": ahead <= near shares
    std::uint64_t tox_ns = 0;     // after a level on side s breaks, no quote on s for this long
    int max_spread = 1 << 30;     // quote only when spread <= max_spread ticks
    std::int64_t flat_at = 0;     // >0: cross to flatten when |inv| >= flat_at
};

class ParamStrategy : public Strategy {
public:
    explicit ParamStrategy(Params p) : p_(p) {}
    const Params& params() const { return p_; }

    Quote decide(const View& v) override {
        Quote q;
        const Market& m = v.mkt;
        if (!m.two_sided || m.ask <= m.bid) return q;
        if (m.ask - m.bid > p_.max_spread) return q;
        // Known limitation: the time conditions (from/to, tox_ns) are only looked at when
        // decide() runs, i.e. on an L1 or own-order change, not when the time passes.
        // Kept as is; published results depend on it (research/MM_README.md, Caveats).
        if (v.ts < p_.t_from || v.ts >= p_.t_to) return q;
        const double fair = m.micro - p_.skew * static_cast<double>(v.inv) / v.qty;
        for (int s = 0; s < 2; ++s) {
            if (p_.tox_ns && m.last_break[s] && v.ts - m.last_break[s] < p_.tox_ns) continue;
            if ((s == 0 ? m.bq : m.aq) < p_.min_q) continue;
            ob::Price px = (s == 0) ? m.bid - p_.offset : m.ask + p_.offset;
            const Working& w = v.w[s];
            if (w.any && w.price != px) {  // keep a slightly worse-priced order: it has priority
                const int d = (s == 0) ? px - w.price : w.price - px;
                if (d > 0 && d <= p_.keep_behind) px = w.price;
            }
            const bool have = w.any && w.price == px;
            const bool reduces = (s == 0) ? v.inv < 0 : v.inv > 0;
            const double thr = (reduces && !std::isnan(p_.qi_reduce))     ? p_.qi_reduce
                               : (have || std::isnan(p_.qi_join)) ? p_.qi_pull
                                                                  : p_.qi_join;
            if (s == 0 ? m.qi < -thr : m.qi > thr) continue;
            const double edge = (s == 0) ? fair - px : px - fair;
            if (edge < p_.edge_min) continue;
            if (w.any && w.price == px) {
                if (p_.protect > 0 && w.live && w.ahead <= p_.near) {
                    const double opp = static_cast<double>(s == 0 ? m.aq : m.bq);
                    const double beh = static_cast<double>(w.behind);
                    if (beh + opp > 0 && beh / (beh + opp) < p_.protect) continue;
                }
            } else if (v.book.qty_at(side_of(s), px) > p_.join_max) {
                continue;
            }
            q.px[s] = px;
        }
        if (p_.flat_at > 0 && (v.inv >= p_.flat_at || -v.inv >= p_.flat_at)) q.take = -v.inv;
        return q;
    }

private:
    Params p_;
};

}  // namespace itch::mm
