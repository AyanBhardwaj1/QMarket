# QMarket Desk: HTTP and WebSocket API

The interface of QMarket Desk is built only on this API, and scripts and notebooks can use it in
the same way.

## Conventions

* **Base URL.** `http://127.0.0.1:8740` by default; set with `--port`.
* **Encoding.** Requests and responses are UTF-8 JSON. Send `Content-Type: application/json`
  on POST and PUT.
* **Field names.** `snake_case`.
* **Dates.** `"YYYY-MM-DD"` strings.
* **Returns and rates.** Decimal fractions: `0.05` means 5%.
* **Money.** In the dataset's currency, unlabelled.
* **Errors.** Any non-2xx response has the body
  `{"error": {"code": "<id>", "message": "<human readable>"}}`, where code is one of
  `bad_request`, `not_found`, `conflict`, `unprocessable`, `forbidden`, `payload_too_large`,
  `method_not_allowed` and `internal`. The transport layer can also return
  `request_timeout` (408), `unsupported_media_type` (415), `upgrade_required` (426),
  `headers_too_large` (431), `not_implemented` (501), `unavailable` (503) and
  `http_version_not_supported` (505). Validation messages name the offending field, with its
  path (for example `legs[2].strike`).
* **Series.** Charted time series are `{"dates": [...], "values": [...]}`, downsampled to at
  most 1,000 points where the response says so, always keeping the first and last point.
* **Weights.** An object `{symbol: weight}`. On input, weights are normalised to sum to 1
  over risky assets; `cash_weight` is separate.
* **Selecting a portfolio** (in every analytics request), one of:
  * `"portfolio": "<id>"` for a saved portfolio;
  * `"dataset": "<id>", "holdings": [{"symbol": "X", "shares": 10}, ...], "cash": 0`, where
    value is shares × the last price;
  * `"dataset": "<id>", "weights": {"X": 0.6, "Y": 0.4}`, which is value-free: currency
    fields are then null.

## Meta

### `GET /api/health`
`{"ok": true, "app": "qmarket-desk", "version": "0.1.0", "uptime_s": 12.3, "data_dir": "/home/u/.qmarket", "restored": null}`

`app` identifies the server. Before binding, a new launch probes the port. If a QMarket Desk on
the same workspace answers, the new launch opens it (with `--open`) and exits. If another
program holds the default port, the new launch binds a free one instead. A Desk also holds an
advisory lock on `<workspace>/.desk.lock` while it runs, so a second Desk on another port cannot
open the same workspace: it exits with a message naming the process that holds it.

`restored` is null, or what this process restored at startup, as in
[`GET /api/backup/pending`](#get-apibackuppending).

## Backups

A backup is the whole workspace as one POSIX tar archive, readable by any tar program:
`qmarket-backup/manifest.json` first, then every workspace file under `qmarket-backup/`. The
manifest names the format and lists each file's path, size and SHA-256:

```json
{"format": "qmarket-backup", "version": 1, "desk_version": "0.1.0", "created_at": "2026-01-01T09:30:00Z",
 "files": [{"path": "portfolios/a4c717b0.json", "size": 915, "sha256": "9f2c…"}, ...]}
```

A backup holds the workspace's `.json` files, with no links followed. It leaves out every name
that starts with `.`, so temporary files, a staged restore and replaced workspaces are never
included. The services write each file by atomic rename, so a backup taken while the Desk runs
holds a complete version of every file.

Restoring checks the whole archive before anything is written, and refuses it with a 422 naming
the first problem:
* **Structure.** Header checksums; sizes against the archive's length; only regular files and
  folders (no links, devices, sparse files or GNU long-name entries); no entry twice; at most
  20,000 files.
* **Paths.** Relative paths, at most 8 deep, built from `[A-Za-z0-9._-]` with no component that
  starts with `.`.
* **Manifest.** It lists exactly the files present, with the right sizes and digests.
* **Content.** Every file parses as JSON.

Pax extended headers (from `tar --format=pax` and macOS tar) are read for a path and otherwise
ignored, and macOS `._` metadata files are skipped. The files may also sit at the archive's top
level, as when the folder's contents are archived again. So a backup that was unpacked and
repacked by GNU tar, macOS tar or Python's `tarfile`, in any of their formats, still restores.
Compressed files (gzip, bzip2, xz, zstd, zip) are refused with a message to decompress them first.

A restore takes effect at the next start, so no file is replaced while a Desk runs:
1. The checked files are written to `<workspace>/.restore-pending/`, and the marker `.ready`
   last.
2. At startup, before any service reads the workspace, the Desk does the following:
   * names a folder `.before-restore-<UTC time>` (in the marker `.phase1`);
   * moves the current workspace into it;
   * writes `.phase2`;
   * moves the backup into place;
   * removes the staging folder.

   After an interruption at any step, the next start resumes from that step with the same folder.
   A staging folder without `.ready` is an upload that never finished, and is discarded. The
   three most recent replaced workspaces are kept.

The same is available from the command line:
* `qmarket_desk --backup FILE` writes a backup of the workspace and exits. It is safe while a
  Desk runs.
* `qmarket_desk --restore FILE` checks FILE and stages it. When no Desk runs on the workspace it
  then starts, restoring first. When one does, it says so; the restore happens when that Desk
  is restarted.

### `GET /api/backup`
The archive, as `application/x-tar` with
`Content-Disposition: attachment; filename="qmarket-backup-20260101T093000Z.tar"`.

### `POST /api/backup/restore`
`{"archive": "<the backup file, base64>"}`. The body is JSON like every other request, which
keeps the rule that a cross-site form cannot post to the Desk. Requests are limited to 48 MiB,
so an archive of up to about 36 MiB can be restored this way; larger ones use `--restore`.
Returns 202:

```json
{"staged": {"created_at": "2026-01-01T09:30:00Z", "desk_version": "0.1.0", "files": 12, "bytes": 40211},
 "restart_required": true}
```

A restore already staged is replaced. Errors: 400 if `archive` is missing or not canonical
base64; 422 if the archive fails a check above.

### `GET /api/backup/pending`
`{"pending": <summary or null>, "restored": <null or {"backup": <summary>, "previous": ".before-restore-20260101T093512Z"}>}`.
`pending` describes a staged restore; `restored` describes the one this process applied at
startup. `previous` is the folder, inside the workspace, that holds the replaced files.

### `DELETE /api/backup/pending`
Discards the staged restore. 204; 404 if none is staged.

## Datasets

### `GET /api/datasets`
```json
{"datasets": [{"id": "demo", "name": "Demo universe (synthetic)", "source": "demo",
  "symbols": ["TECH-1", "..."], "start": "2016-01-04", "end": "2025-12-31", "n_obs": 2520,
  "synthetic": true}]}
```

### `GET /api/datasets/:id`
```json
{"id": "demo", "name": "...", "source": "demo|import", "synthetic": true,
 "assets": [{"symbol": "TECH-1", "name": "Tech 1", "asset_class": "equity", "sector": "Technology"}],
 "dates": ["2016-01-04", "..."], "prices": {"TECH-1": [100.0, "..."]}}
```
`asset_class` is one of `equity`, `bond`, `commodity`, `real_estate`, `cash` and `other`.
Imported assets get `other` unless the request names a class.

### `POST /api/datasets/import`
Request: `{"name": "My ETFs", "csv": "<file text>", "symbol": "SPY"}`. `symbol` is used
only for single-asset OHLCV files and defaults to the name. Optional `"asset_classes": {"SPY": "equity"}`.

Layouts are detected from the header row, case-insensitively:

| Layout | Header row |
|---|---|
| Wide | `date` followed by one column per symbol |
| Long | `date`, `symbol` or `ticker`, and `close` or `adj close` (`price` also accepted) |
| OHLCV | `date`, `open`, `high`, `low`, `close`, optional `adj close` and `volume`; `adj close` is preferred over `close` |

Separators can be commas, semicolons or tabs; quoted fields and a UTF-8 byte-order mark are
handled. Dates may be `YYYY-MM-DD`, `YYYY/MM/DD`, `MM/DD/YYYY` or `DD.MM.YYYY`; the format is
detected per file.

Rows with a missing or non-positive price are dropped. Across symbols, dates are inner-joined.
At least 60 aligned observations are required (422 otherwise).

Response (201):
`{"dataset": {summary as in the list}, "report": {"rows_read", "rows_used", "dropped": [{"row", "reason"}] (first 20), "warnings": ["TECH: 3 daily moves above 25%", ...]}}`

### `DELETE /api/datasets/:id`
Returns 204. The demo dataset cannot be deleted (409).

## Portfolios

### `GET /api/portfolios`
`{"portfolios": [{"id", "name", "dataset", "holdings": [{"symbol", "shares"}], "cash", "value", "as_of",
"transactions": [], "updated_at", "created_at"}]}`

`transactions` is the portfolio's ledger (see [Ledger and performance](#ledger-and-performance)),
in replay order, each in the served form below; it is `[]` for a portfolio whose holdings are
entered by hand. When it is not empty, `holdings` (in order of first purchase) and `cash` are
what replaying it leaves, derived on every write.

### `POST /api/portfolios`
Request `{"name", "dataset", "holdings", "cash"}`, or `{"name", "dataset", "transactions": [...]}`
for a ledger portfolio; response 201 with the stored portfolio (`id` assigned). Unknown symbols
and negative share counts are a 422; so are transactions that do not replay (the message names
`transactions[k]`) and `transactions` sent together with `holdings` or `cash`.

### `GET|PUT|DELETE /api/portfolios/:id`
PUT takes the same body as POST, and replaces the name and dataset. For a ledger portfolio:
* a body without `holdings`, `cash` and `transactions` renames it and keeps the ledger;
* `holdings` or `cash` is a **409**: its holdings come from the ledger and cannot be set by hand;
* `transactions` replaces the ledger (`[]` ends it, and the portfolio takes holdings again).

A portfolio named "Demo balanced portfolio" over the demo dataset is created when the
workspace is first opened.

Stored files (`portfolios/<id>.json`, format 1) gained a `transactions` member with the ledger
in its stored form (the served form without `value` and `cash_effect`, and with only the fields
its type uses). Files written before it existed have no such member and load as portfolios
without a ledger. On load a ledger is replayed again, and a file whose ledger no longer replays
is skipped and listed in the load warnings, like any other unreadable file.

## Ledger and performance

A ledger is a list of dated transactions on the portfolio's dataset calendar. Replaying it in
date order (and in entry order within a date) gives the positions and cash on every day.

Transaction (served form):
```json
{"id": "t7", "date": "2021-07-01", "type": "buy|sell|deposit|withdrawal|dividend|fee",
 "symbol": "TECH-1", "shares": 20, "price": 183.12, "fee": 1, "amount": null, "note": "",
 "value": 3662.4, "cash_effect": -3663.4}
```
* `buy` and `sell` take `symbol`, `shares` > 0, `price` > 0 and `fee` ≥ 0; `amount` is absent.
  `price` defaults to that day's close. A buy's fee is part of its lot's cost basis; a sell's
  fee is deducted from its proceeds.
* `deposit`, `withdrawal` and `fee` take `amount` > 0; `dividend` takes `symbol` and `amount`.
  `symbol`, `shares` and `price` are null on these, and `fee` is 0.
* `value` is shares × price (or the amount); `cash_effect` is its signed effect on cash.
* `id` is assigned by the server (`t1`, `t2`, …, never reused within a portfolio); one sent in
  a request is ignored.
* The date must be a trading day of the dataset; the error names the nearest ones.
* Replay rules: a sell of more shares than are held then is refused; cash may not end a day
  below zero (no margin), so a buy must be funded on or before its day (within a day, a sale
  may follow the buy it funds). Either failure is a 422 naming the transaction:
  `field 'transactions[3]': sells 15 shares of TECH-1 on 2020-03-02 but only 10 are held then`.

### `GET /api/portfolios/:id/transactions`
`{"portfolio": {...}, "transactions": [...], "count": 9}`. The portfolio object is the one of
`GET /api/portfolios/:id`.

### `POST /api/portfolios/:id/transactions`
Appends one transaction (the body is the transaction) or several (`{"transactions": [...]}`),
and re-derives holdings and cash. Response 201: the `GET` body plus `"added": ["t8", "t9"]`.
* 422 when a transaction is invalid or the ledger no longer replays with it: the message names
  `transactions[k]` (or "the new transaction" for a single one) and the ledger is unchanged.
* 409 when the portfolio has hand-entered holdings and no ledger: start the ledger first.

### `DELETE /api/portfolios/:id/transactions/:tid`
Response 200: the `GET` body plus `"removed": "t5"`. 404 for an unknown transaction; 409 when
the rest of the ledger no longer replays without it (for example, the deposit that funds a
later buy), with the reason.

### `POST /api/portfolios/:id/transactions/import`
Request `{"csv": "<file contents>", "mode": "append|replace"}` (default `append`, at most
8 MiB). The header row names at least `date` and `type`, and as needed `symbol`, `shares`,
`price`, `amount`, `fee` and `note`, in any order and case; common aliases are understood
(`trade date`, `action`, `ticker`, `quantity`, `units`, `value`, `total`, `commission`,
`memo`, …), and so are type words such as `bought`, `sold`, `contribution`, `transfer in`,
`distribution` and `charge`. Separators, quoting, decimal commas and date formats are detected
as for dataset import. Negative amounts and share counts are read as their size. A missing
price is the day's close; a date that is not a trading day moves to the next one within a
week, with a warning. Response 201: the `GET` body plus `"added"` and
`"report": {"rows_read", "imported", "mode", "date_format", "separator", "warnings"}`.
The import is all or nothing: the first row that does not parse or replay is a 422 naming its
line (`field 'csv': line 7: ...`). Appending to a portfolio with hand-entered holdings and no
ledger is a 409; `"mode": "replace"` replaces them.

### `POST /api/portfolios/:id/ledger/start`
Request `{"date": "2024-01-02", "replace": false}`. Starts a ledger from the current holdings:
a deposit of their value at that day's closes plus the cash, then a buy of each holding at
those closes. Replaying it reproduces the holdings and the cash. Response 201 as for `POST
.../transactions`. 409 when the portfolio already has a ledger (unless `replace` is true);
422 for a date off the calendar or a portfolio with nothing in it.

### `POST /api/ledger/example`
Creates the "Example ledger" portfolio on the demo dataset, deterministic: 10,000 deposited on
the first trading day of 2018 and 750 on the first trading day of every later month, each
month's cash spent on whole shares of whichever of TECH-1, CONS-1, BOND-AGG and REIT-1 is
furthest below a 25/25/35/15 mix (fee 1 per trade); a sale of 40% of TECH-1 and a 3,000
withdrawal in July 2021; a REIT-1 dividend each December; and a 30 account fee each January
from 2019. Response 201 `{"portfolio": {...}, "created": true}`; when the workspace already has
it, 200 with that portfolio and `"created": false`.

### `POST /api/performance`
Request:
```json
{"portfolio": "<id>" /* or "dataset" + "transactions" */, "lot_method": "fifo",
 "benchmark": "equal_weight", "flow_timing": "start_of_day", "max_points": 1000}
```
* `lot_method`: `fifo` (default), `lifo`, `hifo` (highest cost first) or `average`.
* `benchmark`: a symbol of the dataset, or `equal_weight` (default): the dataset's assets in
  equal weights, rebalanced daily. The benchmark account receives the same dated deposits and
  withdrawals at its closes.
* `flow_timing`: deposits and withdrawals count at the start of their day (default; money
  invested only at the close sits in cash for the day) or at its end.
* A portfolio without transactions is a 409.

Response:
```json
{"portfolio": {"id", "name"}, "dataset": "demo", "synthetic": true,
 "start": "2018-01-01", "end": "2025-08-29", "period_days": 2797, "years": 7.66, "annualised": true,
 "lot_method": "fifo", "flow_timing": "start_of_day", "transactions": 203,
 "benchmark": {"kind": "equal_weight|symbol", "symbol": null, "label": "Equal weight", "exhausted_on": null},
 "series": {"value": {"dates": [], "values": []}, "invested": {}, "cash": {}, "benchmark": {},
            "twr": {}, "drawdown": {}},
 "returns": {"twr_total", "twr_ann", "mwr_total", "mwr_ann",
             "benchmark_twr_total", "benchmark_twr_ann", "benchmark_mwr_total", "benchmark_mwr_ann"},
 "summary": {"value", "cash", "deposits", "withdrawals", "net_contributions", "gain", "dividends", "fees",
             "benchmark_value", "cash_weight_avg"},
 "risk": {"max_drawdown", "peak", "trough", "recovery", "ann_vol"},
 "calendar": [{"year": 2018, "months": [-0.011, null], "year_return": -0.059}],
 "realised": {"total", "short_term", "long_term",
              "by_year": [{"year", "short_term", "long_term", "total", "proceeds", "cost", "sales"}],
              "sales": [{"transaction", "date", "symbol", "shares", "proceeds", "cost", "gain",
                         "short_term", "long_term"}]},
 "lots": [{"symbol", "transaction", "opened", "shares", "cost_per_share", "cost_basis", "price", "value",
           "unrealised", "unrealised_pct", "holding_days", "term": "short|long"}],
 "unrealised": {"total", "short_term", "long_term"},
 "positions": [{"symbol", "shares", "price", "value", "weight", "cost_basis", "unrealised"}],
 "methods": [{"method", "realised_total", "short_term", "long_term", "unrealised"}],
 "notes": ["..."]}
```
* The period runs from the first transaction to the dataset's last date.
* `twr_*` is the time-weighted return of the holdings: daily returns
  r = V / (V_prev + F) − 1 (start of day) or (V − F) / V_prev − 1 (end of day), with F the
  day's net deposits less withdrawals, chain-linked. It does not depend on when money went in
  or out. Dividends and fees are part of the return, not flows.
* `mwr_*` is the money-weighted return (XIRR, Actual/365): the rate at which the dated
  deposits, withdrawals and the final value have zero net present value. It is null when no
  rate solves it (for example, when there is no money coming back).
* `*_ann` is null for periods shorter than a year, which are not annualised (GIPS);
  `annualised` says which applies. `*_total` is over the whole period.
* `series` holds daily values downsampled to at most `max_points` points each (LTTB):
  `value` (account), `invested` (cumulative net deposits), `cash`, `benchmark` (benchmark
  account), `twr` (growth of the time-weighted index, minus one) and `drawdown` (of that index).
* `calendar` has one entry per year from the first transaction; `months` has twelve entries,
  null where the month has no data. Months and years use Modified Dietz (Dietz 1968).
* `risk.max_drawdown` is the largest fall of the time-weighted index (a positive fraction);
  `recovery` is null when it has not recovered. `ann_vol` is the standard deviation of the
  daily time-weighted returns × √252.
* `summary.gain` is value − net contributions; it includes dividends and is after all fees.
* Realised gains are short term or long term by holding period (more than 365 days is long
  term). Under average cost the basis is the pool's average and the holding period is taken
  first in, first out. `methods` repeats realised and unrealised gains under all four methods;
  their sum is the same under each.
* `benchmark.exhausted_on` is the date a withdrawal was larger than the benchmark account
  (which was then emptied), null otherwise.

### `POST /api/rebalance`
Request:
```json
{"portfolio": "<id>" /* or "dataset" + "holdings" (+ "cash") or + "transactions" */,
 "target": {"weights": {"TECH-1": 0.25, "BOND-AGG": 0.75}},
 "band": 0.02, "min_trade": 0, "cash_buffer": 0, "whole_shares": true, "lot_aware": true,
 "lot_method": "fifo", "cost_bps": 0}
```
* `target.weights` are weights of the risky assets, scaled to sum to one; `cash_buffer` is the
  target weight of cash in [0, 0.95]. A holding without a target has target 0.
* `band` is an absolute weight in [0, 1]: a position more than `band` from its target is traded
  back to it; positions inside their band are left alone, except that when the trades leave
  cash outside its own band (or short), the positions whose gap points the right way are moved
  toward target by a common fraction until cash is back at its target.
* Trades smaller than `min_trade` (currency) are dropped. With `whole_shares`, buys are rounded
  down and sells to the nearest share (a position with target 0 is sold entirely), then the
  remaining cash buys one share at a time of the position furthest below target while a share
  narrows that gap; cash never goes below zero (nor below the cash buffer when rounding).
* `cost_bps` is charged on each trade's value and comes out of cash.
* With a ledger, each sale's estimated realised gain comes from the open lots (history under
  `lot_method`): `lot_aware` sells take the highest-cost lots first, which realises the least
  gain. Without a ledger the gains are null. Prices are the dataset's last closes.

Response:
```json
{"portfolio": {"id", "name"}, "dataset": "demo", "synthetic": true, "as_of": "2025-08-29", "has_ledger": true,
 "options": {"band", "min_trade", "cash_buffer", "whole_shares", "lot_aware", "lot_method", "cost_bps"},
 "trades": [{"symbol", "side": "buy|sell", "shares", "price", "value", "cost",
             "est_realised_gain", "short_term", "long_term"}],
 "weights": [{"symbol", "shares_before", "shares_after", "price", "target", "before", "after",
              "outside_before", "outside_after"}],
 "cash_weight": {"target", "before", "after"},
 "value", "value_after", "cash_before", "cash_after", "traded_value", "turnover", "est_cost",
 "est_realised_gain", "max_abs_deviation", "max_abs_deviation_before", "distance_before", "distance_after",
 "rounding_cash", "notes": ["..."]}
```
* `weights` lists the held positions, then the targeted ones not held; weights are of total
  value. `turnover` is traded value / value. `max_abs_deviation` is the largest |weight −
  target| after the trades over the positions and cash; `distance_*` is half the sum of
  |weight − target|. `rounding_cash` is the cash above target left by whole-share rounding.
* 422 for unknown symbols, negative or all-zero targets, out-of-range options, or a portfolio
  with no value.

## Portfolio risk

### `POST /api/risk`
Request:
```json
{"portfolio": "<id>" /* or dataset + holdings|weights */, "lookback_days": 756,
 "confidence": 0.99, "horizon_days": 1, "cov_method": "ledoit_wolf",
 "scenarios": [{"name": "Tech sell-off", "shocks": {"TECH-1": -0.3, "TECH-2": -0.3}}]}
```
* `lookback_days`: 0 means the full history.
* `cov_method`: one of `sample`, `ledoit_wolf`, `ledoit_wolf_cc` and `denoised`.
* `horizon_days`: VaR is scaled by √h for h > 1, and the response says so.

Response:
```json
{"as_of": "2025-12-31", "value": 125000.0, "weights": {"TECH-1": 0.2}, "cash_weight": 0.05,
 "stats": {"ann_return", "ann_vol", "sharpe", "sortino", "max_drawdown", "calmar", "cagr",
           "psr", "skew", "excess_kurtosis", "n_days", "best_day", "worst_day"},
 "var": [{"model": "historical|gaussian|cornish_fisher|fhs_garch|fhs_gjr", "label": "Filtered HS (GARCH)",
          "var": 0.021, "es": 0.029, "var_value": 2625.0, "es_value": 3625.0,
          "backtest": {"days", "exceptions", "expected", "rate", "kupiec_p", "christoffersen_p", "cc_p", "pass": true,
                       "avg_var"},
          "fit": {"omega", "alpha", "beta", "gamma": null, "persistence": 0.974, "half_life_days": 26.7,
                  "next_day_vol": 0.112, "long_run_vol": 0.107, "loglik", "converged": true}}],
 "recommended_model": "fhs_garch",
 "risk_contributions": [{"symbol", "weight", "vol", "contribution", "pct"}],
 "correlation": {"symbols": [], "matrix": [[]], "method": "ledoit_wolf", "shrinkage": 0.21},
 "equity": {"dates": [], "values": []},
 "drawdown": {"dates": [], "values": []},
 "rolling_vol": {"dates": [], "values": []},
 "stress": {"worst_days": [{"date", "return", "value"}],
            "worst_windows": [{"start", "end", "return", "value"}],
            "scenarios": [{"name", "return", "value", "by_symbol": {"TECH-1": -0.06}}]},
 "notes": ["..."]}
```
* `var` and `es` are positive loss fractions; `*_value` is null when the request has no value.
* `rolling_vol` is a 63-day annualised volatility.
* Worst windows are 21-day, non-overlapping, and the top 5 are returned.
* The backtest is a rolling 500-day window over the lookback, skipped (null) when the data is
  too short.
* The recommended model is the passing model (`cc_p` > 0.05) with the smallest average VaR;
  if none passes, the one with the highest `cc_p`. A later model must beat an earlier one by
  more than 0.01% of VaR to displace it, so GJR-GARCH with a zero asymmetry term (which is
  GARCH) never wins on optimiser rounding.
* `fit` is present on the two filtered-HS models: the GARCH(1,1) or GJR-GARCH(1,1) maximum-
  likelihood fit on the whole lookback. `gamma` is the GJR asymmetry term (null for GARCH);
  `persistence` is α + γ/2 + β; `half_life_days` is ln ½ / ln(persistence); `next_day_vol` and
  `long_run_vol` are annualised (×√252).
* The notes compare the two fits. They say when GJR collapses to GARCH (γ < 10⁻⁴); otherwise
  they give the asymmetry as the ratio (α + γ)/α and test γ = 0 by likelihood ratio, using the
  boundary null ½χ²₀ + ½χ²₁ with a 5% critical value of 2.71. They report the GARCH volatility
  half-life, or say that clustering is weak when α < 0.02 or the half-life is under five days.

## Optimiser

### `POST /api/optimize`
Request:
```json
{"dataset": "demo", "symbols": ["..."], "lookback_days": 504, "cov_method": "ledoit_wolf",
 "methods": ["equal", "inverse_vol", "min_variance", "min_variance_long_only", "risk_parity",
             "hrp", "max_diversification"],
 "max_weight": 1.0, "rebalance_days": 21, "cost_bps": 5,
 "current": {"portfolio": "<id>"} /* or {"holdings": [...], "cash": 0} */, "value": 100000}
```
* `symbols` is optional and defaults to the whole dataset.
* `max_weight` applies to the long-only methods (`min_variance_long_only`, `risk_parity`,
  `hrp`, `max_diversification`): weights are capped and the excess is redistributed.
* `value` is used for trades when `current` has none.

Response:
```json
{"as_of", "symbols": [],
 "methods": [{"method": "hrp", "label": "Hierarchical risk parity",
   "weights": {"X": 0.1}, "ex_ante_vol": 0.11, "risk_pct": {"X": 0.08},
   "effective_n": 7.2, "diversification_ratio": 1.4, "max_weight": 0.2,
   "backtest": {"ann_return", "ann_vol", "sharpe", "max_drawdown", "turnover", "psr",
                "equity": {"dates", "values"}},
   "trades": [{"symbol", "shares", "notional", "from_weight", "to_weight"}], "est_cost": 12.5}],
 "notes": []}
```
* `effective_n` is 1/Σw².
* The backtest is walk-forward: at each rebalance date it estimates on the trailing
  `lookback_days` and holds `rebalance_days`. `turnover` is annualised one-way and costs are
  deducted.
* `trades` is empty when there is no current portfolio or value.

## Goal planner

### `POST /api/plan`
Request:
```json
{"initial": 50000, "monthly_contribution": 1000, "contribution_growth": 0.02, "years": 30,
 "withdrawal": {"start_year": 25, "monthly": 3000, "inflation_adjusted": true},
 "inflation": 0.025, "fee_bps": 50, "target": 1000000, "paths": 5000, "seed": 7,
 "model": {"type": "bootstrap", "portfolio": "<id>", "block_months": 6}}
```
* `withdrawal` is optional.
* `model` is either `{"type": "bootstrap", ...}`, with `portfolio`, or `dataset` + `weights`
  (or `holdings`), or `{"type": "parametric", "annual_return": 0.07, "annual_vol": 0.15, "dof": 5}`.
* Limits: `years` ≤ 60 and `paths` ≤ 50,000.

Bootstrap samples monthly returns (compounded from daily) with the stationary bootstrap.
Parametric draws Student-t monthly log returns scaled to the requested mean and volatility.
Fees accrue monthly; contributions come at the start of each month and withdrawals at the
end. Wealth is floored at 0, and a path is then marked depleted.

Response:
```json
{"months": [0, 1, ...], "nominal": {"p5": [], "p25": [], "p50": [], "p75": [], "p95": []},
 "real": {"p5": [], "p25": [], "p50": [], "p75": [], "p95": []},
 "target_probability": 0.62, "depletion_probability": 0.03,
 "median_final": 1.2e6, "median_final_real": 6.1e5, "mean_final": 1.4e6,
 "final_histogram": {"edges": [], "counts": []},
 "fee_drag": {"median_final_without_fees": 1.35e6, "cost": 1.5e5},
 "sustainable_withdrawal": {"monthly": 3400, "success": 0.9} /* null without a withdrawal phase */,
 "total_contributed": 4.9e5, "model": {"type": "bootstrap", "annual_return": 0.071, "annual_vol": 0.12},
 "notes": []}
```
Percentile series are monthly when `years` ≤ 30 and yearly otherwise; `months` gives the
index.

## Options

Common inputs:
* `spot`, `strike`;
* `days` (calendar days to expiry; T = days/365);
* `rate` and `dividend` (continuous, annual);
* `vol` (annual);
* `type`: `call` or `put`.

### `POST /api/options/price`
Request: `{"type", "style": "european|american", "model": "black_scholes|heston", "spot", "strike", "days", "rate", "dividend", "vol", "heston": {"v0", "kappa", "theta", "sigma", "rho"}}`.
Heston applies to European style only; American uses a 1,001-step Leisen–Reimer tree under
Black–Scholes dynamics.

Response:
```json
{"price": 4.23, "intrinsic": 1.0, "time_value": 3.23, "early_exercise_premium": null,
 "greeks": {"delta", "gamma", "vega", "theta", "rho", "vanna", "volga"},
 "prob_itm": 0.48, "breakeven": 104.23, "implied_vol": 0.2, "model": "black_scholes"}
```
* `vega` is per 1 vol point (0.01).
* `theta` is per calendar day.
* `rho` is per 1% rate move.
* For Heston, the Greeks are bump-and-reprice and `implied_vol` is the Black–Scholes
  volatility of the Heston price.

### `POST /api/options/implied_vol`
Request: `{"type", "price", "spot", "strike", "days", "rate", "dividend", "style": "european|american"}`.
Response: `{"implied_vol": 0.231}`. A price outside the no-arbitrage bounds for the style is
a 422. American prices are inverted on the 1,001-step Leisen–Reimer tree with Brent's method.

### `POST /api/options/strategy`
Request:
```json
{"spot": 100, "rate": 0.04, "dividend": 0.0, "vol": 0.25, "multiplier": 100,
 "legs": [{"instrument": "call|put|stock", "side": "long|short", "quantity": 1,
           "strike": 105, "days": 30, "premium": null, "vol": null}],
 "eval_days": 0, "prob_model": "lognormal|student_t", "dof": 4, "price_range": [70, 130]}
```
* `premium` is per unit; when null, the leg is priced with Black–Scholes at the leg's `vol`
  or the global one.
* The payoff is evaluated at the horizon H = `eval_days`, or at the earliest option expiry
  when that is 0. Legs that expire later are revalued with Black–Scholes at H.

Response:
```json
{"net_premium": -250.0, "legs": [{"index", "price", "cost", "greeks": {}}],
 "grid": {"prices": [], "expiry_pnl": [], "horizon_pnl": [], "today_pnl": []},
 "horizon_days": 30, "expiry_days": 30, "breakevens": [103.1],
 "max_profit": 500.0, "max_loss": -250.0, "profit_unbounded": false, "loss_unbounded": false,
 "greeks": {"delta", "gamma", "vega", "theta"}, "prob_profit": 0.41, "expected_pnl": 12.0}
```
* `net_premium` is negative when the position costs money; currency values include the
  multiplier.
* The probability uses 200,000 simulated terminal prices at H under the chosen model, with
  risk-neutral drift.
* `expiry_days` is the earliest option expiry E. An `eval_days` after E is a 422, because the
  P&L after an expiry depends on the path.
* Stock legs count `quantity` lots of `multiplier` shares.
* Leg Greeks are position Greeks: delta in shares, vega and theta in currency.
* The Student-t model has unit variance and the same drift (`dof`, default 4).

### `POST /api/options/smile`
Request: `{"spot", "days", "rate", "dividend", "quotes": [{"strike": 90, "iv": 0.28}, {"strike": 100, "price": 3.1, "type": "call"}]}`.
At least 5 quotes are required.

Response:
```json
{"forward": 100.3, "svi": {"a", "b", "rho", "m", "sigma"}, "rmse_vol": 0.002,
 "points": [{"strike", "iv", "fitted_iv"}], "curve": [{"strike", "iv"}],
 "density": [{"strike", "pdf"}], "butterfly": {"arbitrage_free": true, "min_g": 0.12, "at_strike": 130.0},
 "atm_vol": 0.22, "skew_25d": 0.04}
```
* `skew_25d` is the 25-delta put vol minus the 25-delta call vol (Black forward deltas), so a
  typical equity skew is positive.
* `density` is the closed form p(K) = g(k)·φ(d₋)/(K√w) with Durrleman's g. It is exactly the
  Breeden–Litzenberger density of the fitted smile, and it is negative where the fit has
  butterfly arbitrage.
* A quote given as `price` needs `type`.

## Pairs

### `POST /api/pairs/scan`
Request: `{"dataset", "symbols": [...], "lookback_days": 756, "max_results": 20}`.

Response:
`{"tested": 66, "bonferroni_p": 0.00076, "pairs": [{"a", "b", "correlation", "eg_stat", "pvalue", "hedge_ratio", "half_life", "hurst", "significant_bonferroni"}], "expected_false_positives": 3.3, "notes": []}`

Pairs are sorted by p-value; `hedge_ratio` is from the OLS of log(a) on log(b).

### `POST /api/pairs/backtest`
Request: `{"dataset", "a", "b", "entry_z": 2.0, "exit_z": 0.5, "stop_z": 4.0, "cost_bps": 2, "calibration_days": 500, "recalibrate_days": 63, "n_trials": 66}`.

Response:
```json
{"a", "b", "y": "HLTH-2", "x": "HLTH-1", "direction_loglik": {"a_on_b": 3001.4, "b_on_a": 3078.9},
 "stats": {"sharpe", "sortino", "cagr", "ann_vol", "max_drawdown", "trades", "psr", "dsr", "sharpe_ci": [1.41, 2.40],
           "total_cost", "days"},
 "equity": {"dates", "values"}, "spread_z": {"dates", "values"}, "hedge_ratio": {"dates", "values"},
 "position": {"dates", "values"}, "phi": 0.923, "half_life": 8.7, "notes": []}
```
* The spread model is fitted to log prices: `y = α + β_t x + s_t + ε_t`, with β a random walk and s an
  AR(1). The position holds 1 currency unit of `y` against β units of `x` (`hedge_ratio`), scaled to
  unit gross exposure; `position` +1 is long `y` and short `x`, and `spread_z` is the spread of `y` over `x`.
* The model treats `x` as moving on its own. Both directions are fitted on the calibration window
  only, and the one with the higher joint log-likelihood `log p(y | x) + log p(x)`, with `x` a
  Gaussian random walk, is used, so the result does not depend on the order of `a` and `b`.
* Statistics cover the trading period after `calibration_days` only.

## Market regimes

### `POST /api/regimes`
Request:
```json
{"portfolio": "<id>" /* or dataset + holdings|weights, or dataset + symbol */, "lookback_days": 0,
 "max_states": 3, "states": null, "persistent_only": true, "n_starts": 8, "seed": 1}
```
* The subject is a portfolio, selected as in every analytics request, or one symbol:
  `"dataset": "<id>", "symbol": "TECH-1"`. Giving `symbol` with `portfolio`, `holdings` or
  `weights` is a 422.
* `lookback_days`: 0 (the default) means the full history; otherwise at least 250. A window
  longer than the data uses all of it, with a note. At least 251 prices are needed.
* `max_states`: 1 to 3. Models with 1 to `max_states` regimes are fitted and the number of regimes
  is chosen by BIC. `states` (1 to `max_states`) fixes it instead; the BIC choice is still reported.
* `persistent_only`: when true, BIC chooses only among models in which every state's probability
  of lasting another day, a_ii, is at least ½ (an expected spell of two days or more). Without
  the rule a spare state often picks up isolated large moves (the fat tails of daily returns)
  rather than a regime. The one-regime model always qualifies.
* `n_starts` (1 to 32) and `seed` (0 to 2⁵³ − 1) control the EM starting values. The same
  request always gives the same response.

Response:
```json
{"as_of": "2025-08-29", "subject": {"kind": "portfolio|symbol", "name", "symbol": null, "dataset": "demo"},
 "value": 101882.29, "start": "2016-01-05", "n_obs": 2519, "seed": 1, "n_starts": 8,
 "selected_states": 2, "bic_states": 2, "persistent_only": true,
 "models": [{"states", "n_params", "loglik", "aic", "bic", "converged", "iterations", "persistent",
             "min_expected_duration_days"}],
 "states": [{"index": 0, "label": "calm|normal|turbulent|single", "mean_ann", "vol_ann", "mean_daily",
             "vol_daily", "expected_duration_days", "stationary_prob", "share_of_time", "days", "spells",
             "avg_spell_days", "var_99_1d"}],
 "transition": [[0.955, 0.045], [0.168, 0.832]],
 "current": {"date", "state", "label", "probability", "filtered": [], "since", "spell_days",
             "predicted_next": [], "prob_stay", "var_99_next_day", "var_99_next_day_value"},
 "probabilities": {"dates": [], "smoothed": [[], []], "stride": 1},
 "viterbi": [{"start", "end", "state", "days"}],
 "price": {"dates": [], "values": [], "kind": "value|growth|price"},
 "notes": ["..."]}
```
* The model is a Gaussian hidden Markov model of daily log returns (Hamilton 1989), fitted by
  Baum–Welch EM (scaled forward–backward, Rabiner 1989) from `n_starts` starting values:
  quantile-based ones and seeded random ones. Every start gets 30 EM iterations; the three best
  run on to convergence. Each state's variance is kept at or above 1% of the sample variance.
* `bic_states` is the number of states with the lowest BIC among the persistent models (among
  all of them when `persistent_only` is false). `selected_states` is the number fitted: the same,
  unless the request's `states` fixes it. When the persistence rule changes the choice, a note
  says which model BIC alone preferred and why it was set aside.
* States are ordered by volatility, calmest first, and labelled `calm` / `turbulent` (two
  states), `calm` / `normal` / `turbulent` (three) or `single` (one).
* `models[].n_params` is K² + 2K − 1 (initial distribution, transitions, means and variances);
  `bic` = −2 loglik + n_params · ln n_obs and `aic` = −2 loglik + 2 n_params.
  `persistent` is true when every state has a_ii ≥ ½, and `min_expected_duration_days` is the
  expected spell of the least persistent state (null for one state, which is never left).
* `mean_ann` is the state's mean daily log return × 252 and `vol_ann` its daily standard deviation
  × √252. `expected_duration_days` is 1 / (1 − a_ii), null for a state that is never left.
  `stationary_prob` is the long-run share of time implied by `transition` (rows are "from",
  columns "to"); `share_of_time`, `days` and `spells` count the Viterbi path, and
  `avg_spell_days` is the mean length of its completed spells (the ongoing one counts only when
  there is no other). `var_99_1d` is the one-day 99% VaR within the state, as a positive loss
  fraction: −expm1(μ + σ Φ⁻¹(0.01)).
* `current` uses only data up to `as_of`: `filtered` is P(state | returns so far), `state` its most
  likely value with `probability`, and `since` the first day of the current spell (the last
  Viterbi segment when it agrees, else the run of days with the same filtered argmax);
  `spell_days` counts that day and today. `predicted_next` is tomorrow's state distribution,
  `prob_stay` its entry for today's state. `var_99_next_day` is the 99% VaR of tomorrow's Gaussian
  mixture, as a positive loss fraction (Brent root of the mixture CDF); `var_99_next_day_value` is
  null when the request has no value.
* `probabilities.smoothed[i][t]` is P(state i on `dates[t]` | the whole window), rounded to four
  decimals, one array per state. Windows over 2,600 returns are strided (`stride` > 1) and the
  last date is always kept. `viterbi` is the single most likely state path, as consecutive
  segments that cover every return date. Both use later data and so are a historical
  reading, not what was knowable on the day.
* `price` is the symbol's price, or for a portfolio its value held at today's weights (starting
  at today's value, as the `equity` series of `/api/risk`; growth of 1 for a weights selection),
  over the prices of the window and downsampled to at most 1,000 points.
* The notes state the BIC choice in words (and why a model was set aside under
  `persistent_only`), the current regime since when and how long its spells last, tomorrow's
  probabilities and VaR, the volatility ratio of the turbulent and calm states, and a warning for
  any model whose EM run stopped at its iteration limit.
* On the demo data the full history takes about 0.1 s and a three-year window about 0.04 s.

## Strategy lab

Backtests one systematic rule over a grid of parameter configurations on a dataset's daily closes,
then asks how much of the best result is luck.

### `GET /api/lab/rules`
The rules, each parameter's bounds, default and preset grid, and the limits:
```json
{"rules": [{"rule": "ma_crossover", "label": "Moving-average crossover", "source": "Brock, Lakonishok & LeBaron (1992)",
            "summary", "min_symbols": 1, "uses_base": false, "heatmap": {"x": "fast", "y": "slow"},
            "params": [{"key": "fast", "label": "Fast window", "unit": "days", "type": "integer", "min": 1, "max": 500,
                        "default": 50, "preset": [1, 5, 10, 20, 40], "help"}, ...]}, ...],
 "limits": {"max_configs": 200, "min_blocks": 2, "max_blocks": 20, "default_blocks": 16, "min_block_days": 20,
            "min_test_days": 60, "max_symbols": 100}}
```

| `rule` | Rule | Parameters (preset grid) |
|---|---|---|
| `ts_momentum` | Time-series momentum (Moskowitz, Ooi & Pedersen 2012): long after a rise over `lookback` days, short after a fall, each asset scaled to `vol_target` by its EWMA volatility (centre of mass 60 days), capped at `leverage_cap` times its 1/n share | `lookback` days (21–504), `vol_target` (0.05–0.40), `leverage_cap` (2) |
| `ma_crossover` | Moving-average crossover (Brock, Lakonishok & LeBaron 1992): 1/n of capital in each asset while its `fast`-day average is above its `slow`-day one, cash otherwise | `fast` days (1–40), `slow` days (50–250); combinations with `fast` ≥ `slow` are skipped |
| `xs_momentum` | Cross-sectional momentum (Jegadeesh & Titman 1993): every `rebalance` days, the top `top_fraction` of assets by return over `formation` days ending `skip` days ago, held equally; `long_short` also sells the bottom fraction, half of capital per leg | `formation` (63–252), `skip` (0, 21), `top_fraction` (0.25, 0.5), `long_short` (false, true), `rebalance` (21) |
| `reversal` | Short-term reversal (Lehmann 1990; Lo & MacKinlay 1990): every `rebalance` days, the `top_fraction` of assets that fell most over `formation` days bought and those that rose most sold short, half of capital per leg | `formation` (1–21), `top_fraction` (0.1–0.5), `rebalance` (1, 5, 21) |
| `vol_target` | Volatility targeting (Moreira & Muir 2017): a base portfolio scaled by `min(leverage_cap, vol_target / σ)`, σ the EWMA volatility (half-life `halflife` days) of its daily returns | `halflife` (5–126), `vol_target` (0.06–0.15), `leverage_cap` (2) |

### `POST /api/lab/run`
Request:
```json
{"dataset": "demo", "rule": "ma_crossover", "symbols": [], "grid": {"fast": [5, 10, 20], "slow": [100, 200]},
 "cost_bps": 5, "lookback_days": 0, "cscv_blocks": 16, "heatmap": {"x": "fast", "y": "slow"},
 "base": {"portfolio": "<id>"}}
```
* `symbols`: empty or absent means every asset of the dataset (at most 100). `xs_momentum` and
  `reversal` need at least two.
* `grid`: `{parameter: [values]}` (a single value may be given without the array). Parameters left out
  take their default; with no `grid` at all every parameter takes its preset grid. Configurations are
  the product of the lists, the first parameter varying slowest; ids are their positions in that
  order. At most 200 configurations; a larger grid is a 400 error.
* `cost_bps`: charged on every change of weight, on the traded notional (default 5).
* `lookback_days`: 0 tests over all the history the rules allow; otherwise at least 60, the test then
  covering the last `lookback_days` days.
* `cscv_blocks`: even, 2 to 20 (default 16). Each block needs at least 20 test days (422 otherwise).
* `heatmap`: which parameters the heat map shows (`y` optional). By default the two with the most
  values.
* `base` (`vol_target` only): the portfolio to scale, `{"portfolio": "<id>"}` or
  `{"weights": {...}}` / `{"holdings": [...], "cash": 0}` on the request's dataset; its symbols are then
  the universe and `symbols` must be left out. A portfolio's cash stays cash. Without `base` the base
  is equal weights over `symbols`.

Response:
```json
{"dataset", "rule", "label", "source", "symbols": [...], "start": "2016-12-16", "end": "2025-08-29",
 "days": 2270, "warmup_days": 249, "cost_bps": 5, "grid": {"fast": [1, 5, 10, 20, 40], "slow": [...]},
 "n_configs": 25, "skipped": 0,
 "configs": [{"id": 0, "params": {"fast": 1, "slow": 50}, "sharpe", "ann_return", "ann_vol", "max_drawdown", "turnover"}],
 "best": {"id": 15, "params": {...},
          "stats": {"sharpe": 0.51, "sharpe_ci": [-0.19, 1.11], "psr": 0.94, "dsr": 0.84, "ann_return", "ann_vol",
                    "cagr", "max_drawdown", "turnover", "total_cost"},
          "equity": {"dates", "values"}},
 "median": {"id", "params", "stats": {..., "dsr": null}, "equity"},
 "benchmark": {"stats", "equity"},
 "base": {"stats", "equity", "weights": {...}},
 "deflation": {"n_trials": 25, "sharpe_variance": 0.0084, "expected_max_sharpe": 0.18, "dsr": 0.84},
 "heatmap": {"x": "fast", "y": "slow", "x_values": [...], "y_values": [...], "sharpe": [[...]], "counts": [[...]],
             "aggregate": "single|mean"},
 "pbo": {"value": 0.29, "n_splits": 12870, "blocks": 16, "block_days": 141, "days_dropped": 14,
         "lambda_histogram": {"edges": [...], "counts": [...]},
         "degradation": {"slope": -0.98, "intercept": 0.88, "r2": 0.68},
         "points": {"is": [...], "oos": [...]}, "prob_oos_loss": 0.15,
         "top_winners": [{"id": 15, "share": 0.62}],
         "verdict": {"level": "good|warn|bad", "title", "text"}},
 "notes": []}
```
* **Timing.** Weights are decided at the close of day t from prices up to t and earn day t + 1.
  Every configuration is scored over the same days: from the first day on which the configuration
  with the longest warm-up (`warmup_days`) can trade, or the last `lookback_days`. Each starts from
  cash on that day and pays for its first purchase. Cash earns nothing; borrowing and shorting cost
  nothing.
* **Statistics.** Annualised with 252 days. `sharpe` is the mean over the standard deviation of daily
  returns times √252; `turnover` is one-way traded notional per year, excluding the first purchase;
  `total_cost` is the sum of costs as a fraction of capital. `sharpe_ci` is a 95% stationary-bootstrap
  interval (1,000 resamples, mean block 20 days, fixed seed); the best configuration's interval
  ignores that it was selected.
* **`best`** has the highest Sharpe ratio (lowest id on ties); **`median`** is the configuration at the
  median Sharpe ratio. **`benchmark`** buys the symbols in equal amounts on the first test day and
  holds them (weights drift), paying `cost_bps` once. **`base`** (`vol_target` only) holds the base
  portfolio at constant weights, unscaled.
* **`deflation`**: the deflated Sharpe ratio of `best` (Bailey & López de Prado 2014) with
  `n_trials` = `n_configs` and the observed variance of their Sharpe ratios (`sharpe_variance`,
  annualised); `expected_max_sharpe` is the best Sharpe ratio expected from that many trials with no
  skill. With one configuration it equals the probabilistic Sharpe ratio. When
  `expected_max_sharpe` exceeds the best Sharpe ratio, a note gives the range of Sharpe ratios and
  says that the deflation reads every difference between configurations as luck. With costs above
  zero and a Spearman correlation of −0.5 or less between Sharpe ratio and turnover, it adds that
  trading costs explain much of the spread.
* **`pbo`** (null with one configuration): combinatorially symmetric cross-validation (Bailey,
  Borwein, López de Prado & Zhu 2017). The daily returns of the configurations are cut into
  `blocks` blocks of `block_days` (the first `days_dropped` days are left out); for each of the
  C(S, S/2) choices of half of the blocks as in-sample, the configuration with the best in-sample
  Sharpe ratio is ranked out of sample, `λ = ln(ω / (1 − ω))` with ω = rank / (N + 1) (ties share
  their average rank). `value` is the share of splits with λ ≤ 0; `prob_oos_loss` the share in which
  the in-sample winner had a negative out-of-sample Sharpe ratio; `degradation` the least-squares
  line of out-of-sample on in-sample Sharpe ratio of the winners (`slope` and `r2` null when the
  in-sample values do not vary). `lambda_histogram` covers [−ln N, ln N] with 0 as an edge, λ = 0
  counted to its left. `points` holds at most 500 of the splits, evenly sampled; `top_winners` the
  configurations most often best in-sample. `verdict.level` is `bad` for PBO ≥ 0.5, `warn` for
  PBO ≥ 0.2 and `good` below.
* **Errors.** 400 for a malformed field or a grid of more than 200 configurations; 422 for values out
  of range, unknown parameters (`grid.<name>`), duplicates (`grid.fast[2]`), a grid in which no
  configuration can run, too short a history for the longest warm-up (`grid`) or for the blocks
  (`cscv_blocks`).
* **Cost.** 200 configurations on the 12-asset demo dataset take 0.05 to 0.08 s with 16 blocks and
  about 0.5 s with 20 (184,756 splits), on four cores. The CSCV step alone, for 200 configurations
  and 16 blocks, is about 40 ms on one core.

## Execution

### `POST /api/execution/plan`
Request: `{"side": "sell|buy", "shares": 200000, "price": 50.0, "adv": 2000000, "daily_vol": 0.02, "spread_bps": 5, "days": 2, "periods": 20, "risk_aversion": 1e-6, "eta": null, "gamma": null}`.
If `eta` and `gamma` are null, they are calibrated with the Almgren–Chriss (2000) rules:

* ε is half the spread in currency;
* γ = spread / (0.1 · ADV);
* η = spread / (0.01 · ADV);
* σ = price × daily_vol.

Response:
```json
{"params": {"eta", "gamma", "epsilon", "sigma", "kappa"},
 "schedule": {"t": [], "holdings": [], "trades": []},
 "expected_cost": 15000, "cost_sd": 9000, "cost_bps": 15.0, "cost_sd_bps": 9.0,
 "twap": {"expected_cost", "cost_sd", "cost_bps", "cost_sd_bps"},
 "frontier": [{"risk_aversion", "expected_cost", "cost_sd"}],
 "max_participation": 0.08, "half_life_periods": 4.1, "notes": []}
```
* For a buy, `schedule.holdings` and `schedule.trades` are negative (shares still to buy);
  costs are always positive.
* `half_life_periods` is null for TWAP (κ = 0).
* If κT > 700, the hyperbolic functions overflow; the request is a 422 suggesting a lower
  risk aversion or a shorter horizon.

## Arena (live simulated market)

### `POST /api/arena/sessions`
Request: `{"scenario": "calm|normal|volatile|news", "seed": 123, "duration_s": 300, "speed": 1.0, "bot": true, "player": "anon"}`.
`seed` is optional and random when absent; `duration_s` is in simulated seconds, from 60 to
3,600.

To take over a recorded session at session time `t`, send
`{"from": {"session": "<history id>", "t": 30}, "speed": 1, "player": "anon"}` instead.
* The market comes from the record. `scenario`, `seed`, `duration_s` and `bot` are refused
  alongside `from` (422).
* The new session is rebuilt from the record's journal up to and including `t`: the book,
  the hidden fair value, both accounts, and the player's resting and in-flight orders. It
  starts paused at `t` and waits for a `resume`.
* `t` must be before the recorded end and leave at least one second to play (422). An unknown
  session gives 404, and an incomplete journal 409.
* Forks are recorded like any session, with `forked_from` and `forked_at` in their
  configuration, and are never ranked.

Response (201):
`{"id": "3f9c2a7be104", "ws": "/ws/arena/3f9c2a7be104", "config": {"scenario", "seed", "duration_s", "tick_size": 0.01, "lot_shares": 100, "maker_rebate_ticks": 0.2, "taker_fee_ticks": 0.3, "limits": {"max_position": 100, "max_order_qty": 50, "max_open_orders": 20}}}`,
with `"forked_from"` and `"forked_at"` added for a fork.

### `GET /api/arena/sessions/:id`
`{"id", "state": "waiting|running|paused|ended", "t", "report": null | {...}}`

### `DELETE /api/arena/sessions/:id`
Ends the session and returns 204.

### `GET /api/arena/leaderboard`
`{"entries": [{"player", "scenario", "pnl", "fills", "markout_5s", "ended_at", "seed", "session"}]}`,
the top 50 by P&L. `session` is the id of the session's record in the history (below), or
null for entries written before recording existed.

### WebSocket `/ws/arena/:id`
Text frames carrying one JSON object each. Prices are integer ticks: display price =
ticks × `tick_size`. Quantities are lots. Times are simulated seconds since the session
started.

Server to client:
* `{"type": "hello", "session", "config": {...as above}, "state"}`, on connect.
* `{"type": "tick", "seq", "t", "state", "speed", "remaining",
   "book": {"bids": [[price, qty], ...], "asks": [[price, qty], ...]}` (up to 10 levels per
   side), `"mid", "last_trades": [[t, side, price, qty], ...]` (since the previous tick; side
   +1 means a buyer was the aggressor, −1 a seller), `"you": {"position", "cash", "pnl", "fees",
   "volume", "orders": [{"id", "client_id", "side", "price", "qty", "filled"}]},
   "bot": {"position", "pnl", "bid", "ask"} | null}`, at about 10 Hz wall clock. P&L is
   marked to the mid in currency (lot shares × tick size × ticks) and includes fees and
   rebates.
* `{"type": "ack", "client_id", "order_id", "status": "resting|filled|partial|cancelled", "filled"}`
* `{"type": "fill", "order_id", "client_id", "side": "buy|sell", "price", "qty", "liquidity": "maker|taker", "t"}`
* `{"type": "cancelled", "order_id", "qty"}`
* `{"type": "reject", "client_id", "reason": "position_limit|order_size|open_orders|bad_price|post_only_would_cross|unknown_order|session_ended|bad_request"}`
* `{"type": "end", "report": {"pnl", "fills", "volume", "maker_share", "edge_ticks", "markouts": {"1": x, "5": x, "30": x}, "max_abs_position", "max_drawdown", "bot": {"pnl", "fills"} | null, "fair_value": {"t": [], "value": []}, "mid": {"t": [], "value": []}, "account_path": {"t": [], "position": [], "pnl": [], "bot_pnl": [] | null}, "fills_list": [{"t", "side", "price", "qty", "liquidity", "markout_5s"}], "insights": ["..."]}}`

  Markouts are average signed mid moves in ticks per lot, positive in the player's favour.

Client to server:
* `{"type": "order", "client_id": "c1", "side": "buy|sell", "kind": "limit|market|ioc|post_only", "price": 10012, "qty": 5}`;
  `price` is ignored for `market`.
* `{"type": "cancel", "order_id": 42}`, `{"type": "cancel_all"}`, `{"type": "flatten"}`
* `{"type": "control", "action": "pause|resume|speed|end", "value": 4}`; speed is from 0.25 to 20.

Orders reach the book after a simulated latency of 50 ms. The session ends when the clock
reaches `duration_s` or on `end`.

Session rules:
* **Order validation.**
  * `kind` defaults to `limit`.
  * A limit price must be an integer tick within 1,000 ticks of the mid (`bad_price`).
  * The position limit counts open and in-flight orders on the same side, and rejects only
    orders that would take |exposure| past the limit.
  * `flatten` is exempt from the order-size limit.
  * Malformed messages, unknown types and frames over 8 KiB are rejected with `bad_request`.
  * `client_id` is echoed when it is a string of up to 64 characters or a number.
* **Acknowledgement statuses.**
  * `partial` means some lots filled and the rest rests.
  * IOC and market orders that do not fill completely are acknowledged as `cancelled`,
    followed by a `cancelled` message with the remaining quantity.
  * A crossing post-only order is rejected with `post_only_would_cross` when it reaches the
    book. Fills follow their acknowledgement.
* **Extra ticks.** One is sent right after `hello`, after each control command, about once a
  second while waiting or paused, and once with `state: "ended"` just before `end`.
* **Connections.** Dropping the WebSocket pauses a running session, and reconnecting resumes
  it; an explicit pause survives a reconnect. A newer connection replaces the old one, which
  is closed with code 4000.
* **Leaderboard.** Only sessions that ran to completion or were ended by the player, with at
  least one fill, are ranked.
* **Report.**
  * Values with no data are 0; `bot` is null when the bot is off.
  * `fair_value`, `mid` and `account_path` are sampled every simulated second. Position is
    in lots and P&L in currency.
  * A fill's `markout_5s` is the mid move in ticks per lot, in the player's favour, from just
    before the fill to five seconds later. It is null when the session ended first.

### History and replay

When a session whose clock ran ends, for any reason, its record is written to
`<data_dir>/arena/history/<id>.json`. The 100 most recent records are kept. A record holds:
* the configuration (scenario, seed, length, bot, player);
* every client message handled before the end, with the session time at which it was handled;
* the end time and reason;
* the headline result;
* a 64-bit FNV-1a fingerprint of the outcome: the player's fills, both accounts, the clock and
  the end reason.

The engine's market depends only on the seed and these stamped messages, so the session can
be rebuilt exactly. The replay starts a fresh engine and advances it to each message's time.
It applies the message, except pause, resume and speed controls, which move no simulated
time. It then runs to the recorded end time and compares the fingerprints.

#### `GET /api/arena/history`
`{"sessions": [{"id", "ended_at", "player", "scenario", "seed", "duration_s", "bot",
"forked_from" | null, "forked_at" | null, "end_t",
"reason": "completed|player|deleted|abandoned|shutdown", "ranked", "pnl", "fills",
"markout_5s", "bot_pnl" | null, "actions", "replayable", "desk_version"}]}`, newest first.
`actions` counts the recorded messages. `replayable` is false when more than 20,000 arrived,
because the journal is then incomplete.

#### `GET /api/arena/history/:id`
One entry of the list (404 when unknown).

#### `GET /api/arena/history/:id/replay`
```json
{"id": "3f9c2a7be104", "verified": true, "digest": "8689efbfb0e8ce49",
 "recorded_digest": "8689efbfb0e8ce49", "recorded_with": "0.1.0", "replayed_with": "0.1.0",
 "config": {"scenario", "seed", "duration_s", "tick_size", "...", "bot", "player"},
 "ended_at": "2026-12-31T12:04:41Z", "end": {"t": 60, "reason": "completed"},
 "actions": {"recorded": 13, "applied": 13}, "compute_ms": 3.1,
 "report": {"...": "the end report"},
 "depth": {"t": [0, 1, "..."], "bids": [[[price, qty], "..."], "..."],
           "asks": [["..."]], "own": [[["buy", price, qty], "..."], "..."]}}
```
* `verified` is true when the replay's fingerprint equals the recorded one. If not, the record
  was made by a build whose market behaves differently, and the replay shows what the same
  orders do in this build.
* `depth` holds the top five levels of each side and the player's resting orders at every
  1-second sample, aligned with `report.mid.t`.
* An incomplete journal gives 409. A 300-second session with 430 actions rebuilds in under
  20 ms, and an hour with 5,100 actions in under 200 ms (731 KB of JSON). Records take about
  90 bytes per action.

#### `DELETE /api/arena/history/:id`
Forgets the record and returns 204. Leaderboard entries stay.
