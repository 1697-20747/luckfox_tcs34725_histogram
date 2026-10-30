#!/usr/bin/env python3
"""Compare tcs_logger datasets, e.g. lens filters: one session, or any files.

    python3 analysis/compare_ab.py --latest-session data/board          # newest session pulled
    python3 analysis/compare_ab.py --session data/board/session-002_20261030-101500
    python3 analysis/compare_ab.py --session DIR --ref 3                 # dataset #3 as reference
    python3 analysis/compare_ab.py file1.csv file2.csv ...               # first file = reference

A session's datasets are taken in order from its datasets.tsv. The reference
is the first dataset unless --ref picks another. For each dataset it reports per-channel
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
    meta["name"] = f"#{meta['dataset']} {meta['label']}" if "dataset" in meta else meta["label"]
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


def session_files(folder):
    """Dataset CSVs of a session folder, in dataset order (from datasets.tsv)."""
    index = os.path.join(folder, "datasets.tsv")
    if not os.path.exists(index):
        sys.exit(f"{folder}: no datasets.tsv (is this a session folder?)")
    files = []
    with open(index, newline="") as f:
        for row in csv.DictReader(f, delimiter="\t"):
            p = os.path.join(folder, row["file"])
            if os.path.exists(p):
                files.append((int(row["dataset"]), p))
    if not files:
        sys.exit(f"{folder}: no datasets recorded")
    return [p for _, p in sorted(files)]


def latest_session(root):
    sessions = [d for d in glob.glob(os.path.join(root, "session-*")) if os.path.isdir(d)]
    if not sessions:
        sys.exit(f"{root}: no session-* folders (run tools/pull_logs.sh first)")
    return max(sessions, key=lambda d: int(os.path.basename(d).split("_")[0].split("-")[1]))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="*", help="dataset CSVs; the first is the reference")
    ap.add_argument("--session", metavar="DIR", help="every dataset of one session folder")
    ap.add_argument("--latest-session", metavar="ROOT", help="the newest session-* folder under ROOT")
    ap.add_argument("--ref", type=int, help="reference dataset number (default: the first)")
    ap.add_argument("--skip", type=float, default=0, help="drop the first N seconds of each recording (settling)")
    ap.add_argument("--out", help="output folder (default analysis/out/<timestamp>)")
    ap.add_argument("--no-plots", action="store_true")
    args = ap.parse_args()

    session = args.session or (latest_session(args.latest_session) if args.latest_session else None)
    files = session_files(session) if session else args.files
    if len(files) < 2:
        if session:
            sys.exit(f"{session}: only {len(files)} dataset, need two to compare (pick another with --session)")
        ap.error("need at least two datasets (files, --session DIR or --latest-session ROOT)")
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
    if args.ref is not None:
        pick = [i for i, (m, _) in enumerate(data) if m.get("dataset") == str(args.ref)]
        if not pick:
            sys.exit(f"--ref {args.ref}: no such dataset")
        data.insert(0, data.pop(pick[0]))   # reference first

    lines = ["# Filter comparison", ""]
    if session:
        lines += [f"Session `{os.path.basename(os.path.normpath(session))}`", ""]
    lines.append("| dataset | file | samples | saturated dropped | gain | integration ms |")
    lines.append("|---|---|---|---|---|---|")
    for meta, cols in data:
        gains = sorted(set(int(g) for g in cols["gain"])) if len(cols["gain"]) else []
        atimes = sorted(set(float(a) for a in cols["atime_ms"])) if len(cols["atime_ms"]) else []
        lines.append(f"| {meta['name']} | {meta['file']} | {len(cols['c_n'])} | "
                     f"{meta['saturated_dropped']} | {','.join(map(str, gains))} | {','.join(map(str, atimes))} |")
    lines.append("")

    # per-file channel statistics
    with open(os.path.join(out, "summary.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["file", "dataset", "label", "channel", "n", "mean", "std", "sem", "median", "p5", "p95", "cv"])
        lines += ["## Channels (counts per ms·gain)", "", "| dataset | channel | mean | std | CV | median |", "|---|---|---|---|---|---|"]
        for meta, cols in data:
            for ch in CHANNELS + ["lux"]:
                s = stats(cols[ch])
                w.writerow([meta["file"], meta.get("dataset", ""), meta["label"], ch, s["n"]] + [f"{s[k]:.6g}" for k in ("mean", "std", "sem", "median", "p5", "p95", "cv")])
                lines.append(f"| {meta['name']} | {CH_NAME.get(ch, ch)} | {s['mean']:.4g} | {s['std']:.3g} | {100 * s['cv']:.2f}% | {s['median']:.4g} |")
    lines.append("")

    # transmission vs the reference
    ref_meta, ref = data[0]
    with open(os.path.join(out, "ratios.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["file", "dataset", "label", "reference", "channel", "ratio", "ci95_lo", "ci95_hi", "welch_t"])
        lines += [f"## Transmission vs {ref_meta['name']} ({ref_meta['file']})", "",
                  "| dataset | channel | ratio | 95% CI | Welch t |", "|---|---|---|---|---|"]
        for meta, cols in data[1:]:
            for ch in CHANNELS + ["lux"]:
                r = ratio(ref[ch], cols[ch])
                w.writerow([meta["file"], meta.get("dataset", ""), meta["label"], ref_meta["name"], ch] + [f"{r[k]:.6g}" for k in ("ratio", "lo", "hi", "welch_t")])
                lines.append(f"| {meta['name']} | {CH_NAME.get(ch, ch)} | {100 * r['ratio']:.2f}% | "
                             f"{100 * r['lo']:.2f}–{100 * r['hi']:.2f}% | {r['welch_t']:.1f} |")
    lines += ["", "Ratios assume the light source was the same for both recordings. A CV of more than a "
              "few percent within one recording means the light was drifting: re-record, or repeat the "
              "reference at the end of the session and compare the two runs.", ""]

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
        ax.stairs(frac, edges, label=f"{meta['name']} (n={counts.sum()})", color=colors[i % len(colors)], linewidth=2)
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
    ax1.set_title("Channel distributions (colours as in the histogram)")
    ax1.grid(alpha=0.3, axis="y")

    ref = data[0][1]
    width = 0.8 / max(len(data) - 1, 1)
    for fi, (meta, cols) in enumerate(data[1:]):
        rs = [ratio(ref[ch], cols[ch]) for ch in CHANNELS]
        x = np.arange(len(CHANNELS)) + fi * width
        r = np.array([v["ratio"] for v in rs]) * 100
        err = np.array([(v["hi"] - v["lo"]) / 2 for v in rs]) * 100
        ax2.bar(x, r, width, yerr=err, capsize=3, label=meta["name"],
                color=[ch_colors[ch] for ch in CHANNELS], alpha=0.75, edgecolor=colors[(fi + 1) % len(colors)], linewidth=2)
        for xi, ri in zip(x, r):
            ax2.text(xi, ri + 1, f"{ri:.1f}%", ha="center", fontsize=9)
    ax2.axhline(100, color="#6b7280", linestyle="--", linewidth=1)
    ax2.set_xticks(np.arange(len(CHANNELS)) + width * (len(data) - 2) / 2, [CH_NAME[c] for c in CHANNELS])
    ax2.set_ylabel(f"transmission vs {data[0][0]['name']} (%)")
    if len(data) > 2:
        ax2.legend(fontsize=8)
    ax2.set_title("Relative transmission (95% CI)")
    ax2.grid(alpha=0.3, axis="y")
    fig.tight_layout()
    fig.savefig(os.path.join(out, "channels.png"), dpi=130)
    plt.close(fig)

    # time series
    fig, ax = plt.subplots(figsize=(9, 3.5))
    for i, (meta, cols) in enumerate(data):
        ax.plot(cols["t_rel_s"], cols["lux"], label=meta["name"], color=colors[i % len(colors)], linewidth=1)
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
