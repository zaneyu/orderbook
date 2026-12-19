#pragma once
//
// Multi-venue replay: several ITCH 5.0 streams (e.g. Nasdaq, BX, PSX) merged into one
// event order, and a combined ("Nasdaq-family") view over one BookBuilder per venue.
//
// MERGE ORDER. Every ITCH 5.0 message carries a 6-byte timestamp (ns since midnight)
// at offset 5. MergedReader is a k-way merge by that timestamp over the venues' own
// streams: it always yields the head with the smallest timestamp; on equal timestamps
// the lower venue index goes first (so put the reference venue at index 0); within a
// venue the file order is kept, always, even if a venue's timestamps ever went
// backwards (counted in ts_regressions(), expected 0).
//
// CLOCK ASSUMPTION. Merging by timestamp treats the venues' clocks as one clock. The
// three Nasdaq-operated equity exchanges run on the same platform in the same data
// centre, so the assumption is plausible to within microseconds, not proven; the study
// tool (tools/mv_study.cpp) checks it on the data (cross-venue lock/cross durations
// and the timing of executions in the same symbol on different venues).
//
// COMBINED VIEW. CombinedView reads N BookBuilders built over the SAME symbol list
// (book i is the same security on every venue) and answers: per-venue L1, the combined
// best bid/ask with total size and per-venue attribution at that price, the top-k
// combined levels with per-venue size at each, and the displayed size a taker can
// reach on one venue up to a limit price. A combined book can be locked or crossed
// across venues (no single venue's book is): the view reports it, it does not fix it.
//
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "book_builder.hpp"
#include "itch.hpp"
#include "orderbook/order_book.hpp"

namespace itch {

// Timestamp of any ITCH 5.0 message (all types share the header layout); 0 if the
// record is too short to hold one.
inline std::uint64_t msg_ts(const MsgView& m) { return m.len >= 11 ? be48(m.p + 5) : 0; }

class MergedReader {
public:
    explicit MergedReader(std::vector<Reader*> readers)
        : r_(std::move(readers)),
          head_(r_.size()),
          ts_(r_.size(), 0),
          live_(r_.size(), 0),
          last_ts_(r_.size(), 0),
          regress_(r_.size(), 0),
          count_(r_.size(), 0) {
        for (std::size_t v = 0; v < r_.size(); ++v) advance(v);
    }

    // Next message in merged order. The view stays valid until the next call.
    bool next(MsgView& out, int& venue) {
        if (pending_ >= 0) {
            advance(static_cast<std::size_t>(pending_));
            pending_ = -1;
        }
        int best = -1;
        for (std::size_t v = 0; v < r_.size(); ++v)
            if (live_[v] && (best < 0 || ts_[v] < ts_[static_cast<std::size_t>(best)]))
                best = static_cast<int>(v);  // strict <: ties keep the lower index
        if (best < 0) return false;
        out = head_[static_cast<std::size_t>(best)];
        venue = best;
        pending_ = best;  // advance lazily: `out` points into that reader's buffer
        ++count_[static_cast<std::size_t>(best)];
        return true;
    }

    std::size_t venues() const { return r_.size(); }
    std::uint64_t ts_regressions(std::size_t v) const { return regress_[v]; }
    std::uint64_t count(std::size_t v) const { return count_[v]; }

private:
    void advance(std::size_t v) {
        live_[v] = r_[v]->next(head_[v]) ? 1 : 0;
        if (!live_[v]) return;
        ts_[v] = msg_ts(head_[v]);
        if (ts_[v] < last_ts_[v]) ++regress_[v];
        last_ts_[v] = std::max(last_ts_[v], ts_[v]);
    }

    std::vector<Reader*> r_;
    std::vector<MsgView> head_;
    std::vector<std::uint64_t> ts_;
    std::vector<char> live_;
    std::vector<std::uint64_t> last_ts_, regress_, count_;
    int pending_ = -1;
};

struct VenueL1 {
    bool has_bid = false, has_ask = false;
    ob::Price bid = -1, ask = -1;
    std::uint64_t bsz = 0, asz = 0;
};

class CombinedView {
public:
    static constexpr std::size_t kMaxVenues = 4;
    static constexpr int kMaxDepth = 16;

    struct L1 {
        bool has_bid = false, has_ask = false;
        ob::Price bid = -1, ask = -1;
        std::uint64_t bsz = 0, asz = 0;                    // total at the combined best
        std::array<std::uint64_t, kMaxVenues> vbsz{}, vasz{};  // per venue at that price
        std::uint8_t bid_mask = 0, ask_mask = 0;           // venues at the combined best
        bool locked() const { return has_bid && has_ask && bid == ask; }
        bool crossed() const { return has_bid && has_ask && bid > ask; }
    };

    explicit CombinedView(std::vector<const BookBuilder*> venues) : v_(std::move(venues)) {}

    std::size_t venues() const { return v_.size(); }
    const ob::OrderBook& book(std::size_t venue, std::size_t b) const { return v_[venue]->book(b); }

    VenueL1 venue_l1(std::size_t venue, std::size_t b) const {
        const ob::OrderBook& bk = book(venue, b);
        VenueL1 o;
        o.has_bid = bk.has_bid();
        o.has_ask = bk.has_ask();
        if (o.has_bid) { o.bid = bk.best_bid(); o.bsz = bk.qty_at(ob::Side::Buy, o.bid); }
        if (o.has_ask) { o.ask = bk.best_ask(); o.asz = bk.qty_at(ob::Side::Sell, o.ask); }
        return o;
    }

    L1 l1(std::size_t b) const {
        L1 c;
        for (std::size_t v = 0; v < v_.size(); ++v) {
            const VenueL1 q = venue_l1(v, b);
            if (q.has_bid && (!c.has_bid || q.bid > c.bid)) { c.has_bid = true; c.bid = q.bid; }
            if (q.has_ask && (!c.has_ask || q.ask < c.ask)) { c.has_ask = true; c.ask = q.ask; }
        }
        for (std::size_t v = 0; v < v_.size(); ++v) {
            const VenueL1 q = venue_l1(v, b);
            if (c.has_bid && q.has_bid && q.bid == c.bid) {
                c.vbsz[v] = q.bsz; c.bsz += q.bsz; c.bid_mask |= static_cast<std::uint8_t>(1u << v);
            }
            if (c.has_ask && q.has_ask && q.ask == c.ask) {
                c.vasz[v] = q.asz; c.asz += q.asz; c.ask_mask |= static_cast<std::uint8_t>(1u << v);
            }
        }
        return c;
    }

    // Top `depth` combined price levels of one side, best first:
    // f(price, total_qty, const std::array<uint64_t,kMaxVenues>& per_venue_qty).
    // A price in the combined top-k is in the top-k of every venue that shows it, so
    // each venue only needs its own top-k.
    template <typename F>
    void for_levels(std::size_t b, ob::Side side, int depth, F&& f) const {
        depth = std::min(depth, kMaxDepth);
        struct Lv { ob::Price px; std::uint64_t q; };
        std::array<std::array<Lv, kMaxDepth>, kMaxVenues> lv{};
        std::array<int, kMaxVenues> n{}, at{};
        for (std::size_t v = 0; v < v_.size(); ++v)
            book(v, b).for_levels(side, depth, [&](ob::Price p, std::uint64_t q) {
                lv[v][static_cast<std::size_t>(n[v]++)] = {p, q};
            });
        const bool bids = side == ob::Side::Buy;
        for (int k = 0; k < depth; ++k) {
            bool any = false;
            ob::Price best = 0;
            for (std::size_t v = 0; v < v_.size(); ++v) {
                if (at[v] >= n[v]) continue;
                const ob::Price p = lv[v][static_cast<std::size_t>(at[v])].px;
                if (!any || (bids ? p > best : p < best)) { best = p; any = true; }
            }
            if (!any) return;
            std::array<std::uint64_t, kMaxVenues> per{};
            std::uint64_t tot = 0;
            for (std::size_t v = 0; v < v_.size(); ++v) {
                if (at[v] < n[v] && lv[v][static_cast<std::size_t>(at[v])].px == best) {
                    per[v] = lv[v][static_cast<std::size_t>(at[v])].q;
                    tot += per[v];
                    ++at[v];
                }
            }
            f(best, tot, per);
        }
    }

    // What an IOC taker reaches on one venue: walk the resting side `rest` (Sell = the
    // asks a buyer takes) from its best price while the price is no worse than `limit`,
    // up to `qty` shares. Returns shares filled and their notional (ticks x shares);
    // `avail` (optional) gets every displayed share within the limit.
    std::uint64_t take(std::size_t venue, std::size_t b, ob::Side rest, ob::Price limit,
                       std::uint64_t qty, std::uint64_t& notional,
                       std::uint64_t* avail = nullptr) const {
        notional = 0;
        std::uint64_t got = 0, all = 0;
        book(venue, b).for_levels(rest, kMaxDepth, [&](ob::Price p, std::uint64_t q) {
            const bool ok = rest == ob::Side::Sell ? p <= limit : p >= limit;
            if (!ok) return;
            all += q;
            const std::uint64_t x = std::min(q, qty - got);
            got += x;
            notional += x * static_cast<std::uint64_t>(p);
        });
        if (avail) *avail = all;
        return got;
    }

private:
    std::vector<const BookBuilder*> v_;
};

}  // namespace itch
