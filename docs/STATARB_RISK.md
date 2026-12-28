# Econometrics, Statistical Arbitrage and Portfolio Risk

This document covers three QMarket modules:

| Module | Namespace | Headers |
|---|---|---|
| Econometrics and filtering | `qm::stats` | `regression.hpp`, `unit_root.hpp`, `mean_reversion.hpp`, `garch.hpp`, `kalman.hpp`, `performance.hpp` |
| Statistical arbitrage | `qm::statarb` | `synthetic.hpp`, `backtest.hpp`, `strategies.hpp` |
| Portfolio risk | `qm::risk` | `covariance.hpp`, `portfolio.hpp`, `var.hpp` |

Every estimator is checked against an independent reference implementation
(statsmodels 0.15, arch 9.0, scikit-learn 1.10, SciPy) on the same data. The
reference numbers are pinned in the unit tests, so a regression in any
estimator fails the build. The demos are `qm_statarb` and `qm_risk`, and the
benchmarks are in `bench_risk`.

---

## 1. Time-series econometrics (`qm::stats`)

### OLS with robust inference
`ols(X, y, CovType)` solves least squares by Householder QR. It returns
classical, White (1980) HC0 and Newey-West (1987) Bartlett-kernel HAC
covariances, with the automatic bandwidth `floor(4 (n/100)^(2/9))`. It also
returns the Gaussian log-likelihood and AIC/BIC, which lag selection uses.

### Unit roots: the Augmented Dickey-Fuller test
`adf_test(y, Trend, max_lags, LagSelection)` runs the regression

    Δy_t = γ y_{t-1} + Σ_{i=1..p} δ_i Δy_{t-i} (+ c) (+ βt) + ε_t

The default maximum lag follows Schwert (1989). The lag order is picked by AIC
or BIC over a common sample, and the chosen model is then refitted on all
available observations, which is the statsmodels convention.

* **Critical values** come from the MacKinnon (2010) response surfaces
  `cv(T) = β∞ + β1/T + β2/T² + β3/T³`. They cover the no-constant case for
  N = 1, and the constant and constant-plus-trend cases for N = 1..6.
* **p-values** come from the MacKinnon (1994) approximate asymptotic
  distribution: Φ of a quadratic below τ* and of a cubic above it.

### Cointegration
* `engle_granger(y, {x...})` regresses y on a constant and the x's. It then
  runs an ADF test with no deterministic terms on the residuals and draws
  inference from MacKinnon's N = k+1 surfaces.
* `johansen(series, k_ar_diff)` fits a VECM with an unrestricted constant. It
  concentrates out the short-run dynamics (R0 and R1 residual matrices) and
  solves `|λS11 − S10 S00⁻¹ S01| = 0` as a symmetric eigenproblem
  `L⁻¹ S10 S00⁻¹ S01 L⁻ᵀ`, where `S11 = LLᵀ`. Cointegrating vectors are
  normalised so that `β′S11β = I`. It reports the trace and maximum-eigenvalue
  statistics with Osterwald-Lenum (1992) quantiles, for up to 6 series.

### Mean-reversion diagnostics
* `variance_ratio(log_p, q)` is the Lo-MacKinlay (1988) test with overlapping
  returns and bias correction. It reports both the homoskedastic z and the
  heteroskedasticity-robust z*.
* `hurst_rs` estimates the Hurst exponent by rescaled range, with the
  Anis-Lloyd (1976) small-sample expectation and Peters' correction.
  `dfa_exponent` runs DFA-1 (Peng et al. 1994).
* `fit_ou(x, dt)` is the exact Ornstein-Uhlenbeck MLE through its AR(1)
  representation `b = e^{−θΔt}`. It returns θ, μ, σ, the half-life and the
  stationary standard deviation.

### Volatility: GARCH(1,1) and GJR-GARCH(1,1)
`fit_garch(r, gjr)` is a Gaussian QMLE. The search runs in an unconstrained
reparametrisation: log ω, a logistic transform for the persistence
`α + γ/2 + β < 1`, and a logistic or softmax split of the persistence across
the ARCH, leverage and GARCH terms. Positivity and covariance stationarity
therefore hold by construction. The optimiser is a Nelder-Mead multi-start
followed by a polishing restart. Standard errors come from the inverse of the
numerical Hessian in natural parameters. `garch_forecast` gives the h-step
mean-reverting variance path.

### Kalman filtering
* `KalmanFilter` is a generic linear-Gaussian filter that accepts a
  time-varying observation matrix. It uses the Joseph-form covariance update
  and computes the gain with Cholesky solves. It accumulates the exact
  prediction-error-decomposition log-likelihood.
* `rts_smooth` is the Rauch-Tung-Striebel fixed-interval smoother.
* `DynamicHedgeRatio` is the classic model of Chan (2013), in which y = α_t +
  β_t x has random-walk coefficients.
* `fit_spread_model` and `LatentSpreadFilter` implement a **latent
  mean-reverting spread** state-space model:

      y_t = α + β_t x_t + s_t + e_t,   β_t = β_{t-1} + u_t,   s_t = φ s_{t-1} + η_t

  This is partial cointegration in state-space form (Elliott, van der Hoek &
  Malcolm 2005; Clegg & Krauss 2018). The MLE over (φ, σ²_η, q_β, σ²_e) uses
  an allocation-free, hand-specialised 3-state filter that runs at about 50M
  steps/s. Warm starts make walk-forward recalibration cheap.

#### Research finding: why the textbook Kalman pairs model fails under MLE
When the noise variances of the random-walk-coefficient model are fitted by
maximum likelihood, the optimum puts a large variance on the coefficients. The
filter then absorbs the persistent AR(1) spread into α_t and β_t. Its
one-step-ahead forecasts are excellent, but no residual is left to trade:
MLE-calibrated innovation trading has a Sharpe ratio of about −0.4 in
`qm_statarb`.

Modelling the spread as its own AR(1) state separates reversion from
hedge-ratio drift through their different dynamics. With walk-forward
re-estimation every 63 days on a 750-day window, the model recovers φ ≈ 0.94
(true value 0.92), and the strategy reaches a Sharpe ratio of about 1.5 on the
same data. That matches a hand-tuned innovation model without any tuning by
hand, and a single static calibration manages only about 0.3.

We also found that q_β is only weakly identified from about 250 observations:
the MLE collapses it to zero. With 1000 observations it is identified, and the
estimates land at 2–5e-6 against a true value of 4e-6. Walk-forward
recalibration compensates: every 63 days it re-anchors the (α, β) prior to OLS
on the trailing window, which keeps the mean absolute hedge-ratio error near
0.03.

---

## 2. Statistical arbitrage (`qm::statarb`)

### Vectorised backtester
`backtest_weights(R, W, cost_bps)` holds the weights chosen at the close of
day t over day t+1:

    R_{t+1} = Σ_i w_{t,i} r_{t+1,i} − c Σ_i |w_{t,i} − w_{t−1,i}|

It returns net returns, gross returns, turnover and gross exposure.

### Kalman pairs trading
`run_kalman_pairs(y, x, PairsConfig)` produces a z-score signal from either
the latent-spread model (the default) or the innovations model. Positions use
entry, exit and stop bands. They are dollar-hedged, so long one share of y is
paired with short β̂ shares of x, normalised to unit gross exposure. Nothing
trades during the calibration window, so there is no look-ahead.

### Avellaneda & Lee (2010) PCA residual reversion
`run_avellaneda_lee(R, cfg)` works in three steps:

1. **Eigenportfolios.** It takes the eigenvectors of the trailing correlation
   matrix and scales them by 1/σ_i. These are re-estimated every k days.
2. **OU fit.** It regresses 60-day returns on the factor returns, then fits an
   AR(1) to the cumulative residual X to get κ, m and σ_eq. Names with
   κ < 252/30 are rejected.
3. **Trading.** It computes s-scores `s = (X_T − (m − m̄))/σ_eq` and opens or
   closes on the paper's bands (±1.25 to open, −0.5 or +0.75 to close). Each
   position is factor-neutral: long $1 of stock i and short β_ik units of
   eigenportfolio k.

### Synthetic markets with ground truth
* `simulate_cointegrated_pair`: x follows GBM, the hedge ratio β_t is a random
  walk, and the spread is an AR(1).
* `simulate_factor_universe`: a K-factor model in which each name carries an
  exact-OU idiosyncratic log-price component with a known κ_i, plus
  non-reverting noise.

### Performance analytics (`stats/performance.hpp`)
* Sharpe, Sortino, CAGR, Calmar, and maximum drawdown with its duration.
* The **Probabilistic Sharpe Ratio** (Bailey & López de Prado 2012), adjusted
  for skewness and kurtosis.
* The **expected maximum Sharpe** of N unskilled trials (the False Strategy
  Theorem) and the **Deflated Sharpe Ratio** (2014).
* The **Minimum Track Record Length**.
* **Stationary-bootstrap** confidence intervals (Politis & Romano 1994), with
  geometric blocks and circular wrap.

---

## 3. Portfolio risk (`qm::risk`)

### Covariance estimation
* Sample covariance and the covariance/correlation conversions.
* **Ledoit-Wolf (2004)** shrinkage to a scaled identity with analytic optimal
  intensity. It matches scikit-learn `LedoitWolf` to 1e-8.
* **Ledoit-Wolf (2003)** shrinkage to the constant-correlation target, with the
  π̂, ρ̂ and γ̂ estimators of "Honey, I shrunk…". It matches Wolf's `covCor.m`.
* **Marchenko-Pastur denoising.** Correlation eigenvalues below
  λ+ = σ²(1+√(N/T))² are replaced by their mean, which preserves the trace; the
  result is renormalised to unit diagonal.

### Allocation
* **Global minimum variance**, solved analytically.
* **Long-only minimum variance** by FISTA (Beck & Teboulle 2009) with exact
  Euclidean projection onto the simplex (Duchi et al. 2008). It matches SciPy
  SLSQP to 1e-5.
* **Risk budgeting / ERC** by cyclical coordinate descent (Griveau-Billion,
  Richard & Roncalli 2013) on the convex log-barrier objective of Spinu (2013).
* **Hierarchical Risk Parity** (López de Prado 2016). It applies single
  linkage to the "distance of distances" of `d_ij = √((1−ρ_ij)/2)`, then
  quasi-diagonalises and allocates by recursive bisection with
  inverse-variance clusters. It reproduces the reference Python implementation
  (SciPy linkage), including the leaf order.

### VaR and Expected Shortfall
Both are reported as positive loss fractions at confidence level α.

* Historical simulation, parametric Gaussian, and **Cornish-Fisher** modified
  VaR. For Cornish-Fisher, ES is obtained by integrating the CF quantile
  function over the tail.
* **Filtered historical simulation** (Barone-Adesi et al. 1999). It uses
  GARCH or GJR standardised residuals scaled by the one-step-ahead σ. In the
  rolling version the GARCH parameters are refitted every k days and the
  volatility is updated daily.
* **Monte Carlo** VaR for a linear portfolio, with Gaussian or multivariate
  Student-t paths. The t draws are a normal over √(χ²/ν), with χ² sampled by
  Marsaglia-Tsang gamma and rescaled to unit variance, so the covariance
  matches.
* **Backtests:** Kupiec (1995) proportion of failures, and Christoffersen
  (1998) independence and conditional coverage, as likelihood-ratio tests.

---

## 4. Validation summary

| Quantity | Reference | Pinned tolerance in tests |
|---|---|---|
| ADF statistic, p-value, critical values (c / ct / n; AIC, BIC, fixed lags) | statsmodels `adfuller` | stat 1e-4, p 1e-4 to 1e-5, crit 1e-5 |
| MacKinnon p-values (c, ct, n; N = 1..6) | statsmodels `mackinnonp` | 1e-5 |
| Engle-Granger statistic and critical values | statsmodels `coint` | stat 1e-4, crit 1e-5 |
| Johansen eigenvalues, trace and max-eigen statistics | statsmodels `coint_johansen` | eigenvalues 1e-6, statistics 1e-3 |
| Newey-West and HC0 standard errors | statsmodels OLS `HAC` / `HC0` | 2e-4 (intercept), 2e-5 (slope) |
| Variance ratio, z and robust z* (q = 2, 4, 8, 16) | arch `VarianceRatio` | VR 1e-4, z 2e-3 |
| GARCH(1,1) μ, ω, α, β, log-likelihood, standard errors | arch `arch_model` (n = 3000) | α, β 1e-3; ω 2%; log-lik 0.5; SE 15% (Hessian vs robust) |
| Ledoit-Wolf intensity and matrix | scikit-learn `LedoitWolf` | 1e-7 intensity, 1e-8 relative entries |
| Ledoit-Wolf constant-correlation | Wolf's `covCor.m`, ported | 1e-8 relative |
| HRP leaf order and weights | SciPy `linkage` + López de Prado's reference code | exact order; weights 1e-6 |
| ERC weights | SciPy L-BFGS-B on Spinu's objective | 2e-6 |
| Long-only minimum variance | SciPy SLSQP | 2e-5 |
| Historical and Gaussian VaR / ES | NumPy quantile, SciPy `norm` | 1e-8 |
| Kupiec / Christoffersen LR statistics and p-values | closed form, SciPy χ² | 1e-10 / 1e-8 |
| PSR, expected maximum Sharpe, MinTRL | closed-form expressions | 1e-8 to 1e-12 |

The three reference mismatches below were found during cross-validation and
then fixed: the √T factor in the robust variance-ratio statistic, the sample
size used for the Engle-Granger critical values, and a spurious
degrees-of-freedom correction on HC0/HAC.

Statistical behaviour is also tested:

* ADF size and power on fresh simulations.
* That shrinkage and Marchenko-Pastur denoising improve the condition number.
* That the Kalman filter on a static regression equals recursive least squares,
  that the RTS smoother beats the filter, and that the steady-state Riccati
  variance is reached.
* That GJR recovers the leverage term and dominates GARCH by likelihood and AIC.
* That FHS achieves nominal coverage under volatility clustering.
* That Cornish-Fisher VaR and ES track the empirical tail of a skewed
  distribution far better than the Gaussian estimate.
* That costs reduce Sharpe monotonically.
* That both stat-arb strategies have no edge on independent random walks.

The full suite is 44 tests with 2,024 checks and runs in about 2 seconds.

---

## References

* Anis, A. A. & Lloyd, E. H. (1976). The expected value of the adjusted rescaled Hurst range of independent normal summands. *Biometrika*.
* Avellaneda, M. & Lee, J.-H. (2010). Statistical arbitrage in the US equities market. *Quantitative Finance* 10(7).
* Bailey, D. H. & López de Prado, M. (2012). The Sharpe ratio efficient frontier. *Journal of Risk* 15(2).
* Bailey, D. H. & López de Prado, M. (2014). The deflated Sharpe ratio: correcting for selection bias, backtest overfitting and non-normality. *Journal of Portfolio Management* 40(5).
* Barone-Adesi, G., Giannopoulos, K. & Vosper, L. (1999). VaR without correlations for portfolios of derivative securities. *Journal of Futures Markets*.
* Beck, A. & Teboulle, M. (2009). A fast iterative shrinkage-thresholding algorithm for linear inverse problems. *SIAM J. Imaging Sciences*.
* Bollerslev, T. (1986). Generalized autoregressive conditional heteroskedasticity. *Journal of Econometrics* 31.
* Chan, E. (2013). *Algorithmic Trading: Winning Strategies and Their Rationale*. Wiley.
* Christoffersen, P. (1998). Evaluating interval forecasts. *International Economic Review* 39(4).
* Clegg, M. & Krauss, C. (2018). Pairs trading with partial cointegration. *Quantitative Finance* 18(1).
* Dickey, D. A. & Fuller, W. A. (1979). Distribution of the estimators for autoregressive time series with a unit root. *JASA* 74.
* Duchi, J., Shalev-Shwartz, S., Singer, Y. & Chandra, T. (2008). Efficient projections onto the ℓ1-ball for learning in high dimensions. *ICML*.
* Elliott, R. J., van der Hoek, J. & Malcolm, W. P. (2005). Pairs trading. *Quantitative Finance* 5(3).
* Engle, R. F. & Granger, C. W. J. (1987). Co-integration and error correction: representation, estimation, and testing. *Econometrica* 55(2).
* Glosten, L., Jagannathan, R. & Runkle, D. (1993). On the relation between the expected value and the volatility of the nominal excess return on stocks. *Journal of Finance* 48(5).
* Griveau-Billion, T., Richard, J.-C. & Roncalli, T. (2013). A fast algorithm for computing high-dimensional risk parity portfolios. SSRN 2325255.
* Johansen, S. (1991). Estimation and hypothesis testing of cointegration vectors in Gaussian vector autoregressive models. *Econometrica* 59(6).
* Kupiec, P. (1995). Techniques for verifying the accuracy of risk measurement models. *Journal of Derivatives* 3(2).
* Laloux, L., Cizeau, P., Bouchaud, J.-P. & Potters, M. (1999). Noise dressing of financial correlation matrices. *Physical Review Letters* 83.
* Ledoit, O. & Wolf, M. (2003). Honey, I shrunk the sample covariance matrix. *Journal of Portfolio Management* 30(4).
* Ledoit, O. & Wolf, M. (2004). A well-conditioned estimator for large-dimensional covariance matrices. *Journal of Multivariate Analysis* 88(2).
* Lo, A. W. & MacKinlay, A. C. (1988). Stock market prices do not follow random walks: evidence from a simple specification test. *Review of Financial Studies* 1(1).
* López de Prado, M. (2016). Building diversified portfolios that outperform out of sample. *Journal of Portfolio Management* 42(4).
* López de Prado, M. (2020). *Machine Learning for Asset Managers*. Cambridge University Press.
* MacKinnon, J. G. (1994). Approximate asymptotic distribution functions for unit-root and cointegration tests. *JBES* 12(2).
* MacKinnon, J. G. (2010). Critical values for cointegration tests. Queen's Economics Department Working Paper 1227.
* Marsaglia, G. & Tsang, W. W. (2000). A simple method for generating gamma variables. *ACM TOMS* 26(3).
* Newey, W. K. & West, K. D. (1987). A simple, positive semi-definite, heteroskedasticity and autocorrelation consistent covariance matrix. *Econometrica* 55(3).
* Osterwald-Lenum, M. (1992). A note with quantiles of the asymptotic distribution of the maximum likelihood cointegration rank test statistics. *Oxford Bulletin of Economics and Statistics* 54(3).
* Peng, C.-K. et al. (1994). Mosaic organization of DNA nucleotides. *Physical Review E* 49.
* Politis, D. N. & Romano, J. P. (1994). The stationary bootstrap. *JASA* 89(428).
* Rauch, H. E., Tung, F. & Striebel, C. T. (1965). Maximum likelihood estimates of linear dynamic systems. *AIAA Journal* 3(8).
* Schwert, G. W. (1989). Tests for unit roots: a Monte Carlo investigation. *JBES* 7(2).
* Spinu, F. (2013). An algorithm for computing risk parity weights. SSRN 2297383.
* White, H. (1980). A heteroskedasticity-consistent covariance matrix estimator and a direct test for heteroskedasticity. *Econometrica* 48(4).
* Zangari, P. (1996). A VaR methodology for portfolios that include options. *RiskMetrics Monitor*.
