# Version 2 results: two hosts (ip-172-31-84-129)

Paced at 2 M msgs/s; latency is the median of the clean runs' percentiles; every run is checked against the golden model.

| Path | Timestamp source | p50 | p99 | p99.9 | Max | Messages/s | Book match after loss |
|---|---|---:|---:|---:|---:|---:|---|
| Kernel sockets (two hosts, unicast) | kernel software receive | 15.62 µs | 39.94 µs | 56.32 µs | 318.51 µs | 2.00 M | PASS: 7914 gaps (6367 other line, 1547 re-request, 0 snapshot) |
| AF_XDP (two hosts, unicast) | user-space poll | 11.52 µs | 33.79 µs | 48.13 µs | 262.40 µs | 2.00 M | PASS: 5587 gaps (4439 other line, 1148 re-request, 0 snapshot) |

## kernel UDP sockets (recvmmsg)

| Run | Passed | p50 | p99 | p99.9 | Max | Messages/s | Gaps | Kernel/NIC drops |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| clean 1 | yes | 15.62 µs | 39.94 µs | 56.32 µs | 318.51 µs | 2.00 M | 0 | 0 |
| clean 2 | yes | 15.62 µs | 39.94 µs | 56.32 µs | 278.25 µs | 2.00 M | 0 | 0 |
| clean 3 | yes | 15.87 µs | 41.98 µs | 58.37 µs | 552.49 µs | 2.00 M | 1 | 0 |
| seeded loss | yes | 13.37 ms | 167.77 ms | 184.55 ms | 198.14 ms | 2.00 M | 7914 | 0 |

Re-request recovery time: p50 1.64 ms, p99 132.12 ms; 2517 packets recovered. Checkpoints: 251 of 251 matched (level digest and queue order), final book matches. Heap allocations after warmup: 0.

Full speed: the publisher sent as fast as it could; 287784 kernel/NIC drops; 5 gaps: 0 filled by the other line, 4 by re-request (142546 packets), 5 snapshot loads; book verified at every checkpoint after the last snapshot and at the end. This is a stress test of recovery, not a throughput figure: what the receiver could not take directly came from re-requests and snapshots.

## AF_XDP (copy mode, generic XDP on enp39s0 queue 0)

| Run | Passed | p50 | p99 | p99.9 | Max | Messages/s | Gaps | Kernel/NIC drops |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| clean 1 | yes | 11.52 µs | 33.79 µs | 48.13 µs | 241.98 µs | 2.00 M | 0 | 0 |
| clean 2 | yes | 11.52 µs | 33.79 µs | 49.15 µs | 268.17 µs | 2.00 M | 0 | 0 |
| clean 3 | yes | 11.52 µs | 33.79 µs | 48.13 µs | 262.40 µs | 2.00 M | 0 | 0 |
| seeded loss | yes | 13.89 ms | 171.97 ms | 184.55 ms | 192.58 ms | 2.00 M | 5587 | 0 |

Re-request recovery time: p50 1.57 ms, p99 18.87 ms; 2910 packets recovered. Checkpoints: 251 of 251 matched (level digest and queue order), final book matches. Heap allocations after warmup: 0.

Full speed: the publisher sent as fast as it could; 222118 kernel/NIC drops; 1 gaps: 0 filled by the other line, 0 by re-request (209915 packets), 5 snapshot loads; book verified at every checkpoint after the last snapshot and at the end. This is a stress test of recovery, not a throughput figure: what the receiver could not take directly came from re-requests and snapshots.
