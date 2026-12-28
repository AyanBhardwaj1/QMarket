# Derivatives pricing & volatility surfaces

This module covers closed forms, Fourier methods, simulation, early exercise, smile models,
calibration and static-arbitrage diagnostics. Headers live in `include/qm/pricing` and
`include/qm/vol`, with Sobol' in `include/qm/math/sobol.hpp`. The demo is
`apps/qm_pricing.cpp`, the timings are `bench/bench_pricing.cpp`, and the tests are
`tests/test_pricing_*.cpp`, `tests/test_vol_svi.cpp` and `tests/test_sobol.cpp`.

## Contents

| Component | File | Method |
|---|---|---|
| Black-Scholes-Merton, Black-76 | `pricing/black_scholes.hpp` | Closed form, 8 Greeks (incl. vanna, volga) |
| Bachelier (normal) | `pricing/black_scholes.hpp` | Closed form, vega, implied normal vol |
| Implied volatility | `pricing/black_scholes.hpp` | OTM mapping + Corrado-Miller guess + safeguarded Newton on log-price + Brent fallback |
| Heston | `pricing/heston.hpp` | Albrecher "little trap" CF; COS; Gil-Pelaez reference; LM calibration |
| Monte Carlo / RQMC | `pricing/monte_carlo.hpp` | Antithetics, geometric-Asian control variate, Sobol' + digital shift, Brownian bridge |
| Heston simulation | `pricing/monte_carlo.hpp` | Andersen QE with martingale correction |
| American options | `pricing/american.hpp` | Leisen-Reimer and CRR lattices; Longstaff-Schwartz LSM |
| SABR | `pricing/sabr.hpp` | Hagan 2002 and Obloj 2008 expansions; LM calibration (beta fixed) |
| Rough Bergomi | `pricing/rough_bergomi.hpp` | Hybrid scheme (kappa = 1), exact discrete compensator |
| SVI / SSVI / Dupire | `vol/svi.hpp` | Quasi-explicit SVI fit, Durrleman g(k), calendar check, SSVI power law, local variance |
| Sobol' sequence | `math/sobol.hpp` | Gray code, Joe-Kuo direction numbers for 1024 dims, digital shift |

## Models and numerical methods

### Black-Scholes and implied volatility
Prices are computed on the forward, `F = S e^{(r-q)T}`, using `erfc`-based normal CDFs, so both
tails keep full relative precision. The implied-vol solver works like this:

1. It rejects prices outside the no-arbitrage bounds `intrinsic <= V < S e^{-qT}` (calls) or
   `K e^{-rT}` (puts). A price exactly at intrinsic returns 0.
2. It maps the quote to the **out-of-the-money** option by put-call parity. Deep in-the-money
   premia mostly hold intrinsic value and say little about volatility.
3. It runs Newton's method on `f(s) = log C_otm(s) - log C*`. For OTM options this function is
   concave in `s`, so after at most one overshoot the iterates rise monotonically and converge
   quadratically. A bracket `[lo, hi]` is kept, and Brent's method is the fallback.

The round trip is accurate to `1e-10 + 1e-15 max(F,K)/vega` on a 5 x 7 x 6 grid of maturity,
moneyness and volatility, for calls and puts (1 day to 10 years, K/F from 0.3 to 3, vol from 2%
to 400%). The second term is the conditioning limit, which binds only when total vol exceeds 10
and the price sits on its upper bound. A typical solve takes about 0.4 µs.

### Heston
* **Characteristic function.** The form of Albrecher, Mayer, Schoutens & Tistaert (2007) uses
  `g = (xi - d)/(xi + d)` and `e^{-dT}`, so it never crosses the branch cut of the complex log.
  Complex arithmetic is written out by hand to avoid the Annex G slow paths. One evaluation takes
  about 94 ns.
* **COS method** (Fang & Oosterlee 2008). It expands the density of `z = ln(S_T/S_0)` on
  `[c1 - L sqrt(c2 + sqrt(c4)), c1 + L sqrt(c2 + sqrt(c4))]`, with `L = 12`. The cumulants
  `c1, c2, c4` come from central differences of the cumulant generating function, which works for
  any model with a characteristic function. The pricer does the following:
  * It prices puts directly, because their payoff is bounded and the truncation is robust. Calls
    follow by put-call parity.
  * The vectorised form evaluates the characteristic function once per cosine term and reuses it
    across strikes, at about 1.7 µs per strike.
  * Cosine and sine terms come from a rotation recurrence, re-anchored every 64 terms.
* **Reference.** Gil-Pelaez inversion `C = S e^{-qT} P1 - K e^{-rT} P2`, using composite 8-point
  Gauss-Legendre quadrature on `[0, 400]`.
* **Calibration.** Bounded Levenberg-Marquardt on the five parameters. Residuals are
  vega-normalised OTM price errors, which are first-order implied-vol errors and need no
  inversion inside the loop.

### Monte Carlo and quasi-Monte Carlo
* **GBM.** Exact log-normal simulation with antithetic pairs.
* **Arithmetic Asian.** The control variate is the discretely monitored geometric Asian, priced
  in closed form (Kemna & Vorst 1990), with the optimal beta estimated in-sample.
* **RQMC.** Sobol' points with Joe-Kuo (2008) direction numbers (`new-joe-kuo-6.21201`, first 1024
  dimensions) in Gray-code order (Antonov & Saleev 1979). Independent random digital shifts give
  unbiased replications, and the error bars come from the spread across replications. The
  Brownian bridge assigns the terminal value and coarse bisection points to the leading
  (best-distributed) dimensions.
* **Heston QE** (Andersen 2008). The variance step uses the quadratic or exponential moment-matched
  branch, switching at `psi_c = 1.5`. The log-price uses the central discretisation
  (gamma1 = gamma2 = 1/2). The martingale-corrected drift `K0*` (section 7.2) makes
  `E[S_{t+dt} | S_t] = S_t e^{(r-q)dt}` hold exactly in discrete time. Antithetic pairs use
  `U = Phi(Z_V)`.

### American options
* **Leisen-Reimer** (1996). Peizer-Pratt method-2 inversion of `d1` and `d2` gives smooth,
  nearly second-order convergence (an odd number of steps is enforced). **CRR** is included for
  comparison.
* **Longstaff-Schwartz** (2001). Backward induction regresses discounted realised cash flows on a
  weighted-Laguerre or monomial basis of `S/K`, using in-the-money paths only and Householder QR
  least squares. The estimate is low-biased because the exercise policy is sub-optimal.

### SABR
The Hagan et al. (2002) lognormal expansion and the Obloj (2008) refinement of its leading term
are both available. The Obloj version is exact in the beta = 1, nu -> 0 limit and better behaved
at low strikes. Calibration fixes beta, fits (alpha, rho, nu) with bounded LM from an ATM-implied
alpha, and restarts from three values of rho to avoid the (rho, nu) ridge.

### Rough Bergomi
The model is `V_t = xi0 exp(eta W~_t - eta^2/2 Var W~_t)`, with
`W~_t = sqrt(2H) int_0^t (t-s)^{H-1/2} dW_s` (Bayer, Friz & Gatheral 2016). It is simulated with
the hybrid scheme of Bennedsen, Lunde & Pakkanen (2017) with kappa = 1:

* On the most recent cell, the kernel is integrated exactly through a correlated Gaussian pair
  with covariance `[[dt, dt^{a+1}/(a+1)], [., dt^{2a+1}/(2a+1)]]`.
* On older cells, a Riemann sum evaluates the kernel at the optimal points
  `b_k = ((k^{a+1} - (k-1)^{a+1})/(a+1))^{1/a}`.

By default the compensator uses the scheme's exact discrete variance, so `E[V_t] = xi0` holds
without discretisation bias. The spot step `exp(sqrt(V) dZ - V dt/2)` is an exact discrete
martingale because `dZ_i` is independent of `V_i`.

### Volatility surfaces
* **Raw SVI** (Gatheral 2004), with closed-form `w`, `w'`, `w''` and minimum variance.
* **Calibration** uses the quasi-explicit reduction (Zeliade 2009):
  * For fixed `(m, sigma)` the slice is linear in `(a, d, c)`. The constrained least-squares
    problem on the convex cone `c >= |d|` is solved exactly: the unconstrained solution, else a
    face `d = ±c`, else the vertex.
  * An outer multi-start Nelder-Mead searches over `(m, log sigma)`.
  * A final five-parameter LM polish is kept only if it stays admissible.
* **Butterfly arbitrage** uses Durrleman's condition `g(k) >= 0`, as in Gatheral & Jacquier
  (2014). The detector flags their counter-example (Example 3.1): min g = -0.033 at k = 0.88.
  **Calendar arbitrage** means `w_far(k) >= w_near(k)` for all k.
* **SSVI** (Gatheral & Jacquier 2014) uses the power-law curvature
  `phi(theta) = eta / (theta^gamma (1+theta)^{1-gamma})`. The code includes the exact map from a
  slice to raw SVI, the sufficient butterfly conditions of Theorem 4.2 and the calendar condition
  of Theorem 4.1.
* **Dupire local variance** comes from total implied variance (Gatheral 2006, eq. 1.10):
  `sigma_loc^2 = (dw/dT) / g(k)`, which shares Durrleman's denominator.

## Validation (Release build, `./build/qm_tests`; demo `./build/qm_pricing`)

| Check | Result |
|---|---|
| Heston FO2008 benchmark (Feller violated) | COS N=1024 and Gil-Pelaez agree to 5e-10 (5.7851554344; published 5.785155450) |
| Heston COS vs Gil-Pelaez, 4 maturities x 7 strikes x C/P | max abs diff < 1e-7 at N=512 |
| COS convergence, sigma=0.8 rho=-0.75 | error 2.7e-1, 5.5e-2, 3.7e-4, 1.1e-4, 6.6e-8, 5.4e-10 for N=32 to 1024 |
| Heston, vol of vol -> 0 | matches Black-Scholes to 1e-5 |
| Heston calibration, noiseless 20 quotes | IV RMSE < 1e-5; v0, rho, sigma recovered |
| Heston calibration, 35 quotes with 5 bp noise | IV RMSE 4.5 bp; rho -0.6805 (truth -0.68) |
| Heston QE MC (Feller violated, 32 steps) | martingale within 3.5 s.e.; prices within MC error of COS |
| IV round trip | within 1e-10 + conditioning bound everywhere on the grid |
| Greeks | match central finite differences (delta 1e-8, gamma 1e-6, volga 1e-4) |
| Sobol' | all 1023 polynomials verified primitive over GF(2); direction numbers odd; 2^10-point stratification in 256 dims |
| Asian, geometric control variate | more than 100x variance reduction (league table in the demo: 567x per unit cost) |
| Asian, RQMC + Brownian bridge | about 570x variance reduction per unit cost; bridge beats incremental construction |
| American put S=36 K=40 (LS 2001) | LR(1001) 4.48619, CRR(1001) 4.48663, LSM 4.4718 ± 0.0043 (paper 4.472) |
| SABR calibration, exact quotes | RMSE < 1e-8; alpha, rho, nu recovered to 1e-5 / 1e-4 / 1e-4 |
| SVI calibration, exact slice | RMSE < 1e-9; all five parameters recovered to 1e-6 |
| Dupire with `w = aT + bT^2` | `sigma_loc^2 = a + 2bT` to 1e-6 |
| rBergomi, H = 0.07 | `E[S_T] = 1` within MC error; `E[V_T] / xi0 - 1` < 5%; monotone negative skew |
| rBergomi ATM skew term structure | log-log slope -0.45 to -0.47 vs theoretical H - 1/2 = -0.43 |

### Performance (bench_pricing, one core)

| Operation | Time |
|---|---|
| `bs_price` | 41 ns |
| `bs_greeks` (all 8) | 56 ns |
| `implied_vol` (incl. pricing) | 0.4 µs |
| Heston CF evaluation | 94 ns |
| Heston COS, N = 256 | 34 µs |
| Heston COS, 50 strikes, N = 256 | 87 µs |
| GBM Monte Carlo | 42 M paths/s |
| Heston QE | 26 M steps/s |
| Sobol', 64 dimensions | 12 M points/s |
| LSM, 100k paths x 50 dates | 0.55 s |

## References

* Albrecher, H., Mayer, P., Schoutens, W., Tistaert, J. (2007). The little Heston trap. *Wilmott Magazine*.
* Andersen, L. (2008). Simple and efficient simulation of the Heston stochastic volatility model. *Journal of Computational Finance* 11(3).
* Antonov, I. A., Saleev, V. M. (1979). An economic method of computing LP_tau-sequences. *USSR Comput. Math. Math. Phys.* 19.
* Bayer, C., Friz, P., Gatheral, J. (2016). Pricing under rough volatility. *Quantitative Finance* 16(6).
* Bennedsen, M., Lunde, A., Pakkanen, M. S. (2017). Hybrid scheme for Brownian semistationary processes. *Finance and Stochastics* 21(4).
* Corrado, C. J., Miller, T. W. (1996). A note on a simple, accurate formula to compute implied standard deviations. *Journal of Banking & Finance* 20.
* Cox, J. C., Ross, S. A., Rubinstein, M. (1979). Option pricing: a simplified approach. *Journal of Financial Economics* 7.
* Fang, F., Oosterlee, C. W. (2008). A novel pricing method for European options based on Fourier-cosine series expansions. *SIAM J. Sci. Comput.* 31(2).
* Gatheral, J. (2004). A parsimonious arbitrage-free implied volatility parameterization. Global Derivatives conference.
* Gatheral, J. (2006). *The Volatility Surface: A Practitioner's Guide*. Wiley.
* Gatheral, J., Jacquier, A. (2014). Arbitrage-free SVI volatility surfaces. *Quantitative Finance* 14(1).
* Glasserman, P. (2004). *Monte Carlo Methods in Financial Engineering*. Springer.
* Hagan, P., Kumar, D., Lesniewski, A., Woodward, D. (2002). Managing smile risk. *Wilmott Magazine*.
* Heston, S. (1993). A closed-form solution for options with stochastic volatility. *Review of Financial Studies* 6(2).
* Joe, S., Kuo, F. Y. (2008). Constructing Sobol sequences with better two-dimensional projections. *SIAM J. Sci. Comput.* 30.
* Kemna, A., Vorst, A. (1990). A pricing method for options based on average asset values. *Journal of Banking & Finance* 14.
* Leisen, D., Reimer, M. (1996). Binomial models for option valuation: examining and improving convergence. *Applied Mathematical Finance* 3.
* Longstaff, F., Schwartz, E. (2001). Valuing American options by simulation: a simple least-squares approach. *Review of Financial Studies* 14(1).
* Manaster, S., Koehler, G. (1982). The calculation of implied variances from the Black-Scholes model: a note. *Journal of Finance* 37(1).
* McCrickerd, R., Pakkanen, M. S. (2018). Turbocharging Monte Carlo pricing for the rough Bergomi model. *Quantitative Finance* 18(11).
* Moskowitz, B., Caflisch, R. (1996). Smoothness and dimension reduction in quasi-Monte Carlo methods. *Math. Comput. Modelling* 23.
* Obloj, J. (2008). Fine-tune your smile: correction to Hagan et al. *Wilmott Magazine*.
* Zeliade Systems (2009). Quasi-explicit calibration of Gatheral's SVI model. White paper.
