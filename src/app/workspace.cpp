#include "qm/app/workspace.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <tuple>
#include <utility>

#include "qm/app/dates.hpp"
#include "qm/app/demo_data.hpp"
#include "qm/app/service_util.hpp"
#include "qm/net/http.hpp"

namespace qm::app {

namespace fs = std::filesystem;
using net::ApiError;
using net::Json;

namespace {

constexpr int kFileFormat = 1;
constexpr const char* kMarkerFile = "workspace.json";

bool valid_stored_id(std::string_view id) noexcept {
  if (id.size() < 4 || id.size() > 32) return false;
  for (char c : id)
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  return true;
}

std::string read_file(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  if (!in) throw std::runtime_error("cannot open file");
  std::ostringstream ss;
  ss << in.rdbuf();
  if (in.bad()) throw std::runtime_error("read error");
  return std::move(ss).str();
}

bool is_temp_file(const fs::path& p) {
  const std::string name = p.filename().string();
  return !name.empty() && name[0] == '.' && name.find(".tmp-") != std::string::npos;
}

std::uint64_t entropy_seed() {
  std::random_device rd;
  const std::uint64_t a = (static_cast<std::uint64_t>(rd()) << 32) ^ rd();
  const auto now = static_cast<std::uint64_t>(std::chrono::high_resolution_clock::now().time_since_epoch().count());
  return a ^ (now * 0x9e3779b97f4a7c15ULL);
}

const std::string& member_string(const Json& j, std::string_view key) {
  const Json* v = j.find(key);
  if (!v || !v->is_string()) throw std::invalid_argument("'" + std::string(key) + "' must be a string");
  return v->as_string();
}

}  // namespace

bool is_asset_class(std::string_view s) noexcept {
  return s == "equity" || s == "bond" || s == "commodity" || s == "real_estate" || s == "cash" || s == "other";
}

// ---------------------------------------------------------------------------
// Dataset
// ---------------------------------------------------------------------------

std::optional<std::size_t> Dataset::find(std::string_view symbol) const noexcept {
  for (std::size_t i = 0; i < assets.size(); ++i)
    if (assets[i].symbol == symbol) return i;
  return std::nullopt;
}

std::vector<std::string> Dataset::symbols() const {
  std::vector<std::string> s;
  s.reserve(assets.size());
  for (const Asset& a : assets) s.push_back(a.symbol);
  return s;
}

void Dataset::validate() const {
  if (assets.empty()) throw std::invalid_argument("dataset has no assets");
  if (dates.size() < 2) throw std::invalid_argument("dataset needs at least two dates");
  if (prices.size() != assets.size()) throw std::invalid_argument("one price series is required per asset");
  std::set<std::string_view> seen;
  for (const Asset& a : assets) {
    if (a.symbol.empty()) throw std::invalid_argument("empty asset symbol");
    if (!seen.insert(a.symbol).second) throw std::invalid_argument("duplicate symbol '" + a.symbol + "'");
    if (!is_asset_class(a.asset_class))
      throw std::invalid_argument("asset '" + a.symbol + "' has an unknown asset class '" + a.asset_class + "'");
  }
  std::int64_t prev = 0;
  for (std::size_t t = 0; t < dates.size(); ++t) {
    const auto d = dates::parse_iso(dates[t]);
    if (!d) throw std::invalid_argument("invalid date '" + dates[t] + "'");
    if (t > 0 && *d <= prev) throw std::invalid_argument("dates must be strictly increasing at '" + dates[t] + "'");
    prev = *d;
  }
  for (std::size_t i = 0; i < prices.size(); ++i) {
    if (prices[i].size() != dates.size())
      throw std::invalid_argument("price series of '" + assets[i].symbol + "' has the wrong length");
    for (double p : prices[i])
      if (!(std::isfinite(p) && p > 0.0))
        throw std::invalid_argument("price series of '" + assets[i].symbol + "' has a non-positive price");
  }
}

// ---------------------------------------------------------------------------
// JSON encoding
// ---------------------------------------------------------------------------

Json dataset_summary_json(const Dataset& d) {
  Json j = Json::object();
  j["id"] = d.id;
  j["name"] = d.name;
  j["source"] = d.source;
  j["symbols"] = Json(d.symbols());
  j["start"] = d.dates.empty() ? Json() : Json(d.dates.front());
  j["end"] = d.dates.empty() ? Json() : Json(d.dates.back());
  j["n_obs"] = d.n_obs();
  j["synthetic"] = d.synthetic;
  return j;
}

Json dataset_json(const Dataset& d) {
  Json j = Json::object();
  j["id"] = d.id;
  j["name"] = d.name;
  j["source"] = d.source;
  j["synthetic"] = d.synthetic;
  j["created_at"] = d.created_at;
  Json assets = Json::array();
  for (const Asset& a : d.assets) {
    Json aj = Json::object();
    aj["symbol"] = a.symbol;
    aj["name"] = a.name;
    aj["asset_class"] = a.asset_class;
    aj["sector"] = a.sector;
    assets.push_back(std::move(aj));
  }
  j["assets"] = std::move(assets);
  j["dates"] = Json(d.dates);
  Json prices = Json::object();
  for (std::size_t i = 0; i < d.assets.size(); ++i) prices[d.assets[i].symbol] = Json(d.prices[i]);
  j["prices"] = std::move(prices);
  return j;
}

Dataset dataset_from_json(const Json& j) {
  if (!j.is_object()) throw std::invalid_argument("dataset must be an object");
  Dataset d;
  d.id = member_string(j, "id");
  d.name = member_string(j, "name");
  d.source = j.string_or("source", "import");
  d.synthetic = j.bool_or("synthetic", false);
  d.created_at = j.string_or("created_at", "");
  const Json& assets = j["assets"];
  if (!assets.is_array()) throw std::invalid_argument("'assets' must be an array");
  for (const Json& a : assets.as_array()) {
    Asset as;
    as.symbol = member_string(a, "symbol");
    as.name = a.string_or("name", as.symbol);
    as.asset_class = a.string_or("asset_class", "other");
    as.sector = a.string_or("sector", "");
    d.assets.push_back(std::move(as));
  }
  d.dates = j.strings("dates");
  const Json& prices = j["prices"];
  if (!prices.is_object()) throw std::invalid_argument("'prices' must be an object");
  for (const Asset& a : d.assets) {
    if (!prices.contains(a.symbol)) throw std::invalid_argument("missing prices for '" + a.symbol + "'");
    d.prices.push_back(prices.numbers(a.symbol));
  }
  d.validate();
  return d;
}

Json portfolio_json(const Portfolio& p, const Dataset* ds) {
  Json j = Json::object();
  j["id"] = p.id;
  j["name"] = p.name;
  j["dataset"] = p.dataset;
  Json holdings = Json::array();
  double value = p.cash;
  bool priced = ds != nullptr;
  for (const Holding& h : p.holdings) {
    Json hj = Json::object();
    hj["symbol"] = h.symbol;
    hj["shares"] = h.shares;
    holdings.push_back(std::move(hj));
    if (ds) {
      const auto i = ds->find(h.symbol);
      if (i)
        value += h.shares * ds->last_price(*i);
      else
        priced = false;
    }
  }
  j["holdings"] = std::move(holdings);
  j["cash"] = p.cash;
  j["value"] = priced ? svc::num(value) : Json();
  j["as_of"] = priced && !ds->dates.empty() ? Json(ds->dates.back()) : Json();
  Json txs = Json::array();
  for (const Transaction& t : p.transactions) txs.push_back(transaction_json(t, true));
  j["transactions"] = std::move(txs);
  j["updated_at"] = p.updated_at;
  j["created_at"] = p.created_at;
  return j;
}

Portfolio portfolio_from_json(const Json& j) {
  if (!j.is_object()) throw std::invalid_argument("portfolio must be an object");
  Portfolio p;
  p.id = member_string(j, "id");
  p.name = member_string(j, "name");
  p.dataset = member_string(j, "dataset");
  p.cash = j.number_or("cash", 0.0);
  p.created_at = j.string_or("created_at", "");
  p.updated_at = j.string_or("updated_at", p.created_at);
  const Json& hs = j["holdings"];
  if (!hs.is_null() && !hs.is_array()) throw std::invalid_argument("'holdings' must be an array");
  if (hs.is_array())
    for (const Json& h : hs.as_array()) p.holdings.push_back({member_string(h, "symbol"), h.number("shares")});
  // Files written before ledgers existed have no "transactions" member.
  const Json& txs = j["transactions"];
  if (!txs.is_null() && !txs.is_array()) throw std::invalid_argument("'transactions' must be an array");
  if (txs.is_array())
    for (const Json& t : txs.as_array()) p.transactions.push_back(transaction_from_json(t));
  return p;
}

namespace {

Json stored_portfolio(const Portfolio& p) {
  Json j = Json::object();
  j["format"] = kFileFormat;
  j["id"] = p.id;
  j["name"] = p.name;
  j["dataset"] = p.dataset;
  Json holdings = Json::array();
  for (const Holding& h : p.holdings) {
    Json hj = Json::object();
    hj["symbol"] = h.symbol;
    hj["shares"] = h.shares;
    holdings.push_back(std::move(hj));
  }
  j["holdings"] = std::move(holdings);
  j["cash"] = p.cash;
  Json txs = Json::array();
  for (const Transaction& t : p.transactions) txs.push_back(transaction_json(t));
  j["transactions"] = std::move(txs);
  j["created_at"] = p.created_at;
  j["updated_at"] = p.updated_at;
  return j;
}

bool valid_tx_id(std::string_view id, unsigned long long& n) noexcept {
  if (id.size() < 2 || id.size() > 10 || id[0] != 't' || id[1] == '0') return false;
  n = 0;
  for (char c : id.substr(1)) {
    if (c < '0' || c > '9') return false;
    n = n * 10 + static_cast<unsigned long long>(c - '0');
  }
  return true;
}

/// Keeps well-formed, unique ids ("t<n>") from the first `keep` transactions
/// and gives every other transaction the next free number.
void assign_tx_ids(std::vector<Transaction>& txs, std::size_t keep) {
  std::set<std::string> used;
  std::vector<bool> ok(txs.size(), false);
  unsigned long long next = 1, n = 0;
  for (std::size_t k = 0; k < keep && k < txs.size(); ++k)
    if (valid_tx_id(txs[k].id, n) && used.insert(txs[k].id).second) {
      ok[k] = true;
      next = std::max(next, n + 1);
    }
  for (std::size_t k = 0; k < txs.size(); ++k)
    if (!ok[k]) txs[k].id = "t" + std::to_string(next++);
}

}  // namespace

// ---------------------------------------------------------------------------
// Workspace
// ---------------------------------------------------------------------------

Workspace::Workspace(fs::path dir) : dir_(fs::absolute(std::move(dir))), id_rng_(entropy_seed()) {
  fs::create_directories(dir_ / "datasets");
  fs::create_directories(dir_ / "portfolios");
  demo_ = std::make_shared<const Dataset>(make_demo_dataset());
  load_datasets();
  load_portfolios();
  const fs::path marker = dir_ / kMarkerFile;
  if (!fs::exists(marker)) {
    create_portfolio(make_demo_portfolio(*demo_));
    Json m = Json::object();
    m["format"] = kFileFormat;
    m["created_at"] = dates::utc_timestamp();
    m["app"] = "qmarket-desk";
    svc::write_file_atomic(marker, m.dump(2));
  }
}

void Workspace::load_datasets() {
  std::vector<std::shared_ptr<const Dataset>> loaded;
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(dir_ / "datasets", ec)) {
    const fs::path& p = entry.path();
    if (is_temp_file(p)) {
      fs::remove(p, ec);  // left behind by an interrupted write
      continue;
    }
    if (!entry.is_regular_file() || p.extension() != ".json") continue;
    try {
      Dataset d = dataset_from_json(Json::parse(read_file(p)));
      if (!valid_stored_id(d.id)) throw std::invalid_argument("invalid id '" + d.id + "'");
      if (p.stem().string() != d.id) throw std::invalid_argument("id '" + d.id + "' does not match the file name");
      d.source = "import";
      loaded.push_back(std::make_shared<const Dataset>(std::move(d)));
    } catch (const std::exception& e) {
      load_warnings_.push_back("datasets/" + p.filename().string() + ": skipped (" + e.what() + ")");
    }
  }
  std::sort(loaded.begin(), loaded.end(), [](const auto& a, const auto& b) {
    return std::tie(a->created_at, a->id) < std::tie(b->created_at, b->id);
  });
  for (auto& d : loaded) {
    dataset_order_.push_back(d->id);
    datasets_.emplace(d->id, std::move(d));
  }
}

void Workspace::load_portfolios() {
  std::vector<Portfolio> loaded;
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(dir_ / "portfolios", ec)) {
    const fs::path& p = entry.path();
    if (is_temp_file(p)) {
      fs::remove(p, ec);
      continue;
    }
    if (!entry.is_regular_file() || p.extension() != ".json") continue;
    try {
      Portfolio pf = portfolio_from_json(Json::parse(read_file(p)));
      if (!valid_stored_id(pf.id)) throw std::invalid_argument("invalid id '" + pf.id + "'");
      if (p.stem().string() != pf.id) throw std::invalid_argument("id '" + pf.id + "' does not match the file name");
      assign_tx_ids(pf.transactions, pf.transactions.size());
      derive_ledger_locked(pf, pf.transactions.size(), {});
      check_portfolio_locked(pf);
      loaded.push_back(std::move(pf));
    } catch (const std::exception& e) {
      load_warnings_.push_back("portfolios/" + p.filename().string() + ": skipped (" + e.what() + ")");
    }
  }
  std::sort(loaded.begin(), loaded.end(), [](const Portfolio& a, const Portfolio& b) {
    return std::tie(a.created_at, a.id) < std::tie(b.created_at, b.id);
  });
  for (auto& pf : loaded) {
    portfolio_order_.push_back(pf.id);
    portfolios_.emplace(pf.id, std::move(pf));
  }
}

std::string Workspace::new_id_locked(bool for_dataset) {
  for (;;) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "%08llx", static_cast<unsigned long long>(id_rng_.next() & 0xffffffffULL));
    const std::string id = buf;
    const bool taken = for_dataset ? datasets_.count(id) > 0 : portfolios_.count(id) > 0;
    if (!taken) return id;
  }
}

std::vector<std::shared_ptr<const Dataset>> Workspace::datasets() const {
  std::shared_lock lk(mu_);
  std::vector<std::shared_ptr<const Dataset>> out;
  out.reserve(datasets_.size() + 1);
  out.push_back(demo_);
  for (const std::string& id : dataset_order_) out.push_back(datasets_.find(id)->second);
  return out;
}

std::shared_ptr<const Dataset> Workspace::dataset(std::string_view id) const {
  if (id == kDemoDatasetId) return demo_;
  std::shared_lock lk(mu_);
  const auto it = datasets_.find(id);
  return it == datasets_.end() ? nullptr : it->second;
}

std::shared_ptr<const Dataset> Workspace::add_dataset(Dataset d) {
  d.source = "import";
  d.validate();
  std::unique_lock lk(mu_);
  d.id = new_id_locked(true);
  d.created_at = dates::utc_timestamp();
  svc::write_file_atomic(dir_ / "datasets" / (d.id + ".json"), dataset_json(d).dump());
  auto ptr = std::make_shared<const Dataset>(std::move(d));
  datasets_.emplace(ptr->id, ptr);
  dataset_order_.push_back(ptr->id);
  return ptr;
}

bool Workspace::remove_dataset(std::string_view id) {
  if (id == kDemoDatasetId) throw ApiError::conflict("the demo dataset cannot be deleted");
  std::unique_lock lk(mu_);
  const auto it = datasets_.find(id);
  if (it == datasets_.end()) return false;
  std::string users;
  for (const std::string& pid : portfolio_order_) {
    const Portfolio& p = portfolios_.find(pid)->second;
    if (p.dataset != id) continue;
    if (!users.empty()) users += ", ";
    users += "'" + p.name + "'";
  }
  if (!users.empty())
    throw ApiError::conflict("dataset '" + std::string(id) + "' is used by portfolios " + users +
                             "; delete or move them first");
  std::error_code ec;
  fs::remove(dir_ / "datasets" / (it->first + ".json"), ec);
  if (ec) throw std::runtime_error("cannot delete dataset file: " + ec.message());
  dataset_order_.erase(std::find(dataset_order_.begin(), dataset_order_.end(), it->first));
  datasets_.erase(it);
  return true;
}

std::shared_ptr<const Dataset> Workspace::dataset_locked(std::string_view id) const {
  if (id == kDemoDatasetId) return demo_;
  const auto it = datasets_.find(id);
  return it == datasets_.end() ? nullptr : it->second;
}

void Workspace::check_portfolio_locked(const Portfolio& p) const {
  if (svc::trim(p.name).empty()) throw ApiError::unprocessable("field 'name': must not be empty");
  const std::shared_ptr<const Dataset> ds = dataset_locked(p.dataset);
  if (!ds) throw ApiError::not_found("dataset '" + p.dataset + "' not found");
  if (!(std::isfinite(p.cash) && p.cash >= 0.0))
    throw ApiError::unprocessable("field 'cash': must be zero or positive");
  std::set<std::string_view> seen;
  for (std::size_t k = 0; k < p.holdings.size(); ++k) {
    const Holding& h = p.holdings[k];
    const std::string where = "field 'holdings[" + std::to_string(k) + "]";
    if (!ds->find(h.symbol))
      throw ApiError::unprocessable(where + ".symbol': unknown symbol '" + h.symbol + "' in dataset '" + ds->id + "'");
    if (!seen.insert(h.symbol).second)
      throw ApiError::unprocessable(where + ".symbol': duplicate symbol '" + h.symbol + "'");
    if (!(std::isfinite(h.shares) && h.shares >= 0.0))
      throw ApiError::unprocessable(where + ".shares': must be zero or positive");
  }
}

std::vector<Portfolio> Workspace::portfolios() const {
  std::shared_lock lk(mu_);
  std::vector<Portfolio> out;
  out.reserve(portfolio_order_.size());
  for (const std::string& id : portfolio_order_) out.push_back(portfolios_.find(id)->second);
  return out;
}

std::optional<Portfolio> Workspace::portfolio(std::string_view id) const {
  std::shared_lock lk(mu_);
  const auto it = portfolios_.find(id);
  if (it == portfolios_.end()) return std::nullopt;
  return it->second;
}

void Workspace::derive_ledger_locked(Portfolio& p, std::size_t n_stored, const TransactionLabel& label,
                                     int status) const {
  if (p.transactions.empty()) return;
  if (p.transactions.size() > kMaxTransactions)
    throw ApiError(status, status == 409 ? "conflict" : "unprocessable",
                   "a ledger holds at most " + std::to_string(kMaxTransactions) + " transactions");
  const std::shared_ptr<const Dataset> ds = dataset_locked(p.dataset);
  if (!ds) throw ApiError::not_found("dataset '" + p.dataset + "' not found");
  LedgerReplay r;
  try {
    r = replay_ledger(*ds, p.transactions);
  } catch (const LedgerError& e) {
    const std::size_t k = e.index();
    std::string msg;
    if (k < n_stored) {
      const Transaction& t = p.transactions[k];
      msg = "transaction " + t.id + " (" + describe_transaction(t) + ")" +
            (e.field().empty() ? " " + std::string(e.what()) : ": " + e.field() + ": " + e.what());
    } else {
      const std::size_t j = k - n_stored;
      msg = (label ? label(j) : "field 'transactions[" + std::to_string(j) + "]'") + ": " +
            (e.field().empty() ? std::string(e.what()) : e.field() + ": " + e.what());
    }
    throw ApiError(status, status == 409 ? "conflict" : "unprocessable", msg);
  }
  std::vector<Transaction> sorted;
  sorted.reserve(p.transactions.size());
  for (std::size_t k : r.order) sorted.push_back(std::move(p.transactions[k]));
  p.transactions = std::move(sorted);
  p.holdings.clear();
  for (std::size_t a : r.first_buy)
    if (r.shares[a] > 0.0) p.holdings.push_back({ds->assets[a].symbol, r.shares[a]});
  p.cash = std::round(r.final_cash * 1e6) / 1e6;  // drop the float dust of summing cents
}

Portfolio Workspace::create_portfolio(Portfolio p) {
  std::unique_lock lk(mu_);
  if (!p.transactions.empty()) {
    if (!p.holdings.empty() || p.cash != 0.0)
      throw ApiError::unprocessable("give either 'transactions' or 'holdings' and 'cash', not both: a ledger "
                                    "portfolio's holdings and cash come from replaying its transactions");
    assign_tx_ids(p.transactions, p.transactions.size());
    derive_ledger_locked(p, 0, {});
  }
  check_portfolio_locked(p);
  p.id = new_id_locked(false);
  p.created_at = p.updated_at = dates::utc_timestamp();
  svc::write_file_atomic(dir_ / "portfolios" / (p.id + ".json"), stored_portfolio(p).dump(2));
  portfolios_.emplace(p.id, p);
  portfolio_order_.push_back(p.id);
  return p;
}

std::optional<Portfolio> Workspace::update_portfolio(std::string_view id, Portfolio p, PortfolioEdit edit) {
  std::unique_lock lk(mu_);
  const auto it = portfolios_.find(id);
  if (it == portfolios_.end()) return std::nullopt;
  if (edit.transactions) {
    if (!p.transactions.empty() && edit.holdings)
      throw ApiError::unprocessable("give either 'transactions' or 'holdings' and 'cash', not both: a ledger "
                                    "portfolio's holdings and cash come from replaying its transactions");
    assign_tx_ids(p.transactions, p.transactions.size());
    derive_ledger_locked(p, 0, {});
  } else {
    p.transactions = it->second.transactions;
    if (!p.transactions.empty()) {
      if (edit.holdings)
        throw ApiError::conflict("portfolio '" + it->second.name +
                                 "' keeps a transaction ledger, so its holdings and cash come from replaying it and "
                                 "cannot be set by hand; add transactions instead, or send 'transactions' to replace "
                                 "the ledger");
      derive_ledger_locked(p, p.transactions.size(), {});
    }
  }
  check_portfolio_locked(p);
  p.id = it->second.id;
  p.created_at = it->second.created_at;
  p.updated_at = dates::utc_timestamp();
  svc::write_file_atomic(dir_ / "portfolios" / (p.id + ".json"), stored_portfolio(p).dump(2));
  it->second = p;
  return p;
}

std::optional<Portfolio> Workspace::add_transactions(std::string_view id, std::vector<Transaction> txs, bool replace,
                                                     const TransactionLabel& label, std::vector<std::string>* added) {
  std::unique_lock lk(mu_);
  const auto it = portfolios_.find(id);
  if (it == portfolios_.end()) return std::nullopt;
  Portfolio p = it->second;
  if (replace) p.transactions.clear();
  const std::size_t n_stored = p.transactions.size();
  if (n_stored + txs.size() > kMaxTransactions)
    throw ApiError::unprocessable("a ledger holds at most " + std::to_string(kMaxTransactions) + " transactions; this "
                                  "one has " + std::to_string(n_stored) + " and " + std::to_string(txs.size()) +
                                  " were sent");
  for (Transaction& t : txs) p.transactions.push_back(std::move(t));
  assign_tx_ids(p.transactions, n_stored);
  std::vector<std::string> ids;
  for (std::size_t k = n_stored; k < p.transactions.size(); ++k) ids.push_back(p.transactions[k].id);
  derive_ledger_locked(p, n_stored, label);
  check_portfolio_locked(p);
  p.updated_at = dates::utc_timestamp();
  svc::write_file_atomic(dir_ / "portfolios" / (p.id + ".json"), stored_portfolio(p).dump(2));
  it->second = p;
  if (added) *added = std::move(ids);
  return p;
}

std::optional<Portfolio> Workspace::remove_transaction(std::string_view id, std::string_view tid) {
  std::unique_lock lk(mu_);
  const auto it = portfolios_.find(id);
  if (it == portfolios_.end()) return std::nullopt;
  Portfolio p = it->second;
  const auto pos = std::find_if(p.transactions.begin(), p.transactions.end(),
                                [&](const Transaction& t) { return t.id == tid; });
  if (pos == p.transactions.end())
    throw ApiError::not_found("transaction '" + std::string(tid) + "' not found in portfolio '" + p.name + "'");
  const Transaction removed = *pos;
  p.transactions.erase(pos);
  if (p.transactions.empty()) {
    // Nothing left to replay: the portfolio holds what an empty ledger leaves.
    p.holdings.clear();
    p.cash = 0.0;
  } else {
    try {
      derive_ledger_locked(p, p.transactions.size(), {}, 409);
    } catch (const ApiError& e) {
      throw ApiError::conflict("cannot delete transaction " + removed.id + " (" + describe_transaction(removed) +
                               "): without it, " + e.what());
    }
  }
  check_portfolio_locked(p);
  p.updated_at = dates::utc_timestamp();
  svc::write_file_atomic(dir_ / "portfolios" / (p.id + ".json"), stored_portfolio(p).dump(2));
  it->second = p;
  return p;
}

bool Workspace::remove_portfolio(std::string_view id) {
  std::unique_lock lk(mu_);
  const auto it = portfolios_.find(id);
  if (it == portfolios_.end()) return false;
  std::error_code ec;
  fs::remove(dir_ / "portfolios" / (it->first + ".json"), ec);
  if (ec) throw std::runtime_error("cannot delete portfolio file: " + ec.message());
  portfolio_order_.erase(std::find(portfolio_order_.begin(), portfolio_order_.end(), it->first));
  portfolios_.erase(it);
  return true;
}

std::vector<std::string> Workspace::load_warnings() const {
  std::shared_lock lk(mu_);
  return load_warnings_;
}

}  // namespace qm::app
