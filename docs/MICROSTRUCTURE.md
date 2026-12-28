# Market microstructure, market making and execution

This part of QMarket is a complete research loop for high-frequency trading:
a simulated exchange with realistic order flow, an exact L3 matching engine,
microstructure signals, optimal market-making and execution models, and a
latency-aware event-driven backtester that runs strategies *inside* the
simulated order book.

```
            +-------------------- MarketSimulator --------------------+
            |  Hawkes liquidity flow   power-law placement   cancels  |
            |  latent efficient price F_t  ->  informed IOC flow       |
            +-----------------------------+---------------------------+
                                          | OrderRequest / cancel
                                          v
            +-------------------- OrderBook (L3) ---------------------+
            |  price ladder + intrusive FIFO queues + hier. bitset     |
            +-----+------------------------------------------+---------+
                  | trades / cancels (BookObserver)          ^ strategy orders
                  v                                          | (+ order latency)
            +-------------------- Backtester ------------------------+
            |  conflated L2 feed (+ feed latency), exec reports,      |
            |  truth accounting, markouts, PnL / inventory sampling   |
            +-----------------------------+--------------------------+
                                          | DepthSnapshot, tape, ExecReport
                                          v
            +-------------------- Strategy ---------------------------+
            |  Naive | Avellaneda-Stoikov | GLFT x {mid, weighted mid, |
            |  Stoikov micro-price, linear alpha}                     |
            +---------------------------------------------------------+
```

## 1. Matching engine (`include/qm/lob/`)

| Component | Design | Complexity |
|---|---|---|
| Price levels | Dense ladder of levels indexed by integer tick within a fixed band | O(1) lookup |
| Queue at a level | Intrusive doubly-linked FIFO (`Order::prev/next`) | O(1) add / cancel / fill |
| Best price after a level empties | 3-level hierarchical bitset (64³ = 262,144 ticks), `tzcnt`/`lzcnt` | O(1), three word reads |
| Order lookup | Open-addressing hash map, Fibonacci hashing, linear probing, **backward-shift deletion** (no tombstones) | O(1) expected |
| Memory | Fixed-capacity `ObjectPool` with intrusive free list; no allocation while trading | O(1) |
| Events | Statically dispatched `Listener` template parameter (zero cost with `NullListener`) | — |

Order types: Limit (GTC), Market, IOC, FOK (pre-checked for executable
liquidity), PostOnly (rejected if it would cross). Optional self-trade
prevention (cancel resting). Quantity reductions keep queue priority; price
amendments are cancel/replace and lose it. `queue_ahead(id)` returns the exact
queue position of an order.

**Correctness.** Beyond unit tests for each order type, a randomized
differential test drives 20,000 random operations (limits, IOCs, cancels)
through both the engine and a brute-force reference matcher, and requires
identical trade sequences (maker, taker, price, quantity) and identical depth
at every price. The bitset and hash map have their own brute-force
cross-checks.

**Performance** (`bench_lob`, shared 4-vCPU cloud VM, GCC 13 `-O3`, 3M ops,
50% add / 40% cancel / 10% IOC, ~255k resting orders):

| | mean | p50 | p99 | p99.9 |
|---|---|---|---|---|
| add | 173 ns | 147 ns | 419 ns | 519 ns |
| cancel | 288 ns | 267 ns | 655 ns | 975 ns |
| aggressive match | 230 ns | 177 ns | 615 ns | 975 ns |

Per-operation figures include ~24 ns of clock overhead. Untimed throughput:
**10.5M operations/s** single-threaded. The SPSC ring moves 110M msgs/s
between threads (median one-way latency ~370 ns on this VM).

## 2. Order-flow simulator (`include/qm/sim/`)

### Hawkes processes
`HawkesProcess` simulates a D-dimensional Hawkes process with exponential
kernels by Ogata (1981) thinning, using the current intensity as the
dominating rate (exponential kernels only decay between events).
`hawkes_log_likelihood` evaluates the exact likelihood with the Ozaki (1979)
O(N·D²) recursion. `fit_hawkes` estimates (μ, branching matrix, β) by
**Expectation–Maximisation** (Veen & Schoenberg 2008; Lewis & Mohler 2011)
without ever materialising the N×N branching probabilities: the E-step
sufficient statistics are carried by two O(D²) recursions

    R_ij(t) = Σ e^{-β(t - t_l^j)},        R ← e^{-βΔ} R
    U_ij(t) = Σ (t - t_l^j) e^{-β(t - t_l^j)},  U ← e^{-βΔ}(U + Δ R)

Goodness of fit uses the time-rescaling theorem (Brown et al. 2002): the
compensator increments between events are i.i.d. Exp(1) under the correct
model, which is tested with Kolmogorov–Smirnov.

| Validation | Result |
|---|---|
| Univariate (μ=0.5, n=0.5, β=1.6, T=30k s) | μ̂ = 0.498, n̂ = 0.489, β̂ = 1.571 |
| Bivariate cross-exciting | every branching entry within 0.05 |
| Empirical intensities vs (I − G)⁻¹μ | within 5% |
| KS on time-rescaled residuals | true model accepted; Poisson null rejected (p < 10⁻⁶) |

### Agent-based market
`MarketSimulator` superposes four mechanisms. Each one reproduces a documented
empirical feature.

1. **Liquidity flow**: a 4-d Hawkes process over {market buy, market sell,
   limit buy, limit sell}. It has self-excitation (herding) and cross-excitation
   from market orders to opposite-side replenishment (book resilience). See
   Bacry, Mastromatteo & Muzy 2015 and Large 2007.
2. **Placement**: the distance from the same-side best follows a Pareto law,
   with some orders improving inside the spread. See Bouchaud, Mézard & Potters
   2002 and Zovko & Farmer 2002.
3. **Cancellation**: each resting order dies at rate δ (Smith, Farmer, Gillemot
   & Krishnamurthy 2003). This is implemented exactly by thinning over a
   lazily-pruned id list, so dead ids become no-op events.
4. **Informed flow**: a latent efficient price F_t follows Brownian motion.
   Informed traders arrive at a rate proportional to |F − mid| beyond a
   threshold and send IOC limits capped at F. This creates real adverse
   selection, so signals and markouts carry genuine information.

Stylized facts from `qm_microstructure` (4 simulated hours, seed 11):

| Fact | Measured |
|---|---|
| Heavy tails at high frequency | excess kurtosis 11.5 (1s) → 1.3 (10s) → 0.2 (60s): aggregational Gaussianity |
| Volatility clustering | acf(\|r\|, 1) = 0.28 at 1s |
| Spread (large-tick asset) | 1 tick 75%, 2 ticks 16%, ≥3 ticks 9% |
| Book shape | hump-shaped, with peak depth one tick behind the touch (24 / 32 / 29 / 25 / 21 lots) |
| Order-flow clustering | 2-d Hawkes LR statistic 46,445 vs Poisson; KS p = 0.02 / 0.15 vs ~0 for Poisson |
| Price discovery lag | VR(60) = 2.3: the mid under-reacts to F and converges through informed flow |
| Noise-robust volatility | RV at 1s understates the efficient variance (2,289 vs 5,184 ticks²/h); TSRV recovers 4,907 |
| OFI price impact | R² = 0.26 (L1) and 0.60 (5-level) at 1s, rising to 0.82 / 0.87 at 60s |

The simulator runs at ~4.4M events/s, about 146,000× real time.

## 3. Signals (`include/qm/signals/`)

* **Micro-price** (Stoikov 2018). The state (imbalance bucket, spread) is
  modelled as a Markov chain estimated from 250 ms book samples, with the
  symmetrisation of the paper. The estimator is
  g* = Σ Bⁱ g₁, where g₁ = (1−Q)⁻¹RK and B = (1−Q)⁻¹T. The fitted adjustment
  is antisymmetric, monotone and stays inside the spread:

  | I | 0.05 | 0.25 | 0.45 | 0.55 | 0.75 | 0.95 |
  |---|---|---|---|---|---|---|
  | g*(I, S=1) [ticks] | −0.404 | −0.213 | −0.041 | 0.041 | 0.213 | 0.404 |

* **Order-flow imbalance**: per-level Cont–Kukanov–Stoikov increments, plus
  the integrated multi-level OFI (Xu, Gould & Howison 2019; Kolm, Turiel &
  Westray 2023).
* **VPIN** (Easley, López de Prado & O'Hara 2012), using bulk-volume
  classification.
* **Realised measures**: RV and the signature plot, bipower variation
  (Barndorff-Nielsen & Shephard 2004), Two-Scales RV (Zhang, Mykland &
  Aït-Sahalia 2005), the noise-variance estimate and the Roll (1984) spread.
* **Linear alpha**: a 5-second mid-change forecast built from micro-price,
  signed-flow EWMA and top-5 depth-imbalance features. It is fit in-sample by
  OLS (in-sample R² = 0.27). Research and live quoting share the same
  `AlphaFeatures` code, so there is no train/serve skew.

## 4. Market making and execution (`include/qm/strategy/`)

* **Avellaneda & Stoikov (2008)**: the reservation price
  r = s − qγσ²τ and the spread γσ²τ + (2/γ) ln(1 + γ/k).
* **Guéant, Lehalle & Fernandez-Tapia (2013)**: the closed-form asymptotic
  quotes δ_b = c₁ + (2q+1)c₂/2 and δ_a = c₁ − (2q−1)c₂/2.
* **Online calibration**: Λ(δ) = A e^{−kδ} is estimated from the depth that
  each aggressor reaches on the tape (weighted log-linear LS, R² ≈ 0.99).
  σ comes from an EWMA of mid increments.
* **Almgren & Chriss (2000)**: the optimal liquidation trajectory, its
  expected cost and variance, and the efficient frontier. A Monte-Carlo
  shortfall simulator validates the closed forms, which agree within 0.12%
  on the mean and 0.7% on the standard deviation.

## 5. Backtester (`include/qm/backtest/`)

Strategy orders rest in the same L3 book as the simulated flow. Queue
position, partial fills, impact and adverse selection are therefore exact,
not approximated. The realism features are:

* order-entry latency, plus feed latency for both market data and execution
  reports;
* a conflated L2 feed: the strategy sees the newest snapshot that is at least
  feed-latency old, together with the trade tape;
* strategy-visible position and order state that update only when the
  corresponding report arrives;
* a local pre-trade risk check, maker rebates and taker fees.

The diagnostics are the PnL and inventory paths, maximum drawdown, spread
capture versus the pre-fill mid, and markouts at 0.1s, 1s, 5s and 30s (the
adverse-selection curve).

The backtester reports no Sharpe ratio for a single session. One hour gives
only 60 one-minute PnL increments from one stationary market, and annualising
them produces figures in the hundreds that mostly measure how steady the
simulator is. Sharpe is instead measured across independent sessions (the
mean over the standard deviation of session PnL), together with its
Probabilistic Sharpe Ratio (Bailey & López de Prado 2012), which gives the
probability that the true Sharpe is positive given the number of sessions
and the skewness and kurtosis of their PnL.

## 6. Research result: adverse selection decides market-making PnL

`qm_market_making` calibrates on one session and backtests on eight
independent out-of-sample sessions (1h each, 250 µs order latency, 5-lot
quotes):

| Strategy | PnL/h ($) ± s.e. | Sharpe per session | PSR | 30s markout (ticks/lot) | Edge vs mid | Profitable sessions |
|---|---|---|---|---|---|---|
| Naive (join touch) | −16,483 ± 1,232 | −4.73 | 0.000 | −1.339 | 0.588 | 0/8 |
| Avellaneda–Stoikov | +149 ± 40 | 1.32 | 0.989 | −0.142 | 1.131 | 7/8 |
| GLFT (mid) | −13,078 ± 510 | −9.07 | 0.000 | −1.208 | 0.606 | 0/8 |
| GLFT (Stoikov micro-price) | −6,654 ± 385 | −6.11 | 0.011 | −1.109 | 0.743 | 0/8 |
| **GLFT (linear alpha)** | **+8,919 ± 1,375** | **2.29** | **1.000** | **+1.116** | 0.535 | **8/8** |

Sharpe per session is the mean over the standard deviation of the 8 session
PnLs, not annualised. Annualising would multiply it by √1638 ≈ 40.5, which
assumes every trading hour is an independent draw from one stationary market.
The simulator satisfies that assumption and a real market does not, so the
annual figure would overstate real-world performance and is not reported.

The findings, in order:

1. Quoting at the touch earns about half a spread (0.59 ticks) but loses
   ~1.3 ticks per lot within 30s to informed flow. The GLFT closed form
   assumes uninformed Poisson fills, so it inherits the same problem.
2. Avellaneda–Stoikov is profitable only because its wider spread keeps it
   behind the touch. It trades rarely, about 900 fills per hour against
   6,300 for the joiner.
3. A micro-price fair value halves the loss. It is not enough, because the
   chain only sees L1 imbalance.
4. Leaning quotes on a short-horizon alpha flips adverse selection into
   favourable selection. The 30s markout goes from −1.34 to +1.12 ticks per
   lot, and the strategy is profitable in every out-of-sample session.
5. **Latency.** PnL is flat between 10 µs and 10 ms, because the alpha
   horizon is 5s and the simulated flow has no competing fast liquidity
   providers. It halves at 200 ms (4,071 ± 827 $/h). Adding latency-sensitive
   competitors to the simulator is the natural extension.

## References

* Almgren, R. & Chriss, N. (2000). Optimal execution of portfolio transactions. *Journal of Risk*.
* Avellaneda, M. & Stoikov, S. (2008). High-frequency trading in a limit order book. *Quantitative Finance*.
* Bailey, D. & López de Prado, M. (2012). The Sharpe ratio efficient frontier. *Journal of Risk*.
* Bacry, E., Mastromatteo, I. & Muzy, J.-F. (2015). Hawkes processes in finance. *Market Microstructure and Liquidity*.
* Barndorff-Nielsen, O. & Shephard, N. (2004). Power and bipower variation with stochastic volatility and jumps. *J. Financial Econometrics*.
* Bouchaud, J.-P., Mézard, M. & Potters, M. (2002). Statistical properties of stock order books. *Quantitative Finance*.
* Brown, E., Barbieri, R., Ventura, V., Kass, R. & Frank, L. (2002). The time-rescaling theorem and its application to neural spike train data analysis. *Neural Computation*.
* Cartea, Á., Donnelly, R. & Jaimungal, S. (2018). Enhancing trading strategies with order book signals. *Applied Mathematical Finance*.
* Cont, R., Kukanov, A. & Stoikov, S. (2014). The price impact of order book events. *J. Financial Econometrics*.
* Easley, D., López de Prado, M. & O'Hara, M. (2012). Flow toxicity and liquidity in a high-frequency world. *Review of Financial Studies*.
* Guéant, O., Lehalle, C.-A. & Fernandez-Tapia, J. (2013). Dealing with the inventory risk. *Mathematics and Financial Economics*.
* Kolm, P., Turiel, J. & Westray, N. (2023). Deep order flow imbalance. *Mathematical Finance*.
* Large, J. (2007). Measuring the resiliency of an electronic limit order book. *J. Financial Markets*.
* Lewis, E. & Mohler, G. (2011). A nonparametric EM algorithm for multiscale Hawkes processes.
* Ogata, Y. (1981). On Lewis' simulation method for point processes. *IEEE Trans. Information Theory*.
* Ozaki, T. (1979). Maximum likelihood estimation of Hawkes' self-exciting point processes. *Annals of the Institute of Statistical Mathematics*.
* Roll, R. (1984). A simple implicit measure of the effective bid-ask spread. *J. Finance*.
* Smith, E., Farmer, J. D., Gillemot, L. & Krishnamurthy, S. (2003). Statistical theory of the continuous double auction. *Quantitative Finance*.
* Stoikov, S. (2018). The micro-price: a high-frequency estimator of future prices. *Quantitative Finance*.
* Veen, A. & Schoenberg, F. (2008). Estimation of space-time branching process models in seismology using an EM-type algorithm. *JASA*.
* Xu, K., Gould, M. & Howison, S. (2019). Multi-level order-flow imbalance in a limit order book. *Market Microstructure and Liquidity*.
* Zhang, L., Mykland, P. & Aït-Sahalia, Y. (2005). A tale of two time scales. *JASA*.
* Zovko, I. & Farmer, J. D. (2002). The power of patience. *Quantitative Finance*.
