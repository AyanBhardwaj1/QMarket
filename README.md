# QMarket

**A research-grade quantitative finance platform in modern C++20, with no dependencies.**

QMarket covers the main areas of a quant research desk, each built from the primary literature
and validated against published benchmarks:

| Layer | What's inside |
|---|---|
| **Market microstructure** | L3 matching engine (10M+ ops/s), multivariate Hawkes order-flow simulator with EM estimation, agent-based exchange with informed traders, Stoikov micro-price, multi-level OFI, VPIN, noise-robust realised volatility |
| **Market making & execution** | Avellaneda–Stoikov, Guéant–Lehalle–Fernandez-Tapia with online calibration, alpha-aware quoting, Almgren–Chriss optimal liquidation, latency-aware event-driven backtester with markout analytics |
| **Derivatives & volatility** | Black–Scholes Greeks and a robust implied-vol solver, Heston (COS + Fourier reference + QE Monte Carlo + calibration), RQMC with Sobol′ and Brownian bridge, Longstaff–Schwartz, SABR, **rough Bergomi (hybrid scheme)**, SVI/SSVI with arbitrage diagnostics, Dupire local vol |
| **Statistical arbitrage & risk** | Cointegration tests (ADF, Engle–Granger, Johansen), Kalman-filter pairs trading, Avellaneda–Lee PCA stat-arb, GARCH/GJR, Ledoit–Wolf shrinkage, random-matrix denoising, HRP / ERC portfolios, VaR/ES with backtests, Probabilistic and Deflated Sharpe ratios |
| **Numerical core** | Dense linear algebra (Cholesky, LU, Householder QR, Jacobi eigen), Levenberg–Marquardt, Nelder–Mead, Brent, xoshiro256** RNG with jump-ahead, special functions |

All of it is fully tested. GCC, Clang and ASan/UBSan builds compile with zero warnings under
`-Wall -Wextra -Wpedantic -Wshadow`.

---

## Highlights

**An exchange you can trade against.** The simulator generates order flow from a 4-d Hawkes
process, power-law limit placement, per-order cancellations and informed traders who arbitrage
a latent efficient price. Strategies rest in the *same* L3 book, so queue position, partial
fills and adverse selection are exact rather than modelled. The simulator runs at about 4.4M
events/s, roughly 146,000× real time.

**A real research result.** On 8 independent out-of-sample sessions (`qm_market_making`):

| Strategy | PnL/h ($) ± s.e. | Sharpe per session | PSR | 30s markout (ticks/lot) | Profitable sessions |
|---|---|---|---|---|---|
| Naive (join touch) | −16,483 ± 1,232 | −4.73 | 0.00 | −1.34 | 0/8 |
| Avellaneda–Stoikov | +149 ± 40 | 1.32 | 0.99 | −0.14 | 7/8 |
| GLFT (mid) | −13,078 ± 510 | −9.07 | 0.00 | −1.21 | 0/8 |
| GLFT (Stoikov micro-price) | −6,654 ± 385 | −6.11 | 0.01 | −1.11 | 0/8 |
| **GLFT (linear alpha)** | **+8,919 ± 1,375** | **2.29** | **1.00** | **+1.12** | **8/8** |

Sharpe is measured across independent one-hour sessions and is not annualised, because the
simulator's hours are independent and stationary in a way real trading hours are not. PSR is
the Probabilistic Sharpe Ratio (Bailey & López de Prado 2012): the probability that the true
Sharpe is positive, given only 8 sessions.

Closed-form market making assumes uninformed fills and loses to informed flow. Leaning quotes on
a short-horizon alpha (micro-price, signed flow and depth imbalance, fit in-sample) turns adverse
selection into favourable selection. See [docs/MICROSTRUCTURE.md](docs/MICROSTRUCTURE.md).

**Statistical arbitrage & risk that survive honest evaluation** (`qm_statarb`, `qm_risk`):

| Study | Result |
|---|---|
| Kalman pairs trading, walk-forward latent-spread model, 2 bps costs | Sharpe 1.48, PSR 1.00, DSR 0.999. The textbook MLE-tuned filter gets −0.41, because it absorbs the spread into the hedge ratio |
| Avellaneda–Lee PCA stat-arb, 60 names, 5 bps costs | Sharpe 1.38–1.67, DSR ≥ 0.96 after deflating for 6 configurations |
| Min-variance with N = 100, T = 120: true portfolio vol | sample 28.2% → Ledoit–Wolf 15.5% → Marchenko–Pastur 14.3% (oracle 11.6%) |
| Rolling 99% VaR on GJR-GARCH data with fat tails | Gaussian and 250d historical rejected by Kupiec (p < 0.01); GARCH-filtered HS passes (p = 0.69) |

**Validated against the literature and reference libraries.** A few examples:

| Check | QMarket | Reference |
|---|---|---|
| Heston COS (Fang & Oosterlee 2008 benchmark) | 5.7851554344 | 5.785155450 |
| Longstaff–Schwartz American put, S=36 K=40 | 4.4718 ± 0.0043 | 4.472 (LS 2001, Table 1) |
| Implied-vol round trip, 1d–10y, 2%–400% vol | < 1e-10 | — |
| Hawkes EM (μ, n, β) = (0.5, 0.5, 1.6) | (0.498, 0.489, 1.571) | ground truth |
| Rough Bergomi ATM skew slope, H = 0.07 | −0.46 | H − ½ = −0.43 |
| Almgren–Chriss E[cost], closed form vs MC | 2,691,771 vs 2,688,634 | — |
| Matching engine vs brute-force reference | identical on 20k random ops | — |
| ADF / Engle–Granger / Johansen statistics | match to 1e-4 / 1e-4 / 1e-3 | statsmodels |
| Ledoit–Wolf shrinkage, GARCH(1,1) MLE | 1e-8 relative / ±1e-3 on (α, β) | scikit-learn / arch |

---

## Build

Requires CMake ≥ 3.20 and a C++20 compiler (GCC ≥ 12 or Clang ≥ 15). There are no third-party
dependencies.

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
```
```bash
cmake --build build
```
```bash
./build/qm_tests
```

The build options are `-DQM_NATIVE=ON` (`-march=native`), `-DQM_SANITIZE=ON` (ASan + UBSan),
and `-DQM_BUILD_TESTS/APPS/BENCH=OFF` to skip targets. `./build/qm_tests <substring>` runs a
subset of the tests.

## Research applications

| Binary | What it does |
|---|---|
| `qm_market_making [hours] [seed]` | Calibrates the micro-price, Λ(δ) and the alpha in-sample, then backtests five market makers out-of-sample, with robustness across seeds and latency sensitivity |
| `qm_microstructure [hours] [seed]` | Stylized facts, Hawkes MLE with KS diagnostics, volatility signature plot vs TSRV, OFI price impact, Almgren–Chriss frontier |
| `qm_pricing` | BS vs MC vs RQMC, Heston COS vs Fourier vs QE, variance-reduction league table, American options, Heston/SABR/SVI calibration, rough Bergomi smile, arbitrage checks |
| `qm_statarb` | Cointegration testing, Kalman pairs trading, Avellaneda–Lee PCA stat-arb, PSR/DSR |
| `qm_risk` | Covariance shrinkage and denoising, HRP vs ERC vs min-variance, GARCH VaR/ES with Kupiec/Christoffersen backtests |
| `qm_live_pipeline [events]` | Three-thread feed → strategy → gateway pipeline over lock-free SPSC rings, with tick-to-trade latency distribution |
| `bench_lob`, `bench_pricing`, `bench_risk` | Latency distributions and throughput |

## Performance

Measured on a shared 4-vCPU cloud VM with GCC 13 `-O3`, single thread unless noted.

| Operation | Speed |
|---|---|
| Order book add / cancel / match (p50) | 147 / 267 / 177 ns, at 10.5M ops/s throughput |
| SPSC ring, cross-thread | 110M msgs/s |
| Market simulator | 4.4M events/s |
| Black–Scholes price / implied vol | 41 ns / 0.4 µs |
| Heston COS, 256 terms (50-strike vector) | 34 µs (1.7 µs per strike) |
| GBM Monte Carlo / Heston QE | 43M paths/s / 26M steps/s |
| Feed → strategy → gateway, internal tick-to-trade (p50) | 783 ns (strategy decision 47 ns) |
| GARCH(1,1) MLE fit / filter | ~60 ms / 109M obs/s |

## Layout

```
include/qm/
  core/      types, RNG (xoshiro256**), object pool, SPSC ring, latency histogram
  math/      special functions, linear algebra, optimisers, Sobol'
  stats/     descriptive & streaming statistics, time-series econometrics, GARCH, Kalman
  lob/       L3 order book, hierarchical bitset, flat id map, depth snapshots
  sim/       Hawkes processes, agent-based market simulator
  signals/   micro-price, OFI, VPIN, realised measures, alpha features
  strategy/  Avellaneda-Stoikov, GLFT, market makers, Almgren-Chriss
  backtest/  event-driven latency-aware backtester
  pricing/   Black-Scholes, Heston, Monte Carlo, American, SABR, rough Bergomi
  vol/       SVI / SSVI / Dupire
  statarb/   pairs trading, PCA stat-arb, backtesting
  risk/      covariance estimation, portfolio construction, VaR/ES
src/         implementations (compiled into libqmarket)
tests/       self-registering unit tests (one runner, `qm_tests`)
apps/        research applications
bench/       micro-benchmarks
docs/        design and research notes with full references
```

## Documentation

* [docs/MICROSTRUCTURE.md](docs/MICROSTRUCTURE.md): matching engine, Hawkes simulator, signals, market making, backtester, research results
* [docs/PRICING.md](docs/PRICING.md): pricing models, numerical methods, validation tables
* [docs/STATARB_RISK.md](docs/STATARB_RISK.md): econometrics, statistical arbitrage, portfolio risk

## Design principles

* **Primary literature first.** Every model cites the paper it implements and is checked
  against that paper's numbers or against an independent method.
* **Deterministic research.** Every stochastic component is seeded, so results reproduce
  bit for bit.
* **The same code paths in research and production.** For example, `AlphaFeatures` is shared
  between in-sample fitting and live quoting, and the matching engine used in benchmarks is the
  one the backtester trades against.
* **Hot paths allocate nothing.** The order book uses a fixed pool, intrusive lists and
  open-addressing maps. Listeners are dispatched statically.
