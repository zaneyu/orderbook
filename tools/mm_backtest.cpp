// Passive market-making backtest over a real ITCH day (model: itch/mm_sim.hpp).
//
// Runs every strategy spec in one replay. A spec is one line of `name key=value ...`:
//   qty=100 cap=500 lat=0,5,50,500 (us; a list expands to one runner per latency)
//   offset=0 keep=0 qi=2 edge=-1e9 skew=0 join=inf protect=0 near=0 tox_ms=0
//   max_spread=inf flat_at=0 qi_join=<qi> qi_reduce=<qi> min_q=0 from=HH:MM to=HH:MM
//   (see itch::mm::Params for meanings)
// Writes one summary row per (runner, symbol) and, for selected runners, every fill.
//
//   gunzip -c day.gz | ./mm_backtest --grid grid.txt --day 12302019 --out sum.csv -
//
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "itch/book_builder.hpp"
#include "itch/itch.hpp"
#include "itch/mm_sim.hpp"

namespace {

using namespace itch::mm;

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    std::istringstream in(s);
    while (std::getline(in, cur, sep))
        if (!cur.empty()) out.push_back(cur);
    return out;
}

[[noreturn]] void die(const std::string& msg) {
    std::fprintf(stderr, "mm_backtest: %s\n", msg.c_str());
    std::exit(2);
}

double num(const std::string& k, const std::string& v) {
    if (v == "inf") return std::numeric_limits<double>::infinity();
    char* end = nullptr;
    const double d = std::strtod(v.c_str(), &end);
    if (end == v.c_str() || *end != '\0') die("bad value for " + k + ": " + v);
    return d;
}

std::uint64_t to_u64(double d) {
    return d >= 1.8e19 ? std::numeric_limits<std::uint64_t>::max() : static_cast<std::uint64_t>(d);
}

std::uint64_t parse_hhmm(const char* s) {
    unsigned h = 0, m = 0, sec = 0;
    if (std::sscanf(s, "%u:%u:%u", &h, &m, &sec) < 2) die(std::string("bad time ") + s);
    return hms(h, m, sec);
}

// One spec line -> runners (one per latency).
void parse_spec(const std::string& line, std::vector<std::unique_ptr<Runner>>& out,
                const std::vector<double>& default_lat) {
    const auto tok = split(line, ' ');
    if (tok.empty() || tok[0][0] == '#') return;
    Params p;
    std::uint32_t qty = 100;
    std::int64_t cap = 500;
    std::vector<double> lats = default_lat;
    for (std::size_t i = 1; i < tok.size(); ++i) {
        const auto eq = tok[i].find('=');
        if (eq == std::string::npos) die("bad token " + tok[i]);
        const std::string k = tok[i].substr(0, eq), v = tok[i].substr(eq + 1);
        if (k == "lat") {
            lats.clear();
            for (const auto& x : split(v, ',')) lats.push_back(num(k, x));
        } else if (k == "qty") qty = static_cast<std::uint32_t>(num(k, v));
        else if (k == "cap") cap = static_cast<std::int64_t>(num(k, v));
        else if (k == "offset") p.offset = static_cast<int>(num(k, v));
        else if (k == "keep") p.keep_behind = static_cast<int>(num(k, v));
        else if (k == "qi") p.qi_pull = num(k, v);
        else if (k == "qi_join") p.qi_join = num(k, v);
        else if (k == "qi_reduce") p.qi_reduce = num(k, v);
        else if (k == "min_q") p.min_q = to_u64(num(k, v));
        else if (k == "from") p.t_from = parse_hhmm(v.c_str());
        else if (k == "to") p.t_to = parse_hhmm(v.c_str());
        else if (k == "edge") p.edge_min = num(k, v);
        else if (k == "skew") p.skew = num(k, v);
        else if (k == "join") p.join_max = to_u64(num(k, v));
        else if (k == "protect") p.protect = num(k, v);
        else if (k == "near") p.near = to_u64(num(k, v));
        else if (k == "tox_ms") p.tox_ns = to_u64(num(k, v) * 1e6);
        else if (k == "max_spread") p.max_spread = num(k, v) > 1e9 ? (1 << 30) : static_cast<int>(num(k, v));
        else if (k == "flat_at") p.flat_at = static_cast<std::int64_t>(num(k, v));
        else die("unknown key " + k);
    }
    if (qty == 0 || cap < static_cast<std::int64_t>(qty)) die("need qty > 0 and cap >= qty: " + line);
    for (const double l : lats) {
        auto r = std::make_unique<Runner>();
        r->name = tok[0];
        r->strat = std::make_unique<ParamStrategy>(p);
        r->latency_ns = static_cast<std::uint64_t>(l * 1000.0);
        r->qty = qty;
        r->cap = cap;
        out.push_back(std::move(r));
    }
}

const char* kDefaultSymbols = "AAPL,MSFT,INTC,AMD,NVDA,TSLA,CSCO,QQQ,SPY,FB";

void usage() {
    std::fprintf(stderr,
                 "usage: mm_backtest (--grid FILE | --spec 'name k=v ...')... [--lat 0,5,50,500]\n"
                 "         [--symbols A,B] [--day LABEL] [--out summary.csv]\n"
                 "         [--fills-out fills.csv --fills-for name[,name]]\n"
                 "         [--rebate 0.002] [--take-fee 0.003] [--start 9:35] [--stop 15:55]\n"
                 "         [--no-cross-fill]\n"
                 "         <file | ->\n");
}

}  // namespace

int main(int argc, char** argv) {
    const char* symbols = kDefaultSymbols;
    const char* path = nullptr;
    std::string day = "day", out_path, fills_path;
    std::vector<std::string> spec_lines, fills_for;
    std::vector<double> default_lat = {0};
    SimConfig cfg;
    for (int i = 1; i < argc; ++i) {
        auto val = [&](const char* flag) -> const char* {
            if (std::strcmp(argv[i], flag) == 0 && i + 1 < argc) return argv[++i];
            return nullptr;
        };
        if (const char* v = val("--symbols")) symbols = v;
        else if (const char* v = val("--grid")) {
            std::ifstream in(v);
            if (!in) die(std::string("cannot read ") + v);
            for (std::string line; std::getline(in, line);) spec_lines.push_back(line);
        } else if (const char* v = val("--spec")) spec_lines.emplace_back(v);
        else if (const char* v = val("--lat")) {
            default_lat.clear();
            for (const auto& x : split(v, ',')) default_lat.push_back(num("--lat", x));
        } else if (const char* v = val("--day")) day = v;
        else if (const char* v = val("--out")) out_path = v;
        else if (const char* v = val("--fills-out")) fills_path = v;
        else if (const char* v = val("--fills-for")) fills_for = split(v, ',');
        else if (const char* v = val("--rebate")) cfg.rebate = num("--rebate", v);
        else if (const char* v = val("--take-fee")) cfg.take_fee = num("--take-fee", v);
        else if (const char* v = val("--start")) cfg.t_start = parse_hhmm(v);
        else if (const char* v = val("--stop")) cfg.t_stop = parse_hhmm(v);
        else if (std::strcmp(argv[i], "--no-cross-fill") == 0) cfg.fill_on_crossing_add = false;
        else if (argv[i][0] == '-' && argv[i][1] != '\0') { usage(); return 2; }
        else path = argv[i];
    }
    std::vector<std::unique_ptr<Runner>> runners;
    for (const auto& l : spec_lines) parse_spec(l, runners, default_lat);
    if (!path || runners.empty()) {
        usage();
        return 2;
    }
    for (auto& r : runners)
        for (const auto& n : fills_for)
            if (r->name == n) r->keep_fills = true;

    std::FILE* f = (std::strcmp(path, "-") == 0) ? stdin : std::fopen(path, "rb");
    if (!f) die(std::string("cannot open ") + path);

    itch::BookBuilder::Config bcfg;
    for (const auto& s : split(symbols, ',')) bcfg.symbols.push_back(s);
    itch::BookBuilder builder(std::move(bcfg));
    MmSim sim(cfg, &builder);
    builder.set_sink(&sim);
    for (const auto& r : runners) sim.add_runner(r.get());

    const auto t0 = std::chrono::steady_clock::now();
    itch::Reader reader(f);
    itch::MsgView m;
    while (reader.next(m)) {
        sim.before_message(m);
        builder.apply(m);
    }
    sim.finish();
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (reader.truncated()) std::fprintf(stderr, "mm_backtest: WARNING truncated input\n");

    // ---- summary CSV -------------------------------------------------------------
    std::FILE* out = out_path.empty() ? nullptr : std::fopen(out_path.c_str(), "w");
    if (!out_path.empty() && !out) die("cannot write " + out_path);
    if (out)
        std::fprintf(out,
                     "day,name,lat_us,symbol,n_new,n_cancel,n_reject,n_fills,buy_sh,sell_sh,take_sh,"
                     "spread,rebate,take_fee,take_cost,as_100ms,as_1s,as_10s,as_60s,inv_pnl,residual,"
                     "net,sell_notional,live_bid_s,live_ask_s,max_inv,anomalies,venue_exec_sh\n");
    struct Tot {
        double net = 0, spread = 0, rebate = 0, as1 = 0, fee = 0, tc = 0;
        std::uint64_t fills = 0;
    };
    std::vector<Tot> tot(runners.size());
    const auto& agents = sim.agents();
    for (const auto& a : agents) {
        const auto& S = a.sum;
        std::size_t ri = 0;
        while (runners[ri].get() != a.run) ++ri;
        auto& T = tot[ri];
        T.net += S.net;
        T.spread += S.spread;
        T.rebate += S.rebate;
        T.as1 += S.as[2];
        T.fee += S.take_fee;
        T.tc += S.take_cost;
        T.fills += S.n_fills;
        if (!out) continue;
        std::fprintf(out,
                     "%s,%s,%g,%s,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,"
                     "%.4f,%.4f,%.4f,%.4f,%.4f,%.2f,%.1f,%.1f,%lld,%llu,%llu\n",
                     day.c_str(), a.run->name.c_str(), a.run->latency_ns / 1000.0,
                     builder.name(a.book).c_str(), (unsigned long long)S.n_new,
                     (unsigned long long)S.n_cancel, (unsigned long long)S.n_reject,
                     (unsigned long long)S.n_fills, (unsigned long long)S.buy_sh,
                     (unsigned long long)S.sell_sh, (unsigned long long)S.take_sh, S.spread, S.rebate,
                     S.take_fee, S.take_cost, S.as[1], S.as[2], S.as[3], S.as[4], S.inv_pnl,
                     S.residual, S.net, S.sell_notional, S.live_s[0], S.live_s[1],
                     (long long)S.max_inv, (unsigned long long)S.anomalies,
                     (unsigned long long)sim.market(a.book).exec_sh);
    }
    if (out) std::fclose(out);

    // ---- per-fill CSV ------------------------------------------------------------
    if (!fills_path.empty()) {
        std::FILE* fo = std::fopen(fills_path.c_str(), "w");
        if (!fo) die("cannot write " + fills_path);
        std::fprintf(fo,
                     "day,name,lat_us,symbol,ts,side,passive,how,price,qty,mid,qi,ahead0,"
                     "queue_ms,mo_0,mo_100ms,mo_1s,mo_10s,mo_60s\n");
        for (const auto& a : agents) {
            if (!a.run->keep_fills) continue;
            const Market& mk = sim.market(a.book);
            for (const auto& fl : a.fills) {
                const double sg = fl.side == 0 ? 1.0 : -1.0;
                std::fprintf(fo, "%s,%s,%g,%s,%llu,%c,%d,%d,%d,%u,%.1f,%.4f,%llu,%.3f", day.c_str(),
                             a.run->name.c_str(), a.run->latency_ns / 1000.0, builder.name(a.book).c_str(),
                             (unsigned long long)fl.ts, fl.side == 0 ? 'B' : 'S', fl.passive, fl.how,
                             fl.price, fl.qty, fl.mid2 / 2.0, fl.qi, (unsigned long long)fl.ahead0,
                             fl.passive && fl.ts > fl.t_live ? (fl.ts - fl.t_live) / 1e6 : 0.0);
                for (int h = 0; h < kH; ++h) {  // per-share mark-out in ticks, spread included
                    std::int64_t m2 = mk.mid2_at(std::min(fl.ts + kHorizons[h], cfg.t_close));
                    if (h == 0 || m2 < 0) m2 = fl.mid2;
                    std::fprintf(fo, ",%.2f", sg * (m2 / 2.0 - fl.price));
                }
                std::fputc('\n', fo);
            }
        }
        std::fclose(fo);
    }

    std::printf("mm_backtest %s: %llu messages, %zu runners x %zu books in %.1fs\n", day.c_str(),
                (unsigned long long)builder.stats().msgs, runners.size(), builder.num_books(), secs);
    std::printf("  %-28s %7s %9s %10s %9s %10s %9s %10s\n", "runner", "lat_us", "fills", "spread$",
                "rebate$", "as_1s$", "take$", "net$");
    for (std::size_t i = 0; i < runners.size(); ++i) {
        const auto& T = tot[i];
        std::printf("  %-28s %7g %9llu %10.2f %9.2f %10.2f %9.2f %10.2f\n", runners[i]->name.c_str(),
                    runners[i]->latency_ns / 1000.0, (unsigned long long)T.fills, T.spread, T.rebate,
                    T.as1, T.tc - T.fee, T.net);
    }
    if (f != stdin) std::fclose(f);
    return 0;
}
