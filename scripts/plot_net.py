#!/usr/bin/env python3
"""Version 2 latency chart: wire to book, per receive path, log scale.

    python3 scripts/plot_net.py --one results/v2/net/c7i.2xlarge \\
        --two results/v2/net2/c7i.2xlarge results/v2/net2-dpdk/c7i.2xlarge \\
        --host c7i.2xlarge --out docs/v2_latency.png
    python3 scripts/plot_net.py --one results/v2/net/c7i.metal-24xl \\
        --two results/v2/net2/c7i.metal-24xl --host c7i.metal-24xl --out docs/v2_latency_metal.png

--one and --two each take one or more results directories (from separate
workflow runs: net2 and net2-dpdk run apart); each path comes from the first
directory that has it.

One panel per setup (one host, two hosts). Each line is a receive path's
latency at every percentile, on a "nines" axis (50%, 90%, 99%, 99.9%, ...),
which is where tails differ. The clean runs of a path are merged.

A path drawn from full histograms (<name>.hist.csv, written by
itch_receiver --histogram) is a solid line through every bucket. A path that
only has its JSON percentiles (runs from before --histogram existed) is
drawn through p50, p90, p99 and p99.9 only, dashed, with markers, and the
legend says so. Version 1's file replay (parse to book) comes from its own
histogram.csv when the one-host directory has it.
"""
import argparse
import csv
import glob
import json
import os
import statistics
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
from matplotlib.ticker import FixedLocator, FuncFormatter, NullLocator  # noqa: E402

SERIES = ["#2a78d6", "#eb6834", "#1baf7a", "#eda100"]
SURFACE = "#fcfcfb"
INK = "#0b0b0b"
INK_2 = "#52514e"
GRID = "#e4e3df"
PATHS = [("udp", "kernel sockets", SERIES[0]), ("xdp", "AF_XDP", SERIES[1]), ("dpdk", "DPDK", SERIES[2])]
XMAX = 1.4e5
NINES = [(0.5, "50%"), (0.9, "90%"), (0.99, "99%"), (0.999, "99.9%"), (0.9999, "99.99%"), (0.99999, "99.999%")]


def style():
    plt.rcParams.update({
        "figure.facecolor": SURFACE, "axes.facecolor": SURFACE, "savefig.facecolor": SURFACE,
        "axes.edgecolor": GRID, "axes.labelcolor": INK_2, "axes.titlecolor": INK,
        "axes.titlesize": 12, "axes.titleweight": "bold", "axes.titlelocation": "left",
        "axes.labelsize": 10, "xtick.color": INK_2, "ytick.color": INK_2,
        "xtick.labelsize": 9, "ytick.labelsize": 9, "axes.grid": True, "grid.color": GRID,
        "grid.linewidth": 0.6, "axes.spines.top": False, "axes.spines.right": False,
        "legend.frameon": False, "legend.fontsize": 9, "font.size": 10,
        "lines.linewidth": 2, "figure.dpi": 110,
    })


def fmt_ns(v, _pos=None):
    if v < 1e3:
        return f"{v:.3g} ns"
    if v < 1e6:
        return f"{v / 1e3:.3g} µs"
    return f"{v / 1e6:.3g} ms"


def nines_x(q):
    return 1.0 / (1.0 - q)  # 50% -> 2, 99% -> 100, 99.9% -> 1000


def curve_from_buckets(buckets):
    """[(lo, hi, count)] -> x (nines), y (ns): each bucket's upper bound at its cumulative fraction."""
    buckets = sorted(buckets)
    total = sum(c for _, _, c in buckets)
    xs, ys, cum = [], [], 0
    for lo, hi, c in buckets:
        cum += c
        q = cum / total
        if q >= 1.0:
            break  # the last bucket is the maximum: no finite x
        if q >= 0.5:
            xs.append(nines_x(q))
            ys.append(hi)
    return xs, ys, total


def load_hist(paths):
    merged = {}
    for p in paths:
        with open(p) as f:
            for r in csv.DictReader(f):
                k = (float(r["bucket_lo_ns"]), float(r["bucket_hi_ns"]))
                merged[k] = merged.get(k, 0) + int(r["count"])
    return [(lo, hi, c) for (lo, hi), c in merged.items()]


def path_series(d, key):
    """(xs, ys, from_histograms, max_ns) for one path's clean runs, or None."""
    runs = sorted(glob.glob(os.path.join(d, f"{key}_run*.json")))
    if not runs:
        return None
    hists = [r.replace(".json", ".hist.csv") for r in runs]
    js = [json.load(open(r)) for r in runs]
    max_ns = statistics.median(j["max_ns"] for j in js)
    if all(os.path.exists(h) for h in hists):
        xs, ys, _ = curve_from_buckets(load_hist(hists))
        return xs, ys, True, max_ns
    pts = [(0.5, "p50_ns"), (0.9, "p90_ns"), (0.99, "p99_ns"), (0.999, "p999_ns")]
    return [nines_x(q) for q, _ in pts], [statistics.median(j[k] for j in js) for _, k in pts], False, max_ns


def v1_series(d):
    p = os.path.join(d, "v1", "histogram.csv")
    if not os.path.exists(p):
        return None
    rows = [r for r in csv.DictReader(open(p)) if r["metric"] == "total" and r["median"] == "1"]
    if not rows:
        return None
    xs, ys, _ = curve_from_buckets([(float(r["bucket_lo_ns"]), float(r["bucket_hi_ns"]), int(r["count"])) for r in rows])
    return xs, ys


def panel(ax, dirs, title, with_v1):
    notes = []
    if with_v1:
        v1 = next((v for v in (v1_series(d) for d in dirs) if v), None)
        if v1:
            ax.plot(*v1, color=INK_2, linewidth=1.4, linestyle=(0, (1, 1.5)), label="Version 1 file replay (parse to book)")
    for key, name, color in PATHS:
        s = next((x for x in (path_series(d, key) for d in dirs) if x), None)
        if not s:
            continue
        xs, ys, full, max_ns = s
        # The maximum goes in the legend: with three lines ending close
        # together, labels at the line ends overlap.
        label = f"{name} (max {fmt_ns(max_ns)})"
        if full:
            ax.plot(xs, ys, color=color, label=label)
        else:
            ax.plot(xs, ys, color=color, linestyle=(0, (4, 2)), marker="o", markersize=4,
                    label=f"{label}, p50 to p99.9 only")
            notes.append(name)
    ax.set_xscale("log")
    ax.set_yscale("log")
    ax.xaxis.set_major_locator(FixedLocator([nines_x(q) for q, _ in NINES]))
    ax.xaxis.set_major_formatter(FuncFormatter(lambda v, _p: dict((round(nines_x(q)), l) for q, l in NINES).get(round(v), "")))
    ax.xaxis.set_minor_locator(NullLocator())
    ax.set_xlim(1.8, XMAX)
    ax.yaxis.set_major_formatter(FuncFormatter(fmt_ns))
    ax.set_xlabel("percentile")
    ax.set_title(title)
    ax.legend(loc="upper left")
    return notes


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--one", nargs="+", help="one-host results directories (bench/net_benchmark.sh)")
    ap.add_argument("--two", nargs="+", help="two-host results directories (bench/net_two_host.sh)")
    ap.add_argument("--out", default="docs/v2_latency.png")
    ap.add_argument("--host", default="", help="instance type named in the title, e.g. c7i.metal-24xl")
    a = ap.parse_args()
    panels = [(d, t, v1) for d, t, v1 in [(a.one, "One host: two namespaces, multicast over a veth", True),
                                         (a.two, "Two hosts: EC2 to EC2 over the VPC (ENA), unicast", False)] if d]
    if not panels:
        ap.error("give --one and/or --two")
    style()
    fig, axes = plt.subplots(1, len(panels), figsize=(6.6 * len(panels), 4.8), squeeze=False, sharey=True)
    for ax, (d, title, v1) in zip(axes[0], panels):
        panel(ax, d, title, v1)
    axes[0][0].set_ylabel("wire to book latency (log scale)")
    host = f" on {a.host}" if a.host else ""
    fig.suptitle(f"Version 2{host}: latency at each percentile, full Nasdaq day at 2 M msgs/s, clean runs merged",
                 x=0.01, ha="left", fontsize=13, fontweight="bold", color=INK)
    fig.text(0.01, 0.01, "Kernel sockets: kernel software receive stamp. AF_XDP and DPDK: user-space poll stamp (later, "
             "so the comparison favours sockets). Version 1: parser stamp, cycle counter.", fontsize=8, color=INK_2)
    fig.tight_layout(rect=(0, 0.04, 1, 0.94))
    fig.savefig(a.out)
    print(f"wrote {a.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
