## PerfGuard timing gate (pinned, base and head alternated)

| Metric | Base median | Head median | Change | Head runs slower than base median | Gate | Result |
|---|---:|---:|---:|---:|---:|---|
| ns per book message, untimed | 125.7 ns | 110.4 ns | -12.1% | 0% | +3% | pass |
| p50 | 159.6 ns | 139.6 ns | -12.5% | 0% | +3% | pass |
| p99 | 906.3 ns | 779.6 ns | -14.0% | 0% | +10% | pass |
| p99.9 | 1,692.9 ns | 1,519.6 ns | -10.2% | 8% | +20% | pass |
| p99.99 | 9,812.9 ns | 8,959.6 ns | -8.7% | 0% | - | reported only |
| max | 171,359.1 ns | 169,014.1 ns | -1.4% | 42% | - | reported only |

12 base runs and 12 head runs, from 4 and 4 rounds.

**PASS**
