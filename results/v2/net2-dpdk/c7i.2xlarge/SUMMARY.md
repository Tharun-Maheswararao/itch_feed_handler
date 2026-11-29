# Version 2 results: two hosts (ip-172-31-81-21)

Paced at 2 M msgs/s; latency is the median of the clean runs' percentiles; every run is checked against the golden model.

| Path | Timestamp source | p50 | p99 | p99.9 | Max | Messages/s | Book match after loss |
|---|---|---:|---:|---:|---:|---:|---|
| DPDK (two hosts, unicast) | user-space poll | 4.03 µs | 12.03 µs | 17.41 µs | 224.12 µs | 2.00 M | PASS: 7990 gaps (6797 other line, 1193 re-request, 0 snapshot) |

## DPDK (net_ena, port 0)

| Run | Passed | p50 | p99 | p99.9 | Max | Messages/s | Gaps | Kernel/NIC drops |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| clean 1 | yes | 4.03 µs | 12.03 µs | 17.41 µs | 156.13 µs | 2.00 M | 0 | 0 |
| clean 2 | yes | 3.97 µs | 11.78 µs | 17.41 µs | 692.45 µs | 2.00 M | 0 | 0 |
| clean 3 | yes | 4.22 µs | 12.03 µs | 17.92 µs | 224.12 µs | 2.00 M | 0 | 0 |
| seeded loss | yes | 5.38 µs | 146.80 ms | 159.38 ms | 166.87 ms | 2.00 M | 7990 | 0 |

Re-request recovery time: p50 1.64 ms, p99 41.94 ms; 1607743 packets recovered. Checkpoints: 251 of 251 matched (level digest and queue order), final book matches. Heap allocations after warmup: 0.

Full speed: the publisher sent as fast as it could; 0 kernel/NIC drops; 6 gaps: 0 filled by the other line, 5 by re-request (187488 packets), 5 snapshot loads; book verified at every checkpoint after the last snapshot and at the end. This is a stress test of recovery, not a throughput figure: what the receiver could not take directly came from re-requests and snapshots.
