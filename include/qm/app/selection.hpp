#pragma once
// Portfolio selection, shared by every analytics request. A request names
// its portfolio in one of three ways:
//
//   {"portfolio": "<id>"}                                    a saved portfolio
//   {"dataset": "<id>", "holdings": [{"symbol", "shares"}], "cash": 0}
//                                                            shares priced at the last date
//   {"dataset": "<id>", "weights": {"X": 0.6, "Y": 0.4}}     value-free; optional
//                                                            "cash_weight" in [0, 1)
//
// Weights are normalised to sum to one over the risky assets; the cash share
// of total value is kept separately and earns nothing.

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "qm/app/workspace.hpp"
#include "qm/math/linalg.hpp"
#include "qm/net/json.hpp"

namespace qm::app {

struct PortfolioSelection {
  std::shared_ptr<const Dataset> dataset;
  std::string portfolio_id;         // set for a saved portfolio
  std::string name;                 // the saved portfolio's name, else empty
  std::vector<std::size_t> assets;  // dataset indices of the positions (non-zero weight)
  std::vector<double> weights;      // risky weights over `assets`, summing to 1
  std::vector<double> shares;       // share counts over `assets` (holdings only)
  double cash_weight = 0.0;         // cash / total value
  double cash = 0.0;                // currency (holdings only)
  std::optional<double> value;      // total value; nullopt for a weights selection

  std::vector<std::string> symbols() const;
  /// Weights of the whole portfolio, (1 - cash_weight) * weights.
  std::vector<double> total_weights() const;
  /// Daily simple returns of the whole portfolio held at constant weights,
  /// for the returns ending on dates [first + 1, n_obs).
  std::vector<double> daily_returns(std::size_t first = 0) const;
};

/// Reads the selection from `req` (or from the member object at `parent` for
/// error messages). Throws ApiError: 400 for malformed fields, 404 for an
/// unknown portfolio or dataset, 422 for unknown symbols, negative shares or
/// weights that sum to zero.
PortfolioSelection select_portfolio(const net::Json& req, const Workspace& ws, std::string_view parent = {});

/// The dataset with this id, or ApiError 404 naming `field`.
std::shared_ptr<const Dataset> require_dataset(const Workspace& ws, const std::string& id, std::string_view field);

/// Parses a "holdings" array against `ds`: 400 for wrong types, 422 for unknown
/// or duplicate symbols and negative or non-finite share counts.
std::vector<Holding> parse_holdings(const net::Json& holdings, const Dataset& ds, std::string_view path);

/// Asset indices for `symbols` (all assets when empty): 422 for unknown or
/// duplicate symbols.
std::vector<std::size_t> resolve_symbols(const Dataset& ds, const std::vector<std::string>& symbols,
                                         std::string_view path);

/// Simple returns of the given assets: row t is the return from date
/// first + t to first + t + 1, for `count` rows.
math::Matrix asset_returns(const Dataset& ds, const std::vector<std::size_t>& assets, std::size_t first,
                           std::size_t count);

}  // namespace qm::app
