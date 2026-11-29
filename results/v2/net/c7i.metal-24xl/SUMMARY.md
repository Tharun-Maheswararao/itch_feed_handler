# Version 2 results: c7i.metal-24xl

Paced at 2 M msgs/s; latency is the median of the clean runs' percentiles; every run is checked against the golden model.

| Path | Timestamp source | p50 | p99 | p99.9 | Max | Messages/s | Book match after loss |
|---|---|---:|---:|---:|---:|---:|---|
| File replay (Version 1, parse to book) | cycle counter (rdtsc) | 0.37 µs | 0.75 µs | 1.65 µs | 1.21 ms | 2.04 M | reference |
| Kernel sockets (one host, veth, multicast) | kernel software receive | 4.99 µs | 8.96 µs | 12.54 µs | 177.50 µs | 2.00 M | PASS: 2399 gaps (1141 other line, 1258 re-request, 0 snapshot) |
| AF_XDP (one host, veth, multicast) | user-space poll | 3.46 µs | 7.81 µs | 11.52 µs | 147.76 µs | 2.00 M | PASS: 1242 gaps (6 other line, 1236 re-request, 0 snapshot) |

## kernel UDP sockets (recvmmsg)

| Run | Passed | p50 | p99 | p99.9 | Max | Messages/s | Gaps | Kernel/NIC drops |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| clean 1 | yes | 5.12 µs | 9.21 µs | 12.80 µs | 188.70 µs | 2.00 M | 0 | 0 |
| clean 2 | yes | 4.86 µs | 8.96 µs | 12.54 µs | 177.50 µs | 2.00 M | 0 | 0 |
| clean 3 | yes | 4.99 µs | 8.96 µs | 12.54 µs | 141.99 µs | 2.00 M | 0 | 0 |
| seeded loss | yes | 5.89 µs | 90.18 ms | 98.57 ms | 108.67 ms | 2.00 M | 2399 | 0 |

Re-request recovery time: p50 1.18 ms, p99 54.53 ms; 1913 packets recovered. Checkpoints: 251 of 251 matched (level digest and queue order), final book matches. Heap allocations after warmup: 0.

Full speed: the publisher sent 6.62 M msgs/s; 155229 kernel/NIC drops; 2 gaps: 0 filled by the other line, 1 by re-request (83531 packets), 7 snapshot loads; book verified at every checkpoint after the last snapshot and at the end. This is a stress test of recovery, not a throughput figure: what the receiver could not take directly came from re-requests and snapshots.

## AF_XDP (copy mode, generic XDP on vrx queue 0)

| Run | Passed | p50 | p99 | p99.9 | Max | Messages/s | Gaps | Kernel/NIC drops |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| clean 1 | yes | 3.46 µs | 7.81 µs | 11.52 µs | 210.86 µs | 2.00 M | 0 | 0 |
| clean 2 | yes | 3.65 µs | 7.93 µs | 11.78 µs | 147.76 µs | 2.00 M | 0 | 0 |
| clean 3 | yes | 3.46 µs | 7.81 µs | 11.52 µs | 64.21 µs | 2.00 M | 0 | 0 |
| seeded loss | yes | 4.74 µs | 98.57 ms | 106.95 ms | 119.52 ms | 2.00 M | 1242 | 0 |

Re-request recovery time: p50 1.11 ms, p99 4.46 ms; 2018 packets recovered. Checkpoints: 251 of 251 matched (level digest and queue order), final book matches. Heap allocations after warmup: 0.

Full speed: the publisher sent 13.19 M msgs/s; 99781 kernel/NIC drops; 2 gaps: 0 filled by the other line, 1 by re-request (176621 packets), 2 snapshot loads; book verified at every checkpoint after the last snapshot and at the end. This is a stress test of recovery, not a throughput figure: what the receiver could not take directly came from re-requests and snapshots.
