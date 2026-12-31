#pragma once
// Workspace: the datasets and portfolios a QMarket Desk user works with, and
// their persistence in a folder the user controls.
//
//   <dir>/datasets/<id>.json     imported datasets
//   <dir>/portfolios/<id>.json   saved portfolios (with their transaction ledgers)
//   <dir>/workspace.json         marker written on first open
//
// The demo universe is regenerated deterministically at every start and never
// written to disk; the demo portfolio is created (and persisted) only on the
// first open of a folder, so a user who deletes it does not get it back.
//
// * Datasets are immutable once published and handed out as
//   shared_ptr<const Dataset>: an analytics request keeps a consistent snapshot
//   even if the dataset is deleted while it runs.
// * Every public member is thread-safe. One std::shared_mutex guards the
//   in-memory maps; readers run concurrently, writers serialise.
// * Every file write is atomic: the bytes go to a fresh temporary file in the
//   same directory, are fsync'ed, and the file is renamed over the target, so
//   a crash leaves either the old or the new version, never a torn file.
// * Mutating members validate their input against the current state under the
//   write lock and report failures as net::ApiError (404 unknown id, 409
//   conflict, 422 semantic error), ready for the HTTP layer.
// * A portfolio may keep a transaction ledger (qm/app/ledger.hpp). Its
//   holdings and cash are then whatever replaying the ledger leaves, derived on
//   every write and again on load (the stored holdings are only a copy for
//   people reading the file); they cannot be set by hand. The ledger is kept
//   in replay order (by date, then as entered) with ids t1, t2, ... unique
//   within the portfolio. Files written before ledgers existed simply have no
//   "transactions" member and load as portfolios without one.

#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

#include "qm/app/ledger.hpp"
#include "qm/core/rng.hpp"
#include "qm/net/json.hpp"

namespace qm::app {

inline constexpr const char* kDemoDatasetId = "demo";

/// Asset classes accepted by the API.
bool is_asset_class(std::string_view s) noexcept;

struct Asset {
  std::string symbol;
  std::string name;
  std::string asset_class;  // equity | bond | commodity | real_estate | cash | other
  std::string sector;
};

/// A rectangular price panel: every asset has a price on every date.
struct Dataset {
  std::string id;
  std::string name;
  std::string source;  // "demo" or "import"
  bool synthetic = false;
  std::string created_at;
  std::vector<Asset> assets;
  std::vector<std::string> dates;           // ISO YYYY-MM-DD, strictly increasing
  std::vector<std::vector<double>> prices;  // column-major: prices[asset][t], all > 0

  std::size_t n_assets() const noexcept { return assets.size(); }
  std::size_t n_obs() const noexcept { return dates.size(); }
  std::optional<std::size_t> find(std::string_view symbol) const noexcept;
  std::vector<std::string> symbols() const;
  double last_price(std::size_t asset) const { return prices.at(asset).back(); }
  /// Throws std::invalid_argument describing the first violated invariant.
  void validate() const;
};

struct Holding {
  std::string symbol;
  double shares = 0;
};

struct Portfolio {
  std::string id;
  std::string name;
  std::string dataset;
  std::vector<Holding> holdings;
  double cash = 0;
  std::vector<Transaction> transactions;  // the ledger; empty for a portfolio without one
  std::string created_at;
  std::string updated_at;
};

/// What an update of a portfolio changes besides its name and dataset.
struct PortfolioEdit {
  bool holdings = true;       // the request gave holdings or cash
  bool transactions = false;  // the request gave a transaction list, which replaces the ledger
};

/// Names a new transaction (by its position in the request) in error messages,
/// e.g. "field 'transactions[2]'" or "line 7".
using TransactionLabel = std::function<std::string(std::size_t index)>;

class Workspace {
 public:
  /// Creates dir/{datasets,portfolios} if needed, loads what is there (files
  /// that fail to parse are skipped and listed in load_warnings()), builds the
  /// demo dataset, and on the first open of the folder saves the demo portfolio.
  explicit Workspace(std::filesystem::path dir);
  Workspace(const Workspace&) = delete;
  Workspace& operator=(const Workspace&) = delete;

  const std::filesystem::path& dir() const noexcept { return dir_; }

  // --- datasets -----------------------------------------------------------
  /// The demo dataset first, then the rest in creation order.
  std::vector<std::shared_ptr<const Dataset>> datasets() const;
  /// nullptr when the id is unknown.
  std::shared_ptr<const Dataset> dataset(std::string_view id) const;
  /// Assigns id and created_at, validates, persists and publishes `d`.
  std::shared_ptr<const Dataset> add_dataset(Dataset d);
  /// false when the id is unknown. Throws ApiError 409 for the demo dataset and
  /// for a dataset that saved portfolios still reference.
  bool remove_dataset(std::string_view id);

  // --- portfolios ---------------------------------------------------------
  /// In creation order.
  std::vector<Portfolio> portfolios() const;
  std::optional<Portfolio> portfolio(std::string_view id) const;
  /// Assigns id and timestamps. Throws ApiError 404 when the dataset is
  /// unknown, 422 for unknown or duplicate symbols, negative or non-finite
  /// share counts and negative cash. With transactions, the holdings and cash
  /// are derived from them (422 naming "transactions[k]" when they do not
  /// replay, or when holdings or cash are given too).
  Portfolio create_portfolio(Portfolio p);
  /// Replaces name and dataset, and holdings and cash or the ledger as `edit`
  /// says; nullopt when the id is unknown. Without edit.transactions the
  /// stored ledger is kept, and when there is one, edit.holdings is a 409
  /// (hand-entered holdings are refused for a ledger portfolio).
  std::optional<Portfolio> update_portfolio(std::string_view id, Portfolio p, PortfolioEdit edit = {});
  bool remove_portfolio(std::string_view id);

  // --- ledgers -------------------------------------------------------------
  /// Appends `txs` (fresh ids are assigned) to the ledger, or replaces it with
  /// `replace`, and re-derives holdings and cash. nullopt when the id is
  /// unknown. A ledger that no longer replays is a 422 naming the offending
  /// transaction: label(k) for txs[k] (default "field 'transactions[k]'"), or
  /// "transaction t<n>" for one already stored. `added`, when given, receives
  /// the ids given to txs, in their order.
  std::optional<Portfolio> add_transactions(std::string_view id, std::vector<Transaction> txs, bool replace = false,
                                            const TransactionLabel& label = {},
                                            std::vector<std::string>* added = nullptr);
  /// Removes one transaction. nullopt when the portfolio is unknown; ApiError
  /// 404 when the transaction is, 409 when the rest of the ledger no longer
  /// replays (for example, a buy that a later sell needs).
  std::optional<Portfolio> remove_transaction(std::string_view id, std::string_view tid);

  /// Problems met while loading the folder (unreadable or invalid files).
  std::vector<std::string> load_warnings() const;

 private:
  void load_datasets();
  void load_portfolios();
  std::string new_id_locked(bool for_dataset);
  std::shared_ptr<const Dataset> dataset_locked(std::string_view id) const;
  void check_portfolio_locked(const Portfolio& p) const;
  /// Replays p.transactions (when any): sorts them into replay order and sets
  /// p.holdings and p.cash. On failure throws ApiError `status` whose message
  /// names transaction k as label(k) for k >= n_stored (new ones, at k -
  /// n_stored) and as "transaction <id>" below.
  void derive_ledger_locked(Portfolio& p, std::size_t n_stored, const TransactionLabel& label,
                            int status = 422) const;

  std::filesystem::path dir_;
  mutable std::shared_mutex mu_;
  std::shared_ptr<const Dataset> demo_;
  std::map<std::string, std::shared_ptr<const Dataset>, std::less<>> datasets_;  // excludes demo
  std::map<std::string, Portfolio, std::less<>> portfolios_;
  std::vector<std::string> dataset_order_, portfolio_order_;  // creation order of the ids
  std::vector<std::string> load_warnings_;
  Rng id_rng_;
};

// --- JSON encoding (shared by the routes and the persistence layer) ---------

/// {"id","name","source","symbols","start","end","n_obs","synthetic"}
net::Json dataset_summary_json(const Dataset& d);
/// Full dataset as served by GET /api/datasets/:id.
net::Json dataset_json(const Dataset& d);
/// Inverse of dataset_json (plus "created_at"); throws std::invalid_argument.
Dataset dataset_from_json(const net::Json& j);

/// {"id","name","dataset","holdings","cash","value","as_of","transactions",
/// "updated_at","created_at"}; value and as_of are priced from `priced_by`
/// (null without it); transactions in their served form (ledger.hpp).
net::Json portfolio_json(const Portfolio& p, const Dataset* priced_by);
/// Inverse of portfolio_json for stored files; throws std::invalid_argument.
Portfolio portfolio_from_json(const net::Json& j);

}  // namespace qm::app
