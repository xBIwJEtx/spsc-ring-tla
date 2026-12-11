/* Tests for rb.c. Usage: test_rb [stress_items]
 * Single-threaded edge cases, a 2-thread stress test with a tiny ring
 * (maximum full/empty contention), and a 2-process shared-memory test. */
#define _GNU_SOURCE
#include "rb.c"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>

#define CHECK(c)                                                                 \
    do {                                                                         \
        if (!(c)) {                                                              \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
            exit(1);                                                             \
        }                                                                        \
    } while (0)

static rb_t *new_rb(uint64_t cap) {
    rb_t *rb = aligned_alloc(64, (rb_bytes(cap) + 63) & ~(size_t)63);
    CHECK(rb && rb_init(rb, cap) == 0);
    return rb;
}

static int push_seq(rb_t *rb, uint64_t seq) {
    rb_rec_t r = {.seq = seq};
    return rb_push(rb, &r);
}

static void test_init(void) {
    rb_t *rb = new_rb(2);
    CHECK(rb_init(rb, 0) == -1);
    CHECK(rb_init(rb, 1) == -1);
    CHECK(rb_init(rb, 3) == -1);
    CHECK(rb_init(rb, 6) == -1);
    free(rb);
}

static void test_full_empty_fifo(void) {
    rb_t *rb = new_rb(8);
    rb_rec_t out[16];
    CHECK(rb_pop_batch(rb, out, 16) == 0);
    for (uint64_t i = 0; i < 8; i++) CHECK(push_seq(rb, i) == 0);
    CHECK(push_seq(rb, 99) == -1); /* full */
    CHECK(rb_pop_batch(rb, out, 3) == 3);
    for (uint64_t i = 0; i < 3; i++) CHECK(out[i].seq == i);
    for (uint64_t i = 8; i < 11; i++) CHECK(push_seq(rb, i) == 0);
    CHECK(push_seq(rb, 99) == -1);
    /* Consumer re-reads tail only when its cached tail says empty,
     * so the first batch sees the 5 it already knew about, then the 3 new. */
    CHECK(rb_pop_batch(rb, out, 16) == 5);
    for (uint64_t i = 0; i < 5; i++) CHECK(out[i].seq == i + 3);
    CHECK(rb_pop_batch(rb, out, 16) == 3);
    for (uint64_t i = 0; i < 3; i++) CHECK(out[i].seq == i + 8);
    CHECK(rb_pop_batch(rb, out, 16) == 0);
    free(rb);
}

/* head/tail start just below 2^64 so the counters overflow mid-test. */
static void test_u64_wrap(void) {
    rb_t *rb = new_rb(4);
    uint64_t start = UINT64_MAX - 5;
    rb->head = rb->tail = start;
    rb->head_cache = rb->tail_cache = start;
    rb_rec_t out[4];
    uint64_t next_in = 0, next_out = 0;
    for (int round = 0; round < 20; round++) {
        while (push_seq(rb, next_in) == 0) next_in++;
        CHECK(next_in - next_out == 4); /* full at exactly cap */
        size_t n = rb_pop_batch(rb, out, 3); /* 3 or fewer: cached tail */
        CHECK(n >= 1 && n <= 3);
        for (size_t i = 0; i < n; i++) CHECK(out[i].seq == next_out++);
    }
    CHECK(rb->tail < start); /* really wrapped */
    free(rb);
}

static uint64_t g_items;

static void *producer(void *arg) {
    rb_t *rb = arg;
    for (uint64_t i = 0; i < g_items;)
        if (push_seq(rb, i) == 0) i++;
    return NULL;
}

static void test_threads(void) {
    rb_t *rb = new_rb(4);
    pthread_t th;
    CHECK(pthread_create(&th, NULL, producer, rb) == 0);
    rb_rec_t out[3];
    for (uint64_t expect = 0; expect < g_items;) {
        size_t n = rb_pop_batch(rb, out, 3);
        for (size_t i = 0; i < n; i++) CHECK(out[i].seq == expect++);
    }
    pthread_join(th, NULL);
    CHECK(rb_pop_batch(rb, out, 3) == 0);
    free(rb);
}

static void test_shm_processes(void) {
    const char *name = "/rb_test_shm";
    rb_t *rb = rb_shm_create(name, 16);
    CHECK(rb != NULL);
    CHECK(rb_shm_open("/rb_test_missing") == NULL);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) { /* child = consumer, attaches by name like the exporter */
        rb_t *c = rb_shm_open(name);
        if (!c) _exit(2);
        rb_rec_t out[5];
        for (uint64_t expect = 0; expect < g_items;) {
            size_t n = rb_pop_batch(c, out, 5);
            for (size_t i = 0; i < n; i++)
                if (out[i].seq != expect++) _exit(3);
        }
        _exit(0);
    }
    for (uint64_t i = 0; i < g_items;)
        if (push_seq(rb, i) == 0) i++;
    int st;
    CHECK(waitpid(pid, &st, 0) == pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    shm_unlink(name);
}

int main(int argc, char **argv) {
    g_items = argc > 1 ? strtoull(argv[1], NULL, 10) : 20000000;
    test_init();
    test_full_empty_fifo();
    test_u64_wrap();
    test_threads();
    test_shm_processes();
    printf("ok: all tests passed (stress items=%llu)\n", (unsigned long long)g_items);
    return 0;
}
