// Fixed-clock feature extractor for the OFI / queue-imbalance predictability study.
//
// Replays the feed through the book builder with a FeatureSampler sink and writes one
// CSV row per symbol per grid point inside the session window (default: every 100 ms
// from 09:35 to 16:00 ET). See itch/features.hpp for the exact field definitions and
// the no-look-ahead contract; research/ consumes the CSV.
//
//   gunzip -c day.gz | ./features --out features.csv -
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

const char* kDefaultSymbols = "AAPL,MSFT,INTC,AMD,NVDA,TSLA,CSCO,QQQ,SPY,FB";

void usage() {
    std::fprintf(stderr,
                 "usage: features [--symbols A,B,C] [--grid-ms N] [--start HH:MM] [--end HH:MM]\n"
                 "                --out features.csv <file | ->\n");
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
    itch::FeatureSampler::Config fcfg;
    for (int i = 1; i < argc; ++i) {
        auto arg_val = [&](const char* flag) -> const char* {
            if (std::strcmp(argv[i], flag) == 0 && i + 1 < argc) return argv[++i];
            return nullptr;
        };
        if (const char* v = arg_val("--symbols")) symbols = v;
        else if (const char* v = arg_val("--out")) out_path = v;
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
    if (!path || !out_path || fcfg.end_ns <= fcfg.start_ns) {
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
    std::fprintf(out, ",ofi,signed_vol,buy_vol,sell_vol,n_trades,n_events\n");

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
        std::fprintf(out, ",%lld,%lld,%llu,%llu,%u,%u\n", static_cast<long long>(r.ofi),
                     static_cast<long long>(r.signed_vol),
                     static_cast<unsigned long long>(r.buy_vol),
                     static_cast<unsigned long long>(r.sell_vol), r.n_trades, r.n_events);
        ++rows;
    });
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
    sampler.advance_to(fcfg.end_ns + 1);  // flush the tail of the window (if feed ended early)
    const auto t1 = std::chrono::steady_clock::now();
    std::fclose(out);
    if (f != stdin) std::fclose(f);

    std::fprintf(stderr, "features: %llu messages, %llu rows (%zu symbols, %.0f ms grid) in %.1fs%s\n",
                 static_cast<unsigned long long>(builder.stats().msgs),
                 static_cast<unsigned long long>(rows), builder.num_books(), fcfg.grid_ns / 1e6,
                 std::chrono::duration<double>(t1 - t0).count(),
                 reader.truncated() ? " [input truncated]" : "");
    return 0;
}
