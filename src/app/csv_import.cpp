#include "qm/app/csv_import.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <map>
#include <set>
#include <unordered_map>

#include "qm/app/dates.hpp"

namespace qm::app {

namespace {

constexpr std::string_view kBom = "\xEF\xBB\xBF";

bool is_blank(char c) noexcept { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

std::string_view trim_view(std::string_view s) noexcept {
  while (!s.empty() && is_blank(s.front())) s.remove_prefix(1);
  while (!s.empty() && is_blank(s.back())) s.remove_suffix(1);
  return s;
}

/// Lower case, '_' and '-' as spaces, runs of blanks collapsed.
std::string normalise_header(std::string_view s) {
  s = trim_view(s);
  if (s.substr(0, kBom.size()) == kBom) s.remove_prefix(kBom.size());
  std::string out;
  bool space = false;
  for (char c : s) {
    if (c == '_' || c == '-' || is_blank(c)) {
      space = !out.empty();
      continue;
    }
    if (space) out.push_back(' ');
    space = false;
    out.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
  }
  return out;
}

bool parse_uint(std::string_view s, int& out) noexcept {
  if (s.empty() || s.size() > 4) return false;
  int v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    v = v * 10 + (c - '0');
  }
  out = v;
  return true;
}

/// Splits "a<sep>b<sep>c" into exactly three parts.
bool split3(std::string_view s, char sep, std::string_view part[3]) noexcept {
  const std::size_t p1 = s.find(sep);
  if (p1 == std::string_view::npos) return false;
  const std::size_t p2 = s.find(sep, p1 + 1);
  if (p2 == std::string_view::npos || s.find(sep, p2 + 1) != std::string_view::npos) return false;
  part[0] = s.substr(0, p1);
  part[1] = s.substr(p1 + 1, p2 - p1 - 1);
  part[2] = s.substr(p2 + 1);
  return true;
}

constexpr DateFormat kFormats[] = {DateFormat::iso, DateFormat::ymd_slash, DateFormat::mdy_slash, DateFormat::dmy_slash,
                                   DateFormat::dmy_dot};

std::string pct(double x) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.0f%%", 100.0 * x);
  return buf;
}

struct Layout {
  enum Kind { wide, long_, single } kind = wide;
  std::size_t date_col = 0;
  std::size_t symbol_col = 0;
  std::size_t price_col = 0;
  std::vector<std::size_t> symbol_cols;  // wide
  std::vector<std::string> symbols;      // wide
  std::string price_name;
};

Layout detect_layout(const std::vector<std::string>& header, std::size_t max_symbols) {
  std::vector<std::string> h;
  h.reserve(header.size());
  for (const auto& f : header) h.push_back(normalise_header(f));
  auto find = [&](std::initializer_list<std::string_view> names) -> std::optional<std::size_t> {
    for (std::string_view n : names)
      for (std::size_t i = 0; i < h.size(); ++i)
        if (h[i] == n) return i;
    return std::nullopt;
  };
  Layout L;
  const auto date = find({"date", "datetime", "timestamp", "time", "day", "trade date"});
  if (!date) throw CsvImportError("the header row has no 'date' column");
  L.date_col = *date;
  const auto adj = find({"adj close", "adjclose", "adjusted close", "adj close price"});
  const auto close = find({"close", "close price", "closing price", "last"});
  const auto price = find({"price"});
  const auto symbol = find({"symbol", "ticker"});
  if (symbol) {
    L.kind = Layout::long_;
    L.symbol_col = *symbol;
    const auto p = adj ? adj : close ? close : price;
    if (!p) throw CsvImportError("a file with a 'symbol' column needs a 'close', 'adj close' or 'price' column");
    L.price_col = *p;
    L.price_name = header[*p];
    return L;
  }
  if (adj || close) {
    L.kind = Layout::single;
    L.price_col = adj ? *adj : *close;
    L.price_name = header[L.price_col];
    return L;
  }
  if (price && header.size() == 2) {
    L.kind = Layout::single;
    L.price_col = *price;
    L.price_name = header[*price];
    return L;
  }
  std::set<std::string> seen;
  for (std::size_t i = 0; i < header.size(); ++i) {
    if (i == L.date_col) continue;
    std::string sym(trim_view(header[i]));
    if (sym.empty()) throw CsvImportError("column " + std::to_string(i + 1) + " has an empty header");
    if (sym.size() > 40) throw CsvImportError("column header '" + sym.substr(0, 40) + "...' is too long for a symbol");
    if (!seen.insert(sym).second) throw CsvImportError("symbol '" + sym + "' appears in two columns");
    L.symbol_cols.push_back(i);
    L.symbols.push_back(std::move(sym));
  }
  if (L.symbols.empty()) throw CsvImportError("the header row has a date column but no price columns");
  if (L.symbols.size() > max_symbols)
    throw CsvImportError("the file has " + std::to_string(L.symbols.size()) + " symbols; at most " +
                         std::to_string(max_symbols) + " are supported");
  return L;
}

/// Picks the date format that reads the most cells; resolves month/day ambiguity.
DateFormat detect_date_format(const std::vector<std::string_view>& cells, std::vector<std::string>& warnings) {
  std::size_t counts[5] = {0, 0, 0, 0, 0};
  for (std::string_view c : cells)
    for (std::size_t f = 0; f < 5; ++f)
      if (parse_date(c, kFormats[f])) ++counts[f];
  std::size_t best = 0;
  for (std::size_t f = 1; f < 5; ++f)
    if (counts[f] > counts[best]) best = f;
  if (counts[best] == 0) {
    const std::string example = cells.empty() ? std::string() : std::string(cells.front().substr(0, 40));
    throw CsvImportError("unrecognised date format (for example '" + example +
                         "'); use YYYY-MM-DD, YYYY/MM/DD, MM/DD/YYYY, DD/MM/YYYY or DD.MM.YYYY");
  }
  const std::size_t mdy = 2, dmy = 3;
  if ((best == mdy || best == dmy) && counts[mdy] == counts[dmy]) {
    // Every slash date fits both readings: compare the typical spacing of consecutive rows.
    auto median_gap = [&](DateFormat f) {
      std::vector<double> gaps;
      std::optional<std::int64_t> prev;
      for (std::string_view c : cells) {
        const auto d = parse_date(c, f);
        if (!d) continue;
        if (prev && *d != *prev) gaps.push_back(std::fabs(static_cast<double>(*d - *prev)));
        prev = d;
      }
      if (gaps.empty()) return 0.0;
      std::nth_element(gaps.begin(), gaps.begin() + static_cast<std::ptrdiff_t>(gaps.size() / 2), gaps.end());
      return gaps[gaps.size() / 2];
    };
    const double g_mdy = median_gap(DateFormat::mdy_slash), g_dmy = median_gap(DateFormat::dmy_slash);
    if (g_dmy > 0.0 && g_mdy > 0.0 && std::max(g_mdy, g_dmy) >= 1.5 * std::min(g_mdy, g_dmy)) {
      best = g_mdy <= g_dmy ? mdy : dmy;
      warnings.push_back(std::string("dates fit both MM/DD/YYYY and DD/MM/YYYY; read as ") +
                         date_format_name(kFormats[best]) + " because consecutive rows are then about " +
                         std::to_string(static_cast<long>(std::min(g_mdy, g_dmy))) + " day(s) apart");
    } else {
      best = mdy;
      warnings.push_back("dates are ambiguous between MM/DD/YYYY and DD/MM/YYYY; assumed MM/DD/YYYY");
    }
  }
  return kFormats[best];
}

class Dropper {
 public:
  Dropper(CsvImportReport& r, std::size_t max_listed) : r_(r), max_(max_listed) {}
  void drop(std::size_t line, std::string reason) {
    ++r_.dropped_total;
    if (r_.dropped.size() < max_) r_.dropped.push_back({line, std::move(reason)});
  }

 private:
  CsvImportReport& r_;
  std::size_t max_;
};

std::string describe_cell(std::string_view sym, std::string_view cell, PriceParse status, double value) {
  std::string s(sym);
  if (status == PriceParse::missing) return s + ": missing price";
  if (status == PriceParse::invalid) return s + ": not a number ('" + std::string(cell.substr(0, 24)) + "')";
  char buf[48];
  std::snprintf(buf, sizeof buf, ": non-positive price (%g)", value);
  return s + buf;
}

}  // namespace

const char* date_format_name(DateFormat f) noexcept {
  switch (f) {
    case DateFormat::iso:
      return "YYYY-MM-DD";
    case DateFormat::ymd_slash:
      return "YYYY/MM/DD";
    case DateFormat::mdy_slash:
      return "MM/DD/YYYY";
    case DateFormat::dmy_slash:
      return "DD/MM/YYYY";
    case DateFormat::dmy_dot:
      return "DD.MM.YYYY";
  }
  return "?";
}

char detect_separator(std::string_view text) noexcept {
  if (text.substr(0, kBom.size()) == kBom) text.remove_prefix(kBom.size());
  std::size_t comma = 0, semi = 0, tab = 0;
  bool quoted = false, any = false;
  for (char c : text) {
    if (c == '"') quoted = !quoted;
    if (quoted) continue;
    if (c == '\n' || c == '\r') {
      if (any) break;
      continue;
    }
    if (!is_blank(c)) any = true;
    if (c == ',')
      ++comma;
    else if (c == ';')
      ++semi;
    else if (c == '\t')
      ++tab;
  }
  if (tab > comma && tab >= semi) return '\t';
  if (semi > comma) return ';';
  return ',';
}

std::vector<CsvRecord> split_csv(std::string_view text, char sep) {
  if (text.substr(0, kBom.size()) == kBom) text.remove_prefix(kBom.size());
  std::vector<CsvRecord> out;
  CsvRecord rec;
  std::string field;
  bool in_quotes = false, field_started = false;
  std::size_t line = 1, quote_line = 0;
  rec.line = 1;
  auto end_field = [&] {
    rec.fields.push_back(std::move(field));
    field.clear();
    field_started = false;
  };
  auto end_record = [&] {
    end_field();
    const bool blank = rec.fields.size() == 1 && trim_view(rec.fields[0]).empty();
    const bool comment = !rec.fields.empty() && !rec.fields[0].empty() && rec.fields[0][0] == '#';
    if (!blank && !comment) out.push_back(std::move(rec));
    rec = CsvRecord{};
  };
  const std::size_t n = text.size();
  for (std::size_t i = 0; i < n; ++i) {
    const char c = text[i];
    if (in_quotes) {
      if (c == '"') {
        if (i + 1 < n && text[i + 1] == '"') {
          field.push_back('"');
          ++i;
        } else {
          in_quotes = false;
        }
      } else {
        if (c == '\n' || (c == '\r' && (i + 1 >= n || text[i + 1] != '\n'))) ++line;
        field.push_back(c);
      }
      continue;
    }
    if (c == '"' && trim_view(field).empty() && !field_started) {
      in_quotes = true;
      field_started = true;
      field.clear();
      quote_line = line;
    } else if (c == sep) {
      end_field();
    } else if (c == '\n' || c == '\r') {
      if (c == '\r' && i + 1 < n && text[i + 1] == '\n') ++i;
      end_record();
      ++line;
      rec.line = line;
    } else {
      field.push_back(c);
    }
  }
  if (in_quotes) throw CsvImportError("unterminated quoted field starting on line " + std::to_string(quote_line));
  if (!field.empty() || !rec.fields.empty() || field_started) end_record();
  return out;
}

std::optional<std::int64_t> parse_date(std::string_view s, DateFormat f) noexcept {
  s = trim_view(s);
  // Drop a time of day ("2024-01-02T16:00:00Z", "01/02/2024 16:00").
  const std::size_t cut = s.find_first_of(" T");
  if (cut != std::string_view::npos) s = s.substr(0, cut);
  if (s.size() < 8 || s.size() > 10) return std::nullopt;
  std::string_view p[3];
  int a = 0, b = 0, c = 0;
  switch (f) {
    case DateFormat::iso:
    case DateFormat::ymd_slash:
      if (!split3(s, f == DateFormat::iso ? '-' : '/', p) || p[0].size() != 4) return std::nullopt;
      break;
    case DateFormat::mdy_slash:
    case DateFormat::dmy_slash:
      if (!split3(s, '/', p) || p[2].size() != 4) return std::nullopt;
      break;
    case DateFormat::dmy_dot:
      if (!split3(s, '.', p) || p[2].size() != 4) return std::nullopt;
      break;
  }
  // The year part was checked for four digits above; month and day take one or two.
  const int year_part = (f == DateFormat::iso || f == DateFormat::ymd_slash) ? 0 : 2;
  for (int k = 0; k < 3; ++k)
    if (k != year_part && (p[k].empty() || p[k].size() > 2)) return std::nullopt;
  if (!parse_uint(p[0], a) || !parse_uint(p[1], b) || !parse_uint(p[2], c)) return std::nullopt;
  int y = 0, m = 0, d = 0;
  switch (f) {
    case DateFormat::iso:
    case DateFormat::ymd_slash:
      y = a, m = b, d = c;
      break;
    case DateFormat::mdy_slash:
      m = a, d = b, y = c;
      break;
    case DateFormat::dmy_slash:
    case DateFormat::dmy_dot:
      d = a, m = b, y = c;
      break;
  }
  if (y < 1900 || y > 2200) return std::nullopt;
  if (!dates::valid(y, static_cast<unsigned>(m), static_cast<unsigned>(d))) return std::nullopt;
  return dates::from_civil(y, static_cast<unsigned>(m), static_cast<unsigned>(d));
}

PriceParse parse_price(std::string_view s, bool decimal_comma, double& out) noexcept {
  s = trim_view(s);
  if (!s.empty() && s.front() == '$') s = trim_view(s.substr(1));
  if (s.empty()) return PriceParse::missing;
  if (s.size() <= 4) {
    char low[5] = {0, 0, 0, 0, 0};
    for (std::size_t i = 0; i < s.size(); ++i)
      low[i] = (s[i] >= 'A' && s[i] <= 'Z') ? static_cast<char>(s[i] + 32) : s[i];
    const std::string_view l(low, s.size());
    if (l == "na" || l == "n/a" || l == "nan" || l == "null" || l == "none" || l == "-" || l == "." || l == "#n/a" ||
        l == "--")
      return PriceParse::missing;
  }
  if (s.size() > 48) return PriceParse::invalid;
  char buf[64];
  std::size_t n = 0;
  const std::size_t last_dot = s.rfind('.'), last_comma = s.rfind(',');
  const bool has_dot = last_dot != std::string_view::npos, has_comma = last_comma != std::string_view::npos;
  // Which character is the decimal mark: with both present the later one;
  // with only a comma, it is decimal only when the separator allows it.
  char decimal = '.';
  if (has_dot && has_comma)
    decimal = last_comma > last_dot ? ',' : '.';
  else if (has_comma)
    decimal = decimal_comma ? ',' : '\0';
  for (char c : s) {
    if (c == decimal)
      buf[n++] = '.';
    else if (c == ',' || c == '.' || c == '\'' || c == ' ')
      continue;  // grouping
    else
      buf[n++] = c;
  }
  const char* first = buf;
  if (n > 0 && buf[0] == '+') ++first;
  double v = 0.0;
  const auto res = std::from_chars(first, buf + n, v);
  if (res.ec != std::errc() || res.ptr != buf + n || !std::isfinite(v)) return PriceParse::invalid;
  out = v;
  return PriceParse::ok;
}

CsvPriceTable parse_price_csv(std::string_view text, const CsvImportOptions& opt) {
  CsvPriceTable table;
  CsvImportReport& rep = table.report;
  const char sep = detect_separator(text);
  rep.separator = sep;
  const std::vector<CsvRecord> recs = split_csv(text, sep);
  if (recs.empty()) throw CsvImportError("the file is empty");
  const Layout L = detect_layout(recs[0].fields, opt.max_symbols);
  rep.layout = L.kind == Layout::wide ? "wide" : L.kind == Layout::long_ ? "long" : "ohlcv";
  rep.rows_read = recs.size() - 1;
  if (rep.rows_read == 0) throw CsvImportError("the file has a header row but no data");

  std::vector<std::string_view> date_cells;
  date_cells.reserve(recs.size() - 1);
  for (std::size_t r = 1; r < recs.size(); ++r)
    if (L.date_col < recs[r].fields.size()) date_cells.push_back(recs[r].fields[L.date_col]);
  const DateFormat fmt = detect_date_format(date_cells, rep.warnings);
  rep.date_format = date_format_name(fmt);
  const bool decimal_comma = sep != ',';
  Dropper dropper(rep, opt.max_dropped_listed);

  // Observations per symbol: day -> (price, line). Later duplicates win.
  std::vector<std::string> symbols;
  std::unordered_map<std::string, std::size_t> sym_index;
  std::vector<std::map<std::int64_t, std::pair<double, std::size_t>>> obs;
  std::size_t duplicates = 0;
  auto symbol_slot = [&](const std::string& sym) -> std::size_t {
    const auto it = sym_index.find(sym);
    if (it != sym_index.end()) return it->second;
    if (symbols.size() >= opt.max_symbols)
      throw CsvImportError("the file has more than " + std::to_string(opt.max_symbols) + " symbols");
    sym_index.emplace(sym, symbols.size());
    symbols.push_back(sym);
    obs.emplace_back();
    return symbols.size() - 1;
  };
  auto record = [&](std::size_t s, std::int64_t day, double price, std::size_t line) {
    auto [it, inserted] = obs[s].try_emplace(day, price, line);
    if (!inserted) {
      ++duplicates;
      dropper.drop(it->second.second, "duplicate date " + dates::to_iso(day) + " for " + symbols[s] + " (kept line " +
                                          std::to_string(line) + ")");
      it->second = {price, line};
    }
  };

  std::string single_symbol;
  if (L.kind == Layout::wide) {
    for (const auto& s : L.symbols) symbol_slot(s);
  } else if (L.kind == Layout::single) {
    single_symbol = std::string(trim_view(opt.symbol));
    if (single_symbol.empty()) throw CsvImportError("a single-asset file needs a symbol");
    if (single_symbol.size() > 40) throw CsvImportError("symbol is longer than 40 characters");
    symbol_slot(single_symbol);
  }

  for (std::size_t r = 1; r < recs.size(); ++r) {
    const CsvRecord& rec = recs[r];
    const auto cell = [&](std::size_t c) -> std::string_view {
      return c < rec.fields.size() ? std::string_view(rec.fields[c]) : std::string_view();
    };
    const std::string_view dcell = cell(L.date_col);
    const auto day = parse_date(dcell, fmt);
    if (!day) {
      const std::string_view shown = trim_view(dcell).substr(0, 24);
      dropper.drop(rec.line,
                   shown.empty() ? std::string("missing date") : "unreadable date '" + std::string(shown) + "'");
      continue;
    }
    if (L.kind == Layout::wide) {
      std::string reason;
      std::size_t bad = 0;
      std::vector<double> row(L.symbols.size());
      for (std::size_t k = 0; k < L.symbols.size(); ++k) {
        const std::string_view c = cell(L.symbol_cols[k]);
        double v = 0.0;
        const PriceParse st = parse_price(c, decimal_comma, v);
        if (st != PriceParse::ok || !(v > 0.0)) {
          if (bad++ == 0) reason = describe_cell(L.symbols[k], c, st, v);
          continue;
        }
        row[k] = v;
      }
      if (bad) {
        if (bad > 1) reason += " (and " + std::to_string(bad - 1) + " more)";
        dropper.drop(rec.line, std::move(reason));
        continue;
      }
      for (std::size_t k = 0; k < row.size(); ++k) record(k, *day, row[k], rec.line);
    } else {
      std::string sym = L.kind == Layout::long_ ? std::string(trim_view(cell(L.symbol_col))) : single_symbol;
      if (sym.empty()) {
        dropper.drop(rec.line, "missing symbol");
        continue;
      }
      if (sym.size() > 40) {
        dropper.drop(rec.line, "symbol longer than 40 characters");
        continue;
      }
      const std::string_view c = cell(L.price_col);
      double v = 0.0;
      const PriceParse st = parse_price(c, decimal_comma, v);
      if (st != PriceParse::ok || !(v > 0.0)) {
        dropper.drop(rec.line, describe_cell(sym, c, st, v));
        continue;
      }
      record(symbol_slot(sym), *day, v, rec.line);
    }
  }
  if (symbols.empty() || obs[0].empty()) throw CsvImportError("no usable price rows were found");

  // Inner join: keep the days every symbol has.
  std::vector<std::int64_t> days;
  for (const auto& [day, _] : obs[0]) {
    bool all = true;
    for (std::size_t s = 1; s < obs.size() && all; ++s) all = obs[s].count(day) > 0;
    if (all) days.push_back(day);
  }
  if (obs.size() > 1) {
    std::size_t lost = 0;
    std::set<std::int64_t> kept(days.begin(), days.end());
    for (std::size_t s = 0; s < obs.size(); ++s)
      for (const auto& [day, pl] : obs[s])
        if (!kept.count(day)) {
          ++lost;
          dropper.drop(pl.second, dates::to_iso(day) + " is not available for every symbol");
        }
    if (lost)
      rep.warnings.push_back("aligning dates across symbols dropped " + std::to_string(lost) +
                             " row(s) on dates that "
                             "not every symbol has");
  }
  if (duplicates)
    rep.warnings.push_back(std::to_string(duplicates) + " duplicate date(s); the last row for each was kept");
  if (days.size() < opt.min_observations)
    throw CsvImportError("only " + std::to_string(days.size()) + " aligned observations; at least " +
                         std::to_string(opt.min_observations) + " are required");

  table.symbols = symbols;
  table.dates.reserve(days.size());
  for (std::int64_t d : days) table.dates.push_back(dates::to_iso(d));
  table.prices.assign(symbols.size(), std::vector<double>(days.size()));
  for (std::size_t s = 0; s < symbols.size(); ++s)
    for (std::size_t t = 0; t < days.size(); ++t) table.prices[s][t] = obs[s].at(days[t]).first;
  rep.rows_used = L.kind == Layout::wide ? days.size() : days.size() * symbols.size();

  // Calendar: typical spacing and unusually long gaps.
  std::vector<std::int64_t> gaps;
  for (std::size_t t = 1; t < days.size(); ++t) gaps.push_back(days[t] - days[t - 1]);
  std::vector<std::int64_t> sorted_gaps = gaps;
  std::nth_element(sorted_gaps.begin(), sorted_gaps.begin() + static_cast<std::ptrdiff_t>(sorted_gaps.size() / 2),
                   sorted_gaps.end());
  const std::int64_t median_gap = sorted_gaps[sorted_gaps.size() / 2];
  if (median_gap > 4) {
    rep.warnings.push_back("dates are typically " + std::to_string(median_gap) +
                           " days apart; the analytics assume daily prices");
  } else {
    std::size_t long_gaps = 0, worst = 0;
    for (std::size_t t = 0; t < gaps.size(); ++t)
      if (gaps[t] > 7) {
        ++long_gaps;
        if (gaps[t] > gaps[worst] || gaps[worst] <= 7) worst = t;
      }
    if (long_gaps)
      rep.warnings.push_back(std::to_string(long_gaps) +
                             " gap(s) longer than a week between consecutive dates (longest: " +
                             std::to_string(gaps[worst]) + " days, ending " + table.dates[worst + 1] + ")");
  }
  // Suspicious jumps: split or data errors more often than real moves.
  for (std::size_t s = 0; s < symbols.size(); ++s) {
    std::size_t jumps = 0;
    const auto& p = table.prices[s];
    for (std::size_t t = 1; t < p.size(); ++t)
      if (std::fabs(p[t] / p[t - 1] - 1.0) > opt.jump_threshold) ++jumps;
    if (jumps)
      rep.warnings.push_back(symbols[s] + ": " + std::to_string(jumps) + (jumps == 1 ? " daily move" : " daily moves") +
                             " above " + pct(opt.jump_threshold));
  }
  return table;
}

}  // namespace qm::app
