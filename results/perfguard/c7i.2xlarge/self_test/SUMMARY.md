## PerfGuard timing gate (pinned, base and head alternated)

| Metric | Base median | Head median | Change | Head runs slower than base median | Gate | Result |
|---|---:|---:|---:|---:|---:|---|
| ns per book message, untimed | 109.5 ns | 124.1 ns | +13.3% | 100% | +3% | **FAIL** |
| p50 | 139.6 ns | 152.9 ns | +9.6% | 100% | +3% | **FAIL** |
| p99 | 746.3 ns | 792.9 ns | +6.3% | 100% | +10% | pass |
| p99.9 | 1,412.9 ns | 1,479.6 ns | +4.7% | 100% | +20% | pass |
| p99.99 | 8,959.6 ns | 8,959.6 ns | +0.0% | 100% | - | reported only |
| max | 172,828.8 ns | 172,715.5 ns | -0.1% | 50% | - | reported only |

6 base runs and 6 head runs, from 2 and 2 rounds.

**FAIL**: ns per book message, untimed, p50 regressed.
