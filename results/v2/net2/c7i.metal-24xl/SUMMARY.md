# Version 2 results: two hosts (ip-172-31-95-245)

Paced at 2 M msgs/s; latency is the median of the clean runs' percentiles; every run is checked against the golden model.

| Path | Timestamp source | p50 | p99 | p99.9 | Max | Messages/s | Book match after loss |
|---|---|---:|---:|---:|---:|---:|---|
| Kernel sockets (two hosts, unicast) | kernel software receive | 4.99 µs | 9.73 µs | 14.34 µs | 92.39 µs | 2.00 M | PASS: 2533 gaps (1285 other line, 1248 re-request, 0 snapshot) |
| AF_XDP (two hosts, unicast) | user-space poll | 3.65 µs | 8.45 µs | 12.29 µs | 93.65 µs | 2.00 M | PASS: 1256 gaps (23 other line, 1233 re-request, 0 snapshot) |

## kernel UDP sockets (recvmmsg)

| Run | Passed | p50 | p99 | p99.9 | Max | Messages/s | Gaps | Kernel/NIC drops |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| clean 1 | yes | 5.25 µs | 10.49 µs | 15.62 µs | 90.22 µs | 2.00 M | 0 | 0 |
| clean 2 | yes | 4.74 µs | 9.73 µs | 14.34 µs | 97.93 µs | 2.00 M | 0 | 0 |
| clean 3 | yes | 4.99 µs | 9.73 µs | 13.57 µs | 92.39 µs | 2.00 M | 0 | 0 |
| seeded loss | yes | 6.14 µs | 92.27 ms | 100.66 ms | 111.45 ms | 2.00 M | 2533 | 0 |

Re-request recovery time: p50 1.31 ms, p99 57.67 ms; 1944 packets recovered. Checkpoints: 251 of 251 matched (level digest and queue order), final book matches. Heap allocations after warmup: 0.

Full speed: the publisher sent as fast as it could; 523563 kernel/NIC drops; 6 gaps: 1 filled by the other line, 4 by re-request (442336 packets), 5 snapshot loads; book verified at every checkpoint after the last snapshot and at the end. This is a stress test of recovery, not a throughput figure: what the receiver could not take directly came from re-requests and snapshots.

## AF_XDP (copy mode, native XDP on ens41 queue 0)

| Run | Passed | p50 | p99 | p99.9 | Max | Messages/s | Gaps | Kernel/NIC drops |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| clean 1 | yes | 3.65 µs | 8.19 µs | 12.29 µs | 93.65 µs | 2.00 M | 0 | 0 |
| clean 2 | yes | 3.71 µs | 8.45 µs | 12.29 µs | 67.96 µs | 2.00 M | 0 | 0 |
| clean 3 | yes | 3.65 µs | 8.45 µs | 12.54 µs | 98.78 µs | 2.00 M | 0 | 0 |
| seeded loss | yes | 4.61 µs | 102.76 ms | 111.15 ms | 123.46 ms | 2.00 M | 1256 | 0 |

Re-request recovery time: p50 1.25 ms, p99 4.98 ms; 2043 packets recovered. Checkpoints: 251 of 251 matched (level digest and queue order), final book matches. Heap allocations after warmup: 0.

Full speed: the publisher sent as fast as it could; 3725114 kernel/NIC drops; 29 gaps: 0 filled by the other line, 29 by re-request (5486820 packets), 0 snapshot loads; book NOT verified (stopped: idle before end of session). This is a stress test of recovery, not a throughput figure: what the receiver could not take directly came from re-requests and snapshots.
