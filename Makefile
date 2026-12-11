# Run inside Linux (WSL or Live USB). TLC needs Java; in WSL use: make tla JAVA=java.exe
CC     ?= gcc
GO     ?= go
JAVA   ?= java
CFLAGS ?= -O2 -g -Wall -Wextra -std=gnu17 -pthread
B      := build

.PHONY: all test tsan bench exporter tla clean
all: $(B)/collector $(B)/test_rb exporter bench-bins

$(B):
	mkdir -p $(B)

$(B)/collector: c/collector.c c/rb.c c/rb.h | $(B)
	$(CC) $(CFLAGS) -o $@ c/collector.c c/rb.c

$(B)/test_rb: c/test_rb.c c/rb.c c/rb.h | $(B)
	$(CC) $(CFLAGS) -o $@ c/test_rb.c

$(B)/test_rb_tsan: c/test_rb.c c/rb.c c/rb.h | $(B)
	$(CC) $(CFLAGS) -O1 -fsanitize=thread -o $@ c/test_rb.c

test: $(B)/test_rb
	$(B)/test_rb

tsan: $(B)/test_rb_tsan
	$(B)/test_rb_tsan 200000

exporter: | $(B)
	cd exporter && $(GO) build -o ../$(B)/exporter .

# Benchmark variants. Same bench.c, different rb.c layout switches.
BENCH_BINS := $(B)/bench_mutex $(B)/bench_nopad $(B)/bench_pad $(B)/bench_nopad_cached $(B)/bench_cached $(B)/bench_cached128
bench-bins: $(BENCH_BINS)
$(B)/bench_mutex:        bench/bench.c c/rb.c c/rb.h | $(B) ; $(CC) $(CFLAGS) -Ic -DBENCH_MUTEX -o $@ bench/bench.c
$(B)/bench_nopad:        bench/bench.c c/rb.c c/rb.h | $(B) ; $(CC) $(CFLAGS) -Ic -DRB_PAD=0   -DRB_CACHE=0 -o $@ bench/bench.c
$(B)/bench_pad:          bench/bench.c c/rb.c c/rb.h | $(B) ; $(CC) $(CFLAGS) -Ic -DRB_PAD=64  -DRB_CACHE=0 -o $@ bench/bench.c
$(B)/bench_nopad_cached: bench/bench.c c/rb.c c/rb.h | $(B) ; $(CC) $(CFLAGS) -Ic -DRB_PAD=0   -DRB_CACHE=1 -o $@ bench/bench.c
$(B)/bench_cached:       bench/bench.c c/rb.c c/rb.h | $(B) ; $(CC) $(CFLAGS) -Ic -DRB_PAD=64  -DRB_CACHE=1 -o $@ bench/bench.c
$(B)/bench_cached128:    bench/bench.c c/rb.c c/rb.h | $(B) ; $(CC) $(CFLAGS) -Ic -DRB_PAD=128 -DRB_CACHE=1 -o $@ bench/bench.c

bench: bench-bins
	bench/run.sh

# Translate PlusCal, then model-check the correct spec and every injected bug.
tla:
	cd tla && $(JAVA) -cp tools/tla2tools.jar pcal.trans -nocfg RingBuffer.tla
	cd tla && ./check.sh "$(JAVA)"

clean:
	rm -rf $(B) tla/states
