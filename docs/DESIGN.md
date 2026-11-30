# Design notes

This document explains each design decision in the feed handler, the
alternatives considered, how correctness is established, and what I would
change next. Measured numbers are in the [README](../README.md).

## 1. Pipeline shape

```
mmap(file) ──► parser thread ──► SPSC ring (16384 × 48 B) ──► book thread ──► books[locate]
               decode A F E C X D U R          lock free          apply, stamp, histogram
               stamp t0                                           t1 = pop, t2 = applied
```

Two threads, one queue, one direction. The parser does nothing but byte
decoding, so it runs over 10× faster than the book can absorb messages. The
ring decouples them, so a slow book update (a deep-level insert, a cache miss
in the order map) does not stall decoding, and the reverse.

**Latency points.** `t0` is stamped by the parser once a message is decoded
(or, in paced mode, set to the scheduled arrival time; see §6). The book
thread stamps `t1` right after popping and `t2` right after the book update.
Three histograms record `t1−t0` (queue wait), `t2−t1` (book update) and their
sum (end to end).

## 2. Parser

* **Memory mapped**, `MADV_SEQUENTIAL | MADV_WILLNEED`. The parser walks one
  pointer through the mapping: read the 2-byte length, switch on the type
  byte, decode, advance. There are no copies, no read-buffer management, and
  no chunk-boundary cases.
* **Byte order.** Every multi-byte field is `memcpy` into an integer and then
  `__builtin_bswap*`. That compiles to an unaligned load plus `rev`/`bswap`,
  and it is well-defined C++ (no type-punned pointer casts).
  The 6-byte timestamp is assembled from a 2-byte and a 4-byte load so it
  never reads past the message, which matters for the last message in the map.
* **Only what the book needs** is decoded. Every other type is one increment
  in a 256-entry count array plus a pointer advance. The length prefix is
  trusted for framing; each decoded type is also checked against its spec
  length and counted as malformed if it is short (none in the real file).
* **Message struct: 48 bytes**, `alignas(16)`. 32 bytes is possible by bit
  packing (side into the top bit of price, type into spare bits) or by
  dropping the ITCH timestamp. I kept the timestamp because paced replay and
  the live view use it, and chose clarity over the extra packing. See §10.

Measured: **10.4 ns per message (96 M msgs/s) on the pinned Linux Xeon** over
the full day in page cache, and about 5 ns per message (170–230 M msgs/s) on an
Apple M4 from page cache. On a full-day file that does not fit in RAM, the
parser runs at SSD speed instead.

## 3. SPSC ring buffer

| Decision | Why |
|---|---|
| Power-of-two capacity, template constant | `index & mask`, folded to an immediate |
| 64-bit monotonic `head`/`tail` | full is `head − tail == N`, empty is `head == tail`; no wasted slot, no ABA |
| Producer owns `head`, consumer owns `tail` | each index has exactly one writer, so no RMW atomics, only loads and stores |
| `store(release)` on publish, `load(acquire)` on observe | the consumer that sees the new head also sees the slot written before it |
| Each index and each cached copy on its **own cache line** | no false sharing; padding is 128 B on Apple Silicon (its real line size), 64 B elsewhere |
| Cached copy of the other side's index | the producer rereads `tail` only when it *thinks* the ring is full, the consumer rereads `head` only when it thinks it is empty. In steady state each side touches only its own lines. |
| Busy spin with `pause`/`yield` | lowest wake-up latency, at the cost of a full core per thread |
| 16384 slots (768 KiB) | fits in L2; absorbs bursts of about 1 ms at the book's service rate |

**Optional index batching** (`--ring-batch K`, default 1): each side
publishes its index every *K* messages instead of every message, so the
other core's copy of that cache line is invalidated *K* times less often. To
keep progress guaranteed, a side always publishes before it would wait
(consumer finds the ring empty, producer finds it full), and the producer
flushes whenever it goes idle, which in paced mode means after every message,
so batching adds no latency there. On the M4, raw two-thread transfer drops
from 36 ns to 3 ns per message at K = 32.

The end of the stream is a sentinel message (`MsgType::EndOfStream`), so the
consumer needs no second "done" flag and nothing is lost at shutdown.

Tests: tiny (2), small (64) and large (16384) rings with every value checked
in order (tens of millions of items in CI, **2 billion** run locally), full
48-byte payload integrity, wrap-around, and ThreadSanitizer in CI.

## 4. Order book

Books are a `std::vector` indexed directly by the 2-byte stock locate, with
65536 entries allocated up front, so finding a stock needs no hashing. Order
references are day-unique across the whole feed, so there is a single global
order map, not one per stock.

### Golden model (kept forever)

`std::unordered_map<ref, Order>` plus, for each stock, two
`std::map<price, Level>`. It is obviously correct, slow (about 270–350 ns per
message) and never optimized. Every optimization is checked against it.

### Optimized book

**Order map:** preallocated open addressing.

* Linear probing over a power-of-two table of 24-byte entries (key 0 = empty).
* Fibonacci hashing (`ref × 2^64/φ >> shift`). ITCH references are roughly
  sequential, and masking the low bits would cluster them badly.
* **Backward-shift deletion** instead of tombstones. This day has 118 M adds
  and 118 M removals, and tombstones would steadily lengthen probe chains.
* Sized at 2^23 slots (192 MiB). Peak live orders on this day is 1.92 M, so the
  load factor stays under 0.23. It grows only above 0.5, and the grow count is
  reported (0 on the real day). On Linux the table is 2 MiB-aligned and
  `MADV_HUGEPAGE`d to cut TLB misses on random probes.

**Price levels:** a sorted `std::vector<Level>` per side, ordered worst to
best so the touch is at the back.

* Almost all activity is within a few levels of the touch. A linear scan from
  the back finds the level in one to three compares, and inserting or erasing
  there moves only the few elements behind it.
* The scan is capped at 8 steps, then falls back to `std::lower_bound`.
  Liquid names carry thousands of levels (AAPL has 3500+ bid levels), mostly
  stub quotes far from the touch.
* Both sides use one ordering by storing `key = price` for bids and `~price`
  for asks, so "ascending key" always means "towards the touch".
* Level = {key, order count, total shares}: 16 bytes, four to a cache line.

Measured on the full day, single threaded: **82.5 ns against 272 ns per
message (3.3×) on the Linux Xeon**, and 63–67 ns against 274–352 ns (4.1–5.6×)
on the Apple M4. Inside the two-thread pipeline the same update costs
220–280 ns on the Xeon. That gap is open; see §10.

### Semantics (identical in both books)

| Msg | Action |
|---|---|
| R | locate → symbol |
| A, F | insert at the price level; F's attribution is ignored |
| E, C | reduce shares; remove at zero. C executes at a different price, but the resting order sits at its display price, so the book effect equals E |
| X | reduce shares (removed at zero, defensively) |
| D | remove |
| U | remove the old order, add the new reference with the new price and shares; **side and stock are kept from the original order** (spec 1.4.5) |

Anomalies are counted, never ignored silently: unknown reference, overfill
(execute or cancel larger than the open size), and duplicate add. All three are
**zero** on the real day.

## 5. Proving the optimized pipeline is correct

1. **Running hash of book state.** Each non-empty level contributes
   `mix(locate, side, price, shares, orders)`, and the book hash is the
   wrapping sum of the contributions. Every level change subtracts the old
   contribution and adds the new one, so it costs O(1) and does not depend on
   the order levels are stored in. Both books maintain it, behind a template
   flag so benchmark builds pay nothing.
2. **Per-message chain.** After every message, `digest = mix(digest ^ hash)`.
   Equal final digests mean the two books had equal hashes after *every one* of
   the 263 M messages, not just at the end. Checkpoints every 2^20 messages
   locate the first divergence if there is one.
3. **Full-state comparison.** Every level of every stock, plus counters and
   symbols. The day ends with all orders deleted, so the comparison is also
   run with `--until 12:00:00` against a live book of 1,771,377 orders.
4. **Invariants.** Each level's shares and order count equal the sum of its
   orders, levels are strictly sorted, no order has zero shares, and the live
   count matches. This also proves no order is in two places: each order is in
   exactly one map slot, and the rebuilt aggregates match exactly.
5. **Edge cases**, run against both books in typed tests: a replace that
   moves level, a replace priced through the opposite touch (it stays on its
   side), a replace at the same price, an execution that empties a level, a
   delete of the last order (the hash returns to 0), unknown references,
   overfills, deep books that exercise the binary-search path, and order-map
   churn against `std::unordered_map` with forced wrap-around.
6. **Synthetic feed in CI.** A generator writes a valid random ITCH stream
   with replaces, crosses, unknown references and skipped types. CI runs the
   whole count → golden → verify → bench → plot chain on it, because the real
   file is too large for CI.

## 6. Latency measurement

* **Clock.** `rdtsc` on x86 (invariant TSC, calibrated against
  `steady_clock`), `cntvct_el0` on AArch64 (frequency from `cntfrq_el0`), and
  `steady_clock` as a fallback (`-DFH_USE_CHRONO=ON`). Units and resolution
  are not the same thing. On the Apple M4 the counter reports 1 GHz units but
  only advances in **41.67 ns steps** (a 24 MHz timer scaled up), so a
  60 ns book update reads as one or two steps. The program therefore
  *measures* the resolution at startup and writes it into every result. The
  *mean* book update is also reported from summed busy time, which is accurate
  in aggregate. On x86 with `rdtsc` the resolution is under 1 ns.
* **Histogram.** Log-linear (HDR-style): exact below 32 ticks, then 32
  linear sub-buckets per power of two (≤ 3.1% relative error), 1440 `uint64_t`
  buckets in a fixed array. `record()` is a `clz`, a shift and an increment,
  with no allocation. Percentiles report the bucket's upper edge, so they
  never under-report.
* **Sampled timing** (`--sample-every N`, the benchmark uses 16). Two clock
  reads and three histogram updates per message cost about as much as the
  book update itself, so timing every message measures a pipeline running at
  half speed. The producer marks a random 1-in-N subset (xorshift64, so it
  cannot line up with periodic patterns in the feed). Only marked messages
  are stamped and timed, on both threads; the rest carry no instrumentation.
  Each timed message also records the ring depth at that moment, so a
  backlog between samples still shows up. 1 in 16 still gives about 16 M
  samples per day, more than enough for p99.9. The trade-off is that the
  single slowest message can fall between samples; anything that delays the
  messages behind it cannot. `--sample-every 1` times every message, and the
  benchmark runs one such configuration for comparison.
* **Two replay modes, because they answer different questions.**
  * *Unpaced* replays as fast as possible. That measures throughput, but the
    parser outruns the book, so the ring is always full and every message
    waits about `capacity × service time` (about 1–2 ms). Queue wait in this
    mode is backlog, not a property of the code.
  * *Paced* (`--rate N`) releases messages on a fixed schedule below the book's
    capacity, the way a real feed arrives. This is the latency number that
    means something. The benchmark uses 2 M msgs/s, about 30% of book
    capacity. On macOS it replays 04:00–10:00 (`--until`), which includes the
    open and fits in RAM, so SSD paging stays out of the tail. On Linux it
    replays the full day.
* **Coordinated omission.** In paced mode the stamp is the *scheduled* arrival
  time, not the time the producer got round to the message. If the producer
  stalls (a full ring, a page fault on the mapping), the delay is charged to
  the messages that were delayed instead of disappearing from the histogram.

## 7. Benchmark method

The benchmark is Linux only, because macOS cannot pin threads. Each thread is
pinned to its own physical core (not core 0, never two hyperthread siblings);
`bench/run_benchmark.sh` picks the cores from `lscpu`. The build uses `-O3
-march=native`. Each configuration gets one warmup pass and five timed runs,
and the median by throughput is reported. CPU model, core counts, compiler,
flags and clock source are written into every CSV row. Each run builds fresh
books (the 192 MiB order table is zeroed, which also pre-faults it) outside the
timed region.

## 8. Live view and the seqlock

The view is off by default. When enabled (`--view AAPL`), the book thread
copies the top five levels of one stock into a seqlock every 4096 messages.
That is ten 16-byte levels, and the writer never blocks. The view thread wakes
once per second, reads the snapshot, retries if it caught a half-written copy,
and redraws the terminal with ANSI clear and home.

The payload is stored as relaxed `std::atomic<uint64_t>` words, bracketed by
a release fence and a release store on the writer side, and an acquire load
and an acquire fence on the reader side (Boehm 2012). Concurrent reads are
therefore well-defined C++ rather than a "benign" data race. The view-on and
view-off benchmarks are run back to back to show the pipeline is unaffected.
A recorded frame log becomes the README GIF through `scripts/make_gif.py`,
with no screen recorder involved.

## 9. Things deliberately not done

* No allocation-free golden model, no micro-tuning of it: its job is to be
  obviously right.
* No multi-day state (each file starts from an empty book, as the feed does).
* No MoldUDP64 / SoupBinTCP session layer: the sample file is the raw
  length-prefixed stream.

## 10. What I would change next

The production gaps (network input with gap recovery, an order-level book
with no hot-path allocation, wire-to-book latency with kernel bypass) are
planned as [Version 2](ROADMAP_V2.md). The items below are refinements of
Version 1 itself.

1. **Cheaper timestamps for the split.** Sampling (§6) fixed the cost of
   measurement: on the pinned Xeon, unpaced throughput rose from 3.18 to
   7.69 M msgs/s and paced p99 fell from 4.4–5.3 to 3.0–3.3 µs, with p50,
   p99.9 and max unchanged. What remains is precision: `rdtsc` is not
   ordered, so the queue/book split is only good to tens of ns.
   `rdtscp` + `lfence` on the sampled messages only would sharpen it at a
   cost paid 1 time in 16. Ring index batching (`--ring-batch K`) stays off
   by default: +6–10% unpaced throughput, no paced-latency gain
   ([diagnosis](../results/linux/diagnose/DIAGNOSE.md)).
2. ~~**32-byte messages** by bit-packing side, type and locate. That puts two
   messages per 64-byte line and halves ring bandwidth.~~ Measured, not
   worth it. `micro_bench` moves 32-byte and 48-byte payloads through the
   same ring (M4, mains power, three runs): at batch 1, the default, 32 bytes
   is *slower* (32.5–34.0 against 20.6–24.9 ns per message), because with
   more messages per cache line the producer writes more often into the line
   the consumer is reading, and the line bounces between cores; at batch 8
   it saves about 0.5 ns (4.9–5.2 against 5.5–5.6). Against about 100 ns of
   book work per message on the full day, that is not worth dropping the
   ITCH timestamp and narrowing the latency stamp to fit. x86's 64-byte
   lines change the ratios, not the conclusion; the micro-benchmark stays
   so it can be checked there.
3. ~~**Store a level handle in the order.** A price-indexed array around the
   touch (a ring of levels indexed by `price − base`) gives O(1) level lookup
   and removes the remaining search on every execute, cancel and delete.~~
   Done in the Version 2 book: every order node holds its level's handle,
   and levels near the touch sit in a price-indexed window (section 15).
4. ~~**Prefetch the order slot.** The parser knows the reference before the
   book does, so it could issue a prefetch into a shared LLC hint, or the
   book thread could prefetch slot `i+4` while applying slot `i`.~~ Done as
   a two-message lookahead (section 15): the FIFO book from 119.4 to 102.2
   ns per message on the full day.
5. **Huge pages.** ~~For the mapping (`MAP_HUGETLB` with a tmpfs copy), and
   `mlock` so a run never touches the SSD.~~ Where they matter instead: the
   Version 2 book's tables (order map 128 MB, node pools about 240 MB),
   which every message touches at random, now live in 2 MB-aligned regions
   advised `MADV_HUGEPAGE` and touched at construction
   ([`huge_buffer.hpp`](../include/fh/util/huge_buffer.hpp)), as Version
   1's order map already did. On Linux with transparent huge pages on
   request only (`madvise`, Ubuntu's default, so every EC2 run so far), the
   FIFO book went from 74–81 to 67–69 ns per message on the 10 M-message
   sample in four alternating rounds, while Version 1's book, unchanged,
   stayed at 52; with THP `always` both builds already had huge pages and
   measured the same. The input file is read in order, so huge pages gain it
   little, and locking 8 GB in memory is not sensible on a 16 GB host.
6. ~~**Kernel-bypass input** (AF_XDP / DPDK) and a MoldUDP64 gap-fill path, to
   turn this replay tool into a live feed handler.~~ Done in Version 2
   (section 17): MoldUDP64 on two lines with gap recovery, and AF_XDP and
   DPDK receive paths, measured on EC2.
7. **Per-stock sharding** across several book threads (locate mod N), one ring
   each, once a single book thread is the bottleneck. Built as a benchmark,
   [`shard_bench`](../tools/shard_bench.cpp): one parser, N FifoBook threads
   with the lookahead. A sharded run has no single message order for the
   per-message digest, so it is checked at the end: every queue, folded
   stock by stock from the shard that owns it (`order_hash_locate`), equals
   the golden file's final order-level hash, for every shard count. On the
   M4, unpinned ([log](../results/v2/shard_m4.txt)): on the 10 M-message
   sample 1, 2 and 3 shards give 16.6, 27.1 and 31.1 M book messages/s
   (1.87x at 3); on the full day, where the books are far larger, 13.9,
   19.0 and 17.7 (1.37x at 2, less at 3 and 4). The shards then compete for
   the shared cache and memory bandwidth, and macOS cannot keep each one on
   its own performance core, so the scaling curve that matters needs a
   pinned Linux host. Not yet in the receiver: its golden check chains
   every message in one order, so a sharded receiver needs per-shard
   checkpoints instead.

---

# Stage B: proving the lock-free pipeline is faster *and* correct

## 11. Memory ordering in the SPSC ring

The ring needs exactly one ordering guarantee: **when the consumer sees the
new head index, it must also see the slot the producer wrote before
advancing it.** Everything else can be relaxed.

```
producer                                   consumer
slots_[h & mask] = msg;        (plain)     t == head_cache_ ? head_cache_ = head_.load(acquire)
head_.store(h + 1, release);   ──────────► out = slots_[t & mask];   (plain)
                                            tail_.store(t + 1, release) ──► producer's tail_.load(acquire)
```

* `store(release)` on the index: no earlier write (the slot) may be
  reordered after it.
* `load(acquire)` on the other side: no later read (the slot) may be
  reordered before it. A release store that is read by an acquire load
  creates a *happens-before* edge, so the slot write is visible.
* The same pair runs the other way on `tail_`: the producer must not
  overwrite a slot until the consumer has finished reading it.
* Each side reads its *own* index with `relaxed`, because only it writes it.

What it costs: on x86-64 a release store and an acquire load are ordinary
`mov`s, because x86 (TSO) never reorders a store with an earlier store or a
load with a later load. On ARMv8 they are `stlr` and `ldapr`, real
instructions with real ordering cost. That asymmetry is what §13 exploits.

## 12. False sharing

`spsc_unaligned` is the same queue with `kPadded = false`. The producer's
index, its cached copy of the tail, the consumer's index and its cached copy
of the head then share one or two cache lines. Every producer store to `head_`
invalidates the line the consumer is polling for `tail_`, and vice versa,
even though the two never touch each other's variables. This is *false*
sharing, because the sharing is an accident of layout. Padding each field to
its own line (128 B on Apple Silicon, 64 B elsewhere) removes it.

Measured on the pinned Xeon, 64K slots
([chart](../docs/matrix/c7i.2xlarge/alignment.png)):

| Placement | Padded | Unpadded | |
|---|---:|---:|---|
| cross-core, unpaced throughput | 7.10 M/s | 4.90 M/s | **−31%** |
| cross-core, paced p99 | 21.3 µs | 1.01 ms | **47×** |
| same-core, unpaced throughput | 6.60 M/s | 6.09 M/s | −8% |

On the two hyperthreads of one core, the "other core" shares the same L1, so
an invalidation costs almost nothing and the penalty nearly disappears. False
sharing is a cross-core cost, which is why it never shows up in a
single-machine, unpinned benchmark that happens to schedule both threads
close together.

## 13. The deliberate bug

**The change:** one line, behind `-DFH_INJECT_ORDERING_BUG=ON`. The producer
publishes the head with `memory_order_relaxed` instead of `release`
(`SpscQueue::publish_head`). Everything else is identical.

**1. ThreadSanitizer reports it immediately**
([report](../results/bug_experiment/tsan_report.txt)): *"data race … Read of
size 8 … by thread T1"* (the consumer reading a slot) against *"Previous write
of size 8 … by main thread"* (the producer writing that slot). Without the
release/acquire pair there is no happens-before edge between them, so under
the C++ memory model the program has a data race and undefined behaviour.
CI rebuilds the bug on every push, and the `deliberate-bug` job passes only
if TSan still catches it.

**2. On ARM it corrupts real data.** A release build with the bug on an
Apple M4, through `queue_stress`, which checks every field of every 48-byte
message ([log](../results/bug_experiment/runtime_arm64_m4.txt)):

| Ring | Messages | Out of sequence | Corrupted payload |
|---:|---:|---:|---:|
| 4 slots | 2.78 billion | 2,572,990 | 1,338,995 |
| 64 slots | 14.8 billion | 2,933,300 | 3,324,560 |
| 1024 slots | 17.4 billion | 2,271,726 | 2,287,864 |
| correct build, 4 and 64 slots (control) | 9.6 billion | **0** | **0** |

The buggy build was also *faster* (246 against 130 M ops/s at 64 slots),
because `str` skips the ordering work that `stlr` does. A benchmark alone
would have rewarded the bug.

**3. On x86 it cannot show up with this compiler.** The generated code
([asm](../results/bug_experiment/asm/)) for one `try_push`:

| | correct (`release`) | bug (`relaxed`) |
|---|---|---|
| ARM64 | slot: `stp q1,q2,[x8,#16]`; `str q0,[x8]`; then index: **`stlr x9,[x0]`** | the same slot stores, then **`str x9,[x0]`** |
| x86-64 | slot: three `movaps`; then index: `movq %rax,(%rdi)` | **identical, byte for byte** |

In both ARM builds the compiler keeps the slot stores *before* the index
store. The reordering that corrupted millions of messages is done by the
CPU: ARM lets a later store become visible to another core before an
earlier one, and `stlr` is what forbids that. x86 never reorders
store-store, so a release store *is* a plain store, and the machine code does
not change. The bug is still real on x86. The C++ standard allows the
compiler to sink the slot write below a relaxed store, and a different
compiler version, optimisation level or surrounding code could do so. Only a
tool that checks the *language* rules (TSan) finds it reliably.

**4. The x86 runtime run confirms it.** The same buggy release build, pinned
on the Xeon ([log](../results/bug_experiment/runtime_x86_c7i.2xlarge.txt)):
4, 64 and 1024 slots, 60 s each, **1.09 billion messages, 0 sequence errors,
0 payload errors.** The identical source corrupts millions of messages on ARM
and none on x86.

**The lesson:** a test suite that passes on x86 says nothing about memory
ordering. Run the stress tests on ARM, run TSan, and treat every
`memory_order` argument as a claim that needs a reason.

## 14. Design comparison: Rigtorp and Boost

I read both implementations only after this repo's ring had been designed
and benchmarked in Stage A, so mine could not drift toward theirs. Each sits
behind a thin adapter ([`industry_queues.hpp`](../include/fh/queue/industry_queues.hpp))
that uses only its public API and waits with the same `cpu_relax()` spin.

| | This repo | Rigtorp SPSCQueue (`1053918`) | boost::lockfree::spsc_queue (1.83 / 1.92) |
|---|---|---|---|
| Capacity | compile-time power of two | runtime, any size | compile-time (as used here) |
| Index wrap | `i & mask` on 64-bit indices that never wrap | compare with capacity, reset to 0 | `& mask` only if *N+1* is a power of two, else a subtract loop |
| Full vs empty | `head − tail == N`, all N slots usable | one slack slot (N+1 allocated) | one slack slot (N+1 allocated) |
| Cached copy of the other index | yes, refreshed only when it looks full or empty | yes, same idea | **no**: every push loads `read_index_`, every pop loads `write_index_` |
| Index padding | each index and each cache on its own line; 128 B on Apple Silicon | each on its own line; `hardware_destructive_interference_size`, else 64 B | the two indices padded to a per-architecture size (64 / 128 / 256 B) |
| Slot array | cache-line aligned, not padded at the ends | padded with `kPadding` slots at both ends against neighbouring heap data | stored inside the queue object (compile-time capacity) |
| Read API | copy out (`try_pop(T&)`) | zero-copy (`front()` then `pop()`) | copy out via a functor (`consume_one`) |
| Ordering | relaxed own / acquire other / release publish | identical | identical |
| Extras | optional index batching (`set_batch`) | allocator support, `emplace` | bulk push/pop, iterator ranges |

**Why Boost is slower across cores.** Without a cached index, every
operation reads the other core's cache line. While the producer is writing
`write_index_` once per message, the consumer reads it once per message, so
the line goes back and forth between the cores on almost every operation.
On one core, where the "other core" is the sibling hyperthread on the same
L1, that costs little, and Boost matches the others (6.56 M/s same-core). Across
cores it drops to 5.60 M/s, and in the paced bursts its p99 is 46× this
repo's (983 µs against 21.3 µs). There is also a smaller, avoidable cost here:
`capacity<65536>` allocates 65537 slots, which is not a power of two, so
`next_index` takes the subtract-loop path instead of a mask.
`capacity<65535>` would give Boost its fast path. The matrix keeps the same
nominal capacity for all four queues, as the comparison rules require.

**Rigtorp against this repo: almost the same design, and one difference that
matters.** The memory ordering is identical, both cache the other index, and
both pad each index to its own line. Yet the results depend on where the
threads run:

| Unpaced, 64K slots | same core | different cores | different sockets |
|---|---:|---:|---:|
| this repo, VM (`c7i.2xlarge`) | 6.60 M/s | 7.10 M/s | n/a |
| Rigtorp, VM | 6.73 M/s | 6.08 M/s (−14%) | n/a |
| this repo, bare metal (`c7i.metal-48xl`) | 9.05 M/s | 9.37 M/s | 7.65 M/s |
| Rigtorp, bare metal | 9.30 M/s | 7.89 M/s (−16%) | 4.93 M/s (−36%) |

On one core Rigtorp is slightly *ahead*. The gap appears only when cache
lines travel, and it grows with the distance. That pointed to coherence
rather than instruction count, and `perf c2c` on the bare-metal host,
cross-core, unpaced, 64K slots ([reports](../results/matrix/c7i.metal-48xl/c2c)),
confirms it:

| | this repo | Rigtorp |
|---|---:|---:|
| instructions | 16.7 B | 16.4 B |
| cycles | 32.1 B | **38.3 B (+19%)** |
| loads blocked by data | 366 | **1,110 (3.0×)** |
| sampled loads on the hottest cache line | 3,104 | **6,066 (2.0×)** |
| … loads of that line *by the thread that writes it* | **1** | **101**, 98 of them HITM at ~340 cycles |

The same work takes 19% more cycles, so the difference is stall time. In
both queues one ring index carries almost all the cross-core traffic (83%
and 95% of HITMs): in a full ring the producer is polling the consumer's
index. The difference is what the *owner* of that index does. Rigtorp
re-reads its own index from the shared line at the start of every operation
(`writeIdx_.load(relaxed)` in `try_emplace`, `readIdx_.load(relaxed)` in
`front()` and again in `pop()`). Because the other core is polling that line,
the line has usually just been pulled into the other cache, so the owner's
own-index load becomes a cross-core miss (a HITM), on the critical path,
every time. This ring keeps the owner's copy in a private line
(`Producer::head`, `Consumer::tail`) and only ever *stores* to the shared
line. A store retires into the store buffer and does not stall the thread,
while a load that misses does.

That one choice also explains the pattern across placements. On one core the
"other cache" is the sibling hyperthread's shared L1, so the miss is cheap and
the gap vanishes. Across cores it costs an L2-to-L2 transfer through the mesh
(19%), and across sockets a trip over the socket interconnect (55%). The
other differences in the table above (index representation, slot-array
placement) are not needed to explain it. This is a profile of one
configuration, not a proof that nothing else contributes, but every signal
points the same way.

**What I would take from them.** Rigtorp's end padding of the slot array is
a real improvement this ring lacks: neighbouring heap data can share the
first or last slot's cache line. Its zero-copy `front()`/`pop()` would save a
48-byte copy per message. Boost's bulk `push(begin, end)` is the natural API
for the index batching measured in §10 and Stage A's diagnosis.

---

# Version 2 (Stage C): network path

Plan: [ROADMAP_V2.md](ROADMAP_V2.md). Sections below are added as each
stage is completed.

## 15. Stage C0: the order-level book

Version 1's book keeps only per-level totals. Version 2 keeps every order in
its queue, so "how many shares are ahead of order X" has an answer, and it
does so without allocating after construction
([`fifo_book.hpp`](../include/fh/book/fifo_book.hpp)).

**Structure, sized from the 2019-12-30 day.** A one-off probe of the real
day decided the sizes (peak live orders 1.92 M; peak live levels 784 K, at
most 4,227 on one stock-side; 98.4% of adds within ±256 cents of the
same-side best; 0.51% of adds at sub-cent prices):

| Piece | Choice | Capacity |
|---|---|---|
| orders | `Pool<OrderNode>` (free list) found through a fixed-capacity open-addressing map; overflow is a counted error, never a rehash | 4.2 M nodes; map 8.4 M slots, 75% load limit |
| queues | intrusive doubly linked list per level, head = first in line: O(1) removal from the middle | |
| near levels | per stock and side, a 512-slot window (one slot per cent, ±$2.56 around the touch) of level handles, plus a 512-bit bitset for best-price search | 24,576 windows (17,767 used) |
| far levels | a pool-backed treap per stock and side, for stub quotes, sub-cent prices, and sides without a window | levels pool 2.1 M (784 K peak) |
| window moves | a new best price outside the window recentres it; levels migrate between window and treap both ways | 101,507 moves in the day |

The invariant that makes the two structures one book: a level whose price is
a whole cent inside the window range is always in the window, never in the
treap. `check_invariants()` checks it with every link and total.

**Queue position is computed, not stored.** Walking from the head summing
shares is O(position). Storing "shares ahead" on every order would make each
execution at the head an O(queue length) update of everyone behind it, on
the hot path, to speed up a query that is not.

**Semantics** match ITCH and Version 1's counters: a partial cancel (X) or
execution (E, C) keeps the order's place; a replace (U) deletes and re-adds
at the tail, so it loses its place even at the same price and size.

**Correctness, on the full day** ([log](../results/v2/fifo_check_m4.txt)):

* A deliberately simple reference (`std::map` of `std::list`,
  [`golden_fifo_book.hpp`](../include/fh/book/golden_fifo_book.hpp)) replays
  the day and writes the
  [golden hash file](../results/v2/golden_hashes_12302019.txt): every 2^20
  book messages, a digest of Version 1's level hash chained after every
  message, plus an order-level hash that walks every queue in order. Its
  final level digest is `1f3f7b7bcfdf76de`, **identical to Version 1's**, so
  the new reference agrees with the old golden model message by message.
* FifoBook reproduces all 251 checkpoints and the final state, its invariants
  hold, and **it performs zero heap allocations** across the 263 M messages
  ([`alloc_counter.cpp`](../src/alloc_counter.cpp) replaces every form of
  global `operator new`; a control test proves the counter sees the
  reference book's allocations).
* Unit tests run the queue semantics on both books, the window/treap paths
  (far levels, sub-cent prices, recentring, deep books, capacity exhaustion),
  and a wide synthetic feed checked against both golden models after every
  message. Clean under AddressSanitizer and UBSan.

**Speed.** On a slice that fits in RAM (04:00 to about 09:50, 63 M book
messages), single-threaded parse + book, on mains power: the order-level
book is **about 20% slower** than Version 1's aggregated book. Best of seven
rounds, 66.8 against 55.4 ns per message; rounds 4 to 7 all fell between
+17% and +23% ([log](../results/v2/c0_speed_m4.txt)). The Version 1 number
matches Stage A's 59 ns on this Mac, so the machine was at full speed.

That is the cost of keeping queue position. Version 1's order map slot holds
the order itself (price, shares, side), so one lookup reaches everything a
cancel or execution needs, and the level is usually at the back of a short
sorted vector already in cache. Here the map slot holds a handle, and a
message follows a chain of dependent loads: map slot, then the order node,
then its level node, and on a removal from the middle of a queue, the two
neighbouring order nodes whose links change. Three to five cache lines that
each wait for the one before, against about one.

**A measurement that was wrong.** The first measurement, on battery, showed
the order-level book *17% faster* (179.6 against 216.9 ns). On battery
macOS moves work to the efficiency cores, and the two books, run one after
the other, did not get the same cores; every absolute number was 3 to 4
times too slow, and so was the ratio's sign. Re-measured on mains power
before anything was built on it. Rule kept since: no speed claim from this
laptop on battery, and the baseline (Version 1's 59 ns) is checked first.

**Winning it back: a two-message lookahead.** The chain is per message, but
the messages are known in advance, so the waits can overlap
([`lookahead.hpp`](../include/fh/book/lookahead.hpp)): when message i+2
arrives, its order map slot is prefetched; message i+1, whose slot has had
a message's time to arrive, gets its order node prefetched; message i is
applied. Messages are still applied one at a time and in order, only the
hints run ahead, and a hint is a single look at the key's home slot (no
probing), so a missed hint costs nothing and the book's instruction count,
which the PerfGuard gate watches, does not change. On the M4, mains power
([log](../results/v2/c0_lookahead_m4.txt)):

| | 10 M-message sample | Full day |
|---|---:|---:|
| Version 1 FastBook | 43–49 ns | 100.6 ns |
| FifoBook, applied as parsed | 55–56 ns | 119.4 ns (+19%) |
| **FifoBook with lookahead** | **44 ns** | **102.2 ns (+2%)** |

The book is identical: a test applies a feed both ways, with flushes at
random points, and the level digest matches after every message and the
queue-order hash at the end. In the receiver the lookahead runs only while
the ring holds messages and is flushed the moment it is empty, so a quiet
feed is never held back. Over loopback that kept up with the publisher at
full speed (10.7–10.9 M msgs/s, no gaps) where the receiver without it fell
behind and the kernel dropped packets, and at 2 M msgs/s it left p50
unchanged (3.01 µs) and lowered p99 from 8.06 to 7.04 µs in all four rounds.
Keeping the order's fields in the map slot, as Version 1 does, would remove
one load more; the lookahead made that unnecessary.

## 16. Version 1.1: publishing the book over the network

The live view already reads the book without slowing it down. The publisher
is a second reader of the same seqlock snapshot that sends it to other
processes, over ZeroMQ PUB, serialized with Protobuf
([`snapshot_publisher.cpp`](../src/snapshot_publisher.cpp),
[`book_snapshot.proto`](../proto/book_snapshot.proto)).

```
book thread ──store──> Seqlock<BookSnapshot> ──load──> live view (section 8)
                                              └─load──> publisher thread ──ZeroMQ PUB──> subscribers
```

Built only with `-DFH_ENABLE_PUBLISH=ON`; every other build, including the
three sanitizer jobs and all benchmarks, is unchanged and needs neither
library.

| Choice | Why |
|---|---|
| Own thread, reading the seqlock | the book thread only ever stores into the seqlock and never waits, so nothing on the network side can reach it |
| PUB socket, send limit 1,000, linger 200 ms | a PUB socket drops past the limit instead of blocking, so a stalled subscriber loses snapshots rather than slowing anyone. Without a linger limit, closing the socket waits forever for a subscriber that stopped reading (ZeroMQ's default) |
| Skip a snapshot whose levels equal the last one sent, resend once a second | the book thread rewrites the snapshot every 4096 messages *across all stocks*, so its message count changes even when AAPL's book did not. Comparing the count would resend identical books; comparing the levels does not. The once-a-second resend tells subscribers the publisher is alive |
| `publish_seq` 1, 2, 3, … in every message | a subscriber can see what it missed (the same idea as the sequence numbers Version 2 arbitrates on) |
| Socket created, used and closed on the publisher thread | ZeroMQ sockets are not thread safe; bind errors are passed back to the constructor through a promise |
| ZeroMQ and Protobuf only inside the `.cpp` (pimpl) | `main.cpp` and the rest of the code compile without either header |
| Schema package `fh.wire` | the C++ code already has an `fh::BookSnapshot` (the seqlock payload) |
| Python subscriber loads the schema at run time | generated `_pb2.py` code only runs with a matching protobuf runtime; a descriptor set compiled by `protoc` works with any 3.20+ runtime |

**What it is not.** This is a monitoring and distribution side channel:
snapshots of one stock, ten times a second, to dashboards, research tools or
a risk process. It is not how a trading system moves market data internally.
There the book is shared through shared memory or multicast with fixed binary
layouts (SBE, or plain structs), because Protobuf decoding walks variable
length fields and ZeroMQ over TCP adds on the order of 100 µs. The fast path
is Version 2's job.

**A seqlock detail the tests found.** A writer that stores back to back,
with no pause, starves the reader: every read overlaps a write and retries
(73 successful reads in 300 ms). The book thread stores once per 4096
messages, tens of microseconds apart, so the reader always gets through. The
stalled-subscriber test needs no writer at all: it resends one stored book
on every read.

**Tests** ([`test_snapshot_publisher.cpp`](../tests/test_snapshot_publisher.cpp)):

| Test | What it proves |
|---|---|
| Round trip | every field, a full 5x5 book with shares above 2^32, one-sided and empty books; garbage does not parse |
| Compact | a full 5x5 AAPL snapshot encodes to 153 bytes (the in-memory struct is 296) |
| Consistent and in order | a TCP subscriber in its own context receives snapshots whose levels all belong to one store, with increasing `publish_seq` |
| Unchanged book | an idle book is sent once, then once per heartbeat |
| Stalled subscriber | against a control with no subscriber on the same machine, a subscriber that never reads does not slow the publisher (M4: about 375,000 sends in 300 ms either way; Linux: about 650,000) and `stop()` returns at once; the subscriber holds only about 1,600 of them, so the rest were dropped, not queued |
| Hash chain unchanged | the two-thread pipeline with verify on gives the identical per-message hash chain with a publisher and subscriber active (snapshot every 64 messages) as without; the subscriber's last snapshot equals the seqlock's final state |
| Bind error | a bad endpoint throws in the caller's thread |

**Cost to the pipeline** ([`publish_overhead.sh`](../bench/publish_overhead.sh)):

Pinned, on a `c7i.2xlarge` (Xeon Platinum 8488C, 4 cores / 8 threads,
gcc 13), parser on CPU 1 and book on CPU 2, replay to 10:00:00, off and on
alternated (off, on, on, off), 6 runs each, a Python subscriber connected in
every "on" run (the first run, [workflow run](https://github.com/Tharun-Maheswararao/itch_feed_handler/actions/runs/42064908537);
its summary is in the repository history, the file now holds the rerun below):

| | Publishing off | Publishing on | Difference |
|---|---:|---:|---:|
| unpaced throughput, median (range) | 8.12 M/s (7.98–8.20) | 8.06 M/s (7.95–8.13) | −0.7%, inside the spread |
| paced 2 M/s, end-to-end p50 | 0.45 µs | 0.45 µs | none |
| paced 2 M/s, end-to-end p99, median (range) | 3.04 µs (3.0–3.2) | 3.25 µs (3.1–3.4) | **+0.2 µs (+7%)** |
| paced 2 M/s, end-to-end p99.9 | 8.75 µs | 9.07 µs | +0.3 µs |
| snapshots received / missed | | 761 per paced invocation / 0 | |
| message size | | 148 bytes | |
| publisher send to subscriber receive, median | | 424–614 µs (Python) | |

So in that run publishing was free in throughput and at the median, and
cost about 0.2 µs at p99: small, but in five of six runs above every "off"
run, so it looked real, not noise. Two things change when publishing is on,
and that run could not separate them:

1. **The book thread writes the snapshot** (top five levels per side, a
   296-byte seqlock store) every 4096 messages. With publishing off it does
   not write it at all. That is one write every 2 ms at this rate, too rare
   on its own to move the 99th percentile (1% of messages), unless one write
   delays several messages behind it.
2. **Two more threads run on a 4-core machine**: the publisher and the
   Python subscriber, unpinned. With the pipeline on cores 1 and 2, the
   scheduler can put either one on a hyperthread sibling of the book
   thread's core (CPUs 5 and 6), where it competes for the same execution
   units and L1/L2 caches. This is the more likely cause.

The experiment that separates them is part of
[`bench/publish_overhead.sh`](../bench/publish_overhead.sh) (benchmark
workflow `mode=publish`): at the paced rate it alternates four setups, off,
snapshot only (`--view AAPL --no-draw`: the snapshot is written, no
publisher), on, and on with the publisher (`--publish-cpu`) and the
subscriber pinned to the one physical core the pipeline does not use. If
"pinned away" matched "off", the cost was thread placement; if "snapshot
only" matched "on", it was the snapshot writes.

It ran on EC2 on 29 November 2026 (same instance type, 6 runs of each
setup, [workflow run](https://github.com/Tharun-Maheswararao/itch_feed_handler/actions/runs/46222582630)),
and **the 0.2 µs did not repeat**:

| Paced at 2 M msgs/s | Off | Snapshot only | On | On, pinned away |
|---|---:|---:|---:|---:|
| p50 | 0.45 µs | 0.46 µs | 0.46 µs | 0.47 µs |
| p99, median (range) | 2.61 µs (2.6–2.7) | 2.61 µs (2.5–2.9) | 2.51 µs (2.5–2.6) | 2.64 µs (2.5–2.7) |
| p99.9 | 8.21 µs | 8.32 µs | 8.11 µs | 8.11 µs |
| publisher send to subscriber receive, median | | | 375–575 µs | 201 µs |

Every setup's p99 lies inside the others' ranges, and "on" was, if
anything, the lowest. So neither explanation is confirmed, because there
is no longer a difference to explain: whatever the earlier run measured was
below what this host resolves from one day to the next. (Every setup is
also about 0.4 µs faster at p99 than in the earlier run, a different
instance on a newer kernel: the day-to-day spread is larger than the
effect.) Unpaced throughput is 8.43 M msgs/s off and 8.35 M on (−0.9%,
ranges 8.40–8.50 and 8.28–8.41), a small cost that may be real. The one
clear difference is on the subscriber side: pinned to a core of its own,
the Python subscriber receives each snapshot in 201 µs instead of 375–575
µs. For a production setup the rule stays the same as for any helper
thread: give it its own physical core, away from the hot path's siblings.

On the M4 laptop (unpinned, on battery,
[summary](../results/publish/m4/SUMMARY.md)) throughput and p50 also showed
no cost, but p99 varied by more than 10x between runs with publishing off,
so the laptop could not resolve a 0.2 µs effect at all. The pinned host was
needed for this answer.

## 17. Version 2: the network path (Stages C1 to C4)

Version 1 read a file. Version 2 puts the same book behind a real network
path: the file is replayed as MoldUDP64 on two redundant lines, packets are
lost and recovered, and the order-level book must still come out identical
to the file replay at every checkpoint. The plan is
[ROADMAP_V2.md](ROADMAP_V2.md); this section is what was built and why.

```
publisher host                                   receiver host
──────────────                                   ─────────────
ITCH file (mmap) ─> itch_publisher ──line A──┐   ┌─ RxPath: kernel sockets | AF_XDP | DPDK
                     + seeded loss  ──line B──┼──>│  receiver thread: arbiter, reorder buffer, gap timer
retransmit server <── re-requests ────────────┼───│      │ SPSC requests        ^ SPSC recovered packets
snapshot server  ──── book snapshot (TCP) ────┘   │  recovery thread ───────────┘
                                                  │      │ in-order messages
                                                  └─ SPSC ring ─> book thread: FifoBook, digest chain,
                                                                  golden checkpoints, wire-to-book latency
```

### 17.1 MoldUDP64 and the publisher (C1)

| Choice | Why |
|---|---|
| Packets sent straight from the file mapping | a MoldUDP64 message block is a 2-byte length then the message, exactly the ITCH file's framing, so a packet's blocks are a contiguous slice of the file. `sendmsg` with two iovecs (20-byte header, slice) copies nothing in user space |
| 1,400-byte payload limit | under a standard 1,500-byte MTU with IP and UDP headers, about 40 messages per packet |
| Loss injection in the publisher, not `tc netem` | deterministic and identical on every host, Mac included. Each packet consumes a fixed number of random draws per line whatever happens to it, so the same seed gives the same drops, and changing line B's settings never shifts line A's decisions (both tested) |
| Every non-send action logged with its sequence range | tests assert that what a line is missing is exactly what the log says was dropped |
| Heartbeat when a line is idle for a second; end of session ×3, then once a second while the recovery servers linger | a receiver can tell a quiet line from a dead one, and the heartbeat's or end of session's sequence (the next message) reveals a lost tail. Three end-of-session packets alone were not enough: see the bare-metal finding in §17.3 |

Checked: decoding every packet and concatenating the blocks reproduces the
file byte for byte (in memory, and through sockets plus the arbiter with
`itch_receiver --capture`); the measured send rate is within 5% of the
requested rate; two runs with the same seed drop the same packets.

### 17.2 Arbitration and the receiver (C2)

One receiver thread polls both lines and arbitrates inline: no locks, no
extra queue hop. It keeps one number, `expected`:

| Packet `[s, e)` | Action |
|---|---|
| `e <= expected` | duplicate (usually the other line): drop |
| `s < expected < e` | overlap: deliver only the new tail |
| `s == expected` | deliver, advance, drain the reorder buffer |
| `s > expected` | gap: copy into the reorder buffer |

The reorder buffer is fixed slots of packet copies, found by sequence modulo
a message window. A packet beyond the window, or with every slot taken, is
not stored (counted as overflow); the missing range then runs to the highest
sequence seen and recovery fetches all of it. A gap is simply `expected <
highest`, where `highest` is one past the last message known to exist (a
packet's end, a heartbeat's or end of session's sequence).

A randomised test feeds the arbiter 40 seeds of interleavings (both lines,
different packing on each, loss, duplicates, late recovery) and requires
every message exactly once, in order. It found a real bug on its first run:
two buffered packets with the same first sequence but different lengths
(the lines pack differently) kept the shorter one, and the messages only
the longer one covered were never delivered. The fix keeps the one that
reaches further.

The book thread pops messages from the Version 1 SPSC ring into the
order-level `FifoBook`, chains Version 1's level hash after every message
and compares against the golden file at every checkpoint. Wire to book is
the packet's arrival stamp to `CLOCK_REALTIME` right after the book update,
on 1 in 16 messages, with the stamp's source on every result:

| Source | When |
|---|---|
| hardware (NIC) | `SO_TIMESTAMPING` raw hardware stamp, if the NIC and driver stamp (`--hw-timestamps`; EC2's ENA does not) |
| kernel software | `SO_TIMESTAMPING` software receive stamp on Linux, `SO_TIMESTAMP` (µs) on macOS |
| user-space poll | read right after the descriptors are found: AF_XDP and DPDK |

Verification costs latency: the queue-order hash walks the whole book (1–2 M
orders) at every checkpoint, which stalls the book thread for milliseconds,
so verification runs and latency runs are separate. Latency runs pass
`--no-queue-hash`: the level digest, one hash mix per message, is still
checked at every checkpoint, and the final book's queue order is always
checked.

The receiver allocates everything before the first packet (book pools,
rings, reorder buffer, snapshot buffer, capture buffer) and reports heap
allocations after warmup, which must be zero, with loss and recovery
included. The first full-day run found one: the stop reason was a
`std::string`, and "idle with an unfilled gap" is longer than the
small-string buffer. It is a `const char*` now.

### 17.3 Recovery (C3)

The receiver never blocks on recovery. When a gap has been open for the gap
timer (500 µs by default, for the other line to fill it first), the
receiver pushes a request `[expected, gap_end)` into an SPSC ring; the
recovery thread works on it and hands recovered packets (or "snapshot
ready") back through a second ring that the receiver checks every loop. The
receiver publishes `expected` in an atomic so recovery skips what another
line already filled.

| Step | Detail |
|---|---|
| re-request | MoldUDP64 request packets, 2,048 messages each, 8 in flight; the next round goes out as soon as the last one is filled |
| retry | no progress within the timeout (2 ms, doubling, at most 1 s): retry; 6 retries by default |
| snapshot | the gap is wider than the threshold (late join), retries ran out (beyond retention, server gone), or there is no retransmit server |

**Retransmit server.** Indexes sequence → file offset at startup (one offset
per 64 messages, 34 MB for the full day), so any request is answered
without scanning. It trims requests to 2,048 messages, rate-limits each
client with a token bucket, never serves what the publisher has not sent,
and only keeps the newest `--retention` messages; it answers nothing else,
as a real server would.

**Snapshot server.** A replica `FifoBook` replays the file forward to the
requested sequence, so a snapshot is exact by construction: the directory,
then every order, stock by stock and side by side, levels in price order
and each level in queue order. Loading them with `add()` in stream order
rebuilds every queue. The snapshot also carries the book-message count and
Version 1's chained level digest at that point (verification extras, not
part of Nasdaq's GLIMPSE): with them the book thread resumes the
per-message digest chain, so every golden checkpoint after a snapshot is
still checked in full, and only those before it are skipped.

Loading a snapshot is ordered with the stream: the receiver pushes a control
message into the book ring before it resets the arbiter, so the book thread
clears the book (`FifoBook::clear()`, which resets the pools and the order
map in place, no allocation), loads the snapshot, and only then sees the
buffered messages after it. A snapshot that arrives after the gap was filled
another way is discarded: loading it would move the book backwards.

How long to keep trying is bounded by time without progress, not by
requests: with a gap open, the receiver gives up after
`--recovery-timeout-ms` (120 s) in which not one packet arrived from either
line or from recovery, and reports the gap as unrecovered. The first EC2
run found the version that counted requests instead: the benchmark's
publisher exited 3 s after its last packet, taking the retransmit and
snapshot servers with it, while a receiver on a busy 4-core host still had
gaps to fill. Every request then failed at once and restarted the wait, so
the receiver waited until the instance powered itself off three hours
later, and the job left no log. Now the scripts keep the publisher serving
until the receiver is done, every run has a time limit, the workflow step
ends well before the power-off so logs and partial results always upload,
and `RecoveryLimits.UnrecoverableGapEndsTheRunInsteadOfHanging` checks that
a gap nothing can fill ends the run within seconds.

The second EC2 run found the opposite case. At full speed the publisher sent
the day at 11.3 M msgs/s, far more than a 4-core host can take, so the
receiver fell back to a snapshot, and the snapshot server first replays the
file up to the requested sequence (about 70 s for most of the day on that
host) before it sends a byte. Those 70 s without a packet ran into the
120 s recovery timeout once the publisher had finished. A snapshot download
in progress now counts as progress, bounded by its own `snapshot_timeout`
(10 minutes; `RecoveryLimits.ASlowSnapshotIsWaitedFor`). Separately,
`itch_publisher --snapshot-follow` keeps the replica at the live edge
between requests, so snapshots need no replay, at the cost of a thread
replaying all the time; it is off by default so it cannot disturb latency
runs on small hosts. The same run's AF_XDP ring (4 K entries) overflowed
whenever the book thread paused to walk the queues for verification (1.4 M
drops, all recovered); the default is now 16 K entries over a 64 MB UMEM,
about what the socket path's 64 MB receive buffer holds.

The bare-metal two-host run (two `c7i.metal-24xl`) found a third case, in
its AF_XDP full-speed run: the publisher sent 13 M msgs/s, the receiver
dropped 3.7 M packets and filled 29 gaps by re-request (5.5 M packets), and
then stopped with "idle before end of session". It had delivered everything
up to the highest sequence it knew of and matched all 251 checkpoints, but
the close of the day, the last data packets and all three end-of-session
packets, had been lost on both lines, and nothing after them told the
receiver the tail existed. A heartbeat would have, but the publisher sent
none after the end of session; it sent three end-of-session packets 1 ms
apart and then only answered re-requests. After the close, end of session
now plays the heartbeat's part: `Publisher::repeat_end_of_session()` sends
one per heartbeat interval on
each live line for as long as `itch_publisher` lingers (and the scripts keep
it lingering until the receiver is done). Its sequence, one past the last
message, opens a gap that recovery fills. `LossConfig::drop_ends`
(`--drop-ends N`) loses the first N end-of-session packets per line, and
`RecoveryLimits.LostCloseOfTheDayIsRecoveredFromTheRepeatedEnd` drops the
last 20 data packets and the whole end-of-session burst on both lines: the
repeat recovers the tail and the book verifies; its twin without the repeat
stops exactly as the EC2 run did. The receiver never reported a wrong
book: it failed the final-book check rather than claim a complete day.
Every earlier full-speed run had received at least one of the three
end-of-session packets, which is why this had not shown up.

Test matrix ([`test_net.cpp`](../tests/test_net.cpp)), every row with three
loss seeds, over loopback; each must end with every checkpoint matching:

| Scenario | Expected and checked |
|---|---|
| 1% loss on line A only | line B fills every gap; zero re-requests |
| 1% independent loss on both lines | the other line fills most; the rest re-requested |
| same packets dropped on both lines | filled by re-request |
| 500 consecutive packets lost on both lines | several rounds of re-requests |
| gap bigger than the reorder buffer | overflow counted, whole range recovered |
| duplicates and reordering | each message applied once |
| retransmit server down for 120 ms | retries with backoff, recovers when it answers |
| gap older than the server's retention | retries exhausted, snapshot, book matches from there |
| late join | snapshot straight away; checkpoints before it skipped, all after it match |
| line A dies for good | the run completes on line B, re-requesting B's own losses |

### 17.4 Kernel bypass (C4)

Every transport implements the same `RxPath` (`poll()` a batch of UDP
payloads with arrival stamps, `release()` their buffers), so arbitration,
recovery and the book are shared code and the comparison is fair. The
virtual call is once per batch.

**AF_XDP** ([`xdp_rx.cpp`](../src/xdp_rx.cpp),
[`xdp_feed.bpf.c`](../bpf/xdp_feed.bpf.c)). The NIC stays with the kernel.
The XDP program matches the two line ports (a map the receiver fills) and
redirects those packets into a UMEM region the process maps; everything
else (SSH, ARP, the runner, the recovery thread's own UDP socket) goes on to
the kernel. The receiver busy-polls the receive ring, parses Ethernet, IPv4
and UDP itself ([`frame.hpp`](../include/fh/net/frame.hpp), tested against
short, fragmented, optioned and VLAN-tagged frames) and refills the fill
ring with the same frames on `release()`. Zero-copy if asked for and the
driver supports it, else copy mode; native XDP if asked for, else generic
(any driver, including veth). The mode that ran is in every result. One
socket binds one queue, so on a real NIC all feed packets must land on that
queue (the two-host script sets the NIC to one channel).

**DPDK** ([`dpdk_rx.cpp`](../src/dpdk_rx.cpp)), time-boxed as planned. A
poll-mode driver fills mbufs that `rte_eth_rx_burst` returns, with no system
call and no kernel stack. It works and is verified in CI through DPDK's
`af_packet` device on the namespace veth (no hugepages, no NIC), which
proves the code path, not its speed. Real numbers need a second network
interface for DPDK, so the kernel keeps the first: the workflow's
`mode=net2-dpdk` creates one on the receiver, binds it to `vfio-pci` (no-IOMMU
mode, as EC2 has no guest IOMMU) and sends the feed to it, with a static
neighbour entry on the publisher because nothing answers ARP for an
interface DPDK owns (AWS_BENCHMARK.md). On two `c7i.2xlarge` hosts
([summary](../results/v2/net2-dpdk/c7i.2xlarge/SUMMARY.md)), DPDK's
`net_ena` driver took the second interface (`vfio-pci`, no-IOMMU, 1,024
huge pages) and the receiver ran the full day at 2 M msgs/s: **p50 4.03
µs, p99 12.03 µs, p99.9 17.41 µs** (three clean runs: p50 3.97–4.22 µs),
against 11.52 / 33.79 µs for AF_XDP and 15.62 / 39.94 µs for kernel
sockets on the same pair of instance types. Every run passed against the
golden file, the loss run (7,990 gaps: 6,797 by the other line, 1,193 by
re-request) and the full-speed run included, with zero NIC drops, zero
allocations and zero exceptions after warmup.
`rte_eal_init` pins the calling thread to the main lcore and the book
thread then inherited that single core (2 ms p50 in the first run, both
busy loops sharing one core); the receive path restores the original
affinity after EAL init, and the receiver pins its own threads.

### 17.5 Results so far

Full Nasdaq day over loopback on the M4 (kernel sockets, two lines, 2 M
msgs/s, unpinned; [log](../results/v2/c2_full_day_loopback_m4.txt)): all
268,744,780 messages delivered, **251 of 251 checkpoints and the final book
match the golden file (level digest and queue order)**, zero heap
allocations after warmup. Wire-to-book p50 4.0 µs; the tail in that run is
the queue-order verification walks, not the network.

The same day under seeded loss ([log](../results/v2/c3_full_day_loss_m4.txt)):
0.1% per line, 0.01% on both, a 500-packet burst on both lines, 0.05%
duplicates and reordering, plus 4,865 packets the kernel dropped on its own
(a Docker build shared the machine). 2,374 gaps: 1,676 filled by the other
line within 12 µs (p99), 698 by re-request (5,521 packets, recovery p50
1.3 ms), no snapshot needed. 251 of 251 checkpoints, the final book and zero
heap allocations after warmup, as without loss.

Linux, one host, two namespaces, lines on two multicast groups (Docker on
the M4: arm64, kernel 6.10, unpinned; two separate runs, both in the
[log](../results/v2/netns_linux_docker.txt)), 3 M-message synthetic feed at
1 M msgs/s. Every run of every scenario passed against its golden file:

| Path | Scenario | Gaps (other line / re-request / snapshot), run 2 | p50 run 1 / run 2 | p99 run 1 / run 2 |
|---|---|---|---:|---:|
| kernel sockets (`recvmmsg`) | clean | 0 | 2.88 / 2.43 µs | 1,114 / 6.9 µs |
| kernel sockets | 1% per line, 0.2% both, 500-packet burst, duplicates, reordering | 21 / 144 / 0 | 2.75 / 2.62 µs | 3,604 / 1,737 µs |
| kernel sockets | late join, line A killed | 0 / 0 / 1 | 2.50 / 3.20 µs | 754 / 5,898 µs |
| AF_XDP (copy, generic XDP on veth) | clean | 0 | 1.82 / 1.89 µs | 9.5 / 2,884 µs |
| AF_XDP | loss and a 200-packet burst | 0 / 132 / 0 | 1.82 / 1.85 µs | 1,802 / 1,901 µs |
| DPDK (`af_packet` device) | clean | 0 / 2 / 0 | 1.73 / 1.73 µs | 11.8 / 33,030 µs |

What this does and does not show. The medians repeat to within about 0.5
µs, and the two bypass paths sit about 0.7 µs below the socket path (with a
later timestamp, so if anything that understates the difference). The tails
do not repeat at all: the same configuration's p99 moved by up to 300×
between runs, in both directions, which is the VM and the unpinned threads,
not the code. Version 1 measured the same effect (section 7: unpinned Mac
p99 from 0.5 µs to 193 ms). No conclusion about tails comes from these runs.
Under loss the tail is the recovery time by construction: a message behind
a gap waits for the gap.

**Pinned on EC2** (`c7i.2xlarge`, 4 physical cores; publisher, receiver
and book threads on three of them; the full day at 2 M msgs/s; median of
three clean runs; [summary](../results/v2/net/c7i.2xlarge/SUMMARY.md)):

| Path | Stamp | p50 | p99 | p99.9 | Max (median of runs) |
|---|---|---:|---:|---:|---:|
| Version 1 file replay, parse to book | cycle counter | 0.47 µs | 4.69 µs | 8.96 µs | 1.29 ms |
| kernel sockets, one host | kernel software receive | 6.78 µs | 16.13 µs | 22.53 µs | 166 µs |
| AF_XDP, one host | user-space poll | 5.12 µs | 14.08 µs | 20.48 µs | 172 µs |

Unlike the laptop VM, the pinned host repeats: this is the latest of three
runs on separate days, and across them the socket path's p50 was 6.78 µs
every time, AF_XDP's 4.86–5.12 µs, and p99 moved by under 0.6 µs. AF_XDP
saves about 2 µs at every percentile, although its user-space stamp comes
later than the socket path's kernel stamp, so the comparison favours
sockets. What this setup is
not: generic (copy-mode) XDP on a veth between two namespaces is a software
path end to end, with no NIC and no zero-copy, so this is the floor of what
AF_XDP saves here, not what it saves on a real NIC. That is the two-host
run's job.

Both loss runs (seeded loss on both lines plus a 500-packet burst) matched
all 251 checkpoints with queue order and the final book, with zero heap
allocations; with the 16 K-entry ring, AF_XDP dropped nothing (1.4 M drops
with the old 4 K ring). Re-request recovery took 1.2 ms at p50 on both paths.
At full speed (6.4 and 12.4 M msgs/s sent) both paths fell behind, recovered
by re-request and snapshot resync, and ended with a verified book.

![Version 2 latency at each percentile](v2_latency.png)

The chart puts each path's latency at every percentile on a "nines" axis,
where tails differ ([`plot_net.py`](../scripts/plot_net.py)), drawn from
the receiver's full histograms (`--histogram`), the three clean runs of a
path merged; a run without histograms is drawn dashed through its four
saved percentiles instead.

**Across two EC2 hosts** (`c7i.2xlarge` each, ENA, the VPC between them,
lines unicast to two ports on the receiver;
[summary](../results/v2/net2/c7i.2xlarge/SUMMARY.md)):

| Path | Stamp | p50 | p99 | p99.9 | Max (median of runs) |
|---|---|---:|---:|---:|---:|
| kernel sockets | kernel software receive | 15.62 µs | 39.94 µs | 56.32 µs | 319 µs |
| AF_XDP (copy mode, generic XDP on ENA) | user-space poll | 11.52 µs | 33.79 µs | 48.13 µs | 262 µs |

(The earlier two-host run: 15.36 and 11.26 µs at p50.) The network itself
adds about 8.8 µs at p50 to the socket path and 6.4 µs to AF_XDP, and
AF_XDP's saving grows from about 2 to about 4 µs at p50 and from 2 to 6 µs
at p99 once a real NIC and driver are in the path,
presumably because the work AF_XDP skips (the IP and UDP stack, the
socket queue, the system call per batch) costs more behind a real driver
than on a veth; this run does not break that down. Wire to book is measured on the receiver alone (its
receive stamp to its own clock after the book update), so the hosts'
clocks never need to agree. ENA reports no PTP clock and no hardware
receive stamping, so the rows are software and poll stamps. Zero-copy
AF_XDP was refused by this ENA driver and the run fell back to copy mode;
the receiver's interface was set from 8 queues to 1 for the run so that
every feed packet reached the one queue the socket binds, and restored
afterwards. That run used generic XDP, where zero-copy cannot work at all;
the two-host script now asks for native-mode, zero-copy AF_XDP (lowering
the MTU to the 3498 ENA's native XDP allows) and falls back step by step,
naming the mode that ran (not yet run on EC2), and `mode=net2-dpdk` runs
DPDK on a second interface (results above, in §17.4).

Every run passed against the golden file, including both loss runs (all
251 checkpoints with queue order) and both full-speed runs (recovered by
re-request and snapshot resync).

**Why the two-host loss runs have a millisecond median.** The first two-host
run's loss runs had a median of 3.7 ms (sockets) and 5.1 ms (AF_XDP), against
about 11 µs for the same runs on one host. The full histograms explain it:

| Loss run | Messages waiting > 100 µs | > 10 ms | Gaps |
|---|---:|---:|---:|
| kernel sockets, one host | 42.3% | 38.6% | 3,908 |
| AF_XDP, one host | 42.9% | 39.1% | 1,205 |
| kernel sockets, two hosts | 55.4% | 51.0% | 7,914 |
| AF_XDP, two hosts | 56.7% | 52.3% | 5,587 |
| any clean run | 0.0% | 0.0% | 0 |

A loss run's latency has two clusters, microseconds and tens of
milliseconds. The slow cluster is mostly the verification itself: these are
the runs that walk every order queue at each of the 251 checkpoints, which
holds the book thread for tens of milliseconds while messages queue behind
it (the clean runs, which skip the walk, have no slow cluster at all), plus
the messages waiting behind gaps. On one host the slow cluster holds about
42% of messages, so the median sits in the fast one; across two hosts the
lines arrive further apart, short gaps between them open two to five times
as often, and the slow cluster passes 50%, so the median jumps across.
The p90s were already milliseconds in both setups. So the median of a loss
run is not a latency figure; the clean runs are, and the loss runs prove the
book.

**On bare metal** (`c7i.metal-24xl`, 48 physical cores, no hypervisor, the
same Xeon 8488C; same day, rate, pinning and method, current code with the
lookahead and huge pages; one host
[summary](../results/v2/net/c7i.metal-24xl/SUMMARY.md), two hosts
[summary](../results/v2/net2/c7i.metal-24xl/SUMMARY.md)):

| Path | Stamp | p50 | p99 | p99.9 | Max (median of runs) |
|---|---|---:|---:|---:|---:|
| Version 1 file replay, parse to book | cycle counter | 0.37 µs | 0.75 µs | 1.65 µs | 1.21 ms |
| kernel sockets, one host | kernel software receive | 4.99 µs | 8.96 µs | 12.54 µs | 178 µs |
| AF_XDP, one host (generic XDP, veth) | user-space poll | 3.46 µs | 7.81 µs | 11.52 µs | 148 µs |
| kernel sockets, two hosts | kernel software receive | 4.99 µs | 9.73 µs | 14.34 µs | 92 µs |
| AF_XDP, two hosts (native XDP on ENA, copy mode) | user-space poll | 3.65 µs | 8.45 µs | 12.29 µs | 94 µs |

| Same path, VM → bare metal | p50 | p99 |
|---|---|---|
| Version 1 file replay | 0.47 → 0.37 µs | 4.69 → 0.75 µs |
| kernel sockets, one host | 6.78 → 4.99 µs | 16.13 → 8.96 µs |
| AF_XDP, one host | 5.12 → 3.46 µs | 14.08 → 7.81 µs |
| kernel sockets, two hosts | 15.62 → 4.99 µs | 39.94 → 9.73 µs |
| AF_XDP, two hosts | 11.52 → 3.65 µs | 33.79 → 8.45 µs |

What changes and what does not:

* **The network's cost was mostly the VM.** On the VM, going from one host
  to two added 8.8 µs at p50 to sockets and 6.4 µs to AF_XDP; on bare metal
  it adds 0 and 0.2 µs, and under 1 µs at p99. The software path on one
  host (veth, namespaces) and the ENA path between two hosts now cost about
  the same. The runs do not separate the parts of the VM's cost (vCPU
  scheduling, interrupt delivery through the hypervisor, the virtualised
  ENA path), and the bare-metal hosts were not in a cluster placement
  group either, so this is the cost of that VM setup, not of any one cause.
* **AF_XDP's saving stays about 1.3–1.5 µs at p50 and 1.2 µs at p99** on
  bare metal, in both setups; on the VM it grew to 4–6 µs across two hosts,
  which is consistent with the VM's extra per-packet cost falling mostly on
  the kernel's receive path.
* **Version 1's p99 falls 6×** (4.69 → 0.75 µs) while its p50 falls 20%:
  the VM's tail was interference, the same effect section 7 measured on an
  unpinned Mac. Its extreme tail (beyond 99.99%) is now above the network
  paths' (max 1.21 ms), which may be the file's pages being faulted in
  from the mapping, a cost the network paths do not have; not checked.
* **AF_XDP on two bare-metal hosts (3.65 µs) is below DPDK on two VMs
  (4.03 µs).** Different machines: DPDK was not run on bare metal, so this
  does not rank the two.
* **Recovery.** Re-request recovery p50 is 1.1–1.3 ms everywhere. Its p99 is
  about 5 ms for AF_XDP against 55–58 ms for sockets, the same order as on
  the VM (10–19 against 111–132 ms). Not explained yet: the socket path's
  loss runs also have more gaps filled by the other line, so the two paths
  do not see the same gaps.
* **Full speed:** three of four runs ended with a verified book; the fourth
  (two hosts, AF_XDP) found the lost-close bug described in §17.3, fixed
  since.

![Version 2 latency on bare metal](v2_latency_metal.png)

## 18. PerfGuard: performance gates in CI

Tests catch a wrong book; PerfGuard catches a slower one, on every push and
pull request ([`tools/perfguard.cpp`](../tools/perfguard.cpp)).

| Gate | Fails when | Why it can gate in CI |
|---|---|---|
| Allocation (`perfguard run`) | any heap allocation after warmup | an allocation count does not depend on the machine |
| Instruction count (`perfguard count` under Cachegrind, [`bench/cachegrind_gate.sh`](../bench/cachegrind_gate.sh)) | head's book replay executes more than 1% more instructions than base's | Cachegrind counts executed instructions, not time: two builds of the same code give exactly the same count on any load |

Both gates are proven able to fail: CI builds a deliberate regression for
each (`FH_INJECT_HOT_ALLOC`, `FH_INJECT_SLOW_BOOK`) and passes only if the
gate rejects it.

**Input.** The first 10 M messages of the 2019-12-30 day (to 09:32:05, so it
includes the open, not only pre-market quoting), sliced as a prefix so every
order a later message refers to is inside it. CI fetches it from Nasdaq's
public file, reading only the first few hundred MB of the 3.5 GB download,
checks it against a pinned SHA-256 and caches it by that hash; the data is
never stored in the repository.

**Same job, both builds.** Base (the merge base of a pull request, or the
previous commit on a push) and head are built and counted in one job, on the
same runner image and compiler, so a compiler update on the runners cannot
show up as a regression. Only the replay after a 1 M-message warmup is
counted (Valgrind client requests with `--instr-at-start=no`), so the book's
construction and the file mapping do not dilute the result. On CI's x86-64
runner: 2,477,350,899 instructions for 7.9 M book messages, about 314 per
message, identical for two builds of the same code; the deliberately slowed
build counts 38.5% more. On arm64 the same replay is 2.35 G (298 per
message): counts depend on the instruction set and the compiler, which is
why both builds are counted in one job and only their ratio is gated.

**What it does not catch, and the timing gate that does.** Instructions are
not time: a change that keeps the count but adds cache misses (a worse
memory layout, say) passes it. The timing gate catches that, on a pinned
EC2 host, so it runs on demand (benchmark workflow `mode=perfguard`, about
10 minutes, a few cents) rather than on every push
([`bench/perfguard_timing.sh`](../bench/perfguard_timing.sh),
[`perfguard_compare.py`](../scripts/perfguard_compare.py)):

* base and head are built on the same host and timed on one pinned core
  with `perfguard run`, in alternating rounds (base, head, head, base, ...),
  so drift in the machine lands on both;
* a metric regresses only if head's median is worse by more than its
  threshold **and** at least 90% of head's runs are slower than base's
  median, so one unlucky run cannot fail the gate: untimed time per book
  message and p50 at 3%, p99 at 10%, p99.9 at 20% (looser where runs vary
  more); p99.99 and max are reported, not gated;
* `self_test` also runs head against a deliberately slowed head, which must
  fail.

Checked on Linux: the same build on both sides passes (every metric within
4%); the slowed build fails on time per message (+24.5%, every head run
slower than base's median). That machine's clock steps every 41.67 ns, so
its p50 could not move; on EC2 the timer resolves 15 ns (`perfguard` measures it at start).

**On EC2** (`c7i.2xlarge`, CPU 1, 4 rounds of 3 runs per build,
[run](https://github.com/Tharun-Maheswararao/itch_feed_handler/actions/runs/46228551076),
[summary](../results/perfguard/c7i.2xlarge/SUMMARY.md)), Version 2.0 as base
against `main` on 29 November 2026 as head:

| Metric | v2.0 | main | Change | Head runs slower than base's median |
|---|---:|---:|---:|---:|
| ns per book message, untimed | 125.7 ns | 110.4 ns | **−12.1%** | 0% |
| p50 | 159.6 ns | 139.6 ns | −12.5% | 0% |
| p99 | 906.3 ns | 779.6 ns | −14.0% | 0% |
| p99.9 | 1,692.9 ns | 1,519.6 ns | −10.2% | 8% |
| p99.99 (reported only) | 9,812.9 ns | 8,959.6 ns | −8.7% | 0% |

PASS, and not by a hair: every head run beat base's median on time per
message, p50 and p99. `perfguard run` applies each message as it is parsed,
without the receiver's prefetch lookahead, so the gain comes from the other
book changes since v2.0, most likely the huge pages (§10 item 5), which
gave a similar 10% in Docker. The self-test in the same run
([summary](../results/perfguard/c7i.2xlarge/self_test/SUMMARY.md)) failed
as it must: the slowed build at +13.3% per message and +9.6% at p50, every
one of its runs slower than base's median.

---

## 19. Production hardening

### 19.1 Live counters

A feed handler is watched while it runs, not only read about afterwards.
`itch_receiver --stats FILE` writes one JSON line per interval (default one
second, `--stats-interval-ms`; `-` writes to stdout):

```json
{"t_ms": 1487, "final": true, "packets_a": 14165, "packets_b": 14311, "packets_recovered": 0,
 "messages": 607078, "book_msgs": 578571, "msgs_per_sec": 408256, "expected": 607079,
 "duplicates": 14163, "gaps": 0, "gap_open": false, "gap_requests": 0, "snapshots_loaded": 0,
 "overflow": 0, "kernel_drops": 0, "ring_depth": 0, "sessions": 1, "day_state": "C",
 "lat_interval": 3, "lat_samples": 6434,
 "p50_ns": 2015, "p99_ns": 4031, "max_ns": 328000}
```

([`live_stats.hpp`](../include/fh/net/live_stats.hpp)) The rules that keep
it off the hot path:

- **One writer per field.** The receiver thread owns the packet, message,
  gap and recovery counters; the book thread owns the book count and the
  latency. Each group sits on its own cache lines, so the two hot threads
  never write the same line. They publish with relaxed stores, a dozen after
  each receive batch; nothing waits on a lock.
- **Expensive counters less often.** Kernel drops cost a system call on the
  AF_XDP and DPDK paths (`XDP_STATISTICS`, `rte_eth_stats_get`), so they go
  out every 1,024 batches and while idle, not every batch. The ring depth is
  read by the stats thread itself from the ring's published indices.
- **Latency per interval.** The book thread records each sampled message
  into a second histogram; when a sampled message finds the interval over,
  it publishes that histogram's p50, p99, max and sample count and starts a
  new one. The five fields are replaced under a sequence counter (stored
  with release, read with acquire and checked twice, so ThreadSanitizer can
  follow it without fences), so a line never mixes two intervals. A quiet
  feed publishes nothing new; `lat_interval` says which interval a line
  shows.
- **No allocation.** The stats thread formats integers only, because
  floating-point `printf` may allocate in some C libraries, into a stack
  buffer and calls `write()`. The heap-allocations-after-warmup check counts
  every thread, so it covers the stats thread too: a run with `--stats` on
  still reports 0.
- **A final line with the totals.** After the receiver and book threads stop,
  the main thread publishes once more and writes `"final": true`. Its
  counters equal the report's (`msgs_per_sec` there is the whole run's
  average). `Net.LiveCountersTrackTheRun` checks that: lines every 20 ms
  during a run with loss, every counter non-decreasing, and the last line
  equal to the report.

### 19.2 Sessions: day after day, and a restart mid-day

A real feed runs every day, and each day is a new MoldUDP64 session whose
sequence numbers start again at 1. Version 2 used to stop at the end of its
session and drop every packet of any other session. Now:

- **Following the next session.** `itch_receiver --sessions N` ends after N
  sessions; `--sessions 0` follows every session until stopped. The arbiter
  ([`arbiter.hpp`](../include/fh/arb/arbiter.hpp), `follow_sessions`) still
  drops a different session while the current one runs, because that is
  either a stray publisher or the next day starting early on one line. Once
  the current session has *ended* (end of session seen and every message
  delivered), the first packet of a new session starts it: the reorder
  buffer is emptied, `expected` goes back to 1, and the sink hears
  `session_started()` before the first message. Late copies of the old
  session on the other line are then dropped as stale. The receiver pushes a
  `SessionStart` control message down the ring; the book thread finishes the
  old day (final book against the golden file, invariants), clears the book
  and restarts the per-message digest chain and the checkpoint index, so
  every day is verified in full, not just the first. The receive loop
  forgets the last session's re-request state. Between sessions the feed
  is silent, which is not an error: `--next-session-timeout-s` (default a
  day) replaces the idle timeout there.
- **Start and end of day.** ITCH system events (`S` messages: O start of
  messages, S start of system hours, Q market open, M market close, E end of
  system hours, C end of messages) are recorded per session into a fixed
  buffer: the report prints them (`trading-day events OC|OC`), the JSON has
  `day_events`, and the live counters carry the latest as `day_state`. They
  are reported, not enforced: a receiver that joined late never saw the open.
- **Restart mid-day.** A receiver that dies and is restarted has new
  sockets and an empty book; its first packet is far past sequence 1, so the
  gap is wider than the snapshot threshold and it starts from a snapshot,
  exactly like a late joiner (§17.3).

Tests: `Arbiter.FollowsTheNextSessionAfterEndOfSession` (day 2 starting
early on line B is dropped; after day 1's end, day 2 with its first packet
lost on line A is followed, the gap filled by B, and an old day-1 copy is
dropped) and `Arbiter.WithoutFollowingAnEndedSessionStaysPut`. Over
loopback, `Sessions.FollowsTheNextDaysSession` publishes two days back to
back (day 2 with 1% loss on line A): every checkpoint of both days and
both final books match, events `OC|OC`. `Sessions.RestartMidDayFromASnapshot`
stops a receiver 40% into the day, closes its sockets, starts a fresh one on
the same ports, and checks that it loads one snapshot, matches every
checkpoint after it and the final book. All three also pass under
ThreadSanitizer.

### 19.3 No exceptions after warmup

A `throw` costs a heap allocation (`__cxa_allocate_exception`, which uses
`malloc`, so the operator-new counter never sees it) and a stack unwind:
tens of microseconds, even when the exception is caught a frame later and
nobody outside ever knows. So a hot path must not throw, and like the
allocation rule this is checked, not assumed.

[`exception_counter.cpp`](../src/exception_counter.cpp), in the same
`fh_alloc_counter` library, defines `__cxa_throw`, the Itanium C++ ABI
function every `throw` calls, counts the call, and hands over to the C++
runtime's own through `dlsym(RTLD_NEXT)`. The receiver reads the count at
warmup and at the end, as it does for allocations, and **a run that threw
anything after warmup fails**, caught or not. It prints `exceptions thrown
after warmup OK (0)` and writes `exceptions_after_warmup` to its JSON.

In CI, the `network` job's runs (clean, loss with re-requests, late join,
AF_XDP) already fail when `itch_receiver` fails, so every push checks it on
Linux under recovery as well as clean. `FifoAlloc.ExceptionCounterCountsThrows`
checks the counter itself, and `FifoAlloc.ReplayThrowsNothing` replays a
whole synthetic feed through the book with no throw in the process.

Coverage differs by platform. On Linux every throw is counted, including
those inside libstdc++ (`std::vector::at` out of range, `std::stoi`), which
reach `__cxa_throw` through the dynamic linker; the test checks that case
there. On macOS, libc++ binds its own throws to libc++abi directly
(two-level namespace), so only throws compiled into the program are seen.
Sanitizer builds leave the counter out, as they do the allocation counter.

### 19.4 Capture and replay, bit for bit

`--capture` (§17.2) writes what the arbiter *delivered*: enough to rebuild
the book, not to see how the receiver got there. When a live run goes wrong
(a gap filed the wrong way, a snapshot loaded at the wrong moment), the
interesting part is the order in which things reached the arbiter, and that
is what a recording keeps ([`recording.hpp`](../include/fh/net/recording.hpp)).

`itch_receiver --record FILE` appends, on the receiver thread and in the
order it handled them:

| Record | Holds | Why the replay needs it |
|---|---|---|
| packet | every packet from line A, line B and recovery, with line, arrival stamp and stamp source | the arbiter's input, and the stamps that time each gap |
| snapshot | each snapshot the recovery thread fetched, every byte | replayed at the same point it is loaded (or discarded) the same way |
| request | each gap re-request sent | the gap is then filed under "re-request", as it was live |

`itch_receiver --replay FILE` reads it into memory and plays it back as one
more `RxPath` (`ReplayRx`), through the same arbiter, sink, ring and book
thread. Recovery is not started (its answers are in the recording); a
snapshot record is handed to the book thread through the same control
message as a live one. The arbiter sees the same input in the same order
with the same stamps, so everything it decides is the same: the delivered
bytes, every gap with its duration and how it was filled, the checkpoints
and the final book. Only wire-to-book latency differs, because the book
thread reads the clock of the replay.

`Replay.RecordingReplaysBitForBit` records a run that uses everything: a
late join from a snapshot, 1% loss on each line and 0.3% on both (filled by
the other line and by re-requests), duplicates and reordering. Replaying it
gives an identical capture, byte for byte, and identical counts per line,
duplicates, overlaps, buffered and stale packets, gaps by kind,
re-requests, snapshots, recovery-time percentiles, checkpoints and final
book. By hand on the M4: a 607,078-message synthetic feed (19.5 MB) at
1 M msgs/s with 1% loss on each line and 0.2% on both records 40 MB (both
lines, about twice the feed); replayed, it gives the same report line for
line (32 gaps: 3 by the other line, 29 by re-request, the same recovery
times) and a byte-identical capture, in 0.04 s. `Replay.TruncatedRecordingIsRefused`: a recording is checked when
opened, not halfway through.

Recording writes through a 4 MB stdio buffer on the receiver thread, so a
recording run's latency is not a benchmark; a production setup would record
from a network tap instead.

