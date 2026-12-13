"""Backtest report: PnL / inventory / quotes / markouts / latency.

Usage:  python analysis/analyze.py [results_dir]

Reads <dir>/timeseries.csv, fills.csv, summary.json (from `backtest`) and, if
present, latency_tick_to_trade.csv (from `live_pipeline`). Writes
<dir>/report.png. Only numpy + matplotlib are required.
"""
from __future__ import annotations

import json
import sys
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

TICK = 0.01
HORIZONS = [0, 0.01, 0.05, 0.1, 0.25, 0.5, 1, 2, 5, 10, 30, 60]


def load_csv(path: Path, dtype=float):
    return np.genfromtxt(path, delimiter=",", names=True, dtype=dtype, encoding="utf-8")


def markout_curve(ts: np.ndarray, fills) -> tuple[np.ndarray, np.ndarray]:
    """Volume-weighted average of side * (mid(t + h) - fill_price), in ticks."""
    sign = np.where(fills["side"] == "B", 1.0, -1.0)
    qty = fills["qty"].astype(float)
    out = []
    for h in HORIZONS:
        idx = np.searchsorted(ts["ts_ns"], fills["ts_ns"] + h * 1e9)
        ok = idx < len(ts)
        mid = ts["mid"][idx[ok]]
        out.append(np.sum(sign[ok] * (mid - fills["price"][ok]) * qty[ok]) / max(qty[ok].sum(), 1))
    return np.array(HORIZONS), np.array(out)


def main() -> None:
    d = Path(sys.argv[1] if len(sys.argv) > 1 else "results")
    ts = load_csv(d / "timeseries.csv")
    fills = load_csv(d / "fills.csv", dtype=None)
    summary = json.loads((d / "summary.json").read_text())
    t = (ts["ts_ns"] - ts["ts_ns"][0]) * 1e-9

    lat_path = d / "latency_tick_to_trade.csv"
    has_lat = lat_path.exists()
    fig, axes = plt.subplots(2, 2, figsize=(15, 9))
    fig.suptitle(
        f"Market maker backtest  |  net PnL \\${summary['pnl']:,.0f}  |  "
        f"{summary['volume']:,} shares  |  \\${summary['pnl_per_share']:.4f}/share  |  "
        f"t-stat {summary['pnl_tstat']:.1f}  |  latency "
        f"{(summary['md_latency_ns'] + summary['order_latency_ns']) / 1e3:.1f}us",
        fontsize=12,
    )

    # 1. PnL and inventory
    ax = axes[0, 0]
    ax.plot(t, ts["pnl"], color="tab:green", lw=1.2, label="mark-to-market PnL ($)")
    ax.set_xlabel("session time (s)")
    ax.set_ylabel("PnL ($)")
    ax2 = ax.twinx()
    ax2.fill_between(t, ts["position"], step="post", alpha=0.25, color="tab:blue")
    ax2.set_ylabel("inventory (shares)", color="tab:blue")
    ax.set_title("PnL and inventory")
    ax.grid(alpha=0.3)

    # 2. Zoomed price + our quotes + fills
    ax = axes[0, 1]
    mid_s = len(t) // 2
    win = slice(mid_s, min(mid_s + 1500, len(t)))  # 15 seconds at 10 ms sampling
    ax.plot(t[win], ts["best_bid"][win], color="0.6", lw=0.8, drawstyle="steps-post", label="market bid/ask")
    ax.plot(t[win], ts["best_ask"][win], color="0.6", lw=0.8, drawstyle="steps-post")
    for col, c, lbl in (("our_bid", "tab:blue", "our bid"), ("our_ask", "tab:red", "our ask")):
        q = ts[col][win].astype(float)
        q[q <= 0] = np.nan
        ax.plot(t[win], q, color=c, lw=1.5, drawstyle="steps-post", label=lbl)
    if len(fills):
        ft = (fills["ts_ns"] - ts["ts_ns"][0]) * 1e-9
        sel = (ft >= t[win][0]) & (ft <= t[win][-1])
        buys = sel & (fills["side"] == "B")
        sells = sel & (fills["side"] == "S")
        ax.scatter(ft[buys], fills["price"][buys], marker="^", color="tab:blue", s=50, zorder=5, label="our buy fill")
        ax.scatter(ft[sells], fills["price"][sells], marker="v", color="tab:red", s=50, zorder=5, label="our sell fill")
    ax.set_title("15-second zoom: quotes vs market (ticks)")
    ax.set_xlabel("session time (s)")
    ax.legend(fontsize=8, loc="upper left")
    ax.grid(alpha=0.3)

    # 3. Markout curve
    ax = axes[1, 0]
    if len(fills):
        h, m = markout_curve(ts, fills)
        ax.semilogx(np.maximum(h, 0.005), m, "o-", color="tab:purple")
        ax.axhline(0, color="k", lw=0.8)
        ax.axhline(0.5, color="0.5", ls="--", lw=0.8, label="half spread (0.5 tick)")
        ax.set_xticks(np.maximum(h, 0.005))
        ax.set_xticklabels([f"{x:g}" for x in h], rotation=45)
    ax.set_title("Markouts: avg side*(mid(t+h) - fill px), ticks/share")
    ax.set_xlabel("horizon h (s)")
    ax.set_ylabel("ticks / share")
    ax.legend(fontsize=8)
    ax.grid(alpha=0.3)

    # 4. Latency histogram (if the live pipeline has been run)
    ax = axes[1, 1]
    if has_lat:
        lat = np.genfromtxt(lat_path, delimiter=",", skip_header=1)
        hi = np.percentile(lat, 99.9)
        ax.hist(lat[lat <= hi], bins=120, color="tab:orange", alpha=0.85)
        for p, ls in ((50, "-"), (99, "--"), (99.9, ":")):
            v = np.percentile(lat, p)
            ax.axvline(v, color="k", ls=ls, lw=1, label=f"p{p:g} = {v:,.0f} ns")
        ax.set_yscale("log")
        ax.set_title("Internal tick-to-trade latency (live_pipeline)")
        ax.set_xlabel("ns")
        ax.legend(fontsize=8)
    else:
        ax.text(0.5, 0.5, "run live_pipeline to add\nthe latency histogram", ha="center", va="center")
        ax.set_axis_off()
    ax.grid(alpha=0.3)

    fig.tight_layout()
    out = d / "report.png"
    fig.savefig(out, dpi=110)
    print(f"wrote {out}")
    if len(fills):
        h, m = markout_curve(ts, fills)
        print("markouts (ticks/share): " + "  ".join(f"{a:g}s:{b:+.3f}" for a, b in zip(h, m)))


if __name__ == "__main__":
    main()
