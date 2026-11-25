# Version 2 results: c7i.2xlarge

Paced at 2 M msgs/s; latency is the median of the clean runs' percentiles; every run is checked against the golden model.

| Path | Timestamp source | p50 | p99 | p99.9 | Max | Messages/s | Book match after loss |
|---|---|---:|---:|---:|---:|---:|---|
| File replay (Version 1, parse to book) | cycle counter (rdtsc) | 0.47 µs | 4.69 µs | 8.96 µs | 1.29 ms | 2.04 M | reference |
| Kernel sockets (one host, veth, multicast) | kernel software receive | 6.78 µs | 16.13 µs | 22.53 µs | 166.20 µs | 2.00 M | PASS: 3908 gaps (2486 other line, 1422 re-request, 0 snapshot) |
| AF_XDP (one host, veth, multicast) | user-space poll | 5.12 µs | 14.08 µs | 20.48 µs | 171.79 µs | 2.00 M | PASS: 1205 gaps (6 other line, 1199 re-request, 0 snapshot) |

## kernel UDP sockets (recvmmsg)

| Run | Passed | p50 | p99 | p99.9 | Max | Messages/s | Gaps | Kernel/NIC drops |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| clean 1 | yes | 6.78 µs | 16.38 µs | 23.55 µs | 161.52 µs | 2.00 M | 0 | 0 |
| clean 2 | yes | 6.78 µs | 16.13 µs | 22.53 µs | 379.43 µs | 2.00 M | 0 | 0 |
| clean 3 | yes | 6.78 µs | 16.13 µs | 22.02 µs | 166.20 µs | 2.00 M | 0 | 0 |
| seeded loss | yes | 10.24 µs | 146.80 ms | 163.58 ms | 174.61 ms | 2.00 M | 3908 | 0 |

Re-request recovery time: p50 1.25 ms, p99 111.15 ms; 2218 packets recovered. Checkpoints: 251 of 251 matched (level digest and queue order), final book matches. Heap allocations after warmup: 0.

Full speed: the publisher sent 5.81 M msgs/s; 278617 kernel/NIC drops; 2 gaps: 0 filled by the other line, 1 by re-request (124583 packets), 5 snapshot loads; book verified at every checkpoint after the last snapshot and at the end. This is a stress test of recovery, not a throughput figure: what the receiver could not take directly came from re-requests and snapshots.

## AF_XDP (copy mode, generic XDP on vrx queue 0)

| Run | Passed | p50 | p99 | p99.9 | Max | Messages/s | Gaps | Kernel/NIC drops |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| clean 1 | yes | 5.12 µs | 14.08 µs | 20.48 µs | 155.13 µs | 2.00 M | 0 | 0 |
| clean 2 | yes | 4.99 µs | 14.08 µs | 20.48 µs | 171.79 µs | 2.00 M | 0 | 0 |
| clean 3 | yes | 5.12 µs | 14.08 µs | 20.48 µs | 287.49 µs | 2.00 M | 0 | 0 |
| seeded loss | yes | 8.70 µs | 146.80 ms | 163.58 ms | 173.08 ms | 2.00 M | 1205 | 0 |

Re-request recovery time: p50 1.15 ms, p99 9.96 ms; 2557 packets recovered. Checkpoints: 251 of 251 matched (level digest and queue order), final book matches. Heap allocations after warmup: 0.

Full speed: the publisher sent 11.24 M msgs/s; 41908 kernel/NIC drops; 2 gaps: 0 filled by the other line, 1 by re-request (294750 packets), 2 snapshot loads; book verified at every checkpoint after the last snapshot and at the end. This is a stress test of recovery, not a throughput figure: what the receiver could not take directly came from re-requests and snapshots.
