// Methods: what each number in the app is computed with, and where the method comes from.

import { h, pageHead } from '../ui.js';

const GROUPS = [
  {
    id: 'risk', title: 'Risk', methods: [
      {
        id: 'ledoit-wolf', name: 'Shrunk covariance (Ledoit–Wolf)', used: [['Portfolio risk', '#/risk'], ['Optimiser', '#/optimize']],
        what: 'A sample covariance matrix from a few years of daily returns is noisy: with many assets, its smallest eigenvalues are far too small and optimisers chase that noise. Ledoit–Wolf blends the sample matrix with a simple target, either a scaled identity or a constant-correlation matrix, using the weight that minimises the expected error.',
        formula: 'Σ_LW = δ·F + (1 − δ)·S,   δ chosen to minimise E‖Σ_LW − Σ‖²',
        refs: ['Ledoit, O. and Wolf, M. (2004). A well-conditioned estimator for large-dimensional covariance matrices. Journal of Multivariate Analysis 88(2).', 'Ledoit, O. and Wolf, M. (2003). Honey, I shrunk the sample covariance matrix. Journal of Portfolio Management 30(4).'],
      },
      {
        id: 'marchenko-pastur', name: 'Denoised covariance (Marchenko–Pastur)', used: [['Portfolio risk', '#/risk'], ['Optimiser', '#/optimize']],
        what: 'Random matrix theory says how large the eigenvalues of a correlation matrix of pure noise can be. Eigenvalues below that edge are replaced by their average, which keeps the real structure (market and sector factors) and flattens the rest.',
        formula: 'λ₊ = σ²(1 + √(N/T))²',
        refs: ['Laloux, L., Cizeau, P., Bouchaud, J.-P. and Potters, M. (1999). Noise dressing of financial correlation matrices. Physical Review Letters 83.', 'López de Prado, M. (2020). Machine Learning for Asset Managers. Cambridge University Press.'],
      },
      {
        id: 'fhs', name: 'Filtered historical simulation (GARCH and GJR)', used: [['Portfolio risk', '#/risk'], ['Overview', '#/']],
        what: 'Plain historical simulation assumes tomorrow is like a random past day. Filtered historical simulation first fits a volatility model, divides each past return by the volatility of its day, and rescales the result by today\'s volatility. Calm and turbulent periods then count with today\'s conditions. GJR adds a stronger reaction to falls than to rises.',
        formula: 'σ²ₜ = ω + (α + γ·1[rₜ₋₁ < 0])·r²ₜ₋₁ + β·σ²ₜ₋₁',
        refs: ['Barone-Adesi, G., Giannopoulos, K. and Vosper, L. (1999). VaR without correlations for portfolios of derivative securities. Journal of Futures Markets.', 'Bollerslev, T. (1986). Generalized autoregressive conditional heteroskedasticity. Journal of Econometrics 31.', 'Glosten, L., Jagannathan, R. and Runkle, D. (1993). On the relation between the expected value and the volatility of the nominal excess return on stocks. Journal of Finance 48(5).'],
      },
      {
        id: 'cornish-fisher', name: 'Cornish–Fisher VaR', used: [['Portfolio risk', '#/risk']],
        what: 'A normal-distribution VaR ignores skew and fat tails. The Cornish–Fisher expansion adjusts the normal quantile using the sample skewness and excess kurtosis.',
        formula: 'z_cf = z + (z² − 1)S/6 + (z³ − 3z)K/24 − (2z³ − 5z)S²/36',
        refs: ['Zangari, P. (1996). A VaR methodology for portfolios that include options. RiskMetrics Monitor, first quarter.'],
      },
      {
        id: 'backtests', name: 'VaR backtests (Kupiec and Christoffersen)', used: [['Portfolio risk', '#/risk']],
        what: 'Each model is replayed over past days. Kupiec checks whether the number of days that lost more than the VaR matches the confidence level. Christoffersen also checks that those misses do not bunch together, which would mean the model reacts too slowly. A model is recommended only if it passes.',
        formula: 'LR_uc = −2 ln[(1−p)^(T−x) pˣ] + 2 ln[(1−x/T)^(T−x) (x/T)ˣ]  ~ χ²(1)',
        refs: ['Kupiec, P. (1995). Techniques for verifying the accuracy of risk measurement models. Journal of Derivatives 3(2).', 'Christoffersen, P. (1998). Evaluating interval forecasts. International Economic Review 39(4).'],
      },
      {
        id: 'hmm', name: 'Market regimes (Gaussian hidden Markov model)', used: [['Market regimes', '#/regimes']],
        what: 'Daily returns are modelled as coming from one of a few regimes, each a bell curve with its own average and volatility. The regime itself is never observed: it follows a Markov chain that stays put or switches each day with fixed odds. The odds, averages and volatilities are fitted by maximum likelihood with the Baum–Welch algorithm (expectation–maximisation), run from several starting points because it can stop at a local optimum. Regimes are ordered by volatility, calmest first, and a regime\'s typical spell is 1 / (1 − p) days for a chance p of staying each day. Tomorrow\'s VaR comes from the mix of regime bell curves weighted by tomorrow\'s regime probabilities.',
        formula: 'rₜ | Sₜ = i ~ N(μᵢ, σᵢ²),   P(Sₜ₊₁ = j | Sₜ = i) = aᵢⱼ,   E[spell in i] = 1 / (1 − aᵢᵢ)',
        refs: ['Hamilton, J. D. (1989). A new approach to the economic analysis of nonstationary time series and the business cycle. Econometrica 57(2).', 'Baum, L. E., Petrie, T., Soules, G. and Weiss, N. (1970). A maximization technique occurring in the statistical analysis of probabilistic functions of Markov chains. Annals of Mathematical Statistics 41(1).', 'Rabiner, L. R. (1989). A tutorial on hidden Markov models and selected applications in speech recognition. Proceedings of the IEEE 77(2).'],
      },
      {
        id: 'viterbi', name: 'Regime path and probabilities (Viterbi, filtering and smoothing)', used: [['Market regimes', '#/regimes']],
        what: 'Three different questions get three different answers. The filtered probability uses only the returns up to a day, so it is what could have been known then; today\'s regime and tomorrow\'s forecast use it. The smoothed probability also uses every later day, and the Viterbi path is the single most likely sequence of regimes over the whole history. The last two are clearer in hindsight but would not have been available on the day.',
        formula: 'filtered P(Sₜ | r₁…rₜ),   smoothed P(Sₜ | r₁…r_T),   Viterbi argmax over paths P(S₁…S_T | r₁…r_T)',
        refs: ['Viterbi, A. J. (1967). Error bounds for convolutional codes and an asymptotically optimum decoding algorithm. IEEE Transactions on Information Theory 13(2).', 'Forney, G. D. (1973). The Viterbi algorithm. Proceedings of the IEEE 61(3).', 'Zucchini, W., MacDonald, I. L. and Langrock, R. (2016). Hidden Markov Models for Time Series: An Introduction Using R, 2nd ed. CRC Press.'],
      },
      {
        id: 'bic', name: 'Choosing the number of regimes (BIC)', used: [['Market regimes', '#/regimes']],
        what: 'More regimes always fit the past better, so the fit is charged for its parameters: K regimes need K² + 2K − 1 of them. The Bayesian information criterion picks the model with the lowest score. A spare regime often ends up describing single large moves that are over in a day or two (the fat tails of daily returns) rather than a lasting state, so by default only models whose regimes are more likely to continue than to end each day are considered.',
        formula: 'BIC = −2 ln L + k ln n,   k = K² + 2K − 1',
        refs: ['Schwarz, G. (1978). Estimating the dimension of a model. Annals of Statistics 6(2).', 'Bulla, J. and Bulla, I. (2006). Stylized facts of financial time series and hidden semi-Markov models. Computational Statistics & Data Analysis 51(4).'],
      },
    ],
  },
  {
    id: 'portfolio', title: 'Portfolio construction', methods: [
      {
        id: 'hrp', name: 'Hierarchical risk parity', used: [['Optimiser', '#/optimize']],
        what: 'Assets are clustered by correlation, ordered so that similar assets sit next to each other, and risk is split top-down between clusters in inverse proportion to their variance. No matrix is inverted, so estimation noise does far less damage than in mean-variance optimisation.',
        refs: ['López de Prado, M. (2016). Building diversified portfolios that outperform out of sample. Journal of Portfolio Management 42(4).'],
      },
      {
        id: 'erc', name: 'Equal risk contribution', used: [['Optimiser', '#/optimize']],
        what: 'Weights are chosen so that every asset adds the same amount to total portfolio volatility. Volatile assets get smaller weights; diversifiers get larger ones.',
        formula: 'wᵢ·(Σw)ᵢ = wⱼ·(Σw)ⱼ  for all i, j',
        refs: ['Maillard, S., Roncalli, T. and Teïletche, J. (2010). The properties of equally weighted risk contribution portfolios. Journal of Portfolio Management 36(4).'],
      },
      {
        id: 'maxdiv', name: 'Maximum diversification and minimum variance', used: [['Optimiser', '#/optimize']],
        what: 'Maximum diversification maximises the ratio of weighted average volatility to portfolio volatility. Minimum variance finds the least volatile mix. Both ignore expected returns, which are the hardest input to estimate.',
        formula: 'DR(w) = (wᵀσ) / √(wᵀΣw)',
        refs: ['Choueifaty, Y. and Coignard, Y. (2008). Toward maximum diversification. Journal of Portfolio Management 35(1).'],
      },
      {
        id: 'walk-forward', name: 'Walk-forward backtest', used: [['Optimiser', '#/optimize'], ['Pairs scanner', '#/pairs']],
        what: 'At each rebalance date, weights are estimated only from data before that date, held until the next rebalance, and charged trading costs on the turnover. Nothing from the future leaks into a decision.',
        refs: ['Bailey, D., Borwein, J., López de Prado, M. and Zhu, Q. (2014). Pseudo-mathematics and financial charlatanism. Notices of the AMS 61(5).'],
      },
      {
        id: 'psr', name: 'Probabilistic and deflated Sharpe ratios', used: [['Optimiser', '#/optimize'], ['Pairs scanner', '#/pairs'], ['Strategy lab', '#/lab']],
        what: 'The probabilistic Sharpe ratio is the chance that the true Sharpe ratio is above a benchmark, given the sample length, skew and fat tails. The deflated Sharpe ratio raises the benchmark to the best Sharpe ratio expected by luck from the number of strategies tried, so a winner picked from many backtests is judged fairly.',
        formula: 'PSR = Φ( (SR − SR*)·√(T − 1) / √(1 − γ₃·SR + (γ₄ − 1)/4·SR²) )',
        refs: ['Bailey, D. and López de Prado, M. (2012). The Sharpe ratio efficient frontier. Journal of Risk 15(2).', 'Bailey, D. and López de Prado, M. (2014). The deflated Sharpe ratio. Journal of Portfolio Management 40(5).'],
      },
      {
        id: 'bootstrap', name: 'Stationary bootstrap', used: [['Goal planner', '#/plan'], ['Pairs scanner', '#/pairs'], ['Strategy lab', '#/lab']],
        what: 'To simulate futures from history without assuming a distribution, returns are resampled in blocks of random length, so runs of good and bad months stay together. The goal planner uses it for thousands of paths; the pairs backtest and the strategy lab use it for Sharpe ratio intervals.',
        refs: ['Politis, D. and Romano, J. (1994). The stationary bootstrap. Journal of the American Statistical Association 89(428).'],
      },
    ],
  },
  {
    id: 'performance', title: 'Performance and tax lots', methods: [
      {
        id: 'twr-mwr', name: 'Time-weighted and money-weighted returns', used: [['Performance', '#/performance']],
        what: 'The time-weighted return chains the daily returns of the holdings, with each deposit or withdrawal dividing the period, so the size and timing of the flows do not move it: it measures the investments and is the figure to compare with funds and benchmarks. The money-weighted return is the internal rate of return of your own flows: the single yearly rate that grows every deposit, less every withdrawal, into today\'s value. It is found by a bracketed root search over the whole range of rates; when no rate fits (for example, when no money comes back) none is shown, and when several fit, the one closest to zero growth is. The benchmark gets the same dated flows, so both measures can be compared like with like.',
        formula: 'TWR = ∏ V_t / (V_(t−1) + F_t) − 1,   Σ CF_i · (1 + r)^(−(d_i − d_0)/365) = 0',
        refs: ['CFA Institute (2020). Global Investment Performance Standards (GIPS) for Firms, section 2: input data and calculation methodology.', 'Bacon, C. (2008). Practical Portfolio Performance Measurement and Attribution, 2nd ed. Wiley.', 'Brent, R. (1973). Algorithms for Minimization without Derivatives. Prentice-Hall.'],
      },
      {
        id: 'modified-dietz', name: 'Modified Dietz', used: [['Performance', '#/performance']],
        what: 'The monthly and yearly cells of the calendar. The gain over the period is divided by the starting value plus each flow weighted by the share of the period it was invested. It is close to the true time-weighted return when flows are small against the account, and needs only the values at the two ends.',
        formula: 'R = (V₁ − V₀ − ΣF_i) / (V₀ + Σ w_i·F_i),   w_i = (D − d_i) / D',
        refs: ['Dietz, P. (1968). Components of a measurement model: rate of return, risk, and timing. Journal of Finance 23(2).', 'CFA Institute. GIPS guidance statement on calculation methodology.'],
      },
      {
        id: 'tax-lots', name: 'Tax lots: FIFO, LIFO, HIFO and average cost', used: [['Performance', '#/performance']],
        what: 'Every purchase opens a lot with its own date and cost, fees included. A sale takes shares from lots in a chosen order: oldest first (FIFO), newest first (LIFO) or most expensive first (HIFO, which realises the least gain now), or from one pool at the average cost. The gain is long term when the shares were held for more than a year. The method changes when a gain is realised, not its total: realised plus unrealised gain is the same under all four.',
        refs: ['Internal Revenue Service. Publication 550, Investment Income and Expenses (holding period, identifying the shares sold, average basis).', 'Internal Revenue Service. Publication 551, Basis of Assets.'],
      },
      {
        id: 'rebalancing', name: 'Rebalancing to target weights', used: [['Performance', '#/performance']],
        what: 'A holding is traded only when its weight is further from target than the band, and then back to target. Cash has a target too, the buffer; when the trades leave it off target, holdings inside their bands that lean the right way are moved toward target together until it is back. Trades smaller than the minimum are dropped. With whole shares, buys are rounded down and sells to the nearest share, the cash left over buys single shares where they narrow a gap, and cash never goes below zero. With a ledger, sells take the highest-cost lots first, so the estimated realised gain is as small as the lots allow.',
        formula: 'trade_i = (w*_i − w_i) · V   when |w_i − w*_i| > band',
        refs: ['Masters, S. (2003). Rebalancing. Journal of Portfolio Management 29(3).', 'Daryanani, G. (2008). Opportunistic rebalancing: a new paradigm for wealth managers. Journal of Financial Planning 21(1).'],
      },
    ],
  },
  {
    id: 'options', title: 'Options', methods: [
      {
        id: 'black-scholes', name: 'Black–Scholes', used: [['Options lab', '#/options']],
        what: 'The price of a European option when the underlying follows a lognormal random walk with constant volatility, with closed-form Greeks. Implied volatility is the volatility that makes this formula match a quoted price, found with a bracketed root solver.',
        formula: 'C = S e^(−qT) N(d₁) − K e^(−rT) N(d₂),   d₁ = [ln(S/K) + (r − q + σ²/2)T] / (σ√T)',
        refs: ['Black, F. and Scholes, M. (1973). The pricing of options and corporate liabilities. Journal of Political Economy 81(3).'],
      },
      {
        id: 'heston', name: 'Heston stochastic volatility (COS method)', used: [['Options lab', '#/options']],
        what: 'Variance follows its own mean-reverting random process, correlated with the price, which produces skews and smiles. Prices come from the characteristic function using the Fourier-cosine expansion, which converges quickly for European options.',
        formula: 'dv = κ(θ − v)dt + σ√v dW₂,   d⟨W₁, W₂⟩ = ρ dt',
        refs: ['Heston, S. (1993). A closed-form solution for options with stochastic volatility. Review of Financial Studies 6(2).', 'Fang, F. and Oosterlee, C. (2008). A novel pricing method for European options based on Fourier-cosine series expansions. SIAM Journal on Scientific Computing 31(2).'],
      },
      {
        id: 'leisen-reimer', name: 'American options (Leisen–Reimer tree)', used: [['Options lab', '#/options']],
        what: 'A binomial tree whose up and down probabilities come from a Peizer–Pratt inversion, so it converges smoothly and fast. At each node the holder may exercise, which gives the early-exercise premium.',
        refs: ['Leisen, D. and Reimer, M. (1996). Binomial models for option valuation: examining and improving convergence. Applied Mathematical Finance 3.'],
      },
      {
        id: 'svi', name: 'SVI smile and Durrleman\'s condition', used: [['Options lab: smile', '#/options/smile']],
        what: 'Raw SVI describes total implied variance across log-moneyness with five parameters. The fit is checked for butterfly arbitrage with Durrleman\'s condition: g(k) must stay non-negative, otherwise the implied probability density turns negative somewhere.',
        formula: 'w(k) = a + b(ρ(k − m) + √((k − m)² + σ²)),   g(k) = (1 − kw′/2w)² − (w′²/4)(1/w + 1/4) + w″/2 ≥ 0',
        refs: ['Gatheral, J. (2004). A parsimonious arbitrage-free implied volatility parameterization. Global Derivatives conference.', 'Gatheral, J. and Jacquier, A. (2014). Arbitrage-free SVI volatility surfaces. Quantitative Finance 14(1).'],
      },
      {
        id: 'breeden-litzenberger', name: 'Implied density (Breeden–Litzenberger)', used: [['Options lab: smile', '#/options/smile']],
        what: 'The second derivative of call prices with respect to strike, discounted, is the risk-neutral probability density of the price at expiry. It is computed from the fitted smile.',
        formula: 'f(K) = e^(rT) ∂²C/∂K²',
        refs: ['Breeden, D. and Litzenberger, R. (1978). Prices of state-contingent claims implicit in option prices. Journal of Business 51(4).'],
      },
    ],
  },
  {
    id: 'statarb', title: 'Pairs and statistical arbitrage', methods: [
      {
        id: 'engle-granger', name: 'Engle–Granger cointegration with a Bonferroni correction', used: [['Pairs scanner', '#/pairs']],
        what: 'For each pair, log prices are regressed on each other and the residual is tested for a unit root. A stationary residual means the two prices are tied together. p-values use MacKinnon\'s response surfaces. Because many pairs are tested, the significance threshold is divided by the number of tests.',
        formula: 'ln aₜ = α + β ln bₜ + εₜ,   Δεₜ = ρ εₜ₋₁ + uₜ,   H₀: ρ = 0',
        refs: ['Engle, R. and Granger, C. (1987). Co-integration and error correction. Econometrica 55(2).', 'MacKinnon, J. (2010). Critical values for cointegration tests. Queen\'s Economics Department Working Paper 1227.'],
      },
      {
        id: 'kalman', name: 'Latent-spread Kalman model', used: [['Pairs scanner', '#/pairs']],
        what: 'The hedge ratio drifts as a random walk and the spread is a hidden mean-reverting AR(1) process observed with noise. A Kalman filter estimates both every day from past data only, and the trade signal is the filtered spread in standard deviations.',
        formula: 'yₜ = α + βₜxₜ + sₜ + eₜ,   βₜ = βₜ₋₁ + ηₜ,   sₜ = φ sₜ₋₁ + νₜ',
        refs: ['Elliott, R., van der Hoek, J. and Malcolm, W. (2005). Pairs trading. Quantitative Finance 5(3).', 'Clegg, M. and Krauss, C. (2018). Pairs trading with partial cointegration. Quantitative Finance 18(1).'],
      },
      {
        id: 'hurst', name: 'Half-life and Hurst exponent', used: [['Pairs scanner', '#/pairs']],
        what: 'The half-life is how long a gap takes to close halfway under an AR(1) fit: ln 2 / −ln φ. The Hurst exponent measures how the range of the spread grows with time; below 0.5 suggests mean reversion and 0.5 a random walk.',
        formula: 'half-life = −ln 2 / ln φ',
        refs: ['Hurst, H. (1951). Long-term storage capacity of reservoirs. Transactions of the American Society of Civil Engineers 116.'],
      },
    ],
  },
  {
    id: 'systematic', title: 'Systematic strategies and overfitting', methods: [
      {
        id: 'trading-rules', name: 'Trend, momentum, reversal and volatility-targeting rules', used: [['Strategy lab', '#/lab']],
        what: 'Five classic rules, each turned into daily target weights decided at the close from past prices only and earned the next day, with costs on every change of weight. Time-series momentum holds each asset long after a rise over the lookback and short after a fall, sized so each would swing by the volatility target. The moving-average crossover holds an asset while its fast average is above its slow one. Cross-sectional momentum buys the assets that rose most over the formation period, leaving out the last few days, and long-short also sells the weakest. Short-term reversal buys the recent losers and sells the recent winners. Volatility targeting scales a base portfolio up when its recent volatility is low and down when it is high.',
        formula: 'TS momentum: wᵢ = sign(rᵢ,ₜ₋ₗ→ₜ)·min(cap, σ*/σ̂ᵢ)/n      Vol target: wₜ = min(cap, σ*/σ̂ₜ)·w₀',
        refs: [
          'Moskowitz, T., Ooi, Y. H. and Pedersen, L. H. (2012). Time series momentum. Journal of Financial Economics 104(2).',
          'Brock, W., Lakonishok, J. and LeBaron, B. (1992). Simple technical trading rules and the stochastic properties of stock returns. Journal of Finance 47(5).',
          'Jegadeesh, N. and Titman, S. (1993). Returns to buying winners and selling losers: implications for stock market efficiency. Journal of Finance 48(1).',
          'Lehmann, B. (1990). Fads, martingales, and market efficiency. Quarterly Journal of Economics 105(1).',
          'Lo, A. and MacKinlay, A. C. (1990). When are contrarian profits due to stock market overreaction? Review of Financial Studies 3(2).',
          'Moreira, A. and Muir, T. (2017). Volatility-managed portfolios. Journal of Finance 72(4).',
        ],
      },
      {
        id: 'cscv', name: 'Probability of backtest overfitting (CSCV)', used: [['Strategy lab', '#/lab']],
        what: 'Try enough settings and one will look good by chance. Combinatorially symmetric cross-validation measures how often that happens. The test period is cut into S blocks; for every way of choosing half of them as the in-sample period, the setting with the best in-sample Sharpe ratio is ranked among all settings on the other half. The probability of backtest overfitting is the share of splits in which that winner came in at or below the median. With no real edge it is about one half; a value near zero means picking by backtest found settings that kept working. The lab also fits out-of-sample against in-sample Sharpe ratio of the winners (the degradation line) and counts how often the winner lost money out of sample.',
        formula: 'λ = ln(ω / (1 − ω)),  ω = rank_OOS(n*) / (N + 1),   PBO = Pr[λ ≤ 0] over the C(S, S/2) splits',
        refs: ['Bailey, D., Borwein, J., López de Prado, M. and Zhu, Q. (2017). The probability of backtest overfitting. Journal of Computational Finance 20(4).', 'Bailey, D., Borwein, J., López de Prado, M. and Zhu, Q. (2014). Pseudo-mathematics and financial charlatanism. Notices of the AMS 61(5).'],
      },
    ],
  },
  {
    id: 'markets', title: 'Execution and market microstructure', methods: [
      {
        id: 'almgren-chriss', name: 'Almgren–Chriss optimal execution', used: [['Execution planner', '#/execution']],
        what: 'Selling a large position quickly pushes the price down (temporary and permanent impact); selling slowly leaves it exposed to price moves. Minimising expected cost plus λ times its variance gives a schedule that decays like a hyperbolic sine, and a frontier of best plans for every level of urgency.',
        formula: 'xⱼ = X · sinh(κ(T − tⱼ)) / sinh(κT)',
        refs: ['Almgren, R. and Chriss, N. (2000). Optimal execution of portfolio transactions. Journal of Risk 3(2).'],
      },
      {
        id: 'hawkes', name: 'Hawkes order flow', used: [['Arena', '#/arena']],
        what: 'Orders in real markets arrive in clusters: one trade makes more trades likely soon after. A Hawkes process captures this with an intensity that jumps after each event and decays back. The arena simulates it with Ogata\'s thinning algorithm.',
        formula: 'λ(t) = μ + Σ α e^(−β(t − tᵢ))',
        refs: ['Bacry, E., Mastromatteo, I. and Muzy, J.-F. (2015). Hawkes processes in finance. Market Microstructure and Liquidity 1(1).', 'Ogata, Y. (1981). On Lewis\' simulation method for point processes. IEEE Transactions on Information Theory 27(1).'],
      },
      {
        id: 'agents', name: 'Agent-based market with informed traders', used: [['Arena', '#/arena']],
        what: 'The book is built by noise traders placing and cancelling limit orders around the mid, and by informed traders who see a hidden fair value and trade when the market price is far from it. Trading against them is adverse selection, which the markout chart in the report measures.',
        refs: ['Smith, E., Farmer, J. D., Gillemot, L. and Krishnamurthy, S. (2003). Statistical theory of the continuous double auction. Quantitative Finance 3(6).', 'Bouchaud, J.-P., Mézard, M. and Potters, M. (2002). Statistical properties of stock order books. Quantitative Finance 2(4).', 'Glosten, L. and Milgrom, P. (1985). Bid, ask and transaction prices in a specialist market with heterogeneously informed traders. Journal of Financial Economics 14(1).'],
      },
      {
        id: 'avellaneda-stoikov', name: 'Market-making bot (Avellaneda–Stoikov)', used: [['Arena', '#/arena']],
        what: 'The bot quotes around a reservation price that leans against its inventory, with a spread set by volatility, risk aversion and how quickly orders arrive. Holding a long position, it lowers both quotes to sell more and buy less.',
        formula: 'r = s − q·γ·σ²·(T − t),   δᵃ + δᵇ = γσ²(T − t) + (2/γ) ln(1 + γ/k)',
        refs: ['Avellaneda, M. and Stoikov, S. (2008). High-frequency trading in a limit order book. Quantitative Finance 8(3).', 'Guéant, O., Lehalle, C.-A. and Fernandez-Tapia, J. (2013). Dealing with the inventory risk. Mathematics and Financial Economics 7(4).'],
      },
    ],
  },
];

export async function mount(page, ctx) {
  page.appendChild(pageHead({
    title: 'Methods',
    sub: 'What each number in the app is computed with, and where the method comes from. Everything runs on this computer, in the QMarket library, with no outside services.',
  }));
  const toc = h('nav', { class: 'toc', 'aria-label': 'Methods on this page' });
  const body = h('div', { class: 'methods-body' });
  for (const g of GROUPS) {
    toc.appendChild(h('a', { href: `#/methods/${g.id}`, class: 'toc-group', text: g.title, on: { click: (e) => jump(e, g.id) } }));
    const sec = h('section', { class: 'method-group', id: `m-${g.id}`, 'aria-labelledby': `m-${g.id}-h` }, h('h2', { class: 'section-title', id: `m-${g.id}-h`, text: g.title }));
    for (const m of g.methods) {
      toc.appendChild(h('a', { href: `#/methods/${m.id}`, text: m.name, on: { click: (e) => jump(e, m.id) } }));
      sec.appendChild(h('article', { class: 'method card', id: `m-${m.id}`, 'aria-labelledby': `m-${m.id}-h` },
        h('h3', { class: 'method-title', id: `m-${m.id}-h`, text: m.name }),
        h('p', { text: m.what }),
        m.formula ? h('div', { class: 'formula', role: 'math', 'aria-label': m.formula, text: m.formula }) : null,
        h('div', { class: 'method-used' }, h('span', { class: 'muted', text: 'Used in ' }), m.used.map(([label, href], i) => [i ? ', ' : null, h('a', { href, text: label })])),
        h('div', { class: 'refs' }, h('div', { class: 'refs-title', text: m.refs.length > 1 ? 'References' : 'Reference' }), h('ul', null, m.refs.map((r) => h('li', { text: r }))))));
    }
    body.appendChild(sec);
  }
  page.appendChild(h('div', { class: 'methods-layout' }, toc, body));
  const target = ctx.params[0];
  if (target) {
    const el = document.getElementById(`m-${target}`);
    if (el) requestAnimationFrame(() => el.scrollIntoView({ block: 'start' }));
  }
  function jump(e, id) {
    const el = document.getElementById(`m-${id}`);
    if (!el) return;
    e.preventDefault();
    history.replaceState(null, '', `#/methods/${id}`);
    el.scrollIntoView({ behavior: 'smooth', block: 'start' });
    const hd = el.querySelector('h2, h3');
    if (hd) { hd.tabIndex = -1; hd.focus({ preventScroll: true }); }
  }
}
