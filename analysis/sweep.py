"""Research sweeps over the C++ backtester.

Usage:  python analysis/sweep.py [--build build]

  1. Ablation        naive -> +inventory skew -> +imbalance alpha, on the
                     in-sample day (seed 42) AND an out-of-sample day (seed 7).
                     Parameters were chosen on seed 42 only.
  2. Latency         PnL and fills vs round-trip latency: what is a microsecond
                     worth when you are racing other HFTs for queue position?
  3. Parameter grid  lead-lag weight x imbalance weight heat map (in-sample).

Writes results/sweep_*.png and results/sweep.json, and prints Markdown tables.
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import tempfile
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent


def find_exe(build: Path, name: str) -> Path:
    for cand in (build / name, build / f"{name}.exe", build / "Release" / f"{name}.exe"):
        if cand.exists():
            return cand
    sys.exit(f"cannot find {name} in {build}; build the project first")


def run_backtest(exe: Path, feed: Path, **params) -> dict:
    with tempfile.TemporaryDirectory() as tmp:
        cmd = [str(exe), "--feed", str(feed), "--out", tmp, "--quiet"]
        for k, v in params.items():
            cmd += [f"--{k.replace('_', '-')}", str(v)]
        subprocess.run(cmd, check=True, cwd=ROOT)
        return json.loads((Path(tmp) / "summary.json").read_text())


def ensure_feed(gen: Path, path: Path, seed: int) -> Path:
    if not path.exists():
        subprocess.run([str(gen), "--seed", str(seed), "--out", str(path)], check=True, cwd=ROOT)
    return path


VARIANTS = {
    "naive (join touch)": dict(imbalance=0, lead=0, skew=0),
    "+ inventory skew": dict(imbalance=0, lead=0, skew=1),
    "+ imbalance alpha": dict(imbalance=1, lead=0, skew=1),
    "+ lead-lag alpha": dict(imbalance=1, lead=1, skew=1),
}


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default=str(ROOT / "build"))
    args = ap.parse_args()
    build = Path(args.build)
    bt, gen = find_exe(build, "backtest"), find_exe(build, "gen_data")
    out = ROOT / "results"
    out.mkdir(exist_ok=True)

    feeds = {
        "in-sample (seed 42)": ensure_feed(gen, ROOT / "data" / "feed.bin", 42),
        "out-of-sample (seed 7)": ensure_feed(gen, ROOT / "data" / "feed_oos.bin", 7),
    }
    results: dict = {"ablation": {}, "latency": [], "grid": {}}

    # ------------------------------------------------------------ 1. ablation
    print("\n## Strategy ablation\n")
    print("| day | strategy | net PnL | gross $/share | fills | max DD | t-stat | markout 1s | markout 30s |")
    print("|---|---|---:|---:|---:|---:|---:|---:|---:|")
    for day, feed in feeds.items():
        results["ablation"][day] = {}
        for name, p in VARIANTS.items():
            s = run_backtest(bt, feed, **p)
            results["ablation"][day][name] = s
            gross = s["gross_pnl"] / max(s["volume"], 1)
            print(f"| {day} | {name} | ${s['pnl']:,.0f} | {gross:+.4f} | {s['fills']:,} | "
                  f"${s['max_drawdown']:,.0f} | {s['pnl_tstat']:.1f} | "
                  f"{s['markouts']['1']:+.2f} | {s['markouts']['30']:+.2f} |")

    fig, axes = plt.subplots(1, 2, figsize=(13, 4.5))
    for ax, (day, res) in zip(axes, results["ablation"].items()):
        names = list(res)
        net = [res[n]["pnl"] for n in names]
        gross = [res[n]["gross_pnl"] for n in names]
        x = np.arange(len(names))
        ax.bar(x - 0.2, gross, 0.4, label="spread capture (gross)")
        ax.bar(x + 0.2, net, 0.4, label="net incl. rebates")
        ax.set_xticks(x)
        ax.set_xticklabels(names, fontsize=9)
        ax.axhline(0, color="k", lw=0.8)
        ax.set_title(day)
        ax.set_ylabel("$")
        ax.legend(fontsize=8)
        ax.grid(alpha=0.3, axis="y")
    fig.suptitle("Ablation: what each strategy component is worth")
    fig.tight_layout()
    fig.savefig(out / "sweep_ablation.png", dpi=110)

    # ------------------------------------------------------------- 2. latency
    print("\n## Latency sensitivity (in-sample)\n")
    print("| round trip | full strategy PnL | gross $/share | fills | cancel races won | no-lead-signal PnL |")
    print("|---:|---:|---:|---:|---:|---:|")
    lat_us = [0.5, 1, 2, 4, 8, 16, 50, 200, 1000, 5000]
    feed = feeds["in-sample (seed 42)"]
    no_lead = []
    for rt in lat_us:
        lat = dict(md_latency_us=rt / 2, order_latency_us=rt / 2)
        s = run_backtest(bt, feed, **lat)
        n = run_backtest(bt, feed, lead=0, **lat)
        results["latency"].append({"round_trip_us": rt, **s, "no_lead_pnl": n["pnl"]})
        no_lead.append(n["pnl"])
        races = s["races_won"] + s["races_lost"]
        won = f"{100 * s['races_won'] / races:.0f}% of {races}" if races else "-"
        print(f"| {rt:g} us | ${s['pnl']:,.0f} | {s['gross_pnl'] / max(s['volume'], 1):+.4f} | "
              f"{s['fills']:,} | {won} | ${n['pnl']:,.0f} |")
    fig, ax = plt.subplots(figsize=(8, 4.5))
    ax.semilogx(lat_us, [r["pnl"] for r in results["latency"]], "o-", label="full strategy (uses lead signal)")
    ax.semilogx(lat_us, no_lead, "s--", label="without lead signal")
    ax.axvspan(1.0, 7.0, color="tab:orange", alpha=0.12, label="snipers react (1us + Exp(3us))")
    ax.set_xlabel("round-trip latency (us, log scale)")
    ax.set_ylabel("net PnL ($)")
    ax.set_title("What is a microsecond worth? Losing the cancel race to snipers")
    ax.grid(alpha=0.3, which="both")
    ax.legend()
    fig.tight_layout()
    fig.savefig(out / "sweep_latency.png", dpi=110)

    # ----------------------------------------------------------------- 3. grid
    leads = [0, 0.5, 1.0, 1.5, 2.0]
    weights = [0, 0.5, 1.0, 1.5, 2.0]
    grid = np.zeros((len(leads), len(weights)))
    for i, b in enumerate(leads):
        for j, w in enumerate(weights):
            grid[i, j] = run_backtest(bt, feed, lead=b, imbalance=w)["pnl"]
    results["grid"] = {"lead_weights": leads, "imbalance_weights": weights, "pnl": grid.tolist()}
    fig, ax = plt.subplots(figsize=(7, 5))
    im = ax.imshow(grid, cmap="RdYlGn", aspect="auto")
    ax.set_xticks(range(len(weights)), [f"{w:g}" for w in weights])
    ax.set_yticks(range(len(leads)), [f"{b:g}" for b in leads])
    ax.set_xlabel("imbalance weight w (1 = micro-price)")
    ax.set_ylabel("lead-lag weight beta")
    for i in range(len(leads)):
        for j in range(len(weights)):
            ax.text(j, i, f"{grid[i, j]:,.0f}", ha="center", va="center", fontsize=8)
    fig.colorbar(im, label="net PnL ($)")
    ax.set_title("Parameter surface (in-sample) - look for plateaus, not peaks")
    fig.tight_layout()
    fig.savefig(out / "sweep_grid.png", dpi=110)

    (out / "sweep.json").write_text(json.dumps(results, indent=2))
    print(f"\nwrote {out}/sweep_ablation.png, sweep_latency.png, sweep_grid.png, sweep.json")


if __name__ == "__main__":
    main()
