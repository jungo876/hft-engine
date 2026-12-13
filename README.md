# hft-engine

![CI](https://github.com/jungo876/hft-engine/actions/workflows/ci.yml/badge.svg)
![C++20](https://img.shields.io/badge/C%2B%2B-20-blue)
![deps](https://img.shields.io/badge/dependencies-0-3ecf8e)
![license](https://img.shields.io/badge/license-MIT-lightgrey)

**A low-latency limit-order-book matching engine, lock-free market-data pipeline and
market-making research stack, written from scratch in C++20.**

It covers both halves of the job:
- **Systems:** an L3 order book with no allocation on the hot path, a lock-free SPSC
  pipeline, a binary ITCH-style feed handler, and nanosecond-level latency
  measurement against naive baselines.
- **Quant:** an event-driven exchange simulator with true queue position, latency and
  fees; an Avellaneda-Stoikov market maker with micro-price and lead-lag signals;
  markout analysis, ablations, a latency study and out-of-sample validation.

Header-only core, zero third-party dependencies, 34 test cases / 4.3M assertions, run in CI
with GCC and Clang under AddressSanitizer and ThreadSanitizer, and fuzzed with libFuzzer
(including differential fuzzing of the order book against a reference implementation).

**[▶ Open the interactive demo](https://jungo876.github.io/hft-engine/)**

[![Interactive demo: headline numbers](docs/img/demo-hero.png)](https://jungo876.github.io/hft-engine/)

[![Order-book replay: our quotes, queue positions, sniper trades and PnL](docs/img/demo-replay.png)](https://jungo876.github.io/hft-engine/#replay)

**Interactive demo** (in [`docs/`](docs/), served by GitHub Pages): an animated replay of the
order book with our quotes and their queue positions, the sniper cancel race with a
latency slider, the strategy ablation and the benchmarks. Every chart is drawn from the
engine's own output. See [Interactive demo](#interactive-demo).

---

## Headline numbers

Measured on a laptop (AMD Ryzen 5 7535HS, Windows 11, GCC 13.2, `-O3 -march=native`).
Raw output: `bench --json`, `live_pipeline`. Laptop numbers move by 10–20% between
runs; this table and the demo site come from the same run.

| Component | Result | Baseline |
|---|---|---|
| Order book, replaying 1M L3 events | **37 ns/op, 27M ops/s** | `std::map` + `std::list` book: 145 ns/op (**3.9× slower**) |
| `add_limit` latency p50 / p99 / p99.9 | **30 / 70 / 130 ns** (incl. ~10 ns timer) | 160 / 411 / 611 ns |
| Lock-free SPSC queue | **21.5M msgs/s**, 125 ns core-to-core | `std::mutex` + `std::deque`: 4.2M msgs/s |
| Feed decode (big-endian, gap detection) | **7.9 ns/msg, 4.3 GB/s** | |
| Internal tick-to-trade (feed thread → SPSC → book → strategy decision) | **p50 286 ns, p90 356 ns** | |
| Backtester | **2.9M events/s** (10 min of L3 flow in 0.34 s) | |
| Cancel races won vs snipers | **94% at 0.5 µs, 45% at 4 µs, 0% at 50 µs** | formula e^−(t−1)/3: 100%, 37%, 0% |
| Strategy, **out-of-sample** | gross edge **+$0.0098/share**, PnL t-stat 18.6 | naive market making: **$0.0000/share** |

---

## Architecture

```mermaid
flowchart LR
    subgraph research [Research path]
        GEN[gen_data<br/>agent-based L3 flow:<br/>noise + informed takers,<br/>snipers, HFT joiners,<br/>lead instrument] -->|binary ITCH-style| FEED[(feed.bin)]
        FEED --> SIM[Simulator<br/>matching engine with our orders<br/>+ latency + fees + risk]
        SIM <--> MM[MarketMaker<br/>A-S + micro-price + lead-lag]
        SIM --> OUT[timeseries / fills / summary] --> PY[analysis/*.py<br/>markouts, ablation,<br/>latency sweep]
    end
    subgraph live [Live path: live_pipeline]
        RAW[(raw bytes)] --> FH[Feed thread, core 2<br/>decode + seq check + rdtsc]
        FH -->|lock-free SPSC| EN[Engine thread, core 4<br/>OrderBook → MarketMaker<br/>→ order decision]
    end
```

```
include/hft/
  order_book.hpp        L3 book + price-time matching engine (GTC / IOC / post-only / market)
  flat_id_map.hpp       open-addressing order-id index, backward-shift deletion
  object_pool.hpp       pre-faulted free-list allocator
  spsc_queue.hpp        lock-free single-producer/single-consumer ring
  protocol.hpp          ITCH-style binary encoder / zero-copy parser
  market_generator.hpp  agent-based synthetic order flow
  simulator.hpp         event-driven exchange simulator (backtester)
  market_maker.hpp      Avellaneda-Stoikov market maker
  risk.hpp              pre-trade risk: size, position, rate limit, kill switch
  map_order_book.hpp    naive std::map book (benchmark baseline + test oracle)
  clock.hpp, latency_stats.hpp, platform.hpp   rdtsc timing, percentiles, pinning
apps/      gen_data, backtest, bench, live_pipeline
tests/     unit + differential + concurrency tests (zero-dependency harness)
analysis/  analyze.py (report), sweep.py (ablation, latency, parameter surface),
           export_web.py (builds the demo site)
web/       page.html: source of the interactive demo
docs/      the built demo site (GitHub Pages) and README charts
```

---

## 1. Matching engine: design decisions

| Decision | Why | Evidence |
|---|---|---|
| **Integer tick prices** | No floating-point comparison bugs; prices are array indices | |
| **Dense price ladder** (array indexed by `price - min`) | O(1) level lookup, no tree rebalancing, cache-friendly; books cluster near the touch | |
| **Per-side bitmap of non-empty levels** | When the best level empties, find the next one with `countl_zero` / `countr_zero`: 64 levels per instruction | tested across 64-bit word boundaries |
| **Intrusive doubly-linked FIFO per level** | O(1) append, cancel-from-middle, pop-front; no allocation | |
| **Pre-faulted object pool** | No `malloc` and no page faults while trading | pool exhaustion is a clean `Reject`, not a crash |
| **Open-addressing id map, sequential-id hash** | Exchange ids are sequential, so `id & mask` keeps recent orders in adjacent cache lines | **1.7× faster** than Fibonacci hashing (see [optimisation log](#optimisation-log)) |
| **Listener as a template parameter** | Fill/close callbacks inline at compile time: no virtual calls, no `std::function` | |
| **Order = 56 B, PriceLevel = 32 B** | One order per cache line, two levels per line | `static_assert`ed |

Correctness: every operation is **differentially tested** against the naive `std::map`
book on 200,000 random operations (GTC / IOC / post-only / market / cancel, with
crossing prices). Best prices, depth, order count and traded volume must match after
every single operation. A full structural invariant check (`validate()`) runs
periodically.

## 2. Lock-free pipeline and timing

- **SPSC ring:** power-of-two capacity, monotonic counters, producer and consumer on
  separate cache lines (no false sharing), and *cached* copies of the other side's
  index, so the shared atomic is only re-read when the queue looks full or empty.
  `acquire`/`release` only. Validated under ThreadSanitizer in CI.
- **Timing:** `rdtsc` (a few ns) on the hot path, calibrated against `steady_clock`
  once. All results are tail percentiles (p99, p99.9, p99.99), not means.
- **Threads:** pinned to cores and set to real-time priority. Without the priority
  boost, the Windows scheduler preempted the spinning engine thread for a full ~15 ms
  quantum, and p90 tick-to-trade was **15 ms**. With it, p90 is **396 ns**.

## 3. Wire protocol

ITCH-5.0-style: fixed-layout, **big-endian**, 1-byte type, per-message **sequence
numbers**. The parser detects gaps (UDP packet loss) and truncated or malformed
messages. It never casts the buffer to a struct (that would be an alignment and
strict-aliasing violation); it `memcpy`s each field, which compiles to one
`load + bswap`. Message types: add `A`, cancel `X`, market `M`, and lead-instrument
reference price `R`.

## 4. The simulator: why most HFT backtests lie

The most common backtesting error is assuming you're filled whenever the price touches
your quote. Here the simulated exchange **is a matching engine**, and our orders share
the book with the replayed market:

- **Queue position is real.** We're filled only after the volume ahead of us in the FIFO is consumed.
- **Latency is real.** Our order reaches the book `md_latency + order_latency` after the event we reacted to. Everything in between happens first.
- **Post-only** quotes that would cross on arrival are rejected. **Cancels can lose the race** against fills.
- **Maker rebate / taker fee** ($0.0020 / $0.0030 per share), and **pre-trade risk** (position incl. open orders, order rate, drawdown kill switch).
- **Determinism:** identical PnL to the cent across runs and across GCC/Clang.

The synthetic market (real L3 data is licensed) is an agent-based
Cont-Stoikov-Talreja-style model:
- uninformed liquidity providers
- noise traders and slow **informed takers**
- a **lead instrument** (think ES futures leading SPY)
- **snipers** that sweep stale quotes 1 + Exp(3) µs after every lead move (Budish, Cramton & Shim 2015)
- **competing HFT makers** racing to join every new price level

The mid moves when a touch queue is exhausted, as in real large-tick stocks.

## 5. Strategy

Avellaneda-Stoikov (2008) with two short-horizon alpha signals:

```
fair value     f = mid + w·I·spread/2 + β·(L − mid)      I = (Q_bid − Q_ask)/(Q_bid + Q_ask)
reservation    r = f − q·γ·σ²·τ                          q = inventory in clips, σ² estimated online
half spread    h = max(h_min, γσ²τ/2 + (1/γ)·ln(1 + γ/k))
quotes         bid = ⌊r − h⌋, ask = ⌈r + h⌉, post-only, never crossing
```

**Large-tick insight:** in this market the spread is pinned at one tick 98% of the time,
so A-S's continuous spread becomes a discrete decision per side: *join the touch or back
off*. With `h < 0.5`, a side is pulled exactly when the alpha or the inventory skew
moves the reservation price more than `0.5 − h` ticks against it. In practice that
means not standing in front of a predicted move. Quotes keep their queue position
unless the target price changes. Fair value excludes our own orders (otherwise the
strategy chases its own quotes).

---

## Results

Parameters were chosen on the in-sample day (seed 42) only. The out-of-sample day
(seed 7) was not looked at during tuning. 10 minutes of trading per day, 100-share
clips, ±1,000-share inventory limit, 4 µs round-trip latency.

### Ablation: what each component is worth

| day | strategy | net PnL | gross edge $/share | fills | max DD | PnL t-stat | markout 1s | markout 30s |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| in-sample | naive (join touch) | $1,183 | −0.0003 | 7,124 | $229 | 4.4 | +0.07 | −0.07 |
| in-sample | + inventory skew | $2,169 | +0.0014 | 6,414 | $22 | 21.6 | +0.17 | +0.14 |
| in-sample | + imbalance alpha | $1,857 | +0.0021 | 4,568 | $36 | 25.7 | +0.23 | +0.20 |
| in-sample | + lead-lag alpha | $4,075 | +0.0088 | 3,786 | $34 | 20.6 | +0.71 | +0.93 |
| **out-of-sample** | naive (join touch) | $1,446 | +0.0000 | 7,213 | $175 | 5.0 | +0.10 | +0.06 |
| **out-of-sample** | + inventory skew | $2,175 | +0.0014 | 6,436 | $34 | 21.6 | +0.20 | +0.15 |
| **out-of-sample** | + imbalance alpha | $2,016 | +0.0025 | 4,514 | $18 | 32.7 | +0.29 | +0.26 |
| **out-of-sample** | + lead-lag alpha | $4,322 | +0.0098 | 3,675 | $29 | 18.6 | +0.77 | +0.96 |

![ablation](docs/img/sweep_ablation.png)

What this shows:
- **Naive market making has zero gross edge.** Adverse selection eats the entire half spread; all PnL is exchange rebate. This matches the real economics of large-tick names.
- **Inventory skew** cuts drawdown by 5–10× and raises the t-stat from 4–5 to 22.
- **Imbalance** raises edge per share by about 60% but fills about 30% fewer shares, so *net* PnL dips while risk-adjusted performance (t-stat) improves. That's a genuine trade-off, not a free lunch.
- **Lead-lag** is the dominant signal and holds out-of-sample.

### What is a microsecond worth?

![latency](docs/img/sweep_latency.png)

| round trip | 0.5 µs | 1 µs | 2 µs | 4 µs | 8 µs | 16 µs | 50 µs | 200 µs | 1 ms | 5 ms |
|---|---|---|---|---|---|---|---|---|---|---|
| full strategy | $4,506 | $4,391 | $4,222 | $4,075 | $3,951 | $3,959 | $3,966 | $3,923 | $3,761 | $3,230 |
| without lead signal | $1,976 | $1,959 | $1,913 | $1,857 | $1,834 | $1,800 | $1,807 | $1,798 | $1,789 | $1,644 |

PnL drops about 12% across exactly the window where snipers react: that's the
**cancel race**. It then plateaus, because the remaining edge comes from slower
signals, and decays again past ~1 ms. The strategy *without* the fast signal barely
cares about latency. **Latency only has value if you hold information that decays
faster than your reaction time.**

### Parameter surface

![grid](docs/img/sweep_grid.png)

The lead-lag weight has a broad plateau over 0.5–2, which is what you want before
trusting a parameter. The surface also shows the imbalance signal is largely
*subsumed* by the lead-lag signal (they're correlated; both proxy for the true value).
I kept the theory-driven `w = 1` (micro-price) rather than the in-sample optimum `w = 0`.

### Full backtest report

![report](docs/img/report.png)

Markouts start at +0.24 ticks at fill and rise to about +0.93 by 30 s: the strategy
gets filled on the side the price is about to move *toward*. Bottom right is the
tick-to-trade latency distribution from the live pipeline.

---

## Modelling log: how I made the backtest stop lying

The first version produced a **Sharpe ratio of 220**. Each version below fixed a
specific way the simulation flattered the strategy:

1. **Textbook A-S spread in a 1-tick market.** The formula put quotes 1–2 ticks behind the touch, so there were few fills and the stats meant nothing. I re-derived the strategy for the large-tick regime (above).
2. **Our 4 µs strategy was always first in the queue.** The background flow had no fast participants, so we won every new price level. I added **competing HFT makers** that join new levels within microseconds.
3. **Liquidity providers were informed.** Limit orders leaned toward the true value, so a fast strategy could piggyback on them. Microstructure theory (Glosten-Milgrom, Kyle) says informed traders *take* liquidity. Removing the lean exposed a deeper bug: touch queues were about 75 orders deep, so prices almost never moved. I recalibrated so **the mid moves by queue depletion** (Cont & de Larrard), with about 3 mid changes/s and a 1-tick spread 98% of the time.
4. **Latency didn't matter (flat curve).** The model was missing the latency arms race. I added a **lead instrument** that jumps (as one ES tick spans several SPY ticks) and **snipers** that pick off stale quotes.
5. **Annualised Sharpe from 10 minutes of data is meaningless.** I replaced it with the **t-statistic of 1-second PnL** (is the edge distinguishable from noise?) and added **out-of-sample validation**.

## Optimisation log

| Change | Before | After | Why |
|---|---|---|---|
| Id-map hash: Fibonacci → sequential (`id & mask`) | 74.6 ns/op | **43.6 ns/op** | Fibonacci hashing scatters sequential exchange ids over an 8 MB table, so nearly every lookup missed L2. Sequential ids now land in adjacent slots. Fibonacci remains available as a policy for adversarial id patterns; both are fuzz-tested. |
| Real-time thread priority | tick-to-trade p90 15 ms | **p90 396 ns** | The OS scheduler descheduled the spinning thread for a full quantum. |
| Per-side bitmap for next best level | | O(levels/64) | Avoids scanning empty `PriceLevel`s when the touch is swept. |

---

## Build and run

Requirements: CMake ≥ 3.20, a C++20 compiler (tested with GCC 13 and Clang 16; CI
builds GCC and Clang on Ubuntu), Python 3.10+ for the analysis scripts.

**One command** (build, test, data, backtest, benchmarks, live pipeline, charts):

```bash
bash demo.sh                                              # Linux / macOS   (--quick, --sweep)
powershell -ExecutionPolicy Bypass -File .\demo.ps1       # Windows         (-Quick, -Sweep)
```

Or step by step:

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
./build/unit_tests                       # 34 test cases, ~4.3M assertions

./build/gen_data                         # 1M-event L3 feed -> data/feed.bin (34 MB)
./build/backtest                         # -> results/{timeseries,fills}.csv, summary.json
./build/bench                            # order book / queue / core-to-core / parser
./build/live_pipeline                    # 2-thread tick-to-trade measurement

python -m venv .venv && . .venv/bin/activate   # Windows: .venv\Scripts\activate
pip install -r analysis/requirements.txt
python analysis/sweep.py                 # ablation + latency + parameter surface
python analysis/analyze.py results       # results/report.png
```

### Interactive demo

[`docs/`](docs/) is a static site (no server, no frameworks) built from the engine's
output by [`analysis/export_web.py`](analysis/export_web.py). The page source is
[`web/page.html`](web/page.html).

```bash
python analysis/export_web.py            # backtest with replay recording -> docs/data.json, docs/replay.json, docs/index.html
python -m http.server 8000 --directory docs   # preview at http://localhost:8000
```

To publish it: GitHub → **Settings → Pages → Deploy from a branch → `main` / `docs`**. The
site appears at https://jungo876.github.io/hft-engine/ and links back to the repo by
itself. The simulator records the replay with `backtest --replay-out`, which captures book
frames with our queue positions, every trade, lead-instrument ticks and the outcome of
every cancel race.

Useful flags: `backtest --gamma 0.05 --imbalance 1 --lead 1 --skew 1
--md-latency-us 2 --order-latency-us 2`; `gen_data --seed 7 --events 2000000
--informed 0.4 --sniper-latency-us 3`; `bench --core-a 2 --core-b 4`.
Sanitizers: `-DHFT_SANITIZE=address` or `-DHFT_SANITIZE=thread`.

## Limitations and roadmap

Limitations:
- **Synthetic data.** Absolute PnL is not a forecast. Nobody else in the simulated market uses the lead signal passively, so the lead-lag edge (~$0.01/share) is several times what real large-tick names offer. The *relative* conclusions (what each component is worth, where latency matters) are the point.
- **No feedback from our orders.** Background flow is pre-generated, so it doesn't react to us beyond the book itself.
- **Simplified order lifecycle.** Fills are reported to the strategy instantly; latency is constant (no jitter); single symbol; no auctions, hidden orders or self-trade prevention.
- **Software-only latency.** Latency is measured on a desktop OS with no kernel bypass; "tick-to-trade" excludes the NIC and wire.

Next steps:
- [ ] Parser for real **NASDAQ TotalView-ITCH 5.0** sample files; validate the book against exchange BBO
- [ ] Linux tuning: `isolcpus`/`nohz_full`, huge pages, `perf stat` cache-miss counters, kernel bypass (DPDK / ef_vi)
- [ ] Order-entry encoder (OUCH/FIX), latency jitter and ack modelling
- [ ] Queue-reactive background model (Huang, Lehalle & Rosenbaum 2015); multi-asset lead-lag estimation

## References

- Avellaneda & Stoikov (2008). *High-frequency trading in a limit order book.*
- Cont, Stoikov & Talreja (2010). *A stochastic model for order book dynamics.*
- Cont & de Larrard (2013). *Price dynamics in a Markovian limit order market.*
- Budish, Cramton & Shim (2015). *The high-frequency trading arms race.*
- Stoikov (2018). *The micro-price.*
- Glosten & Milgrom (1985); Kyle (1985). Adverse selection and informed trading.

## Fuzzing

Two [libFuzzer](https://llvm.org/docs/LibFuzzer.html) targets, built with ASan and UBSan, run in CI on every push:

| Target | Property |
|---|---|
| [`fuzz_protocol`](fuzz/fuzz_protocol.cpp) | Market data comes off the network, so the feed parser must survive **any** byte string: no out-of-bounds reads, never more bytes consumed than given, event count consistent. Plus a **round trip**: events built from the fuzz input, encoded and parsed back, are identical, with contiguous sequence numbers. |
| [`fuzz_order_book`](fuzz/fuzz_order_book.cpp) | **Differential**: fuzz bytes become limit (GTC/IOC/post-only), market and cancel orders, applied to the optimised book and to `MapOrderBook`, a deliberately simple `std::map` implementation used as the specification. After every operation they must agree on fills, top of book, depth, order count and traded volume, and `validate()` must hold. |

```bash
cmake -S . -B build-fuzz -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DHFT_FUZZ=ON -DHFT_NATIVE=OFF
cmake --build build-fuzz --target fuzz_protocol fuzz_order_book
./build-fuzz/fuzz_order_book -max_total_time=60 -max_len=4096 corpus/
```

A 60 s local run: `fuzz_protocol` about 4.4M inputs (~73k/s), `fuzz_order_book` about 326k inputs (~5.3k/s), no findings. Sizing the fuzz book for the largest possible input instead of the production default made the differential target 14× faster.

## License

[MIT](LICENSE)
