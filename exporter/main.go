// Exporter: the consumer process. Attaches to the collector's shm ring,
// drains it with rb_pop_batch (one cgo call per batch, not per record),
// checks seq order, and serves Prometheus-style text on /metrics.
package main

/*
#cgo CFLAGS: -O2 -I${SRCDIR}/../c
#include "rb.h"
*/
import "C"

import (
	"flag"
	"fmt"
	"log"
	"net/http"
	"sync/atomic"
	"time"
	"unsafe"
)

const batch = 256

var (
	received, dropped, reordered atomic.Uint64
	last                         [6]atomic.Uint64
)

func main() {
	shm := flag.String("shm", "/rb_demo", "shared memory name used by the collector")
	listen := flag.String("listen", ":9101", "address for /metrics")
	flag.Parse()

	cname := C.CString(*shm)
	var rb *C.rb_t
	for rb = C.rb_shm_open(cname); rb == nil; rb = C.rb_shm_open(cname) {
		log.Printf("waiting for collector shm %s", *shm)
		time.Sleep(time.Second)
	}
	log.Printf("attached to %s, metrics on %s/metrics", *shm, *listen)

	http.HandleFunc("/metrics", func(w http.ResponseWriter, _ *http.Request) {
		fmt.Fprintf(w, "rb_records_received_total %d\n", received.Load())
		fmt.Fprintf(w, "rb_records_dropped_total %d\n", dropped.Load())
		fmt.Fprintf(w, "rb_records_reordered_total %d\n", reordered.Load())
		for i := range last {
			fmt.Fprintf(w, "rb_last_value{field=\"%d\"} %d\n", i, last[i].Load())
		}
	})
	go func() { log.Fatal(http.ListenAndServe(*listen, nil)) }()
	go func() {
		for prev := uint64(0); ; {
			time.Sleep(time.Second)
			r := received.Load()
			log.Printf("rate=%d/s received=%d dropped=%d reordered=%d", r-prev, r, dropped.Load(), reordered.Load())
			prev = r
		}
	}()

	buf := make([]C.rb_rec_t, batch)
	next := uint64(0) // expected seq
	for {
		n := int(C.rb_pop_batch(rb, (*C.rb_rec_t)(unsafe.Pointer(&buf[0])), batch))
		if n == 0 {
			time.Sleep(100 * time.Microsecond) // exporter is not latency critical
			continue
		}
		for _, r := range buf[:n] {
			seq := uint64(r.seq)
			switch {
			case seq < next: // FIFO violation: must never happen
				reordered.Add(1)
			case seq > next: // producer dropped seq..next-1 because the ring was full
				dropped.Add(seq - next)
			}
			if seq >= next {
				next = seq + 1
			}
		}
		for i := range last {
			last[i].Store(uint64(buf[n-1].v[i]))
		}
		received.Add(uint64(n))
	}
}
