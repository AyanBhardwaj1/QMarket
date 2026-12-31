#pragma once
// Workspace: the datasets and portfolios a QMarket Desk user works with, and
// their persistence in a folder the user controls.
//
//   <dir>/datasets/<id>.json     imported datasets
//   <dir>/portfolios/<id>.json   saved portfolios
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

#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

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
  std::string created_at;
  std::string updated_at;
};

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
  /// share counts and negative cash.
  Portfolio create_portfolio(Portfolio p);
  /// Replaces name, dataset, holdings and cash; nullopt when the id is unknown.
  std::optional<Portfolio> update_portfolio(std::string_view id, Portfolio p);
  bool remove_portfolio(std::string_view id);

  /// Problems met while loading the folder (unreadable or invalid files).
  std::vector<std::string> load_warnings() const;

 private:
  void load_datasets();
  void load_portfolios();
  std::string new_id_locked(bool for_dataset);
  void check_portfolio_locked(const Portfolio& p) const;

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

/// {"id","name","dataset","holdings","cash","value","as_of","updated_at",
/// "created_at"}; value and as_of are priced from `priced_by` (null without it).
net::Json portfolio_json(const Portfolio& p, const Dataset* priced_by);
/// Inverse of portfolio_json for stored files; throws std::invalid_argument.
Portfolio portfolio_from_json(const net::Json& j);

}  // namespace qm::app
