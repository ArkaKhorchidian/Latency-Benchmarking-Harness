#!/usr/bin/env python3
"""
plot_histogram.py — Visualise latency benchmark results from CSV output.

Usage:
    # Single run — latency histogram + CDF:
    python3 scripts/plot_histogram.py results/memory.csv

    # Comparison mode — overlay two runs:
    python3 scripts/plot_histogram.py results/memory_before.csv results/memory_after.csv

    # Filter to specific benchmarks:
    python3 scripts/plot_histogram.py results/memory.csv --filter l1,l3,ram

Output:
    - <input>_histogram.png  — bar chart of latency distribution
    - <input>_cdf.png        — CDF with p99/p99.9 annotated
    (or shown interactively if --show is passed)

CSV format (as emitted by print_results()):
    benchmark,iters,p50_ns,p90_ns,p99_ns,p999_ns,p9999_ns,max_ns
"""

import sys
import csv
import argparse
from pathlib import Path

try:
    import matplotlib
    import matplotlib.pyplot as plt
    import matplotlib.ticker as ticker
    import numpy as np
    HAS_MATPLOTLIB = True
except ImportError:
    HAS_MATPLOTLIB = False


def load_csv(path: str) -> list[dict]:
    """Load benchmark results CSV into a list of row dicts."""
    rows = []
    with open(path, newline="") as f:
        reader = csv.DictReader(f)
        for row in reader:
            # Convert numeric fields.
            for k in ("iters", "p50_ns", "p90_ns", "p99_ns", "p999_ns", "p9999_ns", "max_ns"):
                if k in row:
                    row[k] = int(row[k])
            rows.append(row)
    return rows


def print_table(rows: list[dict], label: str = "") -> None:
    """Print a human-readable summary table to stdout."""
    if label:
        print(f"\n=== {label} ===")
    header = f"{'benchmark':<30} {'iters':>10} {'p50':>8} {'p90':>8} {'p99':>8} {'p99.9':>9} {'p99.99':>9} {'max':>9}"
    print(header)
    print("-" * len(header))
    for r in rows:
        print(
            f"{r['benchmark']:<30} {r['iters']:>10} "
            f"{r['p50_ns']:>7}ns {r['p90_ns']:>7}ns {r['p99_ns']:>7}ns "
            f"{r['p999_ns']:>8}ns {r['p9999_ns']:>8}ns {r['max_ns']:>8}ns"
        )
    print()


def plot_bar_comparison(rows_list: list[tuple[str, list[dict]]], output_path: str | None,
                        show: bool) -> None:
    """
    Bar chart comparing p50/p99/p99.9 latencies across benchmarks (and runs).
    One group of bars per benchmark, one bar per percentile × run.
    """
    if not HAS_MATPLOTLIB:
        print("[plot] matplotlib not available. Install with: pip install matplotlib numpy")
        return

    # Collect unique benchmark names (preserving order).
    all_names = []
    seen = set()
    for _, rows in rows_list:
        for r in rows:
            if r["benchmark"] not in seen:
                all_names.append(r["benchmark"])
                seen.add(r["benchmark"])

    n_benchmarks = len(all_names)
    n_runs = len(rows_list)
    percentiles = ["p50_ns", "p99_ns", "p999_ns"]
    percentile_labels = ["p50", "p99", "p99.9"]
    colors = ["#4c72b0", "#dd8452", "#55a868", "#c44e52"]

    fig, ax = plt.subplots(figsize=(max(12, n_benchmarks * 2), 7))

    x = np.arange(n_benchmarks)
    total_bars = n_runs * len(percentiles)
    width = 0.8 / total_bars

    bar_idx = 0
    for run_idx, (run_label, rows) in enumerate(rows_list):
        row_by_name = {r["benchmark"]: r for r in rows}
        for pct_idx, (pct_key, pct_label) in enumerate(zip(percentiles, percentile_labels)):
            values = [row_by_name.get(name, {}).get(pct_key, 0) for name in all_names]
            offset = (bar_idx - total_bars / 2 + 0.5) * width
            label = f"{run_label} {pct_label}" if n_runs > 1 else pct_label
            ax.bar(x + offset, values, width, label=label,
                   color=colors[bar_idx % len(colors)], alpha=0.85)
            bar_idx += 1

    ax.set_xlabel("Benchmark", fontsize=11)
    ax.set_ylabel("Latency (ns)", fontsize=11)
    ax.set_title("Latency Percentiles by Benchmark", fontsize=13, fontweight="bold")
    ax.set_xticks(x)
    ax.set_xticklabels(all_names, rotation=30, ha="right", fontsize=9)
    ax.legend(fontsize=9)
    ax.yaxis.set_major_formatter(ticker.FuncFormatter(lambda v, _: f"{int(v)}ns"))
    ax.grid(axis="y", alpha=0.3)
    fig.tight_layout()

    if output_path:
        fig.savefig(output_path, dpi=150)
        print(f"[plot] Saved histogram to {output_path}")
    if show:
        plt.show()
    plt.close(fig)


def plot_cdf(rows_list: list[tuple[str, list[dict]]], output_path: str | None,
             show: bool) -> None:
    """
    CDF plot: x = latency percentile (ns), y = cumulative fraction [0,1].
    Constructed from the 6 percentile points we have (p50, p90, p99, p99.9,
    p99.99, max). Annotates p99 and p99.9 with vertical dashed lines.

    Note: since we only have 6 data points per benchmark (not the raw histogram),
    this is a piecewise-linear approximation of the true CDF. For the full CDF
    use the bucket CSV output from Histogram::print_csv().
    """
    if not HAS_MATPLOTLIB:
        return

    fig, ax = plt.subplots(figsize=(10, 6))

    colors_cycle = plt.cm.tab10.colors  # type: ignore[attr-defined]

    for run_idx, (run_label, rows) in enumerate(rows_list):
        for bench_idx, r in enumerate(rows):
            xs = [0,
                  r["p50_ns"], r["p90_ns"], r["p99_ns"],
                  r["p999_ns"], r["p9999_ns"], r["max_ns"]]
            ys = [0.0, 0.50, 0.90, 0.99, 0.999, 0.9999, 1.0]
            label = r["benchmark"] if n_runs == 1 else f"{r['benchmark']} ({run_label})"
            color = colors_cycle[(run_idx * len(rows) + bench_idx) % len(colors_cycle)]
            ax.plot(xs, ys, marker="o", markersize=4, label=label, color=color)

    # Annotate p99 and p99.9 lines.
    ax.axhline(0.99,  color="grey", linestyle="--", linewidth=0.8, alpha=0.6)
    ax.axhline(0.999, color="grey", linestyle=":",  linewidth=0.8, alpha=0.6)
    ax.text(ax.get_xlim()[1] if ax.get_xlim()[1] > 0 else 1000, 0.99,
            " p99", va="bottom", ha="left", fontsize=8, color="grey")
    ax.text(ax.get_xlim()[1] if ax.get_xlim()[1] > 0 else 1000, 0.999,
            " p99.9", va="bottom", ha="left", fontsize=8, color="grey")

    ax.set_xlabel("Latency (ns)", fontsize=11)
    ax.set_ylabel("Cumulative fraction", fontsize=11)
    ax.set_title("Latency CDF", fontsize=13, fontweight="bold")
    ax.set_ylim(0, 1.02)
    ax.legend(fontsize=8, loc="lower right")
    ax.grid(alpha=0.3)
    fig.tight_layout()

    if output_path:
        fig.savefig(output_path, dpi=150)
        print(f"[plot] Saved CDF to {output_path}")
    if show:
        plt.show()
    plt.close(fig)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("csvfiles", nargs="+", help="CSV result file(s) to plot")
    parser.add_argument("--filter", default="", help="Comma-separated benchmark name substrings")
    parser.add_argument("--show", action="store_true", help="Show plots interactively")
    parser.add_argument("--no-save", action="store_true", help="Do not save PNG files")
    args = parser.parse_args()

    filter_terms = [t.strip() for t in args.filter.split(",") if t.strip()]

    rows_list: list[tuple[str, list[dict]]] = []
    for csv_path in args.csvfiles:
        rows = load_csv(csv_path)
        if filter_terms:
            rows = [r for r in rows
                    if any(t in r["benchmark"] for t in filter_terms)]
        label = Path(csv_path).stem
        rows_list.append((label, rows))
        print_table(rows, label=label)

    if not rows_list:
        print("No data to plot.")
        return

    # Determine output paths.
    base = Path(args.csvfiles[0]).stem
    histogram_path = None if args.no_save else f"{base}_histogram.png"
    cdf_path       = None if args.no_save else f"{base}_cdf.png"

    global n_runs
    n_runs = len(rows_list)

    plot_bar_comparison(rows_list, histogram_path, args.show)
    plot_cdf(rows_list, cdf_path, args.show)


n_runs = 1  # module-level for plot_cdf access

if __name__ == "__main__":
    main()
