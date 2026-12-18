// Fixed-clock feature extractor for the OFI / queue-imbalance predictability study.
//
// Replays the feed through the book builder with a FeatureSampler sink and writes one
// CSV row per symbol per grid point inside the session window (default: every 100 ms
// from 09:35 to 16:00 ET). See itch/features.hpp for the exact field definitions and
// the no-look-ahead contract; research/ consumes the CSV.
//
//   gunzip -c day.gz | ./features --out features.csv -
//
// Optional:
//   --probe-us 50,1000      grid-row snapshots of the book at T + 50 us and T + 1 ms
//                           (columns p<off>_{bpx,bsz,apx,asz}1..5), for latency pricing
//   --triggers trig.csv     event-time QI triggers (see features.hpp), one row each,
//   --trig-us 0,50,...      with book snapshots (3 levels) at trigger + each offset
//   --trig-min-bucket 6     emit only when |QI| >= 0.6 (and spread = 1 tick)
//
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "itch/book_builder.hpp"
#include "itch/features.hpp"
#include "itch/itch.hpp"

namespace {

std::vector<std::string> split_symbols(const char* s) {
    std::vector<std::string> out;
    std::string cur;
    for (const char* p = s;; ++p) {
        if (*p == ',' || *p == '\0') {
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
    std::vector<std::uint64_t> out;
    for (const std::string& t : split_symbols(s)) out.push_back(std::strtoull(t.c_str(), nullptr, 10));
    return out;
}

const char* kDefaultSymbols = "AAPL,MSFT,INTC,AMD,NVDA,TSLA,CSCO,QQQ,SPY,FB";

void usage() {
    std::fprintf(stderr,
                 "usage: features [--symbols A,B,C] [--grid-ms N] [--start HH:MM] [--end HH:MM]\n"
                 "                [--probe-us a,b] [--triggers trig.csv [--trig-us a,b,..]\n"
                 "                [--trig-min-bucket K]] --out features.csv <file | ->\n");
}

bool parse_hhmm(const char* s, std::uint64_t& ns) {
    int h = 0, m = 0;
    if (std::sscanf(s, "%d:%d", &h, &m) != 2 || h < 0 || h > 23 || m < 0 || m > 59) return false;
    ns = (static_cast<std::uint64_t>(h) * 3600 + static_cast<std::uint64_t>(m) * 60) * 1'000'000'000ull;
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    const char* symbols = kDefaultSymbols;
    const char* path = nullptr;
    const char* out_path = nullptr;
    const char* trig_path = nullptr;
    std::vector<std::uint64_t> probe_us, trig_us = {0, 50, 1000, 100000, 1000000, 5000000,
                                                    10000000, 30000000};
    int trig_min_bucket = 6;
    itch::FeatureSampler::Config fcfg;
    for (int i = 1; i < argc; ++i) {
        auto arg_val = [&](const char* flag) -> const char* {
            if (std::strcmp(argv[i], flag) == 0 && i + 1 < argc) return argv[++i];
            return nullptr;
        };
        if (const char* v = arg_val("--symbols")) symbols = v;
        else if (const char* v = arg_val("--out")) out_path = v;
        else if (const char* v = arg_val("--triggers")) trig_path = v;
        else if (const char* v = arg_val("--probe-us")) probe_us = split_us(v);
        else if (const char* v = arg_val("--trig-us")) trig_us = split_us(v);
        else if (const char* v = arg_val("--trig-min-bucket")) trig_min_bucket = std::atoi(v);
        else if (const char* v = arg_val("--grid-ms")) {
            const long ms = std::atol(v);
            if (ms <= 0) { usage(); return 2; }
            fcfg.grid_ns = static_cast<std::uint64_t>(ms) * 1'000'000ull;
        } else if (const char* v = arg_val("--start")) {
            if (!parse_hhmm(v, fcfg.start_ns)) { usage(); return 2; }
        } else if (const char* v = arg_val("--end")) {
            if (!parse_hhmm(v, fcfg.end_ns)) { usage(); return 2; }
        } else if (argv[i][0] == '-' && argv[i][1] != '\0') { usage(); return 2; }
        else path = argv[i];
    }
    auto bad_offsets = [](const std::vector<std::uint64_t>& v, bool allow_zero) {
        if (v.size() > static_cast<std::size_t>(itch::FeatureSampler::kMaxProbes)) return true;
        for (std::size_t i = 0; i < v.size(); ++i)
            if ((!allow_zero && v[i] == 0) || (i && v[i] <= v[i - 1])) return true;
        return false;
    };
    if (!path || !out_path || fcfg.end_ns <= fcfg.start_ns || bad_offsets(probe_us, false) ||
        bad_offsets(trig_us, true) || trig_min_bucket < 1 || trig_min_bucket > 9) {
        usage();
        return 2;
    }

    std::FILE* f = (std::strcmp(path, "-") == 0) ? stdin : std::fopen(path, "rb");
    if (!f) {
        std::fprintf(stderr, "cannot open %s\n", path);
        return 1;
    }
    std::FILE* out = std::fopen(out_path, "w");
    if (!out) {
        std::fprintf(stderr, "cannot write %s\n", out_path);
        return 1;
    }
    static char outbuf[1 << 20];
    std::setvbuf(out, outbuf, _IOFBF, sizeof outbuf);

    itch::BookBuilder::Config cfg;
    cfg.symbols = split_symbols(symbols);
    itch::BookBuilder builder(std::move(cfg));
    std::vector<const ob::OrderBook*> books;
    for (std::size_t i = 0; i < builder.num_books(); ++i) books.push_back(&builder.book(i));

    std::fprintf(out, "ts_ns,symbol,bid,ask,spread_ticks,qi");
    for (int k = 1; k <= itch::FeatureSampler::kDepth; ++k) std::fprintf(out, ",bsz%d", k);
    for (int k = 1; k <= itch::FeatureSampler::kDepth; ++k) std::fprintf(out, ",asz%d", k);
    std::fprintf(out, ",ofi,signed_vol,buy_vol,sell_vol,n_trades,n_events");
    for (int k = 1; k <= itch::FeatureSampler::kDepth; ++k) std::fprintf(out, ",bpx%d", k);
    for (int k = 1; k <= itch::FeatureSampler::kDepth; ++k) std::fprintf(out, ",apx%d", k);
    for (int k = 1; k <= itch::FeatureSampler::kDepth; ++k) std::fprintf(out, ",mlofi%d", k);
    std::fprintf(out, ",add_b,add_a,can_b,can_a,exe_b,exe_a,hid_buy,hid_sell,hid_mid,n_hidden,"
                      "n_aggr,n_aggr_same");
    auto snap_header = [](std::FILE* o, const std::string& pre, int depth) {
        for (const char* f : {"bpx", "bsz", "apx", "asz"})
            for (int k = 1; k <= depth; ++k) std::fprintf(o, ",%s%s%d", pre.c_str(), f, k);
    };
    for (const auto us : probe_us)
        snap_header(out, "p" + std::to_string(us) + "_", itch::FeatureSampler::kDepth);
    std::fprintf(out, "\n");
    auto snap_row = [](std::FILE* o, const itch::FeatureSampler::Snap& sn, int depth) {
        for (int k = 0; k < depth; ++k) std::fprintf(o, ",%d", sn.bpx[k]);
        for (int k = 0; k < depth; ++k)
            std::fprintf(o, ",%llu", static_cast<unsigned long long>(sn.bsz[k]));
        for (int k = 0; k < depth; ++k) std::fprintf(o, ",%d", sn.apx[k]);
        for (int k = 0; k < depth; ++k)
            std::fprintf(o, ",%llu", static_cast<unsigned long long>(sn.asz[k]));
    };

    std::uint64_t rows = 0;
    itch::FeatureSampler sampler(fcfg, books, [&](const itch::FeatureSampler::Row& r) {
        const bool two = r.has_bid && r.has_ask;
        const double qi = (two && r.bsz[0] + r.asz[0] > 0)
                              ? (static_cast<double>(r.bsz[0]) - static_cast<double>(r.asz[0])) /
                                    static_cast<double>(r.bsz[0] + r.asz[0])
                              : 0.0;
        std::fprintf(out, "%llu,%s,%d,%d,%d,%.6f", static_cast<unsigned long long>(r.ts),
                     builder.name(r.book).c_str(), r.bid, r.ask, two ? r.ask - r.bid : -1, qi);
        for (int k = 0; k < itch::FeatureSampler::kDepth; ++k)
            std::fprintf(out, ",%llu", static_cast<unsigned long long>(r.bsz[k]));
        for (int k = 0; k < itch::FeatureSampler::kDepth; ++k)
            std::fprintf(out, ",%llu", static_cast<unsigned long long>(r.asz[k]));
        std::fprintf(out, ",%lld,%lld,%llu,%llu,%u,%u", static_cast<long long>(r.ofi),
                     static_cast<long long>(r.signed_vol),
                     static_cast<unsigned long long>(r.buy_vol),
                     static_cast<unsigned long long>(r.sell_vol), r.n_trades, r.n_events);
        for (int k = 0; k < itch::FeatureSampler::kDepth; ++k) std::fprintf(out, ",%d", r.bpx[k]);
        for (int k = 0; k < itch::FeatureSampler::kDepth; ++k) std::fprintf(out, ",%d", r.apx[k]);
        for (int k = 0; k < itch::FeatureSampler::kDepth; ++k)
            std::fprintf(out, ",%lld", static_cast<long long>(r.mlofi[k]));
        std::fprintf(out, ",%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%u,%u,%u",
                     static_cast<unsigned long long>(r.add_b), static_cast<unsigned long long>(r.add_a),
                     static_cast<unsigned long long>(r.can_b), static_cast<unsigned long long>(r.can_a),
                     static_cast<unsigned long long>(r.exe_b), static_cast<unsigned long long>(r.exe_a),
                     static_cast<unsigned long long>(r.hid_buy),
                     static_cast<unsigned long long>(r.hid_sell),
                     static_cast<unsigned long long>(r.hid_mid), r.n_hidden, r.n_aggr,
                     r.n_aggr_same);
        for (int k = 0; k < r.n_probes; ++k) snap_row(out, r.probe[k], itch::FeatureSampler::kDepth);
        std::fputc('\n', out);
        ++rows;
    });
    for (auto& us : probe_us) us *= 1000;  // -> ns
    sampler.set_probes(probe_us);

    std::FILE* tout = nullptr;
    static char toutbuf[1 << 20];
    std::uint64_t trig_rows = 0;
    constexpr int kTrigDepth = 3;
    if (trig_path) {
        tout = std::fopen(trig_path, "w");
        if (!tout) {
            std::fprintf(stderr, "cannot write %s\n", trig_path);
            return 1;
        }
        std::setvbuf(tout, toutbuf, _IOFBF, sizeof toutbuf);
        std::fprintf(tout, "ts_ns,symbol,s,prev_s");
        snap_header(tout, "now_", kTrigDepth);
        for (const auto us : trig_us) snap_header(tout, "t" + std::to_string(us) + "_", kTrigDepth);
        std::fprintf(tout, "\n");
        itch::FeatureSampler::TriggerConfig tc;
        tc.min_bucket = trig_min_bucket;
        for (const auto us : trig_us) tc.offsets.push_back(us * 1000);
        sampler.enable_triggers(tc, [&](const itch::FeatureSampler::Trigger& t) {
            std::fprintf(tout, "%llu,%s,%d,%d", static_cast<unsigned long long>(t.ts),
                         builder.name(t.book).c_str(), t.s, t.prev_s);
            snap_row(tout, t.now, kTrigDepth);
            for (int k = 0; k < t.n_probes; ++k) snap_row(tout, t.probe[k], kTrigDepth);
            std::fputc('\n', tout);
            ++trig_rows;
        });
    }
    builder.set_sink(&sampler);

    itch::Reader reader(f);
    const auto t0 = std::chrono::steady_clock::now();
    itch::MsgView m;
    std::uint64_t ts = 0;
    while (reader.next(m)) {
        if (itch::message_ts(m, ts)) sampler.advance_to(ts);
        builder.apply(m);
        sampler.end_message();
    }
    sampler.flush();  // the tail of the window (if the feed ended early) and pending probes
    const auto t1 = std::chrono::steady_clock::now();
    std::fclose(out);
    if (tout) std::fclose(tout);
    if (f != stdin) std::fclose(f);

    std::fprintf(stderr,
                 "features: %llu messages, %llu rows, %llu triggers (%zu symbols, %.0f ms grid) "
                 "in %.1fs%s\n",
                 static_cast<unsigned long long>(builder.stats().msgs),
                 static_cast<unsigned long long>(rows), static_cast<unsigned long long>(trig_rows), builder.num_books(), fcfg.grid_ns / 1e6,
                 std::chrono::duration<double>(t1 - t0).count(),
                 reader.truncated() ? " [input truncated]" : "");
    return 0;
}
