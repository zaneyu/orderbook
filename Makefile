CXX ?= c++
STD  := -std=c++20
WARN := -Wall -Wextra -Wpedantic -Werror
INC  := -Iinclude -Itests -I.
TESTS := test_orderbook test_occupancy test_flat_id_map test_alloc_audit test_itch test_features test_mm_sim test_multi_venue

.PHONY: all test bench tools asan clean
all: test

# ITCH replay + queue-position simulator over real TotalView-ITCH 5.0 days.
tools:
	$(CXX) $(STD) $(WARN) -O3 -DNDEBUG $(INC) tools/itch_replay.cpp -o itch_replay
	$(CXX) $(STD) $(WARN) -O3 -DNDEBUG $(INC) tools/queue_sim.cpp -o queue_sim
	$(CXX) $(STD) $(WARN) -O3 -DNDEBUG $(INC) tools/features.cpp -o features
	$(CXX) $(STD) $(WARN) -O3 -DNDEBUG $(INC) tools/mm_backtest.cpp -o mm_backtest
	$(CXX) $(STD) $(WARN) -O3 -DNDEBUG $(INC) tools/mv_study.cpp -o mv_study
	$(CXX) $(STD) $(WARN) -O3 -DNDEBUG $(INC) tools/alloc_check.cpp -o alloc_check

test:
	@for t in $(TESTS); do \
		echo "== $$t =="; \
		$(CXX) $(STD) $(WARN) -O2 $(INC) tests/$$t.cpp -o $$t && ./$$t || exit 1; \
	done

bench:
	$(CXX) $(STD) -O3 -DNDEBUG -march=native -Iinclude bench/bench.cpp -o ob_bench
	./ob_bench

# Address + UB sanitizers over a smaller fuzz sweep (memory safety is exercised
# regardless of op count). Runs in CI; on some sandboxed macOS setups ASan hangs
# at startup, in which case use `-fsanitize=undefined` alone.
asan:
	$(CXX) $(STD) $(WARN) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
		-DFUZZ_OPS=20000 $(INC) tests/test_orderbook.cpp -o ob_asan
	./ob_asan

clean:
	rm -f ob_bench ob_asan itch_replay queue_sim features mm_backtest mv_study alloc_check $(TESTS)
