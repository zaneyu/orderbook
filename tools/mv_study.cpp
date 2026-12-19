// Multi-venue replay of one day: Nasdaq + BX + PSX ITCH 5.0 streams merged by
// timestamp (itch/multi_venue.hpp), one BookBuilder per venue, and the event-time
// study of itch/mv_study.hpp. Writes CSVs for research/mv/ and prints a validation
// and clock-sync summary.
//
//   ./mv_study --venue NASDAQ=12302019.NASDAQ_ITCH50.gz --venue BX=20191230.BX_ITCH_50.gz \
//              --venue PSX=20191230.PSX_ITCH_50.gz \
//              [--grid grid.csv] [--stale stale.csv] [--qi qi.csv] [--clock clock_prefix]
//
// The first --venue is the reference (main) book; the second is the execution venue
// for the QI triggers (BX). .gz inputs are streamed through `gunzip -c`, never
// decompressed to disk.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "itch/book_builder.hpp"
#include "itch/itch.hpp"
#include "itch/multi_venue.hpp"
#include "itch/mv_study.hpp"

namespace {

std::vector<std::string> split(const char* s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (const char* p = s;; ++p) {
        if (*p == sep || *p == '\0') {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
            if (*p == '\0') break;
        } else {
            cur.push_back(*p);
        }
    }
    return out;
}

std::vector<std::uint64_t> split_us(const char* s) {
    std::vector<std::uint64_t> v;
    for (const auto& t : split(s, ',')) v.push_back(std::stoull(t) * 1000ull);
    return v;
}

const char* kDefaultSymbols = "AAPL,MSFT,INTC,AMD,NVDA,TSLA,CSCO,QQQ,SPY,FB";

struct Input {
    std::string name, path;
    std::FILE* f = nullptr;
    bool piped = false;
};

std::FILE* open_input(Input& in) {
    const auto& p = in.path;
    if (p.size() > 3 && p.compare(p.size() - 3, 3, ".gz") == 0) {
        const std::string cmd = "gunzip -c '" + p + "'";
        in.piped = true;
        return popen(cmd.c_str(), "r");
    }
    return std::fopen(p.c_str(), "rb");
}

std::int64_t q(std::vector<std::int64_t> v, double p) {
    if (v.empty()) return -1;
    const auto k = static_cast<std::size_t>(p * static_cast<double>(v.size() - 1));
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(k), v.end());
    return v[k];
}

void print_l1(std::FILE* f, const itch::VenueL1& v) {
    std::fprintf(f, ",%d,%d,%llu,%llu", v.has_bid ? v.bid : -1, v.has_ask ? v.ask : -1,
                 static_cast<unsigned long long>(v.bsz), static_cast<unsigned long long>(v.asz));
}

void usage() {
    std::fprintf(stderr,
                 "usage: mv_study --venue NAME=path [--venue ...] [--symbols A,B] [--grid csv]\n"
                 "                [--stale csv] [--qi csv] [--clock prefix] [--lat-us 0,50,1000]\n"
                 "                [--mark-ms 100,1000,10000] [--clip 100] [--grid-ms 100]\n");
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<Input> inputs;
    const char* symbols = kDefaultSymbols;
    const char *grid_path = nullptr, *stale_path = nullptr, *qi_path = nullptr, *clock_prefix = nullptr;
    itch::MvStudy::Config cfg;
    std::uint64_t grid_ms = 100;
    for (int i = 1; i < argc; ++i) {
        auto arg = [&](const char* name) { return std::strcmp(argv[i], name) == 0 && i + 1 < argc; };
        if (arg("--venue")) {
            const std::string s = argv[++i];
            const auto eq = s.find('=');
            if (eq == std::string::npos) { usage(); return 2; }
            inputs.push_back({s.substr(0, eq), s.substr(eq + 1)});
        } else if (arg("--symbols")) symbols = argv[++i];
        else if (arg("--grid")) grid_path = argv[++i];
        else if (arg("--stale")) stale_path = argv[++i];
        else if (arg("--qi")) qi_path = argv[++i];
        else if (arg("--clock")) clock_prefix = argv[++i];
        else if (arg("--lat-us")) cfg.lat_ns = split_us(argv[++i]);
        else if (arg("--mark-ms")) {
            cfg.mark_ns.clear();
            for (const auto& t : split(argv[++i], ',')) cfg.mark_ns.push_back(std::stoull(t) * 1'000'000ull);
        } else if (arg("--clip")) cfg.clip = static_cast<std::uint32_t>(std::stoul(argv[++i]));
        else if (arg("--grid-ms")) grid_ms = std::stoull(argv[++i]);
        else { usage(); return 2; }
    }
    if (inputs.size() < 2 || inputs.size() > static_cast<std::size_t>(itch::MvStudy::kVen) ||
        cfg.lat_ns.size() > itch::MvStudy::kLat || cfg.mark_ns.size() > itch::MvStudy::kMark) {
        usage();
        return 2;
    }
    cfg.grid_ns = grid_path ? grid_ms * 1'000'000ull : 0;
    cfg.stale = stale_path != nullptr;
    cfg.qi = qi_path != nullptr;

    const auto syms = split(symbols, ',');
    std::vector<std::unique_ptr<itch::BookBuilder>> builders;
    std::vector<itch::BookBuilder*> bptr;
    std::vector<const itch::BookBuilder*> cptr;
    std::vector<std::unique_ptr<itch::Reader>> readers;
    std::vector<itch::Reader*> rptr;
    for (std::size_t v = 0; v < inputs.size(); ++v) {
        inputs[v].f = open_input(inputs[v]);
        if (!inputs[v].f) { std::fprintf(stderr, "cannot open %s\n", inputs[v].path.c_str()); return 1; }
        itch::BookBuilder::Config bc;
        bc.symbols = syms;
        bc.reserve_orders = v == 0 ? (1u << 20) : (1u << 17);
        builders.push_back(std::make_unique<itch::BookBuilder>(bc));
        bptr.push_back(builders.back().get());
        cptr.push_back(builders.back().get());
        readers.push_back(std::make_unique<itch::Reader>(inputs[v].f));
        rptr.push_back(readers.back().get());
    }
    itch::CombinedView view(cptr);
    itch::MvStudy study(cfg, view, syms.size());
    std::vector<itch::MvStudy::VenueSink> sinks(inputs.size());
    for (std::size_t v = 0; v < inputs.size(); ++v) {
        sinks[v].s = &study;
        sinks[v].venue = static_cast<int>(v);
        builders[v]->set_sink(&sinks[v]);
    }

    const std::size_t nv = inputs.size();
    const std::size_t nl = cfg.lat_ns.size(), nm = cfg.mark_ns.size();
    auto mark_header = [&](std::FILE* f) {
        for (std::size_t j = 0; j < nm; ++j)
            for (std::size_t v = 0; v < nv; ++v)
                std::fprintf(f, ",m%zu_v%zu_bid,m%zu_v%zu_ask,m%zu_v%zu_bsz,m%zu_v%zu_asz", j, v, j, v, j, v, j, v);
    };
    auto mark_row = [&](std::FILE* f, const itch::MvStudy::Marks* m) {
        for (std::size_t j = 0; j < nm; ++j)
            for (std::size_t v = 0; v < nv; ++v) print_l1(f, m[j].v[v]);
    };

    std::FILE* gf = grid_path ? std::fopen(grid_path, "w") : nullptr;
    if (gf) {
        std::fprintf(gf, "ts_ns,symbol");
        for (std::size_t v = 0; v < nv; ++v) std::fprintf(gf, ",v%zu_bid,v%zu_ask,v%zu_bsz,v%zu_asz", v, v, v, v);
        for (int k = 1; k <= 5; ++k) std::fprintf(gf, ",cbpx%d,cbsz%d", k, k);
        for (int k = 1; k <= 5; ++k) std::fprintf(gf, ",capx%d,casz%d", k, k);
        std::fprintf(gf, "\n");
        study.on_grid = [&](std::uint64_t ts, std::size_t b) {
            std::fprintf(gf, "%llu,%s", static_cast<unsigned long long>(ts), syms[b].c_str());
            for (std::size_t v = 0; v < nv; ++v) print_l1(gf, view.venue_l1(v, b));
            for (const ob::Side side : {ob::Side::Buy, ob::Side::Sell}) {
                int k = 0;
                view.for_levels(b, side, 5, [&](ob::Price p, std::uint64_t qty, const auto&) {
                    std::fprintf(gf, ",%d,%llu", p, static_cast<unsigned long long>(qty));
                    ++k;
                });
                for (; k < 5; ++k) std::fprintf(gf, ",-1,0");
            }
            std::fprintf(gf, "\n");
        };
    }
    std::FILE* sf = stale_path ? std::fopen(stale_path, "w") : nullptr;
    if (sf) {
        std::fprintf(sf, "t0,symbol,venue,dir,old_px,new_px,mb0,ma0,mbsz0,masz0,mb1,ma1,mbsz1,masz1,"
                         "by_exec,v_best,stale0,n_orders0,exec_others,cancelled,first_exec_ns,window_ns,end_reason");
        for (std::size_t i = 0; i < nl; ++i)
            std::fprintf(sf, ",taken%zu,canc%zu,avail%zu,fill%zu,notional%zu", i, i, i, i, i);
        mark_header(sf);
        std::fprintf(sf, "\n");
        study.on_stale = [&](const itch::MvStudy::Stale& s) {
            std::fprintf(sf, "%llu,%s,%d,%d,%d,%d", static_cast<unsigned long long>(s.t0), syms[s.book].c_str(),
                         s.venue, s.dir, s.old_px, s.new_px);
            print_l1(sf, s.main0);
            print_l1(sf, s.main1);
            std::fprintf(sf, ",%d,%d,%llu,%u,%llu,%llu,%lld,%llu,%d", s.by_exec ? 1 : 0, s.v_best,
                         static_cast<unsigned long long>(s.stale0), s.n_orders0,
                         static_cast<unsigned long long>(s.exec_others),
                         static_cast<unsigned long long>(s.cancelled),
                         s.t_first_exec ? static_cast<long long>(s.t_first_exec - s.t0) : -1LL,
                         static_cast<unsigned long long>(s.t_end - s.t0), s.end_reason);
            for (std::size_t i = 0; i < nl; ++i)
                std::fprintf(sf, ",%llu,%llu,%llu,%llu,%llu", static_cast<unsigned long long>(s.taken[i]),
                             static_cast<unsigned long long>(s.canc[i]), static_cast<unsigned long long>(s.avail[i]),
                             static_cast<unsigned long long>(s.fill[i]),
                             static_cast<unsigned long long>(s.notional[i]));
            mark_row(sf, s.marks);
            std::fprintf(sf, "\n");
        };
    }
    std::FILE* qf = qi_path ? std::fopen(qi_path, "w") : nullptr;
    if (qf) {
        std::fprintf(qf, "t0,symbol,src,s,prev_s,dir,cbid,cask,cbsz,casz,cbmask,camask,mb,ma,mbsz,masz,"
                         "xb,xa,xbsz,xasz,limit");
        for (std::size_t i = 0; i < nl; ++i)
            std::fprintf(qf, ",xfill%zu,xnot%zu,xavail%zu,mfill%zu,mnot%zu,mavail%zu", i, i, i, i, i, i);
        mark_header(qf);
        std::fprintf(qf, "\n");
        study.on_qi = [&](const itch::MvStudy::Qi& r) {
            std::fprintf(qf, "%llu,%s,%d,%d,%d,%d,%d,%d,%llu,%llu,%u,%u", static_cast<unsigned long long>(r.t0),
                         syms[r.book].c_str(), r.src, r.s, r.prev_s, r.dir, r.c0.bid, r.c0.ask,
                         static_cast<unsigned long long>(r.c0.bsz), static_cast<unsigned long long>(r.c0.asz),
                         r.c0.bid_mask, r.c0.ask_mask);
            print_l1(qf, r.main0);
            print_l1(qf, r.ex0);
            std::fprintf(qf, ",%d", r.limit);
            for (std::size_t i = 0; i < nl; ++i)
                std::fprintf(qf, ",%llu,%llu,%llu,%llu,%llu,%llu", static_cast<unsigned long long>(r.ex_fill[i]),
                             static_cast<unsigned long long>(r.ex_notional[i]),
                             static_cast<unsigned long long>(r.ex_avail[i]),
                             static_cast<unsigned long long>(r.mn_fill[i]),
                             static_cast<unsigned long long>(r.mn_notional[i]),
                             static_cast<unsigned long long>(r.mn_avail[i]));
            mark_row(qf, r.marks);
            std::fprintf(qf, "\n");
        };
    }

    itch::MergedReader merged(rptr);
    const auto t0 = std::chrono::steady_clock::now();
    itch::replay_merged(merged, bptr, &study);
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    std::uint64_t total = 0;
    for (std::size_t v = 0; v < nv; ++v) total += merged.count(v);
    std::printf("mv_study: %llu messages from %zu venues in %.1fs (%.1f M msgs/s)\n",
                static_cast<unsigned long long>(total), nv, secs, static_cast<double>(total) / secs / 1e6);
    for (std::size_t v = 0; v < nv; ++v) {
        const auto& s = builders[v]->stats();
        std::printf("  %-6s msgs %llu  ts-regressions %llu  adds %llu execs %llu  unknown-ref %llu"
                    "  qty-underflow %llu  rest-rejected %llu  crossing-adds-RTH %llu  malformed %llu"
                    "  resting-at-end %zu%s\n",
                    inputs[v].name.c_str(), static_cast<unsigned long long>(merged.count(v)),
                    static_cast<unsigned long long>(merged.ts_regressions(v)),
                    static_cast<unsigned long long>(s.adds), static_cast<unsigned long long>(s.execs),
                    static_cast<unsigned long long>(s.unknown_ref),
                    static_cast<unsigned long long>(s.qty_underflow),
                    static_cast<unsigned long long>(s.rest_rejected),
                    static_cast<unsigned long long>(s.crossing_adds_rth),
                    static_cast<unsigned long long>(s.malformed), builders[v]->tracked_orders(),
                    readers[v]->truncated() ? "  TRUNCATED" : "");
    }
    std::printf("stale records %llu   qi triggers %llu\n", static_cast<unsigned long long>(study.stale_count()),
                static_cast<unsigned long long>(study.qi_count()));

    // clock-sync checks
    std::vector<std::int64_t> lock_dur, lock_main, lock_small;
    std::vector<std::int64_t> lock_dur_rl;  // both sides >= one round lot (protected quotes)
    std::uint64_t n_crossed = 0;
    for (const auto& e : study.lock_episodes) {
        lock_dur.push_back(static_cast<std::int64_t>(e.dur));
        if (e.bsz >= 100 && e.asz >= 100) lock_dur_rl.push_back(static_cast<std::int64_t>(e.dur));
        n_crossed += e.crossed;
    }
    std::printf("clock check (09:35-15:55):\n");
    std::printf("  cross-venue locked/crossed episodes %zu (crossed %llu): duration us p10 %.1f p50 %.1f"
                " p90 %.1f p99 %.1f\n",
                lock_dur.size(), static_cast<unsigned long long>(n_crossed), q(lock_dur, 0.1) / 1e3,
                q(lock_dur, 0.5) / 1e3, q(lock_dur, 0.9) / 1e3, q(lock_dur, 0.99) / 1e3);
    std::printf("  of which both sides >= 100 sh: %zu: duration us p10 %.1f p50 %.1f p90 %.1f p99 %.1f\n",
                lock_dur_rl.size(), q(lock_dur_rl, 0.1) / 1e3, q(lock_dur_rl, 0.5) / 1e3,
                q(lock_dur_rl, 0.9) / 1e3, q(lock_dur_rl, 0.99) / 1e3);
    auto lag_line = [&](const char* what, const std::vector<std::int64_t>& v) {
        std::printf("  %s: n %zu  us p10 %.1f p25 %.1f p50 %.1f p75 %.1f p90 %.1f\n", what, v.size(),
                    q(v, 0.1) / 1e3, q(v, 0.25) / 1e3, q(v, 0.5) / 1e3, q(v, 0.75) / 1e3, q(v, 0.9) / 1e3);
    };
    lag_line("small-venue run after main run (same symbol+side, <=1ms)", study.lag_small_after_main);
    lag_line("main run after small-venue run (same symbol+side, <=1ms)", study.lag_main_after_small);
    if (clock_prefix) {
        const std::string lp = std::string(clock_prefix) + "_locks.csv";
        if (std::FILE* f = std::fopen(lp.c_str(), "w")) {
            std::fprintf(f, "t0,symbol,dur_ns,bid_venue,ask_venue,crossed,bsz,asz\n");
            for (const auto& e : study.lock_episodes)
                std::fprintf(f, "%llu,%s,%llu,%u,%u,%d,%llu,%llu\n", static_cast<unsigned long long>(e.t0),
                             syms[e.book].c_str(), static_cast<unsigned long long>(e.dur), e.bid_v, e.ask_v,
                             e.crossed ? 1 : 0, static_cast<unsigned long long>(e.bsz),
                             static_cast<unsigned long long>(e.asz));
            std::fclose(f);
        }
        const std::string gp = std::string(clock_prefix) + "_lags.csv";
        if (std::FILE* f = std::fopen(gp.c_str(), "w")) {
            std::fprintf(f, "kind,lag_ns\n");
            for (const auto x : study.lag_small_after_main) std::fprintf(f, "small_after_main,%lld\n", static_cast<long long>(x));
            for (const auto x : study.lag_main_after_small) std::fprintf(f, "main_after_small,%lld\n", static_cast<long long>(x));
            std::fclose(f);
        }
    }

    for (auto* f : {gf, sf, qf})
        if (f) std::fclose(f);
    for (auto& in : inputs) {
        if (in.piped) pclose(in.f);
        else std::fclose(in.f);
    }
    return 0;
}
