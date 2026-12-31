#pragma once
// Price-file import for QMarket Desk.
//
// Three layouts are recognised from the header row (case-insensitively;
// spaces, underscores and hyphens in names are equivalent):
//
//   wide   date,SYM1,SYM2,...              one column per symbol
//   long   date,symbol|ticker,close        one row per (date, symbol); the
//                                          price column is "adj close", else
//                                          "close", else "price"
//   ohlcv  date,open,high,low,close[,adj close][,volume]
//                                          one asset (also date,close or
//                                          date,adj close); "adj close" wins
//
// Parsing details:
//   * separators ',', ';' or tab, chosen from the header line; RFC 4180
//     quoting (doubled quotes, separators and line breaks inside quotes);
//     a UTF-8 byte-order mark; CRLF, LF or CR line ends; '#' comment lines;
//   * dates YYYY-MM-DD, YYYY/MM/DD, MM/DD/YYYY, DD/MM/YYYY or DD.MM.YYYY,
//     detected once per file (a trailing time of day is ignored). Slash dates
//     that fit both month-first and day-first are resolved by the spacing of
//     consecutive rows (daily data is about one day apart only in the right
//     reading) and the choice is reported as a warning;
//   * prices accept a decimal comma when the separator is not a comma, and
//     thousands separators; "NA", "N/A", "null", "-" and blanks are missing.
//
// Rows with a missing, unreadable or non-positive price are dropped, dates
// are inner-joined across symbols, and the report lists dropped rows (by
// line number), calendar gaps, and daily moves above 25%.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace qm::app {

/// The file cannot be turned into a price table (maps to HTTP 422).
class CsvImportError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

enum class DateFormat { iso, ymd_slash, mdy_slash, dmy_slash, dmy_dot };
const char* date_format_name(DateFormat f) noexcept;

struct CsvImportOptions {
  std::string symbol;                 // symbol for single-asset (OHLCV) files
  std::size_t min_observations = 60;  // aligned dates required
  std::size_t max_symbols = 100;
  double jump_threshold = 0.25;  // daily move reported as suspicious
  std::size_t max_dropped_listed = 20;
};

struct CsvDroppedRow {
  std::size_t row = 0;  // 1-based line number in the file (the header is line 1)
  std::string reason;
};

struct CsvImportReport {
  std::size_t rows_read = 0;           // data rows (header, blank and comment lines excluded)
  std::size_t rows_used = 0;           // data rows that made it into the aligned table
  std::vector<CsvDroppedRow> dropped;  // the first max_dropped_listed
  std::size_t dropped_total = 0;
  std::vector<std::string> warnings;
  std::string layout;       // "wide", "long" or "ohlcv"
  std::string date_format;  // e.g. "YYYY-MM-DD"
  char separator = ',';
};

struct CsvPriceTable {
  std::vector<std::string> symbols;
  std::vector<std::string> dates;           // ISO, strictly increasing
  std::vector<std::vector<double>> prices;  // prices[symbol][t] > 0
  CsvImportReport report;
};

/// Parses a price file. Throws CsvImportError when the layout cannot be
/// recognised or fewer than min_observations aligned dates remain.
CsvPriceTable parse_price_csv(std::string_view text, const CsvImportOptions& opt = {});

// --- building blocks, exposed for tests -------------------------------------

struct CsvRecord {
  std::size_t line = 0;  // line on which the record starts (1-based)
  std::vector<std::string> fields;
};

/// ',', ';' or '\t': the most frequent of the three outside quotes on the
/// first non-blank line (',' when none occurs).
char detect_separator(std::string_view text) noexcept;

/// Splits text into records. Blank lines and lines starting with '#' are
/// skipped; a leading byte-order mark is ignored. Throws CsvImportError on an
/// unterminated quoted field.
std::vector<CsvRecord> split_csv(std::string_view text, char sep);

/// Serial day number (days since 1970-01-01) of a date in format `f`, or
/// nullopt when it does not parse as a valid calendar date in that format.
std::optional<std::int64_t> parse_date(std::string_view s, DateFormat f) noexcept;

enum class PriceParse { ok, missing, invalid };
/// Parses a price cell; `decimal_comma` allows "12,5" to mean 12.5.
PriceParse parse_price(std::string_view s, bool decimal_comma, double& out) noexcept;

}  // namespace qm::app
