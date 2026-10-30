#!/usr/bin/env python3
"""Compare two (or more) tcs_logger recordings: lens filter A vs B.

    python3 analysis/compare_ab.py data/board/20261030-101500_A.csv data/board/20261030-102000_B.csv
    python3 analysis/compare_ab.py --latest data/board          # newest A and newest B in a folder

The first file is the reference. For each file it reports per-channel
statistics of the normalised counts (counts per ms per gain, so recordings at
different gain / integration settings compare directly), then each other
file's transmission relative to the reference per channel, with a 95%
confidence interval and Welch's t statistic. Saturated samples are dropped.

Writes to --out (default analysis/out/<timestamp>/):
    summary.csv    one row per file and channel
    ratios.csv     transmission vs the reference per channel
    report.md      the same as text
    histogram.png  log-binned lux histograms overlaid (matplotlib)
    channels.png   per-channel distributions and the transmission bars
    timeseries.png lux over each recording

Needs numpy; plots need matplotlib (pip install -r analysis/requirements.txt).
"""
import argparse
import csv
import glob
import math
import os
import sys
import time

import numpy as np

CHANNELS = ["c_n", "r_n", "g_n", "b_n"]
CH_NAME = {"c_n": "Clear", "r_n": "Red", "g_n": "Green", "b_n": "Blue"}
HIST_LOG_MIN, HIST_LOG_MAX, HIST_PER_DECADE = -2, 6, 10   # same bins as the board


def load(path):
    """Returns (meta dict from the # header, dict of numpy columns)."""
    meta, rows, header = {}, [], None
    with open(path, newline="") as f:
        for line in f:
            if line.startswith("#"):
                kv = line[1:].strip()
                if "=" in kv:
                    k, v = kv.split("=", 1)
                    meta[k.strip()] = v.strip()
                continue
            if header is None:
                header = next(csv.reader([line]))
                continue
            if line.strip():
                rows.append(next(csv.reader([line])))
    if header is None:
        sys.exit(f"{path}: no CSV header (is this a tcs_logger recording?)")
    cols = {}
    for i, name in enumerate(header):
        vals = [r[i] for r in rows if len(r) == len(header)]
        try:
            cols[name] = np.array([float(v) for v in vals])
        except ValueError:
            cols[name] = np.array(vals)
    meta.setdefault("label", os.path.basename(path))
    meta["file"] = os.path.basename(path)
    meta["rows"] = len(rows)
    return meta, cols


def clean(cols):
    keep = cols["saturated"] == 0
    return {k: v[keep] for k, v in cols.items()}, int((~keep).sum())


def stats(x):
    n = len(x)
    if n == 0:
        return dict(n=0, mean=math.nan, std=math.nan, sem=math.nan, median=math.nan, p5=math.nan, p95=math.nan, cv=math.nan)
    mean = float(np.mean(x))
    std = float(np.std(x, ddof=1)) if n > 1 else 0.0
    return dict(n=n, mean=mean, std=std, sem=std / math.sqrt(n) if n > 1 else math.nan,
                median=float(np.median(x)), p5=float(np.percentile(x, 5)), p95=float(np.percentile(x, 95)),
                cv=std / mean if mean else math.nan)


def ratio(a, b):
    """b/a with a delta-method 95% CI and Welch's t for the difference of means."""
    sa, sb = stats(a), stats(b)
    if not sa["n"] or not sb["n"] or sa["mean"] == 0:
        return dict(ratio=math.nan, lo=math.nan, hi=math.nan, welch_t=math.nan)
    r = sb["mean"] / sa["mean"]
    rel = math.sqrt((sa["sem"] / sa["mean"]) ** 2 + (sb["sem"] / sb["mean"]) ** 2) if sa["n"] > 1 and sb["n"] > 1 else math.nan
    se_diff = math.sqrt(sa["sem"] ** 2 + sb["sem"] ** 2) if sa["n"] > 1 and sb["n"] > 1 else math.nan
    t = (sb["mean"] - sa["mean"]) / se_diff if se_diff else math.nan
    return dict(ratio=r, lo=r * (1 - 1.96 * rel), hi=r * (1 + 1.96 * rel), welch_t=t)


def log_hist(lux):
    edges = 10.0 ** (HIST_LOG_MIN + np.arange((HIST_LOG_MAX - HIST_LOG_MIN) * HIST_PER_DECADE + 1) / HIST_PER_DECADE)
    counts, _ = np.histogram(lux[lux > 0], bins=edges)
    return edges, counts


def latest_pair(folder):
    files = sorted(f for f in glob.glob(os.path.join(folder, "*.csv")) if not f.endswith("_hist.csv"))
    pick = {}
    for f in files:   # names start with a timestamp, so the last one wins
        label = os.path.basename(f)[:-4].split("_", 2)[-1]
        if label in ("A", "B"):
            pick[label] = f
    if "A" not in pick or "B" not in pick:
        sys.exit(f"{folder}: need at least one *_A.csv and one *_B.csv")
    return [pick["A"], pick["B"]]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="*", help="recordings; the first is the reference")
    ap.add_argument("--latest", metavar="DIR", help="use the newest *_A.csv and *_B.csv in DIR")
    ap.add_argument("--skip", type=float, default=0, help="drop the first N seconds of each recording (settling)")
    ap.add_argument("--out", help="output folder (default analysis/out/<timestamp>)")
    ap.add_argument("--no-plots", action="store_true")
    args = ap.parse_args()

    files = latest_pair(args.latest) if args.latest else args.files
    if len(files) < 2:
        ap.error("give at least two recordings, or --latest DIR")
    out = args.out or os.path.join(os.path.dirname(os.path.abspath(__file__)), "out", time.strftime("%Y%m%d-%H%M%S"))
    os.makedirs(out, exist_ok=True)

    data = []
    for f in files:
        meta, cols = load(f)
        if args.skip:
            keep = cols["t_rel_s"] >= args.skip
            cols = {k: v[keep] for k, v in cols.items()}
        cols, nsat = clean(cols)
        meta["saturated_dropped"] = nsat
        data.append((meta, cols))

    lines = ["# Filter comparison", ""]
    lines.append("| file | label | note | samples | saturated dropped | gain | integration ms |")
    lines.append("|---|---|---|---|---|---|---|")
    for meta, cols in data:
        gains = sorted(set(int(g) for g in cols["gain"])) if len(cols["gain"]) else []
        atimes = sorted(set(float(a) for a in cols["atime_ms"])) if len(cols["atime_ms"]) else []
        lines.append(f"| {meta['file']} | {meta['label']} | {meta.get('note', '')} | {len(cols['c_n'])} | "
                     f"{meta['saturated_dropped']} | {','.join(map(str, gains))} | {','.join(map(str, atimes))} |")
    lines.append("")

    # per-file channel statistics
    with open(os.path.join(out, "summary.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["file", "label", "channel", "n", "mean", "std", "sem", "median", "p5", "p95", "cv"])
        lines += ["## Channels (counts per ms·gain)", "", "| label | channel | mean | std | CV | median |", "|---|---|---|---|---|---|"]
        for meta, cols in data:
            for ch in CHANNELS + ["lux"]:
                s = stats(cols[ch])
                w.writerow([meta["file"], meta["label"], ch, s["n"]] + [f"{s[k]:.6g}" for k in ("mean", "std", "sem", "median", "p5", "p95", "cv")])
                lines.append(f"| {meta['label']} | {CH_NAME.get(ch, ch)} | {s['mean']:.4g} | {s['std']:.3g} | {100 * s['cv']:.2f}% | {s['median']:.4g} |")
    lines.append("")

    # transmission vs the reference
    ref_meta, ref = data[0]
    with open(os.path.join(out, "ratios.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["file", "label", "reference", "channel", "ratio", "ci95_lo", "ci95_hi", "welch_t"])
        lines += [f"## Transmission vs {ref_meta['label']} ({ref_meta['file']})", "",
                  "| label | channel | ratio | 95% CI | Welch t |", "|---|---|---|---|---|"]
        for meta, cols in data[1:]:
            for ch in CHANNELS + ["lux"]:
                r = ratio(ref[ch], cols[ch])
                w.writerow([meta["file"], meta["label"], ref_meta["label"], ch] + [f"{r[k]:.6g}" for k in ("ratio", "lo", "hi", "welch_t")])
                lines.append(f"| {meta['label']} | {CH_NAME.get(ch, ch)} | {100 * r['ratio']:.2f}% | "
                             f"{100 * r['lo']:.2f}–{100 * r['hi']:.2f}% | {r['welch_t']:.1f} |")
    lines += ["", "Ratios assume the light source was the same for both recordings. A CV of more than a "
              "few percent within one recording means the light was drifting: re-record, or alternate "
              "A, B, A and compare the two A runs.", ""]

    report = "\n".join(lines)
    with open(os.path.join(out, "report.md"), "w") as f:
        f.write(report)
    print(report)

    if not args.no_plots:
        try:
            plots(data, out)
        except ImportError:
            print("(matplotlib not installed: no plots. pip install -r analysis/requirements.txt)")
    print(f"-> {out}")


def plots(data, out):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    colors = ["#2563eb", "#ea580c", "#9333ea", "#16a34a", "#db2777", "#0891b2"]
    ch_colors = {"c_n": "#6b7280", "r_n": "#dc2626", "g_n": "#16a34a", "b_n": "#2563eb"}

    # log light histogram overlay
    fig, ax = plt.subplots(figsize=(9, 4.5))
    for i, (meta, cols) in enumerate(data):
        edges, counts = log_hist(cols["lux"])
        frac = counts / max(counts.sum(), 1)
        ax.stairs(frac, edges, label=f"{meta['label']} (n={counts.sum()})", color=colors[i % len(colors)], linewidth=2)
    ax.set_xscale("log")
    nz = [cols["lux"][cols["lux"] > 0] for _, cols in data]
    allv = np.concatenate(nz) if any(len(v) for v in nz) else np.array([1.0])
    ax.set_xlim(allv.min() / 1.5, allv.max() * 1.5)
    ax.set_xlabel("lux (log bins, 10 per decade)")
    ax.set_ylabel("fraction of samples")
    ax.set_title("Log light histogram")
    ax.legend()
    ax.grid(alpha=0.3)
    fig.tight_layout()
    fig.savefig(os.path.join(out, "histogram.png"), dpi=130)
    plt.close(fig)

    # per-channel boxplots + transmission bars
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(12, 4.5))
    pos, vals, cols_c, ticks = [], [], [], []
    for ci, ch in enumerate(CHANNELS):
        for fi, (meta, cols) in enumerate(data):
            pos.append(ci * (len(data) + 1) + fi)
            vals.append(cols[ch])
            cols_c.append(colors[fi % len(colors)])
        ticks.append((ci * (len(data) + 1) + (len(data) - 1) / 2, CH_NAME[ch]))
    bp = ax1.boxplot(vals, positions=pos, widths=0.7, patch_artist=True, showfliers=False)
    for patch, c in zip(bp["boxes"], cols_c):
        patch.set_facecolor(c)
        patch.set_alpha(0.5)
    ax1.set_xticks([t[0] for t in ticks], [t[1] for t in ticks])
    ax1.set_ylabel("counts per ms·gain")
    ax1.set_title("Channel distributions: " + ", ".join(m["label"] for m, _ in data))
    ax1.grid(alpha=0.3, axis="y")

    ref = data[0][1]
    width = 0.8 / max(len(data) - 1, 1)
    for fi, (meta, cols) in enumerate(data[1:]):
        rs = [ratio(ref[ch], cols[ch]) for ch in CHANNELS]
        x = np.arange(len(CHANNELS)) + fi * width
        r = np.array([v["ratio"] for v in rs]) * 100
        err = np.array([(v["hi"] - v["lo"]) / 2 for v in rs]) * 100
        ax2.bar(x, r, width, yerr=err, capsize=3, label=meta["label"],
                color=[ch_colors[ch] for ch in CHANNELS], alpha=0.75, edgecolor=colors[(fi + 1) % len(colors)], linewidth=2)
        for xi, ri in zip(x, r):
            ax2.text(xi, ri + 1, f"{ri:.1f}%", ha="center", fontsize=9)
    ax2.axhline(100, color="#6b7280", linestyle="--", linewidth=1)
    ax2.set_xticks(np.arange(len(CHANNELS)) + width * (len(data) - 2) / 2, [CH_NAME[c] for c in CHANNELS])
    ax2.set_ylabel(f"transmission vs {data[0][0]['label']} (%)")
    ax2.set_title("Relative transmission (95% CI)")
    ax2.grid(alpha=0.3, axis="y")
    fig.tight_layout()
    fig.savefig(os.path.join(out, "channels.png"), dpi=130)
    plt.close(fig)

    # time series
    fig, ax = plt.subplots(figsize=(9, 3.5))
    for i, (meta, cols) in enumerate(data):
        ax.plot(cols["t_rel_s"], cols["lux"], label=meta["label"], color=colors[i % len(colors)], linewidth=1)
    ax.set_yscale("log")
    ax.set_xlabel("seconds into recording")
    ax.set_ylabel("lux")
    ax.legend()
    ax.grid(alpha=0.3)
    fig.tight_layout()
    fig.savefig(os.path.join(out, "timeseries.png"), dpi=130)
    plt.close(fig)


if __name__ == "__main__":
    main()
