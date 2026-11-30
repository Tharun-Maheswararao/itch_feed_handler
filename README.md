# ITCH 5.0 feed handler

![Live AAPL book replayed from the 30 Dec 2019 Nasdaq feed](docs/live_book.gif)
[![CI](https://github.com/Tharun-Maheswararao/itch_feed_handler/actions/workflows/ci.yml/badge.svg)](https://github.com/Tharun-Maheswararao/itch_feed_handler/actions/workflows/ci.yml)

This program replays a full trading day of real Nasdaq TotalView-ITCH 5.0 data
(**268,744,780 messages, 8.25 GB**) through a two-thread pipeline: a parser, a
lock-free SPSC ring, and an order-book builder. It rebuilds the book for every
stock and reports end-to-end tail latency.

The optimized book is checked against a deliberately simple golden model
**after every one of the 263 M book messages**, using a running hash of book
state.

Later versions publish the book over the network and then receive the feed
over a real network, as a production feed handler does. At a glance:

| Part | What it adds | Headline result |
|---|---|---|
| [Version 1](#results) | file replay: parser, lock-free SPSC ring, book builder | **466 ns p50, 3.09 µs p99** parse to book at 2 M msgs/s; 7.69 M msgs/s unpaced; pinned `c7i.2xlarge` |
| [Stage B](#stage-b-lock-free-vs-the-alternatives) | this ring against Rigtorp's SPSCQueue, Boost.Lockfree and a mutex queue | across cores **+17% over Rigtorp, +27% over Boost**; [across sockets](#same-core-different-cores-different-sockets-bare-metal-2-sockets) (bare-metal 2-socket `c7i.metal-48xl`) **+55% and +94%** |
| [Version 1.1](#version-11-publishing-the-book-over-the-network) | book snapshots streamed over **ZeroMQ PUB + Protobuf** | no measurable latency cost (p99 2.61 µs off, 2.51–2.64 µs on); 0 of 761 snapshots missed |
| [Version 2, C0](#version-2-the-book-over-a-real-network-path-stage-c) | **order-level FIFO book**: every order's queue position, zero heap allocations | within 2% of Version 1's aggregated book (102.2 vs 100.6 ns per message) |
| [Version 2, C1–C4](#version-2-the-book-over-a-real-network-path-stage-c) | MoldUDP64 over redundant A/B lines, gap recovery, **AF_XDP and DPDK** kernel bypass | **3.65 µs p50 wire to book** with AF_XDP across two bare-metal hosts (4.99 µs with kernel sockets); DPDK 4.03 µs on two VMs; book exact under injected loss |
| [Hardening](docs/DESIGN.md#19-production-hardening) and [PerfGuard](docs/DESIGN.md#18-perfguard-performance-gates-in-ci) | live counters, day-after-day sessions, no exceptions after warmup, bit-for-bit record/replay; CI gates on allocations, instruction count and EC2 timing | 251 of 251 checkpoints and 0 allocations in every network run |

## Results

Pinned-core run on Linux, produced by the [Linux benchmark workflow](.github/workflows/benchmark.yml)
([run](https://github.com/Tharun-Maheswararao/itch_feed_handler/actions/runs/36891000656),
[summary](results/linux/SUMMARY.md)).

> **Host:** AWS `c7i.2xlarge`, Intel Xeon Platinum 8488C (4 physical / 8
> logical cores), Ubuntu 24.04 (kernel 7.0), gcc 13.3.0, `-O3 -march=native`.
> Parser and book thread **pinned to two separate physical cores**. Clock:
> `rdtsc`, 0.42 ns per tick. Latency is measured on a **random 1-in-16 sample**
> of messages (16.5 M samples per run, see below why); one configuration
> times every message for comparison.

**Correctness: the optimized two-thread pipeline equals the golden model.**

| Check | Linux, full day ([log](results/linux/logs/verify_full_day.txt)) | Mac, cut at 12:00:00 ([log](results/logs/verify_until_noon.txt)) |
|---|---|---|
| Book messages compared | 263,250,843 | 132,659,542 |
| Per-message hash chain (digest after *every* message) | ✅ identical (251 checkpoints) | ✅ identical (126 checkpoints) |
| Full book state, every level of every stock | ✅ (book is empty at end of day) | ✅ **1,771,377 live orders** |
| Invariants (level = Σ orders, sorted, no duplicates) | ✅ both books | ✅ both books |
| Unknown refs / overfills / duplicate adds | 0 / 0 / 0 | 0 / 0 / 0 |

The full-day digest `1f3f7b7bcfdf76de` is **bit-for-bit identical on x86-64
with gcc and on Apple Silicon with clang**
([Mac log](results/logs/verify_full_day.txt)): the same 263 M-message book
history is rebuilt on both.

**End-to-end latency** (parser stamp → book updated), full day, median of 5
runs after 1 warmup:

| Configuration | Timed | Throughput | p50 | p90 | p99 | p99.9 | max |
|---|---:|---:|---:|---:|---:|---:|---:|
| **unpaced** | 1/16 | **7.69 M msgs/s** (7.47–7.73) | 2.13 ms | 2.29 ms | 2.68 ms | 3.71 ms | 4.50 ms |
| **paced 2 M msgs/s** | 1/16 | 2.00 M msgs/s | **466 ns** | **680 ns** | **3.09 µs** | 8.75 µs | 1.30 ms |
| paced 2 M msgs/s, **live view on** | 1/16 | 2.00 M msgs/s | 480 ns | 706 ns | 3.25 µs | 8.75 µs | 1.28 ms |
| paced 2 M msgs/s, every message timed | all | 2.00 M msgs/s | 466 ns | 693 ns | 4.59 µs | 8.75 µs | 1.28 ms |

Across the five paced runs: p50 466 ns in every run, p90 680 ns, and **p99
2.99–3.25 µs**. Book update alone (t2 − t1): p50 150–153 ns, p99 586–600 ns.
At 2 M msgs/s the ring never held more than 5,307 messages at a sample.

**Components** ([micro_bench log](results/linux/logs/micro_bench.txt)), single
threaded unless noted:

| Component | Cost |
|---|---|
| Parser | **10.3 ns/msg: 97 M msgs/s**, 3.0 GB/s (full file in page cache) |
| Golden book (`unordered_map` + `std::map`) | 319 ns per book message |
| Fast book (open addressing + sorted vectors) | **86 ns per book message, 3.7× faster** |
| SPSC ring, 48-byte messages, 2 threads, unpinned | 45.6 ns/msg at batch 1, 25.7 at batch 8, 16.4 at batch 32 |

**How to read this:**

* **Pinning makes the tail repeatable.** On the unpinned Mac, paced p99 ranged
  from 0.5 µs to 193 ms between runs. Pinned on Linux, over the full day
  rather than a slice, it stayed within 3.0–3.3 µs, and the every-message p99
  (4.59 µs) reproduced the first Linux run (4.48 µs) on a different physical
  host. Stamps use the *scheduled* arrival time (coordinated-omission
  correction), so stalls are charged to latency rather than hidden.
* **Why sample.** Timing a message costs two `rdtsc` reads and three histogram
  updates, about as much as the book update itself. Timing every message
  measured a pipeline running at half speed: unpaced throughput was 3.18 M
  msgs/s, and the book thread's extra busy time added queueing that pushed
  paced p99 to 4.4–5.3 µs. With a random 1-in-16 sample, unpaced throughput
  is 7.69 M msgs/s (what the untimed pipeline does) and p99 is 3.0–3.3 µs.
  p50, p99.9 and max are unchanged, so sampling does not hide spikes: each
  timed message also records the ring depth, and a stall delays every message
  behind it.
* **The split between queue wait and book update is approximate.** `rdtsc`
  does not wait for earlier instructions to finish, so where "queue" ends and
  "book" begins is only good to tens of nanoseconds. Sampled and
  every-message runs have the same end-to-end p50 (466 ns) but split it
  320 + 153 and 246 + 233 ns. Use the end-to-end figures.
* **Unpaced is a throughput test.** The parser is about 8× faster than the
  book, so the ring stays full and each message waits behind the ~16k ahead
  of it. The 2.1 ms "latency" is that backlog (16384 × 130 ns), not a
  property of the code.
* **The live view does not affect the pipeline.** With it on, p99 is
  3.04–3.41 µs against 2.99–3.25 µs off: the ranges overlap.
* **Why the pipeline costs more per message than its parts: diagnosed.**
  Single threaded, the fast book costs 82.5 ns per message, but inside the
  pipeline a book update took 220–280 ns. A dedicated run
  ([report](results/linux/diagnose/DIAGNOSE.md), pinned, 04:00–12:00, 132.7 M
  book messages) separated the causes:

  | Experiment (same instance) | Consumer cost | Throughput |
  |---|---:|---:|
  | Single thread, untimed | 123 ns/msg | 8.16 M/s |
  | Single thread, timed with the pipeline's own clock reads | 220 ns/msg | 4.55 M/s |
  | Pipeline, untimed | 135 ns/msg | 7.41 M/s |
  | Pipeline, every message timed | 255 ns/msg | 3.92 M/s |
  | Pipeline, timed, ring batch 8 | 232 ns/msg | 4.31 M/s |
  | Pipeline, timed, both threads on one core's hyperthreads | 241 ns/msg | 4.15 M/s |

  1. **Measuring every message is the main cost.** Two `rdtsc` reads and three
     histogram updates per message nearly halve throughput, single threaded
     (123 → 220 ns) and in the pipeline (7.41 → 3.92 M/s) alike, partly
     because they stop the CPU overlapping one message's cache misses with
     the next. Untimed, the pipeline is within 10% of the single thread.
  2. **Cross-core traffic is real but small.** Publishing the ring indices
     every 8 messages instead of every message adds 6–10% throughput and cuts
     the extra L1 misses caused by the ring by 76% (`perf stat`), and raw ring
     transfer drops from 92.5 to 17.1 ns per message at batch 32. Moving both
     threads onto one physical core gains only 6%.
  3. **Memory is not the difference.** dTLB misses are the same with and
     without the pipeline (about 0.14 per message: the huge pages work), and
     context switches stay under 200 per run (pinning holds).

  At 2 M msgs/s batching did not help: p50 was 506 ns either way, and p99 was
  5.9–6.1 µs at batch 1 against 6.3–7.3 µs at batch 32. The default therefore
  stays at batch 1; `--ring-batch 8` is the throughput setting. The fix for
  the measurement cost is the sampling now used above.

### Charts

Built from [`results/linux/`](results/linux) by `python3 scripts/plot_results.py --results results/linux --out docs/linux`.

![Latency histogram](docs/linux/latency_histogram.png)
![Latency percentiles](docs/linux/latency_percentiles.png)
![Queue wait vs book update](docs/linux/latency_breakdown.png)
![Message mix](docs/linux/message_mix.png)
![Run-to-run stability](docs/linux/throughput_runs.png)

### Apple M4 results (unpinned, indicative)

Same code on a MacBook Pro (Apple M4, 4 performance + 6 efficiency cores,
16 GB RAM, macOS 15.6.1, Apple clang 17, `-O3 -mcpu=native`). macOS cannot pin
threads, the 8.25 GB file did not fit in page cache next to other apps, and the
`cntvct_el0` counter advances in 41.67 ns steps. Paced runs therefore replay
04:00–10:00, which includes the open and fits in RAM.

| Configuration | Book msgs | Throughput | p50 | p90 | p99 | p99.9 | max |
|---|---:|---:|---:|---:|---:|---:|---:|
| unpaced, full day | 263.3 M | 7.10 M msgs/s (7.07–7.21) | 2.23 ms | 2.42 ms | 3.08 ms | 5.51 ms | 21.5 ms |
| paced 2 M msgs/s, 04:00–10:00 | 38.0 M | 2.00 M msgs/s | 183 ns | 263 ns | 607 ns | 4.85 ms | 9.00 ms |
| paced 2 M msgs/s, live view on | 38.0 M | 2.00 M msgs/s | 183 ns | 263 ns | 527 ns | 1.28 ms | 3.27 ms |

Book update alone: p50 125 ns, p99 335–375 ns. Fast book 63–67 ns against
274–352 ns for the golden model (4.1–5.6×); parser about 5 ns/msg from page
cache. Paced p99 swung from 471 ns to 52 µs across runs in this session, and up
to 193 ms in an earlier, more heavily loaded one. The M4 is faster per message;
only pinned Linux gives a repeatable tail. CSVs: [`results/`](results); charts:
[histogram](docs/latency_histogram.png), [percentiles](docs/latency_percentiles.png),
[breakdown](docs/latency_breakdown.png), [stability](docs/throughput_runs.png).
An earlier attempt at 5 M msgs/s over the full day (74% load, paging from SSD)
is kept in [`results/logs/first_attempt_paced_5M/`](results/logs/first_attempt_paced_5M).

### Reproducing on Linux

The benchmark spec calls for Linux with pinned cores. On a compute-optimized
EC2 instance (e.g. `c7i.2xlarge`, or `c7g` for Graviton) with at least 16 GB
RAM, so the whole day stays in page cache:

```bash
sudo dnf install -y gcc-c++ cmake git python3-pip && pip3 install pandas matplotlib pillow
git clone https://github.com/Tharun-Maheswararao/itch_feed_handler.git && cd itch_feed_handler
curl -L -o data/12302019.NASDAQ_ITCH50.gz "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/12302019.NASDAQ_ITCH50.gz" && gunzip -k data/12302019.NASDAQ_ITCH50.gz
sudo cpupower frequency-set -g performance   # optional: stable clocks
bench/run_benchmark.sh data/12302019.NASDAQ_ITCH50
```

On Linux the script pins the parser and book threads to two physical cores and
replays the **full day** in every configuration. It writes the CPU model, core
count, compiler, flags and clock to every CSV row and regenerates every chart
in `docs/`.

**Or let GitHub Actions do it.** The [Linux benchmark](.github/workflows/benchmark.yml)
workflow launches a temporary EC2 instance, runs all of the above with pinned
cores, uploads the results as an artifact, opens a pull request adding
`results/linux/` and `docs/linux/`, and always terminates the instance. It
costs about $0.50 per run. One-time AWS setup:
[docs/AWS_BENCHMARK.md](docs/AWS_BENCHMARK.md).


## Stage B: lock-free vs the alternatives

The same pipeline, with the queue swapped by one template parameter
(`run_pipeline<Queue>`), against three alternatives:

| Queue | What it is | Version |
|---|---|---|
| `spsc` | this repo's ring ([`spsc_queue.hpp`](include/fh/queue/spsc_queue.hpp)) | this repo |
| `rigtorp` | Erik Rigtorp's SPSCQueue, vendored unmodified | [`1053918`](third_party/rigtorp/VERSION) |
| `boost` | `boost::lockfree::spsc_queue`, compile-time capacity | 1.83 (Ubuntu), 1.92 (Mac) |
| `mutex` | `std::mutex` + `std::condition_variable` baseline ([`mutex_queue.hpp`](include/fh/queue/mutex_queue.hpp)) | this repo |
| `spsc_unaligned` | this repo's ring with **unpadded** indices, to measure false sharing | this repo |

Every queue gets the same 48-byte message, capacity, pinning, compiler flags,
spin-wait policy and 1-in-16 latency sampling.
[Full matrix: 60 cells](results/matrix/c7i.2xlarge/TABLE.md): 5 queues × 1K /
64K / 1M slots × same-core / cross-core × full-speed / ITCH-paced, on the
pinned `c7i.2xlarge`, median of 3 runs each.

**Correctness first: a fast queue that fails does not count.**

| Evidence | Result |
|---|---|
| Stress suite ([`test_queue_stress.cpp`](tests/test_queue_stress.cpp)): sequence must be exactly +1, random-delay interleavings, 4-slot wraparound, 48-byte payload integrity, full/empty, book hash vs golden at every checkpoint | ✅ all 5 queues, and clean under ThreadSanitizer, AddressSanitizer and UBSan, each its own CI build |
| Book differential on real data, 04:00–12:00, pinned ([logs](results/matrix/c7i.2xlarge/logs)) | ✅ PASS for all 5 queues |
| Long-run stress ([`queue_stress`](bench/queue_stress.cpp), every field of every message checked) | ✅ **207 billion messages, 0 errors** on the M4 ([log](results/stress/long_run_m4.txt): 63 B this ring, 63 B Rigtorp, 40 B Boost, 30 B unpadded, 11 B mutex; 4-slot wraparound and 1024 slots with random delays), plus [Linux](results/stress/linux_c7i.2xlarge.txt) |
| Deliberate bug: one `release` store made `relaxed` ([details](docs/DESIGN.md#13-the-deliberate-bug)) | ThreadSanitizer reports it (and CI checks it does, every push). **Apple M4: millions of corrupted messages. x86: 0**, and the machine code is byte-identical |

**Headline: cross-core, 64K slots** (pinned Xeon Platinum 8488C):

| Queue | Unpaced throughput | Paced at the open: p50 | p90 | p99 | p99.9 | max |
|---|---:|---:|---:|---:|---:|---:|
| **spsc (this repo)** | **7.10 M msgs/s** | **706 ns** | 4.59 µs | 21.3 µs | 396 µs | 455 µs |
| rigtorp | 6.08 M msgs/s | 773 ns | 4.48 µs | **19.2 µs** | **355 µs** | **419 µs** |
| boost | 5.60 M msgs/s | 800 ns | 10.2 µs | 983 µs | 1.28 ms | 1.30 ms |
| spsc, unpadded | 4.90 M msgs/s | 826 ns | 10.5 µs | 1.01 ms | 1.28 ms | 1.29 ms |
| mutex | 2.23 M msgs/s | 8.11 µs | 192 ms | 273 ms | 276 ms | 276 ms |

"Paced" replays the ITCH timestamps of 09:30:00–09:33:00 at 10× real time,
which includes the opening burst; the messages before 09:30 build the book
untimed.

**What the matrix shows:**

* **The tail gap dwarfs the median gap.** The mutex queue's p50 is 11× the
  lock-free ones, but its p99 is about 13,000×. Every handoff takes the
  lock, and a blocked side sleeps in the kernel and must be woken, so during
  the opening burst it falls 200+ ms behind.
* **This repo's ring has the highest throughput across cores**: +17% over
  Rigtorp (7.09–7.12 against 6.06–6.08 M/s in every run), +27% over Boost,
  3.2× the mutex. On paced latency at 64K it ties Rigtorp (p99 ranges
  19.6–23.9 against 17.5–21.3 µs).
* **Boost's gap comes from coherence traffic.** It keeps no cached copy of the
  other side's index, so every push and pop reads the other core's cache
  line. On one core, where that is cheap, it matches the others (6.56 M/s);
  across cores it drops to 5.60 M/s and its p99 rises to about 1 ms.
* **False sharing costs 31% of throughput** and multiplies p99 by 47 (21 µs
  → 1.01 ms): `spsc_unaligned` is the same code with the four indices packed
  onto shared lines. On one core, where the "other core" shares the L1, the
  penalty almost vanishes (6.60 against 6.09 M/s).
* **Same core is cheaper but worse.** Two hyperthreads of one core
  communicate through a shared L1, giving the best p50 (466 ns for every
  lock-free queue). But they also compete for that core's execution units,
  so paced p99 is about 2 ms against about 20 µs on separate cores.
* **Capacity does not buy throughput** (the book is the bottleneck: 7.08–7.16
  M/s from 1K to 1M slots). It buys burst absorption: at 1K slots the opening
  burst fills every ring, and Rigtorp's p99 rises to 737 µs and Boost's to
  3.3 ms. This repo's ring held 16.6–31.6 µs in two of three runs (one run:
  1.72 ms). Past 64K there is little further gain.
* **Across sockets the gap widens** (bare-metal 2-socket run below): this
  ring loses 18%, Rigtorp 38% and Boost 43%, so its lead grows to +55% over
  Rigtorp and +94% over Boost. The more expensive a cross-core cache miss,
  the more the design matters (`perf c2c` explains why, below).

Why each queue behaves as it does, from reading their code and profiling the
hot cache line: [DESIGN.md section 14](docs/DESIGN.md#14-design-comparison-rigtorp-and-boost).

![Percentiles: four queues](docs/matrix/c7i.2xlarge/queue_percentiles.png)
![Latency CDF: four queues](docs/matrix/c7i.2xlarge/queue_cdf.png)
![False sharing: padded vs unpadded indices](docs/matrix/c7i.2xlarge/alignment.png)
![Thread placement](docs/matrix/c7i.2xlarge/placement.png)
![Ring capacity](docs/matrix/c7i.2xlarge/capacity.png)

### Same core, different cores, different sockets (bare metal, 2 sockets)

`c7i.metal-48xl`: 2 × 48-core Xeon Platinum 8488C, no hypervisor, 64K slots,
median of 3 runs ([table](results/matrix/c7i.metal-48xl/TABLE.md)). "Same
core" is the two hyperthreads of one physical core; "cross-socket" puts the
consumer on the other CPU package, so every cache-line transfer crosses the
socket interconnect.

| Unpaced throughput | same core | different cores | different sockets | cost of crossing sockets |
|---|---:|---:|---:|---:|
| **spsc (this repo)** | 9.05 M/s | **9.37 M/s** | **7.65 M/s** | −18% |
| rigtorp | **9.30 M/s** | 7.89 M/s | 4.93 M/s | −38% |
| boost | 9.08 M/s | 6.94 M/s | 3.94 M/s | −43% |
| spsc, unpadded | 8.33 M/s | 6.56 M/s | 3.75 M/s | −43% |
| mutex | 3.68 M/s | 2.11 M/s | 2.07 M/s | −2% |

| Paced at the open, p50 / p99 | same core | different cores | different sockets |
|---|---:|---:|---:|
| **spsc (this repo)** | 246 ns / 12.2 µs | **506 ns / 7.68 µs** | **1.25 µs / 328 µs** |
| rigtorp | 240 ns / 11.7 µs | 626 ns / 7.89 µs | 1.76 µs / 478 µs |
| boost | 240 ns / 12.4 µs | 573 ns / 12.8 µs | 1.60 µs / 85.6 ms |
| spsc, unpadded | 246 ns / 13.2 µs | 733 ns / 1.91 ms | 2.24 µs / 94.4 ms |
| mutex | 1.97 µs / 7.65 ms | 6.29 µs / 182 ms | 9.81 µs / 292 ms |

* **On one core all four lock-free queues are equal** (9.05–9.30 M/s, p50
  about 240 ns), because the hyperthreads share an L1 and "cross-core"
  traffic never leaves the core. The design differences only show once
  cache lines have to travel.
* **This ring's lead grows with the distance a cache line travels**: about 0%
  on one core, +19% across cores, +55% across sockets over Rigtorp.
  `perf c2c` on the same host found why: Rigtorp re-reads its *own* index
  from the shared, contended cache line on every operation (98 of 101 such
  sampled loads were cross-core misses, about 340 cycles each), while this
  ring keeps a private copy and only *stores* to the shared line
  ([reports](results/matrix/c7i.metal-48xl/c2c), DESIGN.md section 14).
* **False sharing is worse across sockets**: −30% across cores, −51% across
  sockets.
* **Bare metal is faster than the VM on the same CPU model** (9.37 against
  7.10 M/s for this ring across cores) and its same-core tail is far better
  (12 µs against about 2 ms on the VM), so the VM's same-core penalty was
  mostly the hypervisor and its neighbours, not hyperthreading itself.

![Thread placement, bare metal](docs/matrix/c7i.metal-48xl/placement.png)
![False sharing, bare metal](docs/matrix/c7i.metal-48xl/alignment.png)

Rebuild everything with `bench/run_matrix.sh data/12302019.NASDAQ_ITCH50`, or
on EC2 with the [Linux benchmark workflow](.github/workflows/benchmark.yml)
in `mode=matrix`. Each cell writes a `run_stats.csv` with `queue`,
`queue_version`, `capacity` and `placement` columns, and
[`matrix_table.py`](scripts/matrix_table.py) and
[`plot_matrix.py`](scripts/plot_matrix.py) rebuild the table and the five
charts from them.

## Version 1.1: publishing the book over the network

The book thread already writes a seqlock snapshot that the live view reads
without slowing it down. Version 1.1 adds a second reader that sends the
same snapshot to other processes, over **ZeroMQ PUB**, serialized with
**Protobuf** ([schema](proto/book_snapshot.proto),
[DESIGN.md section 16](docs/DESIGN.md#16-version-11-publishing-the-book-over-the-network)).

```
book thread ──store──> seqlock snapshot ──load──> live view
                                         └─load──> publisher thread ──ZeroMQ PUB──> subscribers
```

```bash
brew install protobuf zeromq cppzmq      # Ubuntu: protobuf-compiler libprotobuf-dev libzmq3-dev cppzmq-dev
python3 -m pip install pyzmq protobuf
cmake -S . -B build-pub -DCMAKE_BUILD_TYPE=Release -DFH_ENABLE_PUBLISH=ON && cmake --build build-pub -j
```

```bash
python3 scripts/sub_snapshots.py AAPL      # terminal 1: waits for the publisher
```

```bash
./build-pub/feed_handler bench data/12302019.NASDAQ_ITCH50 --runs 1 --warmup 0 \
  --speedup 1 --pace-from 09:30:00 --until 09:31:00 --publish 'tcp://*:5556'      # terminal 2
```

```
#3      AAPL   09:30:00.033  bid   289.5300 x 686     | ask   289.7400 x 200      book msgs   5,402,624      341 us
#4      AAPL   09:30:00.158  bid   289.5300 x 686     | ask   289.7400 x 300      book msgs   5,468,160      184 us
#5      AAPL   09:30:00.261  bid   289.5300 x 706     | ask   289.7400 x 521      book msgs   5,517,312      236 us
...
received 59 snapshots, missed 0 (sequence gaps after the first), 145 bytes mean; send->receive median 146 us, p99 3668 us
```

* the network can never slow the book: the publisher has its own thread, and
  a PUB socket drops snapshots for a subscriber that falls behind instead of
  blocking (tested with a subscriber that never reads)
* an unchanged book is not resent, except once a second as a heartbeat;
  every message carries a sequence number so subscribers see what they missed
* a full five-level snapshot is about 145 bytes
* publishing does not change what the book computes: the per-message hash
  chain is identical with a publisher and subscriber active

Cost to the pipeline, pinned on a `c7i.2xlarge`, four setups alternated,
6 runs each ([summary](results/publish/c7i.2xlarge/SUMMARY.md)):

| Paced at 2 M msgs/s | Off | Snapshot only | On | On, publisher and subscriber pinned away |
|---|---:|---:|---:|---:|
| p50 | 0.45 µs | 0.46 µs | 0.46 µs | 0.47 µs |
| p99, median (range) | 2.61 µs (2.6–2.7) | 2.61 µs (2.5–2.9) | 2.51 µs (2.5–2.6) | 2.64 µs (2.5–2.7) |
| p99.9 | 8.21 µs | 8.32 µs | 8.11 µs | 8.11 µs |

Unpaced, publishing on gives 8.35 M msgs/s against 8.43 M off (−0.9%;
the ranges just touch). The subscriber missed 0 of 761 snapshots. **No
latency cost could be measured**: every setup's p99 lies inside the others'
ranges. An earlier run had shown +0.2 µs at p99 with publishing on; it did
not repeat with the same method
([analysis](docs/DESIGN.md#16-version-11-publishing-the-book-over-the-network)).

This is a monitoring and distribution side channel (dashboards, research, a
risk process), not a trading fast path: there market data moves through
shared memory or multicast with fixed binary layouts. That fast path is
Version 2.

## Version 2: the book over a real network path (Stage C)

Version 1 reads a file. Version 2 replays the same day as **MoldUDP64 over
UDP on two redundant lines**, loses packets on purpose, recovers them, and
still has to rebuild an **order-level book identical to the file replay at
every checkpoint**. Plan: [ROADMAP_V2.md](docs/ROADMAP_V2.md); design and
results: [DESIGN.md sections 15 and 17](docs/DESIGN.md#17-version-2-the-network-path-stages-c1-to-c4).

| Stage | What | Status |
|---|---|---|
| **C0** | order-level FIFO book (queue position at every level), zero heap allocations; about 20% slower than Version 1's aggregated book when applied as parsed, and **within 2% of it on the full day with a two-message prefetch lookahead** (102.2 vs 100.6 ns per message) | ✅ |
| **C1** | MoldUDP64 replay publisher: packets sent straight from the file mapping, lines A and B, fixed-rate or timestamp pacing, heartbeats, **seeded loss injection** (drops per line and on both, bursts, duplicates, reordering, dead line) | ✅ |
| **C2** | receiver: one busy-polling thread arbitrates both lines (first copy of each sequence wins, duplicates and overlaps dropped, reorder buffer), wire-to-book timestamps with their source on every result | ✅ |
| **C3** | gap recovery off the hot path: other line, then MoldUDP64 re-request, then **book snapshot** resync; retransmit server with retention, request caps and per-client rate limits; a 10-row loss test matrix with 3 seeds each in CI | ✅ |
| **C4** | kernel bypass behind the same receive interface: **AF_XDP** (XDP program redirects only the feed's ports) and **DPDK** (functional, time-boxed) | ✅ EC2 tables below, one host and two hosts; **DPDK on EC2's ENA card: 4.03 µs p50 across two hosts; AF_XDP across two bare-metal hosts: 3.65 µs** |

```
itch_publisher ──line A (UDP)──┐                    ┌─ kernel sockets | AF_XDP | DPDK
  + seeded loss ──line B (UDP)──┼──> receiver thread: arbiter, reorder buffer, gap timer
  retransmit server <── re-request ── recovery thread (SPSC in, SPSC out)
  snapshot server ─── book (TCP) ──┘        │ SPSC ring
                                       book thread: FifoBook, digest chain, golden checkpoints
```

**Pinned on EC2** (`c7i.2xlarge`, the full Nasdaq day at 2 M msgs/s, publisher
and receiver in two network namespaces on one host, lines on two multicast
groups; median of three clean runs;
[summary](results/v2/net/c7i.2xlarge/SUMMARY.md), workflow `mode=net`):

| Receive path | Timestamp source | p50 | p99 | p99.9 | Book after seeded loss |
|---|---|---:|---:|---:|---|
| Version 1 file replay (reference) | cycle counter | 0.47 µs | 4.69 µs | 8.96 µs | reference |
| kernel sockets (`recvmmsg`) | kernel software receive | 6.78 µs | 16.13 µs | 22.53 µs | **251 of 251 checkpoints**, 3,908 gaps recovered |
| **AF_XDP** (copy mode, generic XDP) | user-space poll | **5.12 µs** | **14.08 µs** | **20.48 µs** | **251 of 251 checkpoints**, 1,205 gaps recovered |

* **AF_XDP is about 2 µs faster at every percentile**, although its stamp
  is taken later (after the poll finds the packet), which favours the
  socket path; the real difference is if anything larger. The table is
  the latest of three runs on separate days; the socket path's p50 was
  6.78 µs in all three, AF_XDP's 4.86–5.12 µs, and p99 moved by under
  0.6 µs.
* **Wire to book costs about 6 µs more than Version 1's parse to book**:
  that is the network stack, the MoldUDP64 framing and arbitration, and a
  second clock (CLOCK_REALTIME, not the cycle counter).
* **The book is right under loss**: 0.1% loss per line, 0.02% on both, a
  500-packet burst on both, duplicates and reordering, and every checkpoint
  (level digest after every message, queue order at every checkpoint)
  matches, with zero heap allocations after warmup. The loss runs' latency
  is not a latency result: those runs also walk every order queue at each
  of the 251 checkpoints to prove queue order, which holds the book thread
  for tens of milliseconds each time, so about 42% of their messages wait
  more than 100 µs (0.0% in the clean runs).
* **Full speed** (the publisher sends 6–12 M msgs/s, more than a 4-core host
  receives): hundreds of thousands of packets dropped, filled by re-requests
  and snapshot resyncs, and the book still matches at the end. A recovery
  stress test, not a throughput figure (on bare metal it found a bug, below).

**Across two EC2 hosts** (`c7i.2xlarge` to `c7i.2xlarge` over the VPC, ENA
network card, the lines unicast to two ports on the receiver; same day,
rate and method; [summary](results/v2/net2/c7i.2xlarge/SUMMARY.md),
workflow `mode=net2`):

| Receive path | Timestamp source | p50 | p99 | p99.9 | Book after seeded loss |
|---|---|---:|---:|---:|---|
| kernel sockets (`recvmmsg`) | kernel software receive | 15.62 µs | 39.94 µs | 56.32 µs | **251 of 251 checkpoints**, 7,914 gaps recovered |
| AF_XDP (copy mode, generic XDP on the ENA interface) | user-space poll | 11.52 µs | 33.79 µs | 48.13 µs | **251 of 251 checkpoints**, 5,587 gaps recovered |
| **DPDK** (`net_ena` poll-mode driver on a second ENA interface, [summary](results/v2/net2-dpdk/c7i.2xlarge/SUMMARY.md), workflow `mode=net2-dpdk`) | user-space poll | **4.03 µs** | **12.03 µs** | **17.41 µs** | **251 of 251 checkpoints**, 7,990 gaps recovered |

Over a real network AF_XDP saves about 4 µs at p50 and 6 µs at p99, about
twice what it saved on one host; the earlier two-host run measured 15.36
and 11.26 µs at p50. **DPDK cuts the median to a quarter of the socket
path's** (4.03 against 15.62 µs) and p99 to under a third: the poll-mode
driver reads the ENA's receive ring directly, on an interface the kernel
no longer owns (bound to `vfio-pci`), with no interrupt, no socket buffer
and no system call. Its three clean runs gave p50 3.97–4.22 µs, with zero
NIC drops. DPDK ran in a later workflow run than the other two rows (with
the book's prefetch lookahead and huge pages, which move the book's share
by well under a microsecond); its stamp is a user-space poll stamp, like
AF_XDP's. Both stamps are taken on the receiving
host, so no clock synchronisation between the hosts is involved; ENA has
no hardware timestamping (`ethtool -T`: no PTP clock), so no row says
"NIC". Zero-copy AF_XDP was not available on this ENA driver, so it ran in
copy mode, and the receiver's interface was set to one queue for the run
so every feed packet reached the socket's queue.

![Version 2 wire-to-book latency at each percentile, one host and two hosts](docs/v2_latency.png)

The chart is drawn by [`scripts/plot_net.py`](scripts/plot_net.py) from the
receiver's full histograms (`--histogram`), the three clean runs of each
path merged.

**On bare metal** (`c7i.metal-24xl`: no hypervisor, the same Xeon 8488C;
same day, rate and method; one host
[summary](results/v2/net/c7i.metal-24xl/SUMMARY.md), two hosts
[summary](results/v2/net2/c7i.metal-24xl/SUMMARY.md)):

| Receive path | Timestamp source | p50 | p99 | p99.9 | Book after seeded loss |
|---|---|---:|---:|---:|---|
| Version 1 file replay (reference) | cycle counter | 0.37 µs | 0.75 µs | 1.65 µs | reference |
| kernel sockets, one host | kernel software receive | 4.99 µs | 8.96 µs | 12.54 µs | **251 of 251 checkpoints**, 2,399 gaps recovered |
| AF_XDP, one host (generic XDP on veth) | user-space poll | 3.46 µs | 7.81 µs | 11.52 µs | **251 of 251 checkpoints**, 1,242 gaps recovered |
| kernel sockets, two hosts | kernel software receive | 4.99 µs | 9.73 µs | 14.34 µs | **251 of 251 checkpoints**, 2,533 gaps recovered |
| **AF_XDP, two hosts** (native XDP on ENA, copy mode) | user-space poll | **3.65 µs** | **8.45 µs** | **12.29 µs** | **251 of 251 checkpoints**, 1,256 gaps recovered |

* **Bare metal is about 3× faster than the VM across two hosts at p50 and
  4× at p99** (sockets 15.62 → 4.99 µs at p50, AF_XDP 11.52 → 3.65 µs), and
  roughly halves the one-host p99 and p99.9. Version 1's p99 drops from 4.69 to 0.75 µs: most of the
  VM's tail was the VM.
* **Across two bare-metal hosts the network adds almost nothing**: two hosts
  are within 0.2 µs of one host at p50 and within 1 µs at p99. On the VM the
  network added 6–9 µs, so that cost was virtualisation, not the wire.
* **AF_XDP on bare metal (3.65 µs) is below DPDK on the VM (4.03 µs)**, but
  that compares different machines; DPDK was not run on bare metal.
* AF_XDP fills gaps faster: its re-request recovery p99 is about 5 ms against
  55–58 ms for sockets, the same pattern as on the VM (10–19 against
  111–132 ms). Not explained yet.
* **The full-speed stress test found a bug**, now fixed. In the two-host
  AF_XDP run (publisher unpaced, 3.7 M packets dropped at the receiver) the
  close of the day was lost on both lines, end-of-session packets included,
  and the receiver stopped after 10 s idle with an unverified final book
  (every one of the 251 checkpoints still matched). The publisher sent end
  of session only three times, 1 ms apart; it now repeats it once per
  heartbeat interval while it lingers for re-requests, so a receiver that
  missed the close learns where the session ends and re-requests the tail. The other three full-speed runs ended with
  a verified book. Test:
  `RecoveryLimits.LostCloseOfTheDayIsRecoveredFromTheRepeatedEnd` (and its
  twin without the repeat, which stops exactly as the EC2 run did).

The bare-metal runs used the current code (the book's prefetch lookahead and
huge pages); the VM's socket and AF_XDP rows are older, which moves the
book's share by well under a microsecond. AF_XDP across two hosts ran in
native-mode XDP with copy mode (ENA refused zero-copy), the MTU lowered to
3498 and one queue. The hosts were not in a cluster placement group.

![Version 2 wire-to-book latency on bare metal, one host and two hosts](docs/v2_latency_metal.png)

**The full Nasdaq day over the network** (M4, loopback, two lines, 2 M
msgs/s, [log](results/v2/c2_full_day_loopback_m4.txt)): all 268,744,780
messages delivered, **251 of 251 checkpoints and the final book match the
golden file** (level digest after every message, queue order at every
checkpoint), **zero heap allocations after warmup**.
Again **under seeded loss** (0.1% per line, 0.01% on both, a 500-packet
burst on both, duplicates and reordering; [log](results/v2/c3_full_day_loss_m4.txt)):
2,374 gaps, 1,676 filled by the other line and 698 by re-request (5,521
packets recovered, p50 1.3 ms), and still **251 of 251 checkpoints, the
final book, and zero allocations**.

**One Linux host, two network namespaces, lines on two multicast groups**
(Docker on the M4, unpinned, a 3 M-message synthetic feed at 1 M msgs/s,
two separate runs; [log](results/v2/netns_linux_docker.txt)). Every run is
checked against its golden file, and every one passed:

| Receive path | Scenario | Gaps: other line / re-request / snapshot | Wire to book p50, run 1 / run 2 |
|---|---|---|---:|
| kernel sockets (`recvmmsg`) | clean | 0 | 2.88 / 2.43 µs |
| kernel sockets | 1% loss per line, 0.2% on both, 500-packet burst, duplicates, reordering | 21 / 144 / 0 | 2.75 / 2.62 µs |
| kernel sockets | late join, then line A dies | 0 / 0 / 1 | 2.50 / 3.20 µs |
| AF_XDP (copy mode, generic XDP on the veth) | clean | 0 | 1.82 / 1.89 µs |
| AF_XDP | loss and a 200-packet burst | 0 / 132 / 0 | 1.82 / 1.85 µs |
| DPDK (`af_packet` device) | clean, and under loss | 0 / 138 / 0 under loss | 1.73 / 1.73 µs |

The medians repeat; the tails do not. Unpinned in a laptop VM, the same
configuration's p99 moved by up to 300× between the two runs (AF_XDP clean:
9.5 µs, then 2.9 ms), so this table says nothing about tails, and nothing
here should be read as "AF_XDP has the better tail". The timestamp sources
also differ: the socket rows use the kernel's receive stamp, AF_XDP and DPDK
a user-space poll stamp, which comes later and so flatters the socket path.
The pinned EC2 tables above are the measurement
([how to rerun them](docs/AWS_BENCHMARK.md)).

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
build/golden_hashes data/12302019.NASDAQ_ITCH50 golden.txt     # or use results/v2/golden_hashes_12302019.txt
build/itch_receiver --line-a 127.0.0.1:31001 --line-b 127.0.0.1:31002 --golden golden.txt \
  --retransmit 127.0.0.1:31003 --snapshot 127.0.0.1:31004 --start-timeout-ms 120000
build/itch_publisher data/12302019.NASDAQ_ITCH50 --line-a 127.0.0.1:31001 --line-b 127.0.0.1:31002 \
  --rate 2000000 --retransmit-listen 127.0.0.1:31003 --snapshot-listen 127.0.0.1:31004 \
  --seed 7 --drop-a 0.01 --drop-b 0.01 --drop-both 0.001 --drop-range 1000-1499:ab
```

**Watching it run.** `--stats FILE` (or `-` for stdout) writes the
receiver's live counters as one JSON line a second (`--stats-interval-ms`):
packets per line, messages and the rate over the interval, the expected
sequence, duplicates, gaps and whether one is open now, re-requests,
snapshots, kernel drops, ring depth, and that interval's wire-to-book
p50/p99/max. The last line (`"final": true`) carries the run's totals, the
same numbers as the report. Each counter has one writer thread and is
stored with relaxed atomics; the stats thread formats integers into a stack
buffer and calls `write()`, so the zero-allocations check still holds with
it on ([DESIGN §19.1](docs/DESIGN.md#191-live-counters)).

**Day after day.** `--sessions N` (0: no limit) keeps the receiver running
into each next MoldUDP64 session: at the change the day's book is checked
against the golden file and cleared, and sequence numbers restart at 1. The
report lists each day's ITCH system events (`OC|OC`). A receiver restarted
mid-day joins from a snapshot like a late joiner
([DESIGN §19.2](docs/DESIGN.md#192-sessions-day-after-day-and-a-restart-mid-day)).

**No exceptions after warmup.** Next to the allocation count, the receiver
counts every `throw` in the process (a `__cxa_throw` hook) and fails a run
that threw anything after warmup, caught or not; the CI network runs check
it on every push ([DESIGN §19.3](docs/DESIGN.md#193-no-exceptions-after-warmup)).

**Record and replay.** `--record FILE` keeps the arbiter's whole input:
every packet from both lines and from recovery, every snapshot and
re-request, in order, with their stamps. `--replay FILE` runs it back
through the same code and reproduces the run bit for bit: the same
delivered bytes, gaps, checkpoints and final book. An incident becomes a
test ([DESIGN §19.4](docs/DESIGN.md#194-capture-and-replay-bit-for-bit)).

On Linux, `sudo bench/netns_feed.sh build FILE GOLDEN` runs the same pair in
two namespaces over multicast (`TRANSPORT=xdp` or `dpdk` with
`-DFH_ENABLE_XDP=ON` / `-DFH_ENABLE_DPDK=ON`), and
`sudo bench/net_benchmark.sh build FILE GOLDEN` produces the results table.

## Architecture

```mermaid
flowchart LR
    F["ITCH file<br/>mmap, 8.25 GB"] --> P
    subgraph T1["Thread 1: parser"]
        P["read 2-byte length<br/>switch on type<br/>decode A F E C X D U R<br/>bswap fields<br/>stamp t0"]
    end
    P -- "48-byte Msg" --> Q[["SPSC ring<br/>16384 slots, lock free<br/>release/acquire<br/>cache-line padded"]]
    Q --> B
    subgraph T2["Thread 2: book builder"]
        B["pop, stamp t1<br/>apply to books[locate]<br/>stamp t2<br/>record t1−t0, t2−t1"]
    end
    B --> O["Books for 8,906 stocks<br/>latency histograms<br/>message counts"]
    B -. "seqlock snapshot<br/>every 4096 msgs" .-> V["Thread 3 (optional)<br/>live terminal view"]
    B -. "same snapshot" .-> PUB["Thread 4 (optional, v1.1)<br/>ZeroMQ PUB + Protobuf"]
```

| Component | Implementation | File |
|---|---|---|
| Parser | mmap, length-prefixed walk, `memcpy`+`bswap`, decodes only the 8 book types, counts all 23 | [`parser.hpp`](include/fh/parser/parser.hpp) |
| Message | 48 bytes, fixed size: cycle stamp, ITCH time, ref, new ref or symbol, price, shares, locate, type, side | [`message.hpp`](include/fh/parser/message.hpp) |
| SPSC ring | power-of-two, owner-written head and tail on separate cache lines, cached opposite index, release/acquire, busy spin | [`spsc_queue.hpp`](include/fh/queue/spsc_queue.hpp) |
| Golden book | `std::unordered_map` + `std::map` per side: the reference, never optimized | [`golden_book.hpp`](include/fh/book/golden_book.hpp) |
| Fast book | open-addressing order map (Fibonacci hash, backward-shift delete) + sorted level vectors, touch at the back | [`fast_book.hpp`](include/fh/book/fast_book.hpp), [`order_map.hpp`](include/fh/book/order_map.hpp) |
| Latency | `rdtsc` / `cntvct_el0` / `steady_clock`, log-linear fixed-array histogram, no allocation | [`clock.hpp`](include/fh/stats/clock.hpp), [`histogram.hpp`](include/fh/stats/histogram.hpp) |
| Live view | seqlock snapshot, own thread, ANSI redraw once per second | [`seqlock.hpp`](include/fh/view/seqlock.hpp), [`live_view.cpp`](src/live_view.cpp) |
| Publisher (v1.1) | second seqlock reader, ZeroMQ PUB, Protobuf, drop-not-block, built with `-DFH_ENABLE_PUBLISH=ON` | [`snapshot_publisher.cpp`](src/snapshot_publisher.cpp), [`sub_snapshots.py`](scripts/sub_snapshots.py) |

Every design choice, and what I would change next, is in **[docs/DESIGN.md](docs/DESIGN.md)**.

## Build and run

Requirements: a C++20 compiler (clang ≥ 15 or gcc ≥ 12), CMake ≥ 3.20, and
Python 3 with pandas, matplotlib and Pillow for the charts. GoogleTest is
fetched automatically.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
ctest --test-dir build --output-on-failure
```

Get the data (see [data/README.md](data/README.md)):

```bash
curl -L -o data/12302019.NASDAQ_ITCH50.gz "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/12302019.NASDAQ_ITCH50.gz" && gunzip -k data/12302019.NASDAQ_ITCH50.gz
```

| Command | What it does |
|---|---|
| `feed_handler count FILE --repeat 2` | parse only; message mix; checks counts match across passes |
| `feed_handler golden FILE --at 10:00:00,15:59:00` | single-threaded golden model; invariants; top of book at given times |
| `feed_handler verify FILE [--until 12:00:00]` | golden vs two-thread pipeline: per-message hash chain + full book state |
| `feed_handler bench FILE --runs 5 --warmup 1 [--rate N] [--cpu-producer A --cpu-consumer B]` | timed runs, median, CSVs |
| `feed_handler bench FILE --runs 1 --warmup 0 --view AAPL --speedup 5 --pace-from 09:30:00 --out results/logs/demo_view` | the live terminal view |
| `feed_handler single FILE [--timed] [--cpu N]` | single-threaded parse + book; `--timed` adds the pipeline's per-message clock reads |
| `feed_handler bench … --sample-every 16` | time a random 1-in-16 sample of messages (the benchmark default); `1` times every message |
| `feed_handler bench … --ring-batch 32 --no-latency` | ring index batching; throughput-only run without per-message timing |
| `bench/diagnose.sh FILE` | pipeline-overhead experiments (batching, SMT siblings, timing on/off, `perf stat`) |
| `feed_handler bench … --publish 'tcp://*:5556' [--publish-symbol AAPL]` | publish the book over ZeroMQ (needs `-DFH_ENABLE_PUBLISH=ON`); `scripts/sub_snapshots.py` subscribes |
| `bench/publish_overhead.sh FILE` | throughput and p99 with publishing off and on |
| `feed_handler gen OUT --events N` | synthetic ITCH feed (used by CI) |
| `itch_publisher FILE --line-a H:P --line-b H:P [--rate N] [loss options]` | Version 2: replay as MoldUDP64 on two lines, with retransmit and snapshot servers (`--retransmit-listen`, `--snapshot-listen`) |
| `itch_receiver --line-a H:P --line-b H:P --golden FILE [--retransmit H:P --snapshot H:P]` | Version 2: receive, arbitrate, recover, verify against the golden file; `--transport xdp\|dpdk` on Linux; `--stats FILE` for live counters; `--sessions N` to follow the next days; `--record` / `--replay FILE` |
| `micro_bench FILE` | parse-only, golden vs fast book, raw SPSC transfer |

**Everything (benchmarks, CSVs and all five charts) from one command:**

```bash
bench/run_benchmark.sh data/12302019.NASDAQ_ITCH50
```

On Linux the script pins the parser and the book thread to two physical cores
(never core 0, never hyperthread siblings). To regenerate the charts from
existing CSVs, run `python3 scripts/plot_results.py`.

## Testing

| Test | What it proves |
|---|---|
| [`test_parser`](tests/test_parser.cpp) | every field of every book type decodes correctly from hand-written bytes, including byte order, the 48-bit timestamp, and price scaling (`1234500` → `$123.45`); skip, malformed and truncated paths |
| [`test_spsc_queue`](tests/test_spsc_queue.cpp) | every item arrives once and in order on rings of 2, 64 and 16384 slots (**2.5 billion items run locally**, set with `FH_SPSC_ITEMS`); 48-byte payloads never tear |
| [`test_order_map`](tests/test_order_map.cpp) | 400k-step random churn against `std::unordered_map`, wrap-around, backward-shift delete, growth |
| [`test_book`](tests/test_book.cpp) | the same edge cases on **both** books: replace that moves level, replace priced through the other side (stays on its side), execution that empties a level, delete of the last order (hash returns to 0), unknown refs, overfill, deep books |
| [`test_golden_compare`](tests/test_golden_compare.cpp) | fast book equals golden after every message; the two-thread pipeline (fast and golden books, paced and unpaced, view on) produces the identical per-message hash chain |
| Invariants | each level's shares and order count equal the sum of its orders, levels are strictly sorted, no order is in two places |
| [`test_histogram`](tests/test_histogram.cpp), [`test_seqlock`](tests/test_seqlock.cpp) | bucket math and error bound; no torn snapshot across 3M concurrent writes |
| [`test_snapshot_publisher`](tests/test_snapshot_publisher.cpp) | (v1.1, publisher builds only) Protobuf round trip; a TCP subscriber gets consistent, ordered snapshots; unchanged books are not resent; a stalled subscriber never blocks the publisher; the pipeline's hash chain is identical with publishing on |
| [`test_queue_stress`](tests/test_queue_stress.cpp) | the same 8 stress tests for all five queues (Stage B): exact +1 sequence, random-delay interleavings, 4-slot wraparound, payload integrity, full/empty, book hash vs golden at every checkpoint |
| [`test_mold`](tests/test_mold.cpp) | (Version 2) MoldUDP64 framing round trip byte for byte, payload limit, corrupt packets rejected, sequence index; seeded loss is deterministic, line-independent and logged; the publisher's rate is within 5% of the request; heartbeats; a dead line goes silent |
| [`test_arbiter`](tests/test_arbiter.cpp) | arbitration without sockets: duplicates, a lagging line, reordering, lines that pack differently (overlaps), gaps left for recovery, buffer overflow, heartbeat-revealed tails, snapshot reset, foreign sessions; 40 random interleavings deliver every message exactly once, in order |
| [`test_net`](tests/test_net.cpp) | publisher → loopback UDP → receiver: clean run, line A dies, byte-for-byte capture; the **recovery test matrix** (10 scenarios × 3 seeds), every run matching the golden model |
| [`test_frame`](tests/test_frame.cpp), [`test_fifo_alloc`](tests/test_fifo_alloc.cpp) | Ethernet/IPv4/UDP parsing for AF_XDP and DPDK (VLAN, IP options, padding; short, fragmented and non-UDP frames rejected); `clear()` and snapshot load allocate nothing and rebuild the book exactly |

CI ([`.github/workflows/ci.yml`](.github/workflows/ci.yml)) runs on every
push. It builds with gcc and clang on Linux and clang on macOS, in Release and
Debug, and runs AddressSanitizer, UndefinedBehaviorSanitizer and
ThreadSanitizer as three separate builds. A fourth job builds the deliberate
ordering bug and passes only if ThreadSanitizer reports it. An end-to-end job generates a
synthetic feed and runs count → golden → verify → bench → charts. A publisher
job builds with ZeroMQ and Protobuf, runs their tests, and checks that a
Python subscriber receives the book over TCP. A network job runs Version 2
in two Linux namespaces over multicast, kernel sockets and AF_XDP, clean and
under seeded loss, late join included, each run matching the golden model
with zero allocations; a DPDK job does the same through DPDK's `af_packet`
device.

**PerfGuard**, the performance gate, runs on every push and pull request
too: the head and base builds replay the first 10 M messages of the Nasdaq
day under Cachegrind in the same job, and the head fails if its book replay
executes more than 1% more instructions (about 314 per book message on CI's
x86-64 runner). Instruction counts are deterministic (two builds of the
same code count exactly the same 2,477,350,899 instructions), so unlike
timings they can gate on a shared runner; a deliberately slowed build
(`-DFH_INJECT_SLOW_BOOK=ON`, +38.5%) must fail it. A second gate fails any heap allocation after warmup
(`perfguard run`), and a timing gate compares two commits on a pinned EC2
core, alternating base and head (benchmark workflow `mode=perfguard`; v2.0
against today's `main`: **12% less time per book message**, p99 −14%, and a
deliberately slowed build fails it,
[summary](results/perfguard/c7i.2xlarge/SUMMARY.md)). The input is fetched from Nasdaq's public file and
checked against a pinned SHA-256, never stored in the repository
([`bench/perfguard_slice.sh`](bench/perfguard_slice.sh),
[DESIGN.md section 18](docs/DESIGN.md#18-perfguard-performance-gates-in-ci)).

## Repository layout

```
include/fh/parser/   endian helpers, message struct, parser, mmap wrapper
include/fh/queue/    SPSC ring (+ unpadded variant), mutex queue, Rigtorp/Boost adapters, queue selection
include/fh/book/     golden book, fast book, order map, hashing, comparison
include/fh/stats/    clock, histogram, report/CSV
include/fh/view/     seqlock, snapshot, live view
include/fh/pub/      snapshot publisher (v1.1, ZeroMQ + Protobuf); schema in proto/
include/fh/testing/  ITCH encoder + synthetic feed generator
include/fh/mold/     MoldUDP64 format, sequence index, seeded loss, replay publisher (Version 2)
include/fh/net/      receive paths (kernel UDP, AF_XDP, DPDK), frame parsing, receiver
include/fh/arb/      line arbitration, gap detection, reorder buffer
include/fh/recovery/ retransmit and snapshot servers, recovery thread, snapshot format
include/fh/verify/   golden hash file format and in-memory builder
bpf/                 XDP program for the AF_XDP path
tools/               golden_hashes, fifo_check, perfguard, itch_publisher, itch_receiver
include/fh/pipeline.hpp   two-thread pipeline and single-thread reference run
src/                 CLI, report, sysinfo, live view
tests/               GoogleTest suites
bench/               micro-benchmarks, one-command benchmark script
scripts/             plot_results.py (charts), make_gif.py (README GIF), summarize_results.py, sub_snapshots.py
bench/aws/           one-time AWS setup for the EC2 benchmark workflow
bench/run_matrix.sh  Stage B queue matrix; bench/queue_stress.cpp long-run stress tool
bench/netns_feed.sh  Version 2 in two namespaces; net_benchmark.sh (one host) and net_two_host.sh (two hosts) for the results table
third_party/rigtorp/ vendored SPSCQueue.h (MIT), with VERSION
docs/                charts, GIF, design document
results/             CSV output and logs from the runs shown above
```
