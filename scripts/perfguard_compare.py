#!/usr/bin/env python3
"""PerfGuard timing gate: compare `perfguard run --json` results of two builds.

    python3 scripts/perfguard_compare.py --base base_*.json --head head_*.json [--md SUMMARY.md]

Every run of every round is one sample. A metric regresses only if both:
  * head's median is worse than base's median by more than its threshold, and
  * at least 90% of head's runs are slower than base's median,
so one unlucky run cannot fail the gate, and a real shift always does.
Exit 0 = pass, 1 = regression.
"""
import argparse
import json
import statistics
import sys

# (metric, label, threshold): looser where run-to-run noise is larger.
GATED = [
    ("untimed_ns_per_msg", "ns per book message, untimed", 0.03),
    ("p50_ns", "p50", 0.03),
    ("p99_ns", "p99", 0.10),
    ("p999_ns", "p99.9", 0.20),
]
REPORTED = [("p9999_ns", "p99.99"), ("max_ns", "max")]


def samples(paths, metric):
    out = []
    for p in paths:
        with open(p) as f:
            out += [r[metric] for r in json.load(f)["runs"]]
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--base", nargs="+", required=True)
    ap.add_argument("--head", nargs="+", required=True)
    ap.add_argument("--md")
    a = ap.parse_args()

    lines = ["## PerfGuard timing gate (pinned, base and head alternated)", "",
             "| Metric | Base median | Head median | Change | Head runs slower than base median | Gate | Result |",
             "|---|---:|---:|---:|---:|---:|---|"]
    failed = []
    for metric, label, thr in GATED + [(m, l, None) for m, l in REPORTED]:
        b, h = samples(a.base, metric), samples(a.head, metric)
        bm, hm = statistics.median(b), statistics.median(h)
        change = hm / bm - 1 if bm else 0.0
        slower = sum(x > bm for x in h) / len(h)
        if thr is None:
            verdict, gate = "reported only", "-"
        else:
            bad = change > thr and slower >= 0.9
            verdict, gate = ("**FAIL**" if bad else "pass"), f"+{thr:.0%}"
            if bad:
                failed.append(label)
        lines.append(f"| {label} | {bm:,.1f} ns | {hm:,.1f} ns | {change:+.1%} | {slower:.0%} | {gate} | {verdict} |")
    n_b, n_h = len(samples(a.base, "p50_ns")), len(samples(a.head, "p50_ns"))
    lines += ["", f"{n_b} base runs and {n_h} head runs, from {len(a.base)} and {len(a.head)} rounds.", ""]
    lines.append(f"**FAIL**: {', '.join(failed)} regressed." if failed else "**PASS**")
    text = "\n".join(lines)
    print(text)
    if a.md:
        with open(a.md, "w") as f:
            f.write(text + "\n")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
