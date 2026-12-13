#!/usr/bin/env bash
# One-command demo (Linux / macOS): build -> test -> data -> backtest -> bench
# -> live pipeline -> charts.   Usage: ./demo.sh [--quick] [--sweep]
set -euo pipefail
cd "$(dirname "$0")"

QUICK=0; SWEEP=0
for a in "$@"; do
  case "$a" in --quick) QUICK=1 ;; --sweep) SWEEP=1 ;; esac
done
step() { printf '\n\033[36m=== %s ===\033[0m\n' "$1"; }

step "1/6  Build (Release)"
[ -f build/CMakeCache.txt ] || cmake -S . -B build -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build build -j

step "2/6  Unit tests"
./build/unit_tests | tail -4

step "3/6  Generate synthetic L3 market data"
[ -f data/feed.bin ] && echo "data/feed.bin exists (delete to regenerate)" || ./build/gen_data

step "4/6  Backtest"
./build/backtest

if [ "$QUICK" = 0 ]; then step "5/6  Benchmarks (~40 s)"; ./build/bench; fi

step "6/6  Live pipeline"
./build/live_pipeline

PY=""
for p in .venv/bin/python python3 python; do
  if command -v "$p" >/dev/null 2>&1 && "$p" -c "import numpy, matplotlib" 2>/dev/null; then PY="$p"; break; fi
done
if [ -n "$PY" ]; then
  step "Charts"
  "$PY" analysis/analyze.py results
  [ "$SWEEP" = 1 ] && "$PY" analysis/sweep.py
else
  echo "No python with numpy+matplotlib: python3 -m venv .venv && .venv/bin/pip install -r analysis/requirements.txt"
fi
printf '\n\033[32mDone. Outputs in ./results/\033[0m\n'
