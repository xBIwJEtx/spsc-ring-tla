/* SPSC benchmark. One binary per variant (see Makefile):
 *   bench_mutex   : same ring, every push/pop under a pthread mutex (baseline)
 *   bench_nopad   : lock-free, head/tail on one cache line, no index cache
 *   bench_pad     : lock-free, head/tail on separate lines (alignas 64), no cache
 *   bench_nopad_cached : lock-free, cached indices, but all on one cache line
 *   bench_cached  : lock-free, separate lines + cached indices (= production rb.c)
 *   bench_cached128 : as cached, but 128-byte separation (adjacent-line prefetcher)
 *
 * Usage: bench <prod_cpu> <cons_cpu> <tput|lat>      (cpu -1 = not pinned)
 * Env:   ITEMS (tput, default 20000000)  LAT_ITEMS (default 1000000)
 *        CAP (default 1024)  BATCH (default 32)  REPS (tput, default 5)
 *        PACE_NS (lat: producer sends one record every PACE_NS, default 2000)
 * Output (CSV): mode,ops_per_sec,p50_ns,p99_ns,p999_ns
 *   tput: median ops/s over REPS runs, producer pushes as fast as it can
 *   lat : one-way latency push->pop of paced records (queue mostly empty,
 *         so this is handoff latency, not queueing delay) */
#define _GNU_SOURCE
#include <immintrin.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef BENCH_MUTEX
#include "rb.h"
typedef struct {
    pthread_mutex_t mu;
    uint64_t head, tail, cap, mask;
    rb_rec_t *slots;
} q_t;
static q_t *q_new(uint64_t cap) {
    q_t *q = calloc(1, sizeof *q);
    pthread_mutex_init(&q->mu, NULL);
    q->cap = cap, q->mask = cap - 1;
    q->slots = aligned_alloc(64, cap * sizeof(rb_rec_t));
    return q;
}
static int q_push(q_t *q, const rb_rec_t *r) {
    pthread_mutex_lock(&q->mu);
    int full = q->tail - q->head == q->cap;
    if (!full) q->slots[q->tail++ & q->mask] = *r;
    pthread_mutex_unlock(&q->mu);
    return full ? -1 : 0;
}
static size_t q_pop(q_t *q, rb_rec_t *out, size_t max) {
    pthread_mutex_lock(&q->mu);
    uint64_t avail = q->tail - q->head;
    size_t n = avail < max ? (size_t)avail : max;
    for (size_t i = 0; i < n; i++) out[i] = q->slots[(q->head + i) & q->mask];
    q->head += n;
    pthread_mutex_unlock(&q->mu);
    return n;
}
#else
#include "rb.c"
typedef rb_t q_t;
static q_t *q_new(uint64_t cap) {
    rb_t *rb = aligned_alloc(64, (rb_bytes(cap) + 63) & ~(size_t)63);
    rb_init(rb, cap);
    return rb;
}
#define q_push rb_push
#define q_pop rb_pop_batch
#endif

#define MAX_BATCH 256

typedef struct {
    q_t *q;
    int cpu, lat;
    uint64_t items, pace_ns;
    size_t batch;
    uint64_t *lat_ns; /* consumer fills, one per record */
} arg_t;

static atomic_int g_go;

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Spin, but yield now and then so both threads on one CPU still progress. */
static inline void backoff(unsigned *spins) {
    if (++*spins < 1024) _mm_pause();
    else *spins = 0, sched_yield();
}

static void pin(int cpu) {
    if (cpu < 0) return;
    cpu_set_t s;
    CPU_ZERO(&s);
    CPU_SET(cpu, &s);
    if (pthread_setaffinity_np(pthread_self(), sizeof s, &s) != 0) {
        fprintf(stderr, "cannot pin to cpu %d\n", cpu);
        exit(2);
    }
}

static void *producer(void *p) {
    arg_t *a = p;
    pin(a->cpu);
    while (!atomic_load(&g_go)) _mm_pause();
    uint64_t next = now_ns();
    for (uint64_t i = 0; i < a->items; i++) {
        rb_rec_t r = {.seq = i};
        unsigned s = 0;
        if (a->lat) {
            next += a->pace_ns;
            while (now_ns() < next) backoff(&s);
            r.ts_ns = now_ns();
        }
        while (q_push(a->q, &r) != 0) backoff(&s);
    }
    return NULL;
}

static void *consumer(void *p) {
    arg_t *a = p;
    pin(a->cpu);
    rb_rec_t buf[MAX_BATCH];
    while (!atomic_load(&g_go)) _mm_pause();
    unsigned s = 0;
    for (uint64_t expect = 0; expect < a->items;) {
        size_t n = q_pop(a->q, buf, a->batch);
        if (n == 0) { backoff(&s); continue; }
        uint64_t t = a->lat ? now_ns() : 0;
        for (size_t j = 0; j < n; j++, expect++) {
            if (buf[j].seq != expect) { /* the benchmark doubles as a FIFO check */
                fprintf(stderr, "FIFO violation: got %lu want %lu\n", buf[j].seq, expect);
                exit(3);
            }
            if (a->lat) a->lat_ns[expect] = t - buf[j].ts_ns;
        }
    }
    return NULL;
}

static double run_once(arg_t *pa, arg_t *ca) {
    pthread_t tp, tc;
    atomic_store(&g_go, 0);
    pthread_create(&tc, NULL, consumer, ca);
    pthread_create(&tp, NULL, producer, pa);
    struct timespec settle = {0, 20000000}; /* let both threads pin and spin */
    nanosleep(&settle, NULL);
    uint64_t t0 = now_ns();
    atomic_store(&g_go, 1);
    pthread_join(tp, NULL);
    pthread_join(tc, NULL);
    return (double)pa->items * 1e9 / (double)(now_ns() - t0);
}

static uint64_t env_u64(const char *k, uint64_t def) {
    const char *v = getenv(k);
    return v ? strtoull(v, NULL, 10) : def;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static int cmp_dbl(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s <prod_cpu> <cons_cpu> <tput|lat>\n", argv[0]);
        return 2;
    }
    int lat = strcmp(argv[3], "lat") == 0;
    uint64_t cap = env_u64("CAP", 1024);
    size_t batch = env_u64("BATCH", 32);
    if (batch < 1 || batch > MAX_BATCH || cap < 2 || (cap & (cap - 1))) {
        fprintf(stderr, "need 1<=BATCH<=%d and CAP a power of two\n", MAX_BATCH);
        return 2;
    }
    uint64_t items = lat ? env_u64("LAT_ITEMS", 1000000) : env_u64("ITEMS", 20000000);
    int reps = lat ? 1 : (int)env_u64("REPS", 5);
    if (reps < 1) reps = 1;

    arg_t pa = {.cpu = atoi(argv[1]), .lat = lat, .items = items, .pace_ns = env_u64("PACE_NS", 2000)};
    arg_t ca = {.cpu = atoi(argv[2]), .lat = lat, .items = items, .batch = batch};
    if (lat) ca.lat_ns = malloc(items * sizeof(uint64_t));

    double ops[64];
    if (reps > 64) reps = 64;
    for (int r = 0; r < reps; r++) {
        pa.q = ca.q = q_new(cap); /* fresh ring per rep; leaked, process is short-lived */
        ops[r] = run_once(&pa, &ca);
    }
    if (!lat) {
        qsort(ops, reps, sizeof ops[0], cmp_dbl);
        printf("tput,%.0f,,,\n", ops[reps / 2]);
    } else {
        qsort(ca.lat_ns, items, sizeof(uint64_t), cmp_u64);
#define PCT(p) ca.lat_ns[(size_t)((p) * (double)(items - 1))]
        printf("lat,,%lu,%lu,%lu\n", PCT(0.50), PCT(0.99), PCT(0.999));
    }
    return 0;
}
