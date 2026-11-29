## Publishing overhead: Intel(R) Xeon(R) Platinum 8488C, Linux 7.0.0-1018-aws x86_64

Every run, so the spread is visible (book msgs/s; end-to-end p99 for paced):

* unpaced off: 8.44 M, 8.41 M, 8.40 M, 8.50 M, 8.47 M, 8.43 M
* unpaced on: 8.39 M, 8.36 M, 8.41 M, 8.32 M, 8.34 M, 8.28 M
* paced off: 2.00 M / 2.6 us, 2.00 M / 2.6 us, 2.00 M / 2.6 us, 2.00 M / 2.7 us, 2.00 M / 2.6 us, 2.00 M / 2.7 us
* paced snapshot only (no publisher): 2.00 M / 2.8 us, 2.00 M / 2.6 us, 2.00 M / 2.5 us, 2.00 M / 2.9 us, 2.00 M / 2.6 us, 2.00 M / 2.6 us
* paced on: 2.00 M / 2.5 us, 2.00 M / 2.5 us, 2.00 M / 2.5 us, 2.00 M / 2.6 us, 2.00 M / 2.5 us, 2.00 M / 2.6 us
* paced on, pinned away from the pipeline: 2.00 M / 2.7 us, 2.00 M / 2.7 us, 2.00 M / 2.7 us, 2.00 M / 2.6 us, 2.00 M / 2.6 us, 2.00 M / 2.5 us

| Replay | Publishing | Runs | Book msgs/s (median) | p50 | p99 | p99.9 |
|---|---|---:|---:|---:|---:|---:|
| unpaced | off | 6 | 8.43 M | backlog | backlog | backlog |
| unpaced | on | 6 | 8.35 M | backlog | backlog | backlog |
| paced | off | 6 | 2.00 M | 0.45 us | 2.61 us | 8.21 us |
| paced | snapshot only (no publisher) | 6 | 2.00 M | 0.46 us | 2.61 us | 8.32 us |
| paced | on | 6 | 2.00 M | 0.46 us | 2.51 us | 8.11 us |
| paced | on, pinned away from the pipeline | 6 | 2.00 M | 0.47 us | 2.64 us | 8.11 us |

Subscriber (per invocation):
  received 762 snapshots, missed 0 (sequence gaps after the first), 148 bytes mean; send->receive median 575 us, p99 777 us
  received 762 snapshots, missed 0 (sequence gaps after the first), 148 bytes mean; send->receive median 375 us, p99 611 us
  received 761 snapshots, missed 0 (sequence gaps after the first), 148 bytes mean; send->receive median 201 us, p99 232 us
  received 761 snapshots, missed 0 (sequence gaps after the first), 148 bytes mean; send->receive median 201 us, p99 230 us
  received 183 snapshots, missed 0 (sequence gaps after the first), 148 bytes mean; send->receive median 607 us, p99 840 us
  received 184 snapshots, missed 0 (sequence gaps after the first), 148 bytes mean; send->receive median 482 us, p99 689 us
