/* Collector: the producer process. Creates the shm ring and pushes records.
 * Usage: collector [shm_name] [synth|procstat] [rate_per_sec]
 *   synth    : synthetic events, rate 0 = as fast as possible
 *   procstat : samples the aggregate "cpu" line of /proc/stat
 * When the ring is full the record is dropped (telemetry must not block);
 * seq still advances, so the consumer sees drops as gaps in seq. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>

#include "rb.h"

#define CAP 4096

static volatile sig_atomic_t g_stop;
static void on_signal(int s) { (void)s; g_stop = 1; }

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void read_procstat(uint64_t v[6]) {
    memset(v, 0, 6 * sizeof v[0]);
    FILE *f = fopen("/proc/stat", "r");
    if (!f) return;
    /* cpu  user nice system idle iowait irq ... (USER_HZ ticks) */
    if (fscanf(f, "cpu %lu %lu %lu %lu %lu %lu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
        memset(v, 0, 6 * sizeof v[0]);
    fclose(f);
}

int main(int argc, char **argv) {
    const char *name = argc > 1 ? argv[1] : "/rb_demo";
    int procstat = argc > 2 && strcmp(argv[2], "procstat") == 0;
    long rate = argc > 3 ? atol(argv[3]) : (procstat ? 10 : 1000000);

    rb_t *rb = rb_shm_create(name, CAP);
    if (!rb) { perror("rb_shm_create"); return 1; }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    fprintf(stderr, "collector: shm=%s mode=%s rate=%ld/s cap=%d\n", name,
            procstat ? "procstat" : "synth", rate, CAP);

    /* Pace in 1 ms ticks: push rate/1000 records per tick (at least 1 tick apart for low rates). */
    uint64_t seq = 0, pushed = 0, dropped = 0;
    uint64_t tick_ns = rate > 0 && rate < 1000 ? 1000000000ull / (uint64_t)rate : 1000000ull;
    uint64_t per_tick = rate >= 1000 ? (uint64_t)rate / 1000 : 1;
    uint64_t next = now_ns(), report = next + 1000000000ull;
    while (!g_stop) {
        for (uint64_t i = 0; i < per_tick || rate == 0; i++) {
            rb_rec_t r = {.seq = seq++, .ts_ns = now_ns()};
            if (procstat) read_procstat(r.v);
            else r.v[0] = r.seq * 2654435761u; /* some payload */
            if (rb_push(rb, &r) == 0) pushed++;
            else dropped++;
            if (rate == 0 && (seq & 0xfffff) == 0) break; /* let the reporter run */
        }
        uint64_t t = now_ns();
        if (t >= report) {
            fprintf(stderr, "collector: pushed=%lu dropped=%lu\n", pushed, dropped);
            report += 1000000000ull;
        }
        if (rate > 0) {
            next += tick_ns;
            struct timespec ts = {.tv_sec = next / 1000000000ull, .tv_nsec = next % 1000000000ull};
            clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
        }
    }
    fprintf(stderr, "collector: done pushed=%lu dropped=%lu\n", pushed, dropped);
    shm_unlink(name);
    return 0;
}
