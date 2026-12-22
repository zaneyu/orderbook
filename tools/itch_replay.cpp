// Replay a NASDAQ TotalView-ITCH 5.0 day through the matching engine and report
// throughput plus the validation counters (see itch/book_builder.hpp for what each
// one proves). Reads the raw length-prefixed file from a path or stdin, so the
// multi-GB .gz never needs to land on disk uncompressed:
//
//   gunzip -c 12302019.NASDAQ_ITCH50.gz | ./itch_replay --symbols AAPL,MSFT,SPY -
//   ./itch_replay day.itch                 (uncompressed file)
//   ./itch_replay --match-mode -           (also validate the matching path, see
//                                           itch/book_builder.hpp)
//   ./itch_replay --latency -              (also time each book message, by type)
//
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "itch/book_builder.hpp"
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
                 "usage: itch_replay [--symbols A,B,C] [--match-mode | --latency] <file | ->\n"
                 "  default symbols: %s\n",
                 kDefaultSymbols);
}

double pct(std::uint64_t num, std::uint64_t den) {
    return den == 0 ? 0.0 : 100.0 * static_cast<double>(num) / static_cast<double>(den);
}

// ---- --latency: per-message time of BookBuilder::apply, by message type ------------
using clk = std::chrono::steady_clock;

std::uint32_t ns_between(clk::time_point a, clk::time_point b) {
    return static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
}

void latency_row(const char* name, std::vector<std::uint32_t>& ns) {
    if (ns.empty()) return;
    std::sort(ns.begin(), ns.end());
    double sum = 0;
    for (const auto v : ns) sum += v;
    auto q = [&](double p) { return ns[static_cast<std::size_t>(p * (ns.size() - 1))]; };
    std::printf("  %-8s %10zu %8.1f %6u %6u %7u\n", name, ns.size(), sum / ns.size(), q(0.50), q(0.99),
                q(0.999));
}

struct Latency {
    std::vector<std::uint32_t> add, exec, cancel, del, replace;

    // Same loop as the default replay, with a clock read either side of each book
    // message. A sample is kept only if the message was applied to a tracked book.
    void replay(itch::Reader& reader, itch::BookBuilder& builder) {
        const auto& s = builder.stats();
        itch::MsgView m;
        while (reader.next(m)) {
            const std::uint64_t* applied = nullptr;
            std::vector<std::uint32_t>* out = nullptr;
            switch (m.type()) {
                case 'A':
                case 'F': applied = &s.adds, out = &add; break;
                case 'E':
                case 'C': applied = &s.execs, out = &exec; break;
                case 'X': applied = &s.cancels, out = &cancel; break;
                case 'D': applied = &s.deletes, out = &del; break;
                case 'U': applied = &s.replaces, out = &replace; break;
                default: builder.apply(m); continue;
            }
            const std::uint64_t before = *applied;
            const auto a = clk::now();
            builder.apply(m);
            const auto b = clk::now();
            if (*applied != before) out->push_back(ns_between(a, b));
        }
    }

    void report() {
        std::vector<std::uint32_t> empty(1'000'000);  // two clock reads with nothing between
        for (auto& v : empty) {
            const auto a = clk::now();
            const auto b = clk::now();
            v = ns_between(a, b);
        }
        std::printf("\nper-message latency (ns) of applying one message to a tracked book, timer included:\n");
        std::printf("  %-8s %10s %8s %6s %6s %7s\n", "message", "count", "mean", "p50", "p99", "p99.9");
        latency_row("add", add);
        latency_row("execute", exec);
        latency_row("cancel", cancel);
        latency_row("delete", del);
        latency_row("replace", replace);
        latency_row("(timer)", empty);
    }
};

}  // namespace

int main(int argc, char** argv) {
    const char* symbols = kDefaultSymbols;
    const char* path = nullptr;
    bool match_mode = false;
    bool latency = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--symbols") == 0 && i + 1 < argc) {
            symbols = argv[++i];
        } else if (std::strcmp(argv[i], "--match-mode") == 0) {
            match_mode = true;
        } else if (std::strcmp(argv[i], "--latency") == 0) {
            latency = true;
        } else if (argv[i][0] == '-' && argv[i][1] != '\0') {
            usage();
            return 2;
        } else {
            path = argv[i];
        }
    }
    // match mode buffers executions until the run ends, so their time would land on
    // whichever message ends it
    if (!path || (latency && match_mode)) {
        usage();
        return 2;
    }

    std::FILE* f = (std::strcmp(path, "-") == 0) ? stdin : std::fopen(path, "rb");
    if (!f) {
        std::fprintf(stderr, "cannot open %s\n", path);
        return 1;
    }

    itch::BookBuilder::Config cfg;
    cfg.symbols = split_symbols(symbols);
    cfg.match_mode = match_mode;
    itch::BookBuilder builder(std::move(cfg));
    itch::Reader reader(f);

    Latency lat;
    const auto t0 = std::chrono::steady_clock::now();
    itch::MsgView m;
    if (latency) lat.replay(reader, builder);
    else while (reader.next(m)) builder.apply(m);
    builder.finish();
    const auto t1 = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(t1 - t0).count();

    const auto& s = builder.stats();
    std::printf("itch_replay: %llu messages in %.2fs  ->  %.1f M msgs/s%s\n",
                static_cast<unsigned long long>(s.msgs), secs, s.msgs / secs / 1e6,
                reader.truncated() ? "  (stream truncated mid-record)" : "");
    std::printf("\napplied to %zu tracked books:\n", builder.num_books());
    std::printf("  adds %llu   execs %llu   partial-cancels %llu   deletes %llu   replaces %llu   hidden-trades %llu\n",
                static_cast<unsigned long long>(s.adds), static_cast<unsigned long long>(s.execs),
                static_cast<unsigned long long>(s.cancels), static_cast<unsigned long long>(s.deletes),
                static_cast<unsigned long long>(s.replaces),
                static_cast<unsigned long long>(s.hidden_trades));

    std::printf("\nvalidation (all should be ~0):\n");
    std::printf("  unknown refs %llu   rest rejected %llu   qty underflow %llu   crossing adds (RTH) %llu   malformed %llu\n",
                static_cast<unsigned long long>(s.unknown_ref),
                static_cast<unsigned long long>(s.rest_rejected),
                static_cast<unsigned long long>(s.qty_underflow),
                static_cast<unsigned long long>(s.crossing_adds_rth),
                static_cast<unsigned long long>(s.malformed));
    std::printf("  skipped: sub-penny %llu   out-of-ladder %llu   (their later events: %llu, excluded above)\n",
                static_cast<unsigned long long>(s.subpenny_skipped),
                static_cast<unsigned long long>(s.out_of_band),
                static_cast<unsigned long long>(s.ignored_events));

    std::printf("\nfront-of-queue fidelity (regular hours, uncrossed book%s):\n",
                match_mode ? ": not populated in match mode, where E runs are checked by the matching path below" : "");
    std::printf("  clean levels (steady state, no released orders): %llu executions,"
                " %.4f%% hit the head of our best-price FIFO exactly\n",
                static_cast<unsigned long long>(s.e_clean),
                pct(s.e_clean_front_best, s.e_clean));
    std::printf("  all steady state (>5min after open):             %llu executions, %.4f%%\n",
                static_cast<unsigned long long>(s.e_steady),
                pct(s.e_steady_front_best, s.e_steady));
    std::printf("  incl. the open window:                           %llu executions, %.4f%%\n",
                static_cast<unsigned long long>(s.e_rth), pct(s.e_front_best, s.e_rth));
    std::printf("  released/re-displayed adds detected: %llu (their exchange priority is"
                " not public; levels holding one are excluded from 'clean')\n",
                static_cast<unsigned long long>(s.released_adds));
    std::printf("  misses: %llu head-of-level-not-best, %llu second-in-queue, %llu deeper"
                "   (crossed-book execs excluded: %llu)\n",
                static_cast<unsigned long long>(s.e_front_only),
                static_cast<unsigned long long>(s.e_miss_second),
                static_cast<unsigned long long>(s.e_miss_deeper),
                static_cast<unsigned long long>(s.e_crossed));

    if (match_mode) {
        std::printf("\nmatching path (each aggressor's run of visible fills replayed as add_ioc):\n");
        std::printf("  groups %llu   validated %llu (%llu multi-fill, longest %llu)   fills compared %llu"
                    "   (crossed-book groups applied as decreases: %llu)\n",
                    static_cast<unsigned long long>(s.m_groups),
                    static_cast<unsigned long long>(s.m_validated),
                    static_cast<unsigned long long>(s.m_multi),
                    static_cast<unsigned long long>(s.m_max_fills),
                    static_cast<unsigned long long>(s.m_fills),
                    static_cast<unsigned long long>(s.m_crossed));
        std::printf("  exact match, clean levels:  %llu / %llu = %.4f%%\n",
                    static_cast<unsigned long long>(s.m_clean_exact),
                    static_cast<unsigned long long>(s.m_clean), pct(s.m_clean_exact, s.m_clean));
        std::printf("  exact match, steady state:  %llu / %llu = %.4f%%\n",
                    static_cast<unsigned long long>(s.m_steady_exact),
                    static_cast<unsigned long long>(s.m_steady), pct(s.m_steady_exact, s.m_steady));
        std::printf("  exact match, unfiltered:    %llu / %llu = %.4f%%\n",
                    static_cast<unsigned long long>(s.m_exact),
                    static_cast<unsigned long long>(s.m_validated), pct(s.m_exact, s.m_validated));
        std::printf("  mismatches: wrong maker %llu   wrong qty %llu   wrong price %llu   extra fill %llu"
                    "   missing fill %llu\n",
                    static_cast<unsigned long long>(s.m_wrong_maker),
                    static_cast<unsigned long long>(s.m_wrong_qty),
                    static_cast<unsigned long long>(s.m_wrong_price),
                    static_cast<unsigned long long>(s.m_extra_fill),
                    static_cast<unsigned long long>(s.m_missing_fill));
        std::printf("  state != decrease path after an exact group: %llu   levels resynced: %llu groups\n",
                    static_cast<unsigned long long>(s.m_state_mismatch),
                    static_cast<unsigned long long>(s.m_resyncs));
    }

    std::printf("\nend of stream: %zu orders still resting across books\n", builder.tracked_orders());
    for (std::size_t i = 0; i < builder.num_books(); ++i) {
        const auto& b = builder.book(i);
        std::printf("  %-8s resting %-7zu", builder.name(i).c_str(), b.resting_orders());
        if (b.has_bid() && b.has_ask())
            std::printf(" last book %.2f / %.2f", b.best_bid() / 100.0, b.best_ask() / 100.0);
        std::printf("\n");
    }

    if (latency) lat.report();

    if (f != stdin) std::fclose(f);
    return 0;
}
