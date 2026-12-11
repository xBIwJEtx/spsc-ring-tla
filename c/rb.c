/* SPSC ring buffer. See rb.h and tla/RingBuffer.tla.
 *
 * Compile-time switches (used by the benchmark; production = defaults):
 *   RB_PAD   64: head and tail on separate cache lines (alignas 64)
 *            128: separate 128-byte blocks (beats the adjacent-line prefetcher)
 *            0: everything packed into one line (shows false sharing)
 *   RB_CACHE 1: producer caches head, consumer caches tail; the shared
 *               index is re-read only when the cached one says full/empty
 *            0: read the other side's index on every call
 *
 * Memory ordering:
 *   producer: write slot, then store tail (release)
 *   consumer: load tail (acquire), then read slot
 *   consumer: read slot, then store head (release)
 *   producer: load head (acquire), then overwrite slot
 */
#include "rb.h"

#include <fcntl.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef RB_PAD
#define RB_PAD 64
#endif
#ifndef RB_CACHE
#define RB_CACHE 1
#endif

#if RB_PAD
#define RB_LINE _Alignas(RB_PAD)
#else
#define RB_LINE
#endif

_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2, "need lock-free 64-bit atomics for shm");
_Static_assert(sizeof(rb_rec_t) == 64, "record must be one cache line");

/* Magic encodes the layout so a mismatched build refuses to attach. */
#define RB_MAGIC (0x5242554646000000ull | (RB_PAD << 1) | RB_CACHE)

struct rb {
    _Atomic uint64_t magic; /* stored last by init (release) */
    uint64_t cap, mask;     /* read-only after init */

    RB_LINE _Atomic uint64_t tail; /* written by producer */
    RB_LINE uint64_t head_cache;   /* producer-private */
    RB_LINE _Atomic uint64_t head; /* written by consumer */
    RB_LINE uint64_t tail_cache;   /* consumer-private */

    _Alignas(RB_PAD > 64 ? RB_PAD : 64) rb_rec_t slots[]; /* always line-aligned, in every variant */
};

size_t rb_bytes(uint64_t cap) { return sizeof(struct rb) + cap * sizeof(rb_rec_t); }

int rb_init(rb_t *rb, uint64_t cap) {
    if (cap < 2 || (cap & (cap - 1)) != 0) return -1;
    memset(rb, 0, sizeof *rb);
    rb->cap = cap;
    rb->mask = cap - 1;
    atomic_store_explicit(&rb->magic, RB_MAGIC, memory_order_release);
    return 0;
}

int rb_push(rb_t *rb, const rb_rec_t *r) {
    uint64_t t = atomic_load_explicit(&rb->tail, memory_order_relaxed); /* own index */
#if RB_CACHE
    if (t - rb->head_cache >= rb->cap) {
        rb->head_cache = atomic_load_explicit(&rb->head, memory_order_acquire);
        if (t - rb->head_cache >= rb->cap) return -1;
    }
#else
    if (t - atomic_load_explicit(&rb->head, memory_order_acquire) >= rb->cap) return -1;
#endif
    rb->slots[t & rb->mask] = *r;
    atomic_store_explicit(&rb->tail, t + 1, memory_order_release);
    return 0;
}

size_t rb_pop_batch(rb_t *rb, rb_rec_t *out, size_t max) {
    uint64_t h = atomic_load_explicit(&rb->head, memory_order_relaxed); /* own index */
#if RB_CACHE
    uint64_t avail = rb->tail_cache - h;
    if (avail == 0) {
        rb->tail_cache = atomic_load_explicit(&rb->tail, memory_order_acquire);
        avail = rb->tail_cache - h;
    }
#else
    uint64_t avail = atomic_load_explicit(&rb->tail, memory_order_acquire) - h;
#endif
    size_t n = avail < max ? (size_t)avail : max;
    for (size_t i = 0; i < n; i++) out[i] = rb->slots[(h + i) & rb->mask];
    if (n) atomic_store_explicit(&rb->head, h + n, memory_order_release);
    return n;
}

rb_t *rb_shm_create(const char *name, uint64_t cap) {
    size_t sz = rb_bytes(cap);
    shm_unlink(name);
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) return NULL;
    if (ftruncate(fd, (off_t)sz) != 0) { close(fd); return NULL; }
    void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return NULL;
    if (rb_init(p, cap) != 0) { munmap(p, sz); return NULL; }
    return p;
}

rb_t *rb_shm_open(const char *name) {
    int fd = shm_open(name, O_RDWR, 0);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(struct rb)) { close(fd); return NULL; }
    size_t sz = (size_t)st.st_size;
    rb_t *rb = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (rb == MAP_FAILED) return NULL;
    /* Segment comes from another process: validate before trusting cap/mask. */
    int ok = atomic_load_explicit(&rb->magic, memory_order_acquire) == RB_MAGIC; /* before cap */
    uint64_t cap = rb->cap;
    if (!ok || cap < 2 || (cap & (cap - 1)) != 0 || rb->mask != cap - 1 || rb_bytes(cap) != sz) {
        munmap(rb, sz);
        return NULL;
    }
    return rb;
}
