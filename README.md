# logagent — Multithreaded Log Ingest Agent (C11)

A zero-copy, lock-free log aggregation agent. Reads log files, collapses each
message to its normalised **shape**, and reports the shapes by volume with level
breakdowns and latency percentiles.

**8.3M lines/s, 1.11 GiB/s** on an 8-core M-series laptop. Clean under
AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer.

```
$ make run

════════════════════════════════════════════════════════════════════════════════════
 LOG INGEST REPORT
════════════════════════════════════════════════════════════════════════════════════
 input      : 200000 lines, 27.51 MiB
 parsed     : 200000 (100.0%), skipped 0
 elapsed    : 0.036 s
 throughput : 5589402 lines/s, 768.78 MiB/s
 distinct   : 42 message shapes, 5 services

────────────────────────────────────────────────────────────────────────────────────
 TOP MESSAGE SHAPES
────────────────────────────────────────────────────────────────────────────────────
      COUNT  SHARE  SHAPE                                              LEVELS
      60686  30.3%  charge authorised order_id=# customer=#            INFO=60686 | avg 54ms
      12108   6.1%  session # refreshed for user #                     INFO=12108 | avg 54ms
      10147   5.1%  Connection is not available, pool exhausted act... WARN=10147 | avg 54ms
       6116   3.1%  connection refused from # port #                   ERROR=6116 | avg 52ms
       5149   2.6%  timeout calling user # from # after #ms            ERROR=5149 | avg 55ms

────────────────────────────────────────────────────────────────────────────────────
 LATENCY (200000 samples)
────────────────────────────────────────────────────────────────────────────────────
 min 1ms   mean 54.2ms   p50 29ms   p90 123ms   p99 383ms   max 3672ms
```

## The idea

A production fleet emits millions of lines an hour and perhaps two thousand distinct
*shapes*. Shipping the lines costs bandwidth and storage; shipping the shapes costs
neither and answers the same questions. So this runs next to the application and sends
counts, not text — 200,000 lines in, 42 rows out.

That reduction is why the parser turns

```
timeout calling user 8842 from 10.0.3.14 after 1500ms
```

into

```
timeout calling user # from # after #ms
```

## Build and run

```bash
make          # build/logagent
make test     # 29 unit tests
make check    # tests under ASan+UBSan and TSan
make run      # generate a sample log and analyse it
make bench    # throughput across 1/2/4/8 threads
```

No dependencies beyond a C11 compiler, pthreads, and Python 3 for the sample generator.
`-Wall -Wextra -Werror -Wconversion -Wshadow` is on by default.

## Architecture

```
  ┌────────────┐   line_t slices (zero copy, straight into the mmap)
  │   reader   │──┬──► ring[0] ──► worker 0 ──► arena / hashmap / histogram
  │  mmap +    │  ├──► ring[1] ──► worker 1 ──► arena / hashmap / histogram
  │  split     │  └──► ring[N] ──► worker N ──► arena / hashmap / histogram
  └────────────┘                                        │
                                                        ▼
                                            merge once, after the joins
```

Three decisions, and each one forces the next:

**One ring per worker.** Every queue then has exactly one producer and one consumer —
the only case where a ring buffer can be lock-free with nothing but two atomic counters.
A single shared MPMC queue would put every worker on the same cache line and the same
lock, and at these rates that lock *is* the program.

**Thread-local aggregation, merged once.** Workers share nothing on the hot path: no
atomics, no false sharing, no lock. The merge is O(distinct shapes) — thousands, not
millions. Map-reduce, in one process.

**Zero copy until normalisation.** The reader hands out pointers into the mapping. The
only bytes ever copied are the normalised shape keys, which are new bytes that have to
be materialised anyway.

## Scaling

```
$ make bench
input: 275M
threads=1  throughput : 2274262 lines/s, 312.85 MiB/s
threads=2  throughput : 4781120 lines/s, 657.71 MiB/s
threads=4  throughput : 7951654 lines/s, 1.07 GiB/s
threads=8  throughput : 8288919 lines/s, 1.11 GiB/s
```

Near-linear to 4 threads, then the single reader becomes the bottleneck — it is
page-faulting through the mapping and can only hand out lines so fast. That is the
expected shape for this design, and the `producer stalls` counter in `--verbose` tells
you which side is limiting on your hardware.

## The parts worth reading

**[`spsc_ring.h`](src/spsc_ring.h)** — the memory ordering is the whole thing:

```c
producer: writes slot, then RELEASE-stores tail
consumer: ACQUIRE-loads tail, then reads slot
```

That release/acquire pair on `tail` is what publishes the slot write; the same pairing
on `head` publishes the slot becoming free. Each side loads *its own* counter relaxed,
because nobody else writes it. `head` and `tail` are `_Alignas(64)` on separate cache
lines — without that padding the two threads ping-pong one line between cores and
throughput roughly halves. Counters are free-running and never wrapped: unsigned
overflow is defined in C and `tail - head` stays correct across it, so "full or empty?"
needs no spare slot and no flag.

**[`hashmap.c`](src/hashmap.c)** — open addressing with linear probing, because the hot
operation is looking up a key that is already there (a few thousand shapes repeating
millions of times) and linear probing keeps that inside one or two cache lines. A
chained map costs a pointer chase to a randomly-placed node on every probe, and the
cache misses dominate everything else the program does. The hash is cached per entry, so
resize never rehashes and a probe rejects a mismatch without touching the key's memory.
FNV-1a gets a final `hash ^= hash >> 32` mix — FNV leaves weak entropy in the low bits,
and the low bits are exactly what the bitmask index uses.

**[`arena.c`](src/arena.c)** — millions of tiny identically-lived allocations is the
workload malloc is worst at. A bump pointer is one increment; nothing is freed
individually, and the whole arena goes at the end, which is precisely the lifetime these
keys have. One arena per worker means allocation needs no synchronisation at all.

**[`histogram.c`](src/histogram.c)** — HdrHistogram in miniature. An exact p99 needs
every sample kept and sorted, which is unbounded memory on an unbounded stream. Bucketing
by magnitude and sub-dividing linearly gives bounded relative error in a fixed 4 KiB,
O(1) recording, and merge-by-addition. `histogram_quantile` returns a bucket's upper
bound clamped to the true max — a reported p99 is never lower than the real one.

**[`parser.c`](src/parser.c)** — normalisation order matters. UUIDs and IPv4 are matched
before the generic number rule, which would otherwise chew a UUID into six separate
placeholders. Adjacent placeholders collapse, so `"retry 1 2 3 done"` and
`"retry 9 8 done"` are one shape rather than two. Short hex is a word (`cafe`), long hex
is an id.

## Two bugs the tooling caught, and what changed

Both of these are in the code's history because they are the kind of thing that does not
show up in a passing test run.

**Use-after-unmap.** The reader originally `munmap`'d each file as soon as it finished
reading it. But `line_t` holds *borrowed* pointers into that mapping — that is the whole
point of the zero-copy design — so workers still draining their rings were reading memory
that had just been torn out from under them. With one small file the reader usually
finishes last and nothing looks wrong; under load, or at a different optimisation level,
it segfaults. ASan found it on the first run. Mappings now live until after the joins
([`agent.c`](src/agent.c)).

**No header dependencies in the Makefile.** Adding a field to `struct hashmap` recompiled
only the two `.c` files I had edited. Everything else kept its stale object file, compiled
against the old struct layout — so the halves of the program disagreed about where fields
lived and it aborted with no message at all. `-MMD -MP` now generates a `.d` per object,
and touching a header rebuilds every translation unit that includes it.

## Tests

29 tests, no framework — a handful of macros is enough for C, and a dependency-free test
binary still builds in five years.

```
$ make check
29 tests, 0 failed     # plain
29 tests, 0 failed     # AddressSanitizer + UndefinedBehaviorSanitizer
29 tests, 0 failed     # ThreadSanitizer
all sanitizer runs clean
```

The threaded ring test is meaningless without TSan: a data race in a lock-free structure
passes an ordinary run every single time, right up until it doesn't. It pushes 200,000
items through a 64-slot ring so the producer hits "full" constantly and the two threads
genuinely interleave, then asserts every item arrived exactly once in order.

Others worth noting: the ring's counter wraparound (1000 push/pop cycles through a 4-slot
ring), key prefixes (`"ab"` must not match `"abc"` — keys are pointer+length),
hashmap merge taking *extremes* not sums for first/last timestamps, normalisation
truncating without overflowing (ASan turns any off-by-one into a hard failure), and a
histogram test asserting that p99 surfaces a tail the mean hides.

## Layout

```
src/
  spsc_ring.{h,c}   lock-free SPSC ring, C11 atomics
  arena.{h,c}       bump allocator
  hashmap.{h,c}     open addressing, FNV-1a, cached hashes
  parser.{h,c}      logfmt parsing + shape normalisation
  histogram.{h,c}   log-linear latency histogram
  agent.{h,c}       mmap reader, worker threads, merge
  main.c            CLI, signal handling, report
tests/test_all.c
tools/generate_log.py
Makefile
```

## Deliberate limits

- **One reader thread.** Parallel readers would need either MPMC rings or per-file
  sharding, and the bench shows the reader only becomes the limit past four workers.
  Sharding by file is the right next step, not a lock-free MPMC queue.
- **Bounded shape length** (512 bytes). Longer messages truncate. A shape key longer than
  that is not a shape, it is a payload.
- **Percentiles are bucket-accurate**, not exact. Fine for "did this get slower",
  not for billing.
- **Backpressure blocks, it never drops.** If every ring is full the reader yields and
  retries. Silently losing lines is the worst possible failure mode for a tool people use
  to explain outages.
