#!/usr/bin/env python3
"""
compare_runs.py — Diff two benchmark result CSVs and report regressions/improvements.

Usage:
    python3 scripts/compare_runs.py results/before.csv results/after.csv

    # Flag regressions > 10% as warnings:
    python3 scripts/compare_runs.py before.csv after.csv --threshold 10

    # Compare only specific benchmarks:
    python3 scripts/compare_runs.py before.csv after.csv --filter lob,memory

    # Output as markdown table (for PR descriptions):
    python3 scripts/compare_runs.py before.csv after.csv --format markdown

Output:
    A comparison table showing absolute and relative change for each percentile.
    Regressions (increase) marked with ▲ and coloured red.
    Improvements (decrease) marked with ▼ and coloured green.
    No change within threshold marked with ≈.

Exit code:
    0 — no regressions above threshold
    1 — one or more regressions above threshold (useful in CI)

Example output:
    benchmark              metric    before    after    delta    change
    lob_add_order          p50       142ns     158ns    +16ns    +11.3% ▲ REGRESSION
    lob_add_order          p99       312ns     298ns    -14ns     -4.5% ▼
    lob_best_bid_ask       p50        12ns      11ns     -1ns     -8.3% ▼
"""

import sys
import csv
import argparse
from pathlib import Path
from typing import NamedTuple


PERCENTILES = ["p50_ns", "p90_ns", "p99_ns", "p999_ns", "p9999_ns", "max_ns"]
PERCENTILE_LABELS = ["p50", "p90", "p99", "p99.9", "p99.99", "max"]


def load_csv(path: str) -> dict[str, dict]:
    """Load CSV into {benchmark_name: row_dict}."""
    result = {}
    with open(path, newline="") as f:
        reader = csv.DictReader(f)
        for row in reader:
            for k in ("iters", "p50_ns", "p90_ns", "p99_ns", "p999_ns", "p9999_ns", "max_ns"):
                if k in row:
                    row[k] = int(row[k])
            result[row["benchmark"]] = row
    return result


class DiffRow(NamedTuple):
    benchmark: str
    metric: str
    before: int
    after: int
    delta: int
    pct_change: float

    def is_regression(self, threshold: float) -> bool:
        return self.pct_change > threshold

    def is_improvement(self, threshold: float) -> bool:
        return self.pct_change < -threshold


def compute_diff(before: dict[str, dict], after: dict[str, dict],
                 filter_terms: list[str]) -> list[DiffRow]:
    rows = []
    common_benchmarks = sorted(set(before) & set(after))

    for name in common_benchmarks:
        if filter_terms and not any(t in name for t in filter_terms):
            continue
        b = before[name]
        a = after[name]
        for pct_key, pct_label in zip(PERCENTILES, PERCENTILE_LABELS):
            bval = b.get(pct_key, 0)
            aval = a.get(pct_key, 0)
            delta = aval - bval
            pct = (delta / bval * 100.0) if bval != 0 else 0.0
            rows.append(DiffRow(name, pct_label, bval, aval, delta, pct))

    return rows


def format_table(rows: list[DiffRow], threshold: float, fmt: str,
                 before_label: str, after_label: str) -> str:
    if fmt == "markdown":
        return format_markdown(rows, threshold, before_label, after_label)
    else:
        return format_text(rows, threshold, before_label, after_label)


def format_text(rows: list[DiffRow], threshold: float,
                before_label: str, after_label: str) -> str:
    RED   = "\033[91m"
    GREEN = "\033[92m"
    RESET = "\033[0m"

    header = (f"{'benchmark':<32} {'metric':>8} "
              f"{before_label:>10} {after_label:>10} {'delta':>10} {'change':>10}  status")
    lines = [header, "-" * len(header)]

    for r in rows:
        if r.is_regression(threshold):
            status = f"{RED}▲ REGRESSION{RESET}"
            delta_str = f"+{r.delta}ns"
            change_str = f"+{r.pct_change:.1f}%"
            color = RED
        elif r.is_improvement(threshold):
            status = f"{GREEN}▼ improved{RESET}"
            delta_str = f"{r.delta}ns"
            change_str = f"{r.pct_change:.1f}%"
            color = GREEN
        else:
            status = "≈"
            delta_str = f"{r.delta:+d}ns"
            change_str = f"{r.pct_change:+.1f}%"
            color = ""

        lines.append(
            f"{color}{r.benchmark:<32}{RESET} {r.metric:>8} "
            f"{r.before:>9}ns {r.after:>9}ns "
            f"{delta_str:>10} {change_str:>10}  {status}"
        )

    return "\n".join(lines)


def format_markdown(rows: list[DiffRow], threshold: float,
                    before_label: str, after_label: str) -> str:
    lines = [
        f"| benchmark | metric | {before_label} | {after_label} | delta | change | status |",
        "|-----------|--------|--------|-------|-------|--------|--------|",
    ]
    for r in rows:
        if r.is_regression(threshold):
            status = "⚠️ REGRESSION"
            delta_str = f"+{r.delta}ns"
            change_str = f"+{r.pct_change:.1f}%"
        elif r.is_improvement(threshold):
            status = "✅ improved"
            delta_str = f"{r.delta}ns"
            change_str = f"{r.pct_change:.1f}%"
        else:
            status = "≈"
            delta_str = f"{r.delta:+d}ns"
            change_str = f"{r.pct_change:+.1f}%"

        lines.append(
            f"| {r.benchmark} | {r.metric} | {r.before}ns | {r.after}ns "
            f"| {delta_str} | {change_str} | {status} |"
        )
    return "\n".join(lines)


def print_summary(rows: list[DiffRow], threshold: float) -> None:
    regressions = [r for r in rows if r.is_regression(threshold)]
    improvements = [r for r in rows if r.is_improvement(threshold)]

    print(f"\nSummary: {len(regressions)} regression(s), "
          f"{len(improvements)} improvement(s), "
          f"{len(rows) - len(regressions) - len(improvements)} unchanged (threshold={threshold}%)")

    if regressions:
        worst = max(regressions, key=lambda r: r.pct_change)
        print(f"  Worst regression: {worst.benchmark} {worst.metric} "
              f"+{worst.pct_change:.1f}% ({worst.before}ns → {worst.after}ns)")
    if improvements:
        best = min(improvements, key=lambda r: r.pct_change)
        print(f"  Best improvement: {best.benchmark} {best.metric} "
              f"{best.pct_change:.1f}% ({best.before}ns → {best.after}ns)")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("before", help="CSV file for the baseline run")
    parser.add_argument("after",  help="CSV file for the comparison run")
    parser.add_argument("--threshold", type=float, default=5.0,
                        help="Percentage change threshold for regression (default: 5%%)")
    parser.add_argument("--filter", default="",
                        help="Comma-separated substrings to filter benchmarks")
    parser.add_argument("--format", choices=["text", "markdown"], default="text",
                        help="Output format (default: text)")
    parser.add_argument("--metric", default="all",
                        choices=["all"] + PERCENTILE_LABELS,
                        help="Which percentile to compare (default: all)")
    args = parser.parse_args()

    filter_terms = [t.strip() for t in args.filter.split(",") if t.strip()]

    before = load_csv(args.before)
    after  = load_csv(args.after)

    diff_rows = compute_diff(before, after, filter_terms)

    if args.metric != "all":
        diff_rows = [r for r in diff_rows if r.metric == args.metric]

    if not diff_rows:
        print("No matching benchmarks to compare.")
        sys.exit(0)

    before_label = Path(args.before).stem
    after_label  = Path(args.after).stem

    print(format_table(diff_rows, args.threshold, args.format, before_label, after_label))
    print_summary(diff_rows, args.threshold)

    regressions = [r for r in diff_rows if r.is_regression(args.threshold)]
    sys.exit(1 if regressions else 0)


if __name__ == "__main__":
    main()
