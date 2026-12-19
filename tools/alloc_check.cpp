// Which allocation rule does a venue use? For every regular-hours aggressor run (the
// consecutive 'E' fills of one incoming order: same book, same timestamp, match numbers
// +1, nothing in between) that fills at ONE price level holding >= 2 displayed orders,
// compare the venue's fills with three predictions made from the level as it stood
// just before the run:
//   fifo      price-time: from the head of the queue down
//   prorata   PSX Rule 3307(b) as filed in SR-Phlx-2014-24: the price setter (taken to
//             be the oldest order at the level) gets the larger of 40% and its pro-rata
//             share; the rest is split pro rata by displayed size, each share rounded
//             down to a round lot; leftover round lots go one at a time to the largest
//             order (time breaks ties); an incoming odd lot goes to the largest order
//   size      plain pro rata by size, no price-setter guarantee
// A prediction matches when it assigns exactly the venue's shares to exactly the
// venue's orders. Also reported: runs where the head could have filled the whole run
// but the fills were spread (impossible under FIFO), and the head's share of the run.
//
//   gunzip -c 20190130.PSX_ITCH_50.gz | ./alloc_check -
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "itch/book_builder.hpp"
#include "itch/itch.hpp"

namespace {

using Fill = std::map<ob::OrderId, std::uint64_t>;
struct Ord { ob::OrderId id; std::uint64_t q; std::size_t pos; };

std::uint64_t rl(double x) { return static_cast<std::uint64_t>(x / 100.0) * 100; }

Fill fifo(const std::vector<Ord>& lv, std::uint64_t x) {
    Fill f;
    for (const auto& o : lv) {
        if (!x) break;
        const auto n = std::min(o.q, x);
        f[o.id] = n;
        x -= n;
    }
    return f;
}

// Leftover shares: one round lot at a time to the largest original order, time order
// on ties, skipping full orders.
void leftover(const std::vector<Ord>& lv, Fill& f, std::uint64_t left) {
    std::vector<Ord> by = lv;
    std::stable_sort(by.begin(), by.end(), [](const Ord& a, const Ord& b) { return a.q > b.q; });
    while (left) {
        bool any = false;
        for (const auto& o : by) {
            if (!left) break;
            const std::uint64_t room = o.q - f[o.id];
            if (!room) continue;
            const auto n = std::min({room, left, std::uint64_t{100}});
            f[o.id] += n;
            left -= n;
            any = true;
        }
        if (!any) break;
    }
}

Fill prorata(const std::vector<Ord>& lv, std::uint64_t x, bool setter) {
    Fill f;
    std::uint64_t tot = 0;
    for (const auto& o : lv) tot += o.q;
    if (x < 100) {  // incoming odd lot: largest order first
        leftover(lv, f, x);
        std::erase_if(f, [](const auto& kv) { return kv.second == 0; });
        return f;
    }
    std::uint64_t used = 0;
    std::size_t start = 0;
    std::uint64_t rest_tot = tot;
    double pool = static_cast<double>(x);
    if (setter) {
        const auto& s = lv[0];
        const double share = std::max(0.4 * static_cast<double>(x),
                                      static_cast<double>(x) * static_cast<double>(s.q) / static_cast<double>(tot));
        const std::uint64_t a = std::min(s.q, rl(share));
        f[s.id] = a;
        used += a;
        start = 1;
        rest_tot -= s.q;
        pool = static_cast<double>(x - a);
    }
    for (std::size_t i = start; i < lv.size() && rest_tot; ++i) {
        const auto a = std::min(lv[i].q, rl(pool * static_cast<double>(lv[i].q) / static_cast<double>(rest_tot)));
        f[lv[i].id] += a;
        used += a;
    }
    leftover(lv, f, x - std::min(x, used));
    std::erase_if(f, [](const auto& kv) { return kv.second == 0; });
    return f;
}

}  // namespace

int main(int argc, char** argv) {
    const char* path = argc > 1 ? argv[argc - 1] : "-";
    std::FILE* in = std::strcmp(path, "-") == 0 ? stdin : std::fopen(path, "rb");
    if (!in) { std::fprintf(stderr, "cannot open %s\n", path); return 1; }

    struct Info { std::uint16_t book; ob::Side side; ob::Price px; };
    std::unordered_map<ob::OrderId, Info> where;
    struct Track : itch::BookBuilder::Sink {
        std::unordered_map<ob::OrderId, Info>* w;
        void on_event(const itch::Event& e) override {
            if (e.kind == itch::Event::Add) (*w)[e.ref] = {e.book, e.side, e.price};
        }
    } track;
    track.w = &where;
    itch::BookBuilder::Config cfg;
    cfg.symbols = {"AAPL", "MSFT", "INTC", "AMD", "NVDA", "TSLA", "CSCO", "QQQ", "SPY", "FB"};
    itch::BookBuilder bb(cfg, &track);
    itch::Reader rd(in);

    struct Pend { std::vector<std::uint8_t> bytes; ob::OrderId ref; std::uint32_t sh; };
    std::vector<Pend> run;
    std::uint64_t r_ts = 0, r_match = 0;
    std::uint16_t r_loc = 0;
    bool open = false;
    std::uint64_t n_runs = 0, n_multi = 0, m_fifo = 0, m_pr = 0, m_size = 0, spread_head_could = 0;
    std::uint64_t head_ge40 = 0, odd_in = 0, d_n = 0, d_fifo = 0, d_size = 0, d_pr = 0;
    double head_share_sum = 0;
    std::vector<std::uint8_t> buf;

    auto apply_bytes = [&](const std::vector<std::uint8_t>& b) {
        itch::MsgView m{b.data(), b.size()};
        bb.apply(m);
    };
    auto flush = [&]() {
        if (run.empty()) return;
        ++n_runs;
        // one level, known orders?
        bool ok = true;
        Info lvl{};
        for (std::size_t i = 0; i < run.size(); ++i) {
            const auto it = where.find(run[i].ref);
            if (it == where.end()) { ok = false; break; }
            if (i == 0) lvl = it->second;
            else if (it->second.px != lvl.px || it->second.side != lvl.side || it->second.book != lvl.book) ok = false;
        }
        if (ok) {
            std::vector<Ord> lv;
            bb.book(lvl.book).for_orders(lvl.side, lvl.px, [&](ob::OrderId id, ob::Qty q) {
                lv.push_back({id, q, lv.size()});
            });
            const bool best = lvl.side == ob::Side::Buy ? bb.book(lvl.book).best_bid() == lvl.px
                                                        : bb.book(lvl.book).best_ask() == lvl.px;
            if (lv.size() >= 2 && best) {
                ++n_multi;
                Fill venue;
                std::uint64_t x = 0;
                for (const auto& p : run) { venue[p.ref] += p.sh; x += p.sh; }
                const Fill pf = fifo(lv, x), pp = prorata(lv, x, true), ps = prorata(lv, x, false);
                m_fifo += pf == venue;
                m_pr += pp == venue;
                m_size += ps == venue;
                if (pf != ps) {  // the runs that tell FIFO and pro rata apart
                    ++d_n;
                    d_fifo += pf == venue;
                    d_size += ps == venue;
                    d_pr += pp == venue;
                }
                if (lv[0].q >= x && venue.size() > 1) ++spread_head_could;
                const double hs = static_cast<double>(venue.count(lv[0].id) ? venue[lv[0].id] : 0) / static_cast<double>(x);
                head_share_sum += hs;
                head_ge40 += hs >= 0.4 - 1e-9 || (venue.count(lv[0].id) && venue[lv[0].id] == lv[0].q);
                odd_in += x < 100;
            }
        }
        for (const auto& p : run) apply_bytes(p.bytes);
        run.clear();
    };

    itch::MsgView m;
    while (rd.next(m)) {
        if (m.type() == 'E' && m.len == itch::expected_len('E') && bb.market_open()) {
            const auto e = itch::decode_exec(m.p);
            const std::uint64_t match = itch::exec_match_number(m.p);
            const bool cont = open && e.ts == r_ts && e.locate == r_loc && match == r_match + 1;
            if (!cont) flush();
            run.push_back({std::vector<std::uint8_t>(m.p, m.p + m.len), e.ref, e.shares});
            r_ts = e.ts; r_loc = e.locate; r_match = match; open = true;
            continue;
        }
        flush();
        open = false;
        bb.apply(m);
    }
    flush();
    auto pct = [](std::uint64_t a, std::uint64_t b) { return b ? 100.0 * static_cast<double>(a) / static_cast<double>(b) : 0.0; };
    std::printf("aggressor runs (RTH) %llu; at one best level holding >= 2 orders: %llu (incoming odd lot: %llu)\n",
                static_cast<unsigned long long>(n_runs), static_cast<unsigned long long>(n_multi),
                static_cast<unsigned long long>(odd_in));
    std::printf("  exact match  fifo %.2f%%   prorata+setter %.2f%%   size-only prorata %.2f%%\n",
                pct(m_fifo, n_multi), pct(m_pr, n_multi), pct(m_size, n_multi));
    std::printf("  runs where fifo and size-prorata predict differently: %llu; match fifo %.2f%%  size-prorata %.2f%%"
                "  prorata+setter %.2f%%\n",
                static_cast<unsigned long long>(d_n), pct(d_fifo, d_n), pct(d_size, d_n), pct(d_pr, d_n));
    std::printf("  head could fill the whole run but fills were spread: %.2f%%\n", pct(spread_head_could, n_multi));
    std::printf("  head (oldest) order's share of the run: mean %.3f; >= 40%% or filled in full: %.2f%%\n",
                n_multi ? head_share_sum / static_cast<double>(n_multi) : 0.0, pct(head_ge40, n_multi));
    if (in != stdin) std::fclose(in);
    return 0;
}
