# Project 1: Lock-free SPSC ring buffer (C + TLA+ + Go)

Ring buffer แบบ single-producer / single-consumer ที่ไม่ใช้ lock อยู่ใน shared memory
มี C collector เป็น producer และ Go exporter เป็น consumer อยู่คนละ process
algorithm ถูก model-check ด้วย TLA+/PlusCal และวัดผลเทียบกับ mutex queue

```
 ┌──────────────────┐   POSIX shm "/rb_demo"    ┌─────────────────────────┐
 │ C collector      │  ┌─────────────────────┐  │ Go exporter             │
 │ (producer)       │─▶│ header | slots[cap] │─▶│ (consumer)              │
 │ rb_push()        │  └─────────────────────┘  │ cgo: rb_pop_batch(256)  │
 │ synth / procstat │                           │ GET /metrics            │
 └──────────────────┘                           └─────────────────────────┘
          ▲                                                  ▲
          └──────────── c/rb.c (โค้ดชุดเดียว) ─────────────────┘
                          ▲
                tla/RingBuffer.tla (model ของ rb.c)
```

**โค้ดที่ verify = โค้ดที่ใช้จริง**: algorithm มีที่เดียวคือ [c/rb.c](c/rb.c)
collector, test, benchmark และ Go exporter คอมไพล์ไฟล์นี้ทั้งหมด
(Go ดึงเข้ามาผ่าน [exporter/rb_cgo.c](exporter/rb_cgo.c) ที่ `#include "../c/rb.c"`)
ฝั่ง Go ไม่มี algorithm ซ้ำ และ pop ทีละ batch 256 records เพื่อเกลี่ย overhead ของ cgo call

## โครงสร้าง

| Path | คืออะไร |
|---|---|
| `c/rb.h`, `c/rb.c` | ring buffer + สร้าง/attach shared memory |
| `c/collector.c` | producer process: synthetic events หรือ `/proc/stat` |
| `c/test_rb.c` | unit test, stress test 2 threads, test 2 processes ผ่าน shm |
| `exporter/` | Go consumer process (cgo) + `/metrics` |
| `tla/RingBuffer.tla` | PlusCal spec + translation |
| `tla/check.sh` | รัน TLC ทั้งตัวจริงและตัวที่ใส่บั๊ก |
| `tla/out/*.txt` | output ของ TLC รวม counterexample เต็ม ๆ |
| `bench/bench.c`, `bench/run.sh` | benchmark |
| `bench/results/` | ผล benchmark (CSV) |

## Build และรัน (Linux / WSL)

ต้องมี `gcc`, `make`, Go ≥ 1.21, Java 11+ (สำหรับ TLC)
และ `tla/tools/tla2tools.jar` (โหลดจาก https://github.com/tlaplus/tlaplus/releases)

```bash
make test        # unit + stress 20M items + 2-process shm test
make tsan        # stress test ภายใต้ ThreadSanitizer
make all         # collector, exporter, benchmark binaries
make tla         # PlusCal -> TLA+, แล้ว TLC ทุก variant (ใน WSL ที่มี Java แค่ฝั่ง Windows: make tla JAVA=java.exe)
make bench       # benchmark ทั้งชุด, CSV ออก stdout
```

Demo end-to-end:

```bash
build/collector /rb_demo synth 2000000 &    # 2M records/s
build/exporter -shm /rb_demo -listen :9101 &
curl -s localhost:9101/metrics
# หรือเก็บจาก /proc/stat 10 ครั้งต่อวินาที:
build/collector /rb_demo procstat 10
```

`rb_records_reordered_total` ต้องเป็น 0 เสมอ (FIFO)
ส่วน `rb_records_dropped_total` นับจากช่องว่างของ `seq` เพราะ collector จะ drop ทันทีเมื่อ ring เต็ม
(telemetry ไม่ควร block producer)

## Design

- **SPSC เท่านั้น**: `tail` มีคนเขียนคนเดียวคือ producer, `head` มีคนเขียนคนเดียวคือ consumer
  เลยไม่ต้องใช้ CAS ใช้แค่ load/store ธรรมดาแบบ atomic
- **capacity เป็นยกกำลังสอง**: slot = `index & mask` ไม่ต้องหาร
- **head/tail เป็น `uint64_t` ที่นับขึ้นอย่างเดียว** ไม่ wrap ที่ cap:
  `tail - head` คือจำนวนของใน ring เสมอ (ถึงจะ overflow ที่ 2^64 ก็ยังถูก เพราะเป็น unsigned arithmetic, มี test `test_u64_wrap`)
  และแยก "เต็ม" กับ "ว่าง" ได้โดยไม่ต้องเสีย slot ไป 1 ช่อง
- **record ขนาดคงที่ 64 byte** = 1 cache line (`seq`, `ts_ns`, `v[6]`)
- **memory ordering** (C11 `<stdatomic.h>`):

  | ฝั่ง | ลำดับ | ทำให้ |
  |---|---|---|
  | producer | เขียน slot → `store(tail, release)` | |
  | consumer | `load(tail, acquire)` → อ่าน slot | ไม่อ่าน slot ที่ยังเขียนไม่เสร็จ |
  | consumer | อ่าน slot → `store(head, release)` | |
  | producer | `load(head, acquire)` → เขียน slot | ไม่เขียนทับ slot ที่ consumer ยังอ่านไม่เสร็จ |

  index ของตัวเองอ่านแบบ `relaxed` ได้ เพราะไม่มีใครอื่นเขียน
- **cached index**: producer จำ `head_cache` ไว้ และจะอ่าน `head` ตัวจริงก็ต่อเมื่อ cache บอกว่าเต็ม
  consumer ก็จำ `tail_cache` แบบเดียวกัน ค่าที่ cache ไว้อาจเก่า แต่ counter นับขึ้นอย่างเดียว
  ค่าเก่าจึง ≤ ค่าจริงเสมอ ผลคือมองว่า ring เต็มกว่า/ว่างกว่าความจริง ซึ่งเป็นฝั่งที่ปลอดภัย
- **layout**: `tail`, `head_cache`, `head`, `tail_cache` แยกคนละ cache line ด้วย `_Alignas(64)` (`RB_PAD=64`, ค่า default)
- **shared memory**: collector `shm_open` + `mmap` แล้ว `rb_init` เขียน `magic` เป็นอย่างสุดท้ายด้วย release
  exporter ตรวจ `magic` (ซึ่ง encode layout flags ไว้ด้วย), cap เป็นยกกำลังสอง และขนาดไฟล์ตรงกับ cap
  ก่อนจะเชื่อค่าใน header เพราะเป็นข้อมูลที่มาจาก process อื่น

## TLA+ / PlusCal

Spec: [tla/RingBuffer.tla](tla/RingBuffer.tla) เป็น model ของ `rb.c` ตัว production (`RB_CACHE=1`)
หนึ่ง step = การแตะ shared state หนึ่งครั้งเหมือนในโค้ด C:

- Producer: `P_check` (อ่าน `head` ถ้า cache บอกว่าเต็ม) → `P_write` (เขียน slot) → `P_publish` (store `tail`)
- Consumer: `C_check` (อ่าน `tail` ถ้า cache บอกว่าว่าง) → `C_read` (อ่านทีละ slot สูงสุด B ช่อง) → `C_release` (store `head`)

Ghost variables สำหรับเช็ก: `unread[s]` (slot นี้มีของที่ยังไม่ถูกอ่าน) และ `out` (ลำดับของที่ consumer ได้รับ)

| Property | เขียนเป็น |
|---|---|
| `0 ≤ tail − head ≤ N` | invariant `Bounded` |
| ไม่อ่าน slot ที่ยังไม่ถูกเขียน | `assert unread[Slot(h+k)]` ใน `C_read` |
| ไม่เขียนทับ slot ที่ยังไม่ถูกอ่าน | `assert ~unread[Slot(t)]` ใน `P_write` |
| FIFO | invariant `FIFO == \A j: out[j] = j` |
| Liveness: producer หยุดแล้ว consumer อ่านจนหมด | `Drains == (pc["P"] = "Done") ~> (head = tail /\ Len(out) = K)` ใช้ `fair process` (weak fairness) |

### ผล TLC

```
none_small             N=2 K=6 B=2  expect=pass got=pass 840 distinct states found
none_large             N=4 K=9 B=3  expect=pass got=pass 4,278 distinct states found
no_full_check          N=2 K=4 B=2  expect=fail got=fail 61 distinct states found Error: The first argument of Assert evaluated to FALSE
publish_before_write   N=2 K=4 B=2  expect=fail got=fail 32 distinct states found Error: The first argument of Assert evaluated to FALSE
head_before_read       N=2 K=4 B=2  expect=fail got=fail 92 distinct states found Error: The first argument of Assert evaluated to FALSE
wait_full_batch        N=2 K=3 B=2  expect=fail got=fail 142 distinct states found Error: Temporal properties were violated.
ALL AS EXPECTED
```

`check.sh` ใช้ `-workers 1` ให้ BFS deterministic: รันกี่ครั้งก็ได้ counterexample เดิม (ที่สั้นที่สุด)

### บั๊กที่ใส่เองและ counterexample ที่ TLC เจอ

ใส่บั๊กได้ด้วย constant `Bug` โดยไม่ต้อง copy spec trace เต็มอยู่ใน `tla/out/<ชื่อ>.txt`
ข้างล่างย่อให้เหลือเฉพาะตัวแปรที่เปลี่ยน (N=2) เลข state ตรงกับในไฟล์ `n →` หมายถึง step ที่ทำต่อจาก state n แล้ว assert พัง

**1. `no_full_check`: ลบการเช็กว่า buffer เต็ม**
TLC หาเจอใน 11 states:

| state | action | ผล |
|---|---|---|
| 4–5 | P เขียน slot 0 แล้ว publish | `tail=1`, `unread=[T,F]` |
| 8–9 | P เขียน slot 1 แล้ว publish | `tail=2`, `unread=[T,T]` — ring เต็ม, consumer ยังไม่ได้ทำอะไรเลย (`head=0`) |
| 11 → | P ไม่เช็กว่าเต็ม ไปทำ `P_write` ของ item 3 → slot `2 % 2 = 0` | **Assertion failed (line 56)**: เขียนทับ slot 0 ที่ยังไม่ถูกอ่าน |

consumer แค่ช้าไป (ยังไม่ได้รัน step ไหนเลย) ก็พอแล้วที่จะทำให้ข้อมูลหาย
ถ้าเอา assert ออก invariant `Bounded` (`tail − head = 3 > N`) ก็จะจับได้ใน step ถัดไป

**2. `publish_before_write`: store `tail` ก่อนเขียน slot** (เท่ากับการสลับลำดับ ซึ่ง release store ป้องกันไว้)

| state | action | ผล |
|---|---|---|
| 4 | P store `tail=1` แต่ยังไม่เขียน slot 0 | `buf=[0,0]`, `unread=[F,F]` |
| 6 | C อ่าน `tail=1` เห็นว่ามีของ 1 ชิ้น | `tc=1`, `n=1` |
| 7 → | C ทำ `C_read` อ่าน slot 0 | **Assertion failed (line 89)**: อ่าน slot ที่ยังไม่ถูกเขียน (ได้ค่าขยะ `0`) |

**3. `head_before_read`: consumer store `head` ก่อนอ่าน slot จริง**

| state | action | ผล |
|---|---|---|
| 4–12 | P ใส่ 2 ชิ้นจน ring เต็ม, แล้ว C อ่าน `tail=2` | `unread=[T,T]`, `n=2` |
| 13 | C store `head=2` ก่อน (ยังไม่ได้อ่านอะไร) | `head=2`, `out=<<>>` |
| 14 | P cache บอกว่าเต็ม จึงอ่าน `head` ใหม่ได้ 2 เลยคิดว่าว่าง | `hc=2` |
| 14 → | P ทำ `P_write` เขียน slot 0 | **Assertion failed (line 56)**: เขียนทับของที่ C ยังอ่านไม่ถึง |

บั๊กนี้หาด้วย test ยาก เพราะต้องให้ producer เข้ามาแทรกตรงช่วงแคบ ๆ ระหว่าง store head กับ copy

**4. `wait_full_batch`: consumer ยอม pop ก็ต่อเมื่อได้ครบ batch B** (safety ผ่านหมด แต่ liveness พัง)
K=3, B=2: C ได้ item 1–2 ไปแล้ว พอ producer เป็น `Done` (`tail=3`, `head=2`) ก็เหลือ 1 ชิ้นซึ่งไม่ครบ B
TLC ตอบ `Temporal properties were violated` แล้วให้ lasso เป็น state 23 → 27 → **Back to state 23**:
consumer วน `C_check → C_early → C_read → C_release` ไปเรื่อย ๆ ด้วย `n=0` แต่ `head=2 ≠ tail=3` ตลอดไป
นี่คือเหตุผลที่ต้องใส่ weak fairness: ถ้าไม่มี fairness TLC จะเจอ counterexample ที่ "consumer ไม่ทำอะไรเลย"
ซึ่งไม่ได้บอกอะไรเกี่ยวกับ algorithm

### ข้อจำกัดของ model

- TLC เช็กแบบ interleaving ที่เป็น **sequentially consistent** แต่ไม่ได้เช็ก C11 memory model
  ส่วนที่เชื่อม model กับ C คือคู่ release/acquire ในตาราง memory ordering ข้างบน
  ซึ่งให้ happens-before ตรงกับลำดับ step ที่ model ใช้ (บั๊ก 2 กับ 3 คือสิ่งที่เกิดเมื่อลำดับนั้นหายไป)
  ฝั่ง C ใช้ ThreadSanitizer (`make tsan`) กับ stress test ช่วยเช็กเพิ่ม
- model ใช้ N, K, B ขนาดเล็ก (small-scope hypothesis) และไม่ได้ model การ overflow ของ `uint64_t`
  (มี unit test `test_u64_wrap` แทน)

## Benchmark

`bench/bench.c` ไฟล์เดียว คอมไพล์เป็น 6 binary โดยสลับ `-DRB_PAD=0|64|128` และ `-DRB_CACHE=0|1` ของ `rb.c` ตัวเดียวกัน:

| variant | layout | cached index |
|---|---|---|
| `mutex` | ring เดียวกัน แต่ทุก push/pop อยู่ใต้ `pthread_mutex` (baseline) | – |
| `nopad` | `tail`/`head`/cache อยู่ cache line เดียวกัน | ไม่ |
| `pad` | แยก line ด้วย `alignas(64)` | ไม่ |
| `nopad_cached` | line เดียวกัน | ใช่ |
| `cached` | แยก line ด้วย `alignas(64)` (= production `rb.c`) | ใช่ |
| `cached128` | แยกทีละ 128 byte (กัน adjacent-line prefetcher ที่ดึง line เป็นคู่) | ใช่ |

- **throughput**: producer push เร็วที่สุดที่ทำได้ 20M records, consumer `pop_batch(32)`, ใช้ median จาก 5 รอบ
- **latency**: producer ส่ง 1 record ทุก 2 µs (ring เกือบว่าง จึงวัด handoff latency ไม่ใช่ queueing delay)
  latency = `clock_gettime(MONOTONIC)` ตอน pop ลบ timestamp ตอน push, รายงาน p50/p99/p99.9 จาก 1M samples
- consumer เช็ก `seq` ทุก record ด้วย benchmark จึงเป็น FIFO test ไปในตัว
- **placement** ที่ `run.sh` หาเองจาก `/sys`:
  `same_cpu` (ทั้งคู่ CPU เดียวกัน), `smt_sibling` (core เดียวกันคนละ hyperthread),
  `cross_core` (คนละ core, L3 เดียวกัน), `cross_ccx` (คนละ L3 ถ้าเครื่องมี), `unpinned`
- ตอนรอ ใช้ `pause` แล้ว `sched_yield()` ทุก 1024 รอบ เพื่อให้ `same_cpu` ไม่ค้างทั้ง time slice

### ข้อควรระวังเรื่องสภาพแวดล้อม

- การ pin thread ใน WSL เป็นการ pin กับ **vCPU ไม่ใช่ core จริง** และ Hyper-V ย้าย vCPU ไปมาได้
  ฉะนั้นการเทียบ core เดียวกัน/ต่าง core/ต่าง CCX **ต้องไปทำบน Live USB** ไม่งั้นผลเชื่อไม่ได้
- ปรับความถี่ CPU จากใน WSL ไม่ได้ ให้ตั้ง power plan ของ Windows เป็น **Best performance** และเสียบสายชาร์จไว้
- p99.9 จะมี noise จาก Windows ปนมา ใช้ตอนพัฒนาได้ แต่**อย่าเอาไปเป็นตัวเลขสุดท้าย**
- `run.sh` พิมพ์คำเตือนเหล่านี้ให้เองเมื่อตรวจเจอว่ารันใน WSL
- เครื่องที่ใช้พัฒนาคือ Ryzen 7 6800HS (8 cores / 16 threads, **CCX เดียว** L3 16MB)
  จึงไม่มีผล `cross_ccx` ต้องใช้เครื่อง Zen 2/Zen 3 desktop ที่มีหลาย CCD หรือเครื่อง 2 sockets

### บน Live USB

```bash
sudo cpupower frequency-set -g performance   # ถ้ามี
make bench-bins && bench/run.sh | tee bench/results/baremetal.csv
```

### ผลบน WSL2 (ตัวเลขตอนพัฒนา ไม่ใช่ตัวเลขสุดท้าย)

Ryzen 7 6800HS, WSL2 (ไม่ได้ตรวจ power mode ตอนรัน), CAP=1024, BATCH=32, record 64 byte
CSV เต็ม: [bench/results/wsl-dev.csv](bench/results/wsl-dev.csv)
ในตารางนี้ `smt_sibling` กับ `cross_core` แทบไม่ต่างกัน ซึ่งตรงกับที่คาดว่า pin ใน WSL แล้วไม่ได้ core จริง

Throughput (M records/s, median 5 รอบ)

| variant | same_cpu | smt_sibling | cross_core | unpinned |
|---|---:|---:|---:|---:|
| `mutex` | 13.8 | 9.5 | 9.5 | 9.5 |
| `nopad` | 18.1 | 39.9 | 41.7 | 41.2 |
| `pad` | 17.9 | 33.0 | 30.3 | 31.4 |
| `nopad_cached` | 18.1 | 40.1 | 40.2 | 39.9 |
| `cached` | 18.2 | 30.2 | 29.8 | 30.9 |
| `cached128` | 18.1 | 32.6 | 33.1 | 35.5 |

Latency p50 / p99 / p99.9 (ns ถ้าไม่ระบุหน่วย, รวม overhead ของ `clock_gettime` ฝั่งละครั้งไปด้วย)

| variant | same_cpu | smt_sibling | cross_core | unpinned |
|---|---:|---:|---:|---:|
| `mutex` | 402.3 us / 1.9 ms / 2.0 ms | 633 / 2810 / 25.4 us | 632 / 5029 / 1.4 ms | 550 / 5512 / 35.1 us |
| `nopad` | 605.8 us / 1.9 ms / 2.1 ms | 138 / 3626 / 25.2 us | 132 / 3996 / 37.1 us | 135 / 4695 / 31.7 us |
| `pad` | 706.1 us / 1.9 ms / 2.0 ms | 122 / 3896 / 26.2 us | 121 / 2675 / 30.0 us | 124 / 1992 / 24.5 us |
| `nopad_cached` | 523.1 us / 1.8 ms / 4.0 ms | 141 / 4242 / 33.5 us | 141 / 4288 / 29.1 us | 141 / 2144 / 26.1 us |
| `cached` | 579.4 us / 1.7 ms / 2.1 ms | 134 / 1252 / 18.6 us | 139 / 12.8 us / 196.4 us | 136 / 2313 / 30.0 us |
| `cached128` | 734.2 us / 1.4 ms / 1.5 ms | 134 / 2107 / 35.3 us | 134 / 1835 / 61.1 us | 135 / 5741 / 45.7 us |

Sweep CAP × BATCH ที่ cross_core: [bench/results/wsl-sweep.txt](bench/results/wsl-sweep.txt)

### อ่านผลยังไง

- **lock-free ชนะ mutex ชัดเจน**: throughput 3–4 เท่า, p50 latency ราว 130 ns เทียบกับ 630 ns
- **`same_cpu` แย่ทุกตัว** (latency ระดับ ms): spin-wait บน CPU เดียวกันต้องรอ `sched_yield`/time slice
  ให้อีก thread ได้รัน ring buffer แบบ spin เหมาะกับ thread ที่อยู่คนละ CPU เท่านั้น
- **padding ไม่ได้ช่วยตามตำรา บนเครื่องนี้**: `nopad` (~40M) ชนะ `pad` (~30M) ทุก placement และทุกค่า CAP/BATCH ใน sweep
  เหตุผลที่น่าจะเป็น: ใน variant ที่ไม่มี cache ทั้งสองฝั่ง*ต้อง*อ่าน index ของอีกฝั่งทุกครั้งอยู่แล้ว
  นี่คือ true sharing ไม่ใช่ false sharing การแยก `head`/`tail` ไปคนละ line จึงทำให้ต้องย้าย 2 line ต่อการส่งต่อแทนที่จะเป็น 1 line
  แถม record 64 byte ทำให้ทุก record ต้องย้าย slot line ข้าม core อยู่แล้ว ต้นทุนของ index เลยเป็นส่วนน้อย
- **cached index ช่วยเฉพาะบาง regime**: ที่ CAP=64, BATCH=1 `cached` 45M และ `cached128` 51M ซึ่งเร็วที่สุดของทั้ง sweep
  แต่ที่ BATCH=32 consumer อ่าน `tail` แค่ครั้งละ batch อยู่แล้ว cache จึงแทบไม่ได้ลดอะไร
  และตอน ring เต็ม producer ก็ต้อง refresh `head` บ่อยอยู่ดี
- **128 vs 64**: `cached128` ดีกว่า `cached` นิดหน่อยในหลายจุด ตรงกับสมมติฐานเรื่อง adjacent-line prefetcher
  ที่ดึง line เป็นคู่ 128 byte (`head_cache` อยู่ line 2 กับ `head` อยู่ line 3 ซึ่งเป็นคู่เดียวกัน)
  แต่ความต่างยังอยู่ในระดับ noise ของ WSL
- **p99.9** ทุกตัวอยู่ที่หลายสิบ µs ถึงหลายร้อย µs นี่คือ noise จาก Windows/Hyper-V ห้ามเอาไปสรุป

สิ่งที่ต้องทำต่อบน Live USB: รัน `bench/run.sh` ใหม่ทั้งชุด แล้วใช้ `perf c2c record` ยืนยันว่า line ไหนเด้งจริง
ก่อนจะสรุปเรื่อง padding/caching ถ้าบน bare metal `nopad` ยังชนะอยู่ ก็แปลว่าสำหรับ record 64 byte
ควรเก็บ `tail`/`head` ไว้ line เดียวกันแต่แยก field ที่เป็น private (`head_cache`/`tail_cache`) ออกไป

## ข้อจำกัดที่รู้อยู่

- ถ้า collector restart มันจะ `shm_unlink` แล้วสร้าง segment ใหม่ แต่ exporter ยังถือ mapping เก่าอยู่
  ต้อง restart exporter ตาม (shortcut: ถ้าจะใช้จริงให้ใส่ generation counter ใน header แล้วให้ exporter re-attach)
- exporter `sleep(100µs)` เมื่อ ring ว่าง ประหยัด CPU แลกกับ latency ซึ่งรับได้สำหรับ telemetry
- SPSC เท่านั้น ถ้าใช้ producer หรือ consumer มากกว่า 1 ตัวจะพังทันที (มีคนเขียน `tail`/`head` หลายคน)
