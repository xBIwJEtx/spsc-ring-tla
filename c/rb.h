/* SPSC lock-free ring buffer over shared memory.
 * One producer, one consumer. Capacity is a power of two.
 * head/tail are uint64_t counters that only increase; slot = index & mask.
 * This is the single implementation: collector, tests, bench and the Go
 * exporter (via cgo) all compile this code. tla/RingBuffer.tla models it. */
#ifndef RB_H
#define RB_H

#include <stddef.h>
#include <stdint.h>

/* Fixed-size record: 64 bytes = one cache line. */
typedef struct {
    uint64_t seq;   /* producer sequence number (gaps = drops) */
    uint64_t ts_ns; /* CLOCK_MONOTONIC at push time */
    uint64_t v[6];  /* payload */
} rb_rec_t;

typedef struct rb rb_t; /* opaque: layout lives in rb.c */

/* Bytes needed for a ring of `cap` records (header + slots). */
size_t rb_bytes(uint64_t cap);

/* Initialise in caller memory (64-byte aligned, rb_bytes(cap) long).
 * Returns 0, or -1 if cap is not a power of two >= 2. */
int rb_init(rb_t *rb, uint64_t cap);

/* Producer only. Returns 0 on success, -1 if full (record not stored). */
int rb_push(rb_t *rb, const rb_rec_t *r);

/* Consumer only. Copies up to `max` records into `out`, oldest first.
 * Returns how many were copied (0 if empty). */
size_t rb_pop_batch(rb_t *rb, rb_rec_t *out, size_t max);

/* Shared memory (POSIX shm). create: replaces any old segment of that name.
 * open: returns NULL if missing, not yet initialised, or layout mismatch. */
rb_t *rb_shm_create(const char *name, uint64_t cap);
rb_t *rb_shm_open(const char *name);

#endif
