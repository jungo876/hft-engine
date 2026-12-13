"""Builds the interactive demo site in docs/ from the engine's real outputs.

Usage:  python analysis/export_web.py [--build build] [--repo-url https://github.com/<you>/hft-engine]

Runs whatever is missing (backtest with replay recording, sweep, bench, live
pipeline), then writes:

  docs/index.html   web/page.html wrapped in a full HTML document (GitHub Pages)
  docs/data.json    summary, sweep, benchmarks, latency histograms, trades, races
  docs/replay.json  order-book frames for the replay (one frame per line)
  docs/.nojekyll    serve files as-is on GitHub Pages

Preview locally (fetch() needs http, not file://):
  python -m http.server 8000 --directory docs   ->  http://localhost:8000
"""
from __future__ import annotations

import argparse
import csv
import json
import math
import platform
import subprocess
import sys
from datetime import date
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RESULTS = ROOT / "results"
DOCS = ROOT / "docs"
HEAD_MARKER = "<!-- /head -->"

SKELETON = """<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1, viewport-fit=cover">
<style>:root{{color-scheme:light;padding-top:env(safe-area-inset-top,0px);padding-bottom:env(safe-area-inset-bottom,0px)}}body{{margin:0;font:14px/1.4 system-ui,sans-serif}}img{{max-width:100%}}[hidden]{{display:none!important}}</style>
{head}
</head>
<body>
{body}
</body>
</html>
"""


def find_exe(build: Path, name: str) -> Path:
    for cand in (build / name, build / f"{name}.exe", build / "Release" / f"{name}.exe"):
        if cand.exists():
            return cand
    sys.exit(f"cannot find {name} in {build}; build the project first")


def run(cmd: list, label: str) -> None:
    print(f"-> {label}")
    subprocess.run([str(c) for c in cmd], check=True, cwd=ROOT, stdout=subprocess.DEVNULL)


def cpu_name() -> str:
    try:
        if platform.system() == "Windows":
            import winreg

            key = winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0")
            return winreg.QueryValueEx(key, "ProcessorNameString")[0].strip()
        if platform.system() == "Linux":
            for line in Path("/proc/cpuinfo").read_text().splitlines():
                if line.startswith("model name"):
                    return line.split(":", 1)[1].strip()
        if platform.system() == "Darwin":
            return subprocess.check_output(["sysctl", "-n", "machdep.cpu.brand_string"], text=True).strip()
    except Exception:
        pass
    return platform.processor() or "unknown CPU"


def log_histogram(path: Path, lo: float = 40.0, hi: float = 200_000.0, bins: int = 56) -> dict:
    """Log-spaced histogram of a one-column latency CSV (ns)."""
    edges = [lo * (hi / lo) ** (i / bins) for i in range(bins + 1)]
    counts = [0] * bins
    below = above = total = 0
    with path.open() as f:
        next(f)
        for row in f:
            v = float(row)
            total += 1
            if v < lo:
                below += 1
            elif v >= hi:
                above += 1
            else:
                counts[min(bins - 1, int(math.log(v / lo) / math.log(hi / lo) * bins))] += 1
    return {"edges": [round(e, 2) for e in edges], "counts": counts, "below": below, "above": above, "total": total}


def session_series(path: Path, step: int = 100) -> dict:
    """1-second samples of the whole session from the 10 ms timeseries."""
    t, pnl, pos, mid = [], [], [], []
    t0 = None
    with path.open() as f:
        for i, row in enumerate(csv.DictReader(f)):
            ts = int(row["ts_ns"])
            t0 = ts if t0 is None else t0
            if i % step:
                continue
            t.append(round((ts - t0) / 1e9, 2))
            pnl.append(round(float(row["pnl"]), 2))
            pos.append(int(row["position"]))
            mid.append(float(row["mid"]))
    return {"t": t, "pnl": pnl, "pos": pos, "mid": mid}


KEEP = ["pnl", "gross_pnl", "fees_net", "volume", "fills", "pnl_per_share", "max_drawdown", "pnl_tstat",
        "max_abs_position", "orders_sent", "cancels_sent", "races_won", "races_lost", "markouts", "sim_seconds"]


def trim(s: dict, extra: tuple = ()) -> dict:
    return {k: s[k] for k in (*KEEP, *extra) if k in s}


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default=str(ROOT / "build"))
    ap.add_argument("--repo-url", default="", help="link shown on the site, e.g. https://github.com/you/hft-engine")
    ap.add_argument("--replay-start", default="300", help="replay window start, seconds into the session")
    args = ap.parse_args()
    build = Path(args.build)
    RESULTS.mkdir(exist_ok=True)

    feed = ROOT / "data" / "feed.bin"
    if not feed.exists():
        run([find_exe(build, "gen_data"), "--out", feed], "generating market data")
    run([find_exe(build, "backtest"), "--feed", feed, "--out", RESULTS, "--quiet",
         "--replay-out", RESULTS / "replay.json", "--replay-start", args.replay_start], "backtest with replay recording")

    sweep_path = RESULTS / "sweep.json"
    if not sweep_path.exists() or "races_won" not in json.loads(sweep_path.read_text())["latency"][0]:
        run([sys.executable, ROOT / "analysis" / "sweep.py", "--build", build], "research sweep (~3 min)")
    if not (RESULTS / "bench.json").exists():
        run([find_exe(build, "bench"), "--json", RESULTS / "bench.json"], "benchmarks (~40 s)")
    if not (RESULTS / "live_pipeline.json").exists():
        run([find_exe(build, "live_pipeline"), "--out", RESULTS], "live pipeline")

    replay = json.loads((RESULTS / "replay.json").read_text())
    summary = json.loads((RESULTS / "summary.json").read_text())
    sweep = json.loads(sweep_path.read_text())
    bench = json.loads((RESULTS / "bench.json").read_text())
    live = json.loads((RESULTS / "live_pipeline.json").read_text())

    w0 = replay["window_start_ns"]
    ms = lambda ts: round((ts - w0) / 1e6, 4)  # noqa: E731  (ms since window start)

    frames = []
    for f in replay["frames"]:
        frames.append({"t": ms(f["t"]), "mid": f["mid"], "lead": round(f["lead"], 2), "pos": f["pos"],
                       "pnl": round(f["pnl"], 2), "b": f["b"], "a": f["a"], "o": f["o"]})

    data = {
        "meta": {
            "generated": date.today().isoformat(),
            "cpu": cpu_name(),
            "os": f"{platform.system()} {platform.release()}",
            "repo": args.repo_url,
        },
        "summary": trim(summary, ("gamma", "imbalance_weight", "lead_weight", "md_latency_ns", "order_latency_ns")),
        "session": session_series(RESULTS / "timeseries.csv"),
        "replay": {
            "session_start_ns": replay["session_start_ns"],
            "window_start_ns": w0,
            "window_offset_s": round((w0 - replay["session_start_ns"]) / 1e9, 3),
            "frame_ms": replay["frame_ns"] / 1e6,
            "tick_size": replay["tick_size"],
            "round_trip_ns": replay["round_trip_ns"],
            "trades": [[ms(t[0]), t[1], t[2], t[3], t[4]] for t in replay["trades"]],
            "leads": [[ms(t), round(p, 2)] for t, p in replay["leads"]],
            "fills": [[ms(t), s, p, q] for t, s, p, q in replay["fills"]],
        },
        "races": replay["races"],
        "sweep": {
            "ablation": {day: {name: trim(s) for name, s in res.items()} for day, res in sweep["ablation"].items()},
            "latency": [trim(r, ("round_trip_us", "no_lead_pnl")) for r in sweep["latency"]],
            "grid": sweep["grid"],
        },
        "bench": bench,
        "live": {
            **live,
            "hist_tick_to_trade": log_histogram(RESULTS / "latency_tick_to_trade.csv"),
            "hist_processing": log_histogram(RESULTS / "latency_processing.csv"),
        },
    }

    DOCS.mkdir(exist_ok=True)
    (DOCS / "data.json").write_text(json.dumps(data, separators=(",", ":")), encoding="utf-8")
    with (DOCS / "replay.json").open("w", encoding="utf-8") as out:
        out.write("[\n" + ",\n".join(json.dumps(f, separators=(",", ":")) for f in frames) + "\n]\n")

    page = (ROOT / "web" / "page.html").read_text(encoding="utf-8")
    head, _, body = page.partition(HEAD_MARKER)
    (DOCS / "index.html").write_text(SKELETON.format(head=head.strip(), body=body.strip()), encoding="utf-8")
    (DOCS / ".nojekyll").write_text("", encoding="utf-8")

    kb = lambda p: (DOCS / p).stat().st_size / 1024  # noqa: E731
    print(f"wrote docs/index.html ({kb('index.html'):.0f} KB), docs/data.json ({kb('data.json'):.0f} KB), "
          f"docs/replay.json ({kb('replay.json'):.0f} KB, {len(frames)} frames)")
    print("preview: python -m http.server 8000 --directory docs  ->  http://localhost:8000")


if __name__ == "__main__":
    main()
