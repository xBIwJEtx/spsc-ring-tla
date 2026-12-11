# Project 1: Lock-free SPSC ring buffer (C + TLA+ + Go)

A lock-free single-producer / single-consumer ring buffer in shared memory.
A C collector (producer) and a Go exporter (consumer) run as separate processes.
The algorithm is model-checked with TLA+/PlusCal and benchmarked against a mutex queue.

```
 ┌──────────────────┐   POSIX shm "/rb_demo"    ┌─────────────────────────┐
 │ C collector      │  ┌─────────────────────┐  │ Go exporter             │
 │ (producer)       │─▶│ header | slots[cap] │─▶│ (consumer)              │
 │ rb_push()        │  └─────────────────────┘  │ cgo: rb_pop_batch(256)  │
 │ synth / procstat │                           │ GET /metrics            │
 └──────────────────┘                           └─────────────────────────┘
          ▲                                                  ▲
          └──────────── c/rb.c (single implementation) ──────┘
                          ▲
                tla/RingBuffer.tla (model of rb.c)
```

**The verified code is the code that runs.** The algorithm lives in one place, [c/rb.c](c/rb.c).
The collector, tests, benchmark and Go exporter all compile that file
(Go pulls it in through [exporter/rb_cgo.c](exporter/rb_cgo.c), which does `#include "../c/rb.c"`).
There is no second copy of the algorithm in Go. The exporter pops 256 records per call
to amortize cgo call overhead.

## Layout

| Path | What it is |
|---|---|
| `c/rb.h`, `c/rb.c` | ring buffer + create/attach shared memory |
| `c/collector.c` | producer process: synthetic events or `/proc/stat` |
| `c/test_rb.c` | unit tests, 2-thread stress test, 2-process shm test |
| `exporter/` | Go consumer process (cgo) + `/metrics` |
| `tla/RingBuffer.tla` | PlusCal spec + translation |
| `tla/check.sh` | runs TLC on the real algorithm and on each injected bug |
| `tla/out/*.txt` | TLC output, including full counterexamples |
| `bench/bench.c`, `bench/run.sh` | benchmark |
| `bench/results/` | benchmark results (CSV) |

## Build and run (Linux / WSL)

Requires `gcc`, `make`, Go ≥ 1.21, Java 11+ (for TLC),
and `tla/tools/tla2tools.jar` (from https://github.com/tlaplus/tlaplus/releases).

```bash
make test        # unit + 20M-item stress + 2-process shm test
make tsan        # stress test under ThreadSanitizer
make all         # collector, exporter, benchmark binaries
make tla         # PlusCal -> TLA+, then TLC on every variant (WSL with Java only on Windows: make tla JAVA=java.exe)
make bench       # full benchmark suite, CSV on stdout
```

End-to-end demo:

```bash
build/collector /rb_demo synth 2000000 &    # 2M records/s
build/exporter -shm /rb_demo -listen :9101 &
curl -s localhost:9101/metrics
# or sample /proc/stat 10 times per second:
build/collector /rb_demo procstat 10
```

`rb_records_reordered_total` must always be 0 (FIFO).
`rb_records_dropped_total` is counted from gaps in `seq`: the collector drops a record
immediately when the ring is full (telemetry should never block the producer).

## Design

- **SPSC only.** `tail` has exactly one writer (the producer) and `head` has exactly one writer
  (the consumer), so no CAS is needed, only plain atomic loads and stores.
- **Power-of-two capacity.** slot = `index & mask`, no division.
- **head/tail are monotonically increasing `uint64_t` counters** that never wrap at cap.
  `tail - head` is always the number of items in the ring (still correct across 2^64 overflow
  thanks to unsigned arithmetic, covered by `test_u64_wrap`), and "full" vs "empty" is
  distinguishable without sacrificing a slot.
- **Fixed-size 64-byte records** = one cache line (`seq`, `ts_ns`, `v[6]`).
- **Memory ordering** (C11 `<stdatomic.h>`):

  | Side | Order | Guarantees |
  |---|---|---|
  | producer | write slot → `store(tail, release)` | |
  | consumer | `load(tail, acquire)` → read slot | never reads a slot before it is fully written |
  | consumer | read slot → `store(head, release)` | |
  | producer | `load(head, acquire)` → write slot | never overwrites a slot the consumer is still reading |

  Each side reads its own index with `relaxed`, since nobody else writes it.
- **Cached index.** The producer keeps `head_cache` and only re-reads the real `head` when the
  cache says the ring is full; the consumer keeps `tail_cache` the same way. A cached value may
  be stale, but the counters only increase, so a stale value is always ≤ the real one. The
  effect is to see the ring as fuller/emptier than it really is, which is the safe direction.
- **Layout.** `tail`, `head_cache`, `head`, `tail_cache` each sit on their own cache line via
  `_Alignas(64)` (`RB_PAD=64`, the default).
- **Shared memory.** The collector does `shm_open` + `mmap`, then `rb_init` writes `magic` last
  with a release store. Before trusting the header, the exporter checks `magic` (which also
  encodes the layout flags), that cap is a power of two, and that the file size matches cap,
  because the data comes from another process.

## TLA+ / PlusCal

The spec [tla/RingBuffer.tla](tla/RingBuffer.tla) models the production `rb.c` (`RB_CACHE=1`).
One step = one access to shared state, as in the C code:

- Producer: `P_check` (read `head` if the cache says full) → `P_write` (write slot) → `P_publish` (store `tail`)
- Consumer: `C_check` (read `tail` if the cache says empty) → `C_read` (read up to B slots, one per step) → `C_release` (store `head`)

Ghost variables used for checking: `unread[s]` (slot holds an item not yet read) and `out`
(the sequence of items the consumer received).

| Property | Expressed as |
|---|---|
| `0 ≤ tail − head ≤ N` | invariant `Bounded` |
| never read a slot that has not been written | `assert unread[Slot(h+k)]` in `C_read` |
| never overwrite a slot that has not been read | `assert ~unread[Slot(t)]` in `P_write` |
| FIFO | invariant `FIFO == \A j: out[j] = j` |
| Liveness: once the producer stops, the consumer drains everything | `Drains == (pc["P"] = "Done") ~> (head = tail /\ Len(out) = K)` with `fair process` (weak fairness) |

### TLC results

```
none_small             N=2 K=6 B=2  expect=pass got=pass 840 distinct states found
none_large             N=4 K=9 B=3  expect=pass got=pass 4,278 distinct states found
no_full_check          N=2 K=4 B=2  expect=fail got=fail 61 distinct states found Error: The first argument of Assert evaluated to FALSE
publish_before_write   N=2 K=4 B=2  expect=fail got=fail 32 distinct states found Error: The first argument of Assert evaluated to FALSE
head_before_read       N=2 K=4 B=2  expect=fail got=fail 92 distinct states found Error: The first argument of Assert evaluated to FALSE
wait_full_batch        N=2 K=3 B=2  expect=fail got=fail 142 distinct states found Error: Temporal properties were violated.
ALL AS EXPECTED
```

`check.sh` uses `-workers 1` so the BFS is deterministic: every run gives the same (shortest) counterexample.

### Injected bugs and the counterexamples TLC found

Bugs are switched on with the `Bug` constant, without copying the spec. Full traces are in
`tla/out/<name>.txt`. Below they are trimmed to the variables that change (N=2). State numbers
match the files; `n →` means the step taken from state n is the one whose assert fails.

**1. `no_full_check`: remove the full check**
TLC finds it in 11 states:

| state | action | result |
|---|---|---|
| 4–5 | P writes slot 0, then publishes | `tail=1`, `unread=[T,F]` |
| 8–9 | P writes slot 1, then publishes | `tail=2`, `unread=[T,T]`: ring is full and the consumer has not taken a single step (`head=0`) |
| 11 → | P skips the full check and runs `P_write` for item 3 → slot `2 % 2 = 0` | **Assertion failed (line 56)**: overwrites slot 0 before it was read |

A consumer that is merely slow (has not run at all yet) is enough to lose data.
Without the assert, invariant `Bounded` (`tail − head = 3 > N`) would catch it one step later.

**2. `publish_before_write`: store `tail` before writing the slot** (the reordering that the release store prevents)

| state | action | result |
|---|---|---|
| 4 | P stores `tail=1` but has not written slot 0 yet | `buf=[0,0]`, `unread=[F,F]` |
| 6 | C reads `tail=1` and sees one item | `tc=1`, `n=1` |
| 7 → | C runs `C_read` on slot 0 | **Assertion failed (line 89)**: reads a slot that was never written (garbage value `0`) |

**3. `head_before_read`: consumer stores `head` before actually reading the slots**

| state | action | result |
|---|---|---|
| 4–12 | P fills the ring with 2 items, then C reads `tail=2` | `unread=[T,T]`, `n=2` |
| 13 | C stores `head=2` first (has read nothing yet) | `head=2`, `out=<<>>` |
| 14 | P's cache says full, so it re-reads `head`, gets 2, and concludes the ring is empty | `hc=2` |
| 14 → | P runs `P_write` on slot 0 | **Assertion failed (line 56)**: overwrites data C has not reached yet |

This bug is hard to hit with tests: the producer has to land in the narrow window between the
head store and the copy.

**4. `wait_full_batch`: consumer only pops when a full batch of B is available** (all safety holds, liveness breaks)
K=3, B=2: C has taken items 1–2. Once the producer is `Done` (`tail=3`, `head=2`), one item is
left, which is less than B. TLC reports `Temporal properties were violated` with the lasso
state 23 → 27 → **Back to state 23**: the consumer loops `C_check → C_early → C_read → C_release`
forever with `n=0`, while `head=2 ≠ tail=3` stays true.
This is why weak fairness is needed: without it TLC finds the trivial counterexample where the
consumer simply never runs, which says nothing about the algorithm.

### Model limitations

- TLC explores **sequentially consistent** interleavings; it does not check the C11 memory model.
  The bridge between model and C is the release/acquire pairs in the memory-ordering table above,
  which give exactly the happens-before ordering the model's step order assumes (bugs 2 and 3 show
  what happens when that order is lost). On the C side, ThreadSanitizer (`make tsan`) and the
  stress tests provide extra checking.
- The model uses small N, K, B (small-scope hypothesis) and does not model `uint64_t` overflow
  (covered by the `test_u64_wrap` unit test instead).

## Benchmark

`bench/bench.c` is a single file compiled into 6 binaries by switching `-DRB_PAD=0|64|128` and
`-DRB_CACHE=0|1` on the same `rb.c`:

| variant | layout | cached index |
|---|---|---|
| `mutex` | same ring, every push/pop under a `pthread_mutex` (baseline) | – |
| `nopad` | `tail`/`head`/caches on one cache line | no |
| `pad` | separate lines via `alignas(64)` | no |
| `nopad_cached` | one line | yes |
| `cached` | separate lines via `alignas(64)` (= production `rb.c`) | yes |
| `cached128` | 128-byte separation (defeats the adjacent-line prefetcher, which fetches lines in pairs) | yes |

- **Throughput:** the producer pushes 20M records as fast as it can, the consumer uses `pop_batch(32)`, median of 5 runs.
- **Latency:** the producer sends one record every 2 µs (the ring is nearly empty, so this measures
  handoff latency, not queueing delay). Latency = `clock_gettime(MONOTONIC)` at pop minus the
  timestamp taken at push; p50/p99/p99.9 over 1M samples.
- The consumer checks `seq` on every record, so the benchmark doubles as a FIFO test.
- **Placements** that `run.sh` discovers from `/sys`:
  `same_cpu` (both on one CPU), `smt_sibling` (same core, other hyperthread),
  `cross_core` (different core, shared L3), `cross_ccx` (different L3, if the machine has one), `unpinned`.
- While waiting, threads spin with `pause` and call `sched_yield()` every 1024 spins so `same_cpu`
  does not stall for a whole time slice.

### Environment caveats

- Pinning a thread in WSL pins it to a **vCPU, not a physical core**, and Hyper-V can move vCPUs.
  The same-core / cross-core / cross-CCX comparison therefore **must be run from a Live USB**;
  otherwise the results cannot be trusted.
- CPU frequency cannot be set from inside WSL. Set the Windows power plan to **Best performance**
  and keep the charger plugged in.
- p99.9 includes noise from Windows. It is fine during development but **must not be used as a final number**.
- `run.sh` prints these warnings itself when it detects WSL.
- The development machine is a Ryzen 7 6800HS (8 cores / 16 threads, **single CCX**, 16 MB L3),
  so there is no `cross_ccx` result. That needs a multi-CCD Zen 2/Zen 3 desktop or a 2-socket machine.

### On a Live USB

```bash
sudo cpupower frequency-set -g performance   # if available
make bench-bins && bench/run.sh | tee bench/results/baremetal.csv
```

### WSL2 results (development numbers, not final)

Ryzen 7 6800HS, WSL2 (power mode not checked during the run), CAP=1024, BATCH=32, 64-byte records.
Full CSV: [bench/results/wsl-dev.csv](bench/results/wsl-dev.csv).
`smt_sibling` and `cross_core` are nearly identical here, as expected if WSL pinning does not map to real cores.

Throughput (M records/s, median of 5 runs)

| variant | same_cpu | smt_sibling | cross_core | unpinned |
|---|---:|---:|---:|---:|
| `mutex` | 13.8 | 9.5 | 9.5 | 9.5 |
| `nopad` | 18.1 | 39.9 | 41.7 | 41.2 |
| `pad` | 17.9 | 33.0 | 30.3 | 31.4 |
| `nopad_cached` | 18.1 | 40.1 | 40.2 | 39.9 |
| `cached` | 18.2 | 30.2 | 29.8 | 30.9 |
| `cached128` | 18.1 | 32.6 | 33.1 | 35.5 |

Latency p50 / p99 / p99.9 (ns unless a unit is given; includes one `clock_gettime` call on each side)

| variant | same_cpu | smt_sibling | cross_core | unpinned |
|---|---:|---:|---:|---:|
| `mutex` | 402.3 us / 1.9 ms / 2.0 ms | 633 / 2810 / 25.4 us | 632 / 5029 / 1.4 ms | 550 / 5512 / 35.1 us |
| `nopad` | 605.8 us / 1.9 ms / 2.1 ms | 138 / 3626 / 25.2 us | 132 / 3996 / 37.1 us | 135 / 4695 / 31.7 us |
| `pad` | 706.1 us / 1.9 ms / 2.0 ms | 122 / 3896 / 26.2 us | 121 / 2675 / 30.0 us | 124 / 1992 / 24.5 us |
| `nopad_cached` | 523.1 us / 1.8 ms / 4.0 ms | 141 / 4242 / 33.5 us | 141 / 4288 / 29.1 us | 141 / 2144 / 26.1 us |
| `cached` | 579.4 us / 1.7 ms / 2.1 ms | 134 / 1252 / 18.6 us | 139 / 12.8 us / 196.4 us | 136 / 2313 / 30.0 us |
| `cached128` | 734.2 us / 1.4 ms / 1.5 ms | 134 / 2107 / 35.3 us | 134 / 1835 / 61.1 us | 135 / 5741 / 45.7 us |

CAP × BATCH sweep at cross_core: [bench/results/wsl-sweep.txt](bench/results/wsl-sweep.txt)

### Reading the results

- **Lock-free clearly beats the mutex:** 3–4× the throughput, p50 latency around 130 ns vs 630 ns.
- **`same_cpu` is bad for every variant** (millisecond latency): spin-waiting on one CPU has to wait
  for `sched_yield`/the time slice before the other thread runs. A spinning ring buffer only makes
  sense with the two threads on different CPUs.
- **Padding does not help as the textbook says, on this machine:** `nopad` (~40M) beats `pad` (~30M)
  in every placement and at every CAP/BATCH in the sweep. Likely reason: in the non-cached variants
  each side *must* read the other side's index on every call anyway. That is true sharing, not false
  sharing, so splitting `head`/`tail` onto separate lines means two lines move per handoff instead of one.
  On top of that, with 64-byte records every record already moves a slot line across cores, so the
  index cost is a small share of the total.
- **The cached index only helps in some regimes:** at CAP=64, BATCH=1, `cached` reaches 45M and
  `cached128` 51M, the fastest in the whole sweep. At BATCH=32 the consumer already reads `tail`
  only once per batch, so the cache saves little, and when the ring is full the producer still has
  to refresh `head` often.
- **128 vs 64:** `cached128` is slightly better than `cached` in several cells, consistent with the
  adjacent-line prefetcher hypothesis (lines are fetched in 128-byte pairs, and `head_cache` on line 2
  and `head` on line 3 form one pair). The difference is still within WSL noise.
- **p99.9** sits at tens to hundreds of µs for every variant. That is Windows/Hyper-V noise; do not draw conclusions from it.

Next step on a Live USB: rerun the full `bench/run.sh`, then use `perf c2c record` to confirm which
lines actually bounce before concluding anything about padding/caching. If `nopad` still wins on
bare metal, then for 64-byte records `tail`/`head` should stay on one line while the private fields
(`head_cache`/`tail_cache`) are moved off it.

## Known limitations

- When the collector restarts it does `shm_unlink` and creates a new segment, but the exporter keeps
  its old mapping, so the exporter must be restarted too (shortcut: for real use, add a generation
  counter to the header and have the exporter re-attach).
- The exporter sleeps 100 µs when the ring is empty, trading latency for CPU, which is acceptable for telemetry.
- SPSC only. More than one producer or consumer breaks it immediately (multiple writers of `tail`/`head`).
