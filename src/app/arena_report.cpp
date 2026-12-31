// End-of-session report and its plain-language insights.
//
// The insights explain the P&L through the identity used by the engine,
//   P&L = spread capture + post-fill price moves - net fees,
// where spread capture is the edge against the pre-fill mid, and then look at
// the three risks a market maker manages: adverse selection (markouts),
// inventory (peak position and drawdown) and costs (fees against rebates),
// before comparing with the bot and adding a scenario note. Thresholds are in
// ticks per lot, the unit the markouts are reported in.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "qm/app/arena_engine.hpp"

namespace qm::app {

using net::Json;

namespace {

constexpr const char* kMinus = "\xE2\x88\x92";  // U+2212

std::string group_thousands(long long v) {
  std::string digits = std::to_string(v < 0 ? -v : v);
  std::string out;
  const std::size_t n = digits.size();
  for (std::size_t i = 0; i < n; ++i) {
    out.push_back(digits[i]);
    if ((n - 1 - i) % 3 == 0 && i + 1 < n) out.push_back(',');
  }
  return out;
}

/// 1234.5 -> "1,234.50" (no sign).
std::string amount(double x) {
  const double a = std::round(std::fabs(x) * 100.0);
  const auto whole = static_cast<long long>(a / 100.0);
  const auto cents = static_cast<int>(a - static_cast<double>(whole) * 100.0);
  char buf[8];
  std::snprintf(buf, sizeof buf, ".%02d", cents);
  return group_thousands(whole) + buf;
}

/// Signed currency amount: "+1,234.50", "−45.00", "0.00".
std::string money(double x) {
  if (std::round(std::fabs(x) * 100.0) == 0.0) return "0.00";
  return std::string(x > 0 ? "+" : kMinus) + amount(x);
}

/// Signed ticks with one decimal: "+0.8", "−1.2", "0.0".
std::string ticks(double x, int decimals = 1) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.*f", decimals, std::fabs(x));
  const std::string body = buf;
  const double shown = std::strtod(buf, nullptr);
  if (shown == 0.0) return body;
  return std::string(x > 0 ? "+" : kMinus) + body;
}

std::string unsigned_ticks(double x) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.1f", std::fabs(x));
  return buf;
}

std::string percent(double x) { return std::to_string(static_cast<int>(std::lround(x * 100.0))) + "%"; }

std::string plural(long long n, const char* one, const char* many) {
  return group_thousands(n) + " " + (n == 1 || n == -1 ? one : many);
}

}  // namespace

Json ArenaEngine::build_report() const {
  const double mid = mark_mid();
  const double sc = scale();
  Json r = Json::object();
  r["pnl"] = std::round(player_.value(mid) * sc * 100.0) / 100.0;
  r["fills"] = player_.fills;
  r["volume"] = player_.volume;
  const double vol = static_cast<double>(player_.volume);
  r["maker_share"] = vol > 0 ? std::round(static_cast<double>(player_.maker_volume) / vol * 1e4) / 1e4 : 0.0;
  r["edge_ticks"] = vol > 0 ? std::round(player_.edge / vol * 1e4) / 1e4 : 0.0;
  Json mk = Json::object();
  const char* keys[3] = {"1", "5", "30"};
  for (std::size_t h = 0; h < 3; ++h)
    mk[keys[h]] = player_.markout_qty[h] > 0
                      ? std::round(player_.markout_sum[h] / player_.markout_qty[h] * 1e4) / 1e4
                      : 0.0;
  r["markouts"] = std::move(mk);
  r["max_abs_position"] = player_.max_abs_position;
  r["max_drawdown"] = std::round(player_.max_drawdown * sc * 100.0) / 100.0;
  if (cfg_.bot)
    r["bot"] = Json::object({{"pnl", std::round(bot_acct_.value(mid) * sc * 100.0) / 100.0},
                             {"fills", bot_acct_.fills}});
  else
    r["bot"] = Json();
  r["fair_value"] = Json::object({{"t", Json(path_t_)}, {"value", Json(path_fv_)}});
  r["mid"] = Json::object({{"t", Json(path_t_)}, {"value", Json(path_mid_)}});
  r["account_path"] = Json::object({{"t", Json(path_t_)},
                                    {"position", Json(path_pos_)},
                                    {"pnl", Json(path_pnl_)},
                                    {"bot_pnl", cfg_.bot ? Json(path_bot_pnl_) : Json()}});
  Json fills = Json::array();
  for (const FillRecord& f : fills_)
    fills.push_back(Json::object({{"t", std::round(f.t * 1000.0) / 1000.0},
                                  {"side", f.side == Side::Buy ? "buy" : "sell"},
                                  {"price", f.price},
                                  {"qty", f.qty},
                                  {"liquidity", f.maker ? "maker" : "taker"},
                                  {"markout_5s", std::isfinite(f.markout[1])
                                                     ? Json(std::round(f.markout[1] * 1e4) / 1e4)
                                                     : Json()}}));
  r["fills_list"] = std::move(fills);
  r["insights"] = Json(build_insights());
  return r;
}

std::vector<std::string> ArenaEngine::build_insights() const {
  const double sc = scale();
  const double mid = mark_mid();
  const double pnl = player_.value(mid) * sc;
  const double fv_end = path_fv_.empty() ? fv_start_ : path_fv_.back();
  std::vector<std::string> out;

  std::string bot_line;
  if (cfg_.bot) {
    const double bot_pnl = bot_acct_.value(mid) * sc;
    if (bot_acct_.fills == 0) {
      bot_line = "The bot did not trade this session, so there is nothing to compare against.";
    } else {
      const double diff = pnl - bot_pnl;
      const double bm = bot_acct_.markout_qty[1] > 0 ? bot_acct_.markout_sum[1] / bot_acct_.markout_qty[1] : 0.0;
      bot_line = "The bot made " + money(bot_pnl) + " on " +
                 plural(static_cast<long long>(bot_acct_.fills), "fill", "fills") +
                 " quoting around a short-term forecast from the micro-price and order flow (5-second markout " +
                 ticks(bm) + " ticks per lot); you finished " +
                 (std::round(std::fabs(diff) * 100.0) == 0.0 ? std::string("level with it.")
                                                             : amount(diff) + (diff > 0 ? " ahead of it." : " behind it."));
    }
  }

  std::string scenario_line;
  switch (cfg_.scenario) {
    case ArenaScenario::News:
      if (jumps_ > 0)
        scenario_line = "The hidden value jumped " + plural(static_cast<long long>(jumps_), "time", "times") +
                        " (largest " + unsigned_ticks(max_jump_) +
                        " ticks). Quotes left resting through a jump are filled at stale prices: when the tape "
                        "suddenly turns one-sided, pull or widen your quotes.";
      else
        scenario_line =
            "No news jump happened this time, but in this scenario the hidden value can gap 3 to 8 ticks without "
            "warning, so resting quotes carry jump risk.";
      break;
    case ArenaScenario::Volatile:
      scenario_line =
          "In the volatile scenario the hidden value moves about 2 ticks per square-root second and informed "
          "traders are more active, so quotes go stale quickly and adverse selection is the main risk.";
      break;
    case ArenaScenario::Calm:
      scenario_line =
          "The calm scenario has a slow-moving hidden value and few informed traders, so patient passive quoting "
          "is rewarded and crossing the spread rarely pays.";
      break;
    case ArenaScenario::Normal:
      break;
  }

  if (player_.fills == 0) {
    out.push_back("You did not trade, so your P&L is zero.");
    out.push_back("Over the session the mid moved " + ticks(mid - mid_start_) + " ticks and the hidden fair value " +
                  ticks(fv_end - fv_start_) + " ticks.");
    if (!bot_line.empty()) out.push_back(bot_line);
    out.push_back(
        "To start, rest a small limit order one tick inside the spread and watch what happens after it fills: if "
        "the price keeps running through your fills, quote wider or step back.");
    if (!scenario_line.empty()) out.push_back(scenario_line);
    if (out.size() < 3)
      out.push_back("Maker orders earn a rebate of " + unsigned_ticks(cfg_.maker_rebate_ticks) +
                    " ticks per lot; market orders pay " + unsigned_ticks(cfg_.taker_fee_ticks) + ".");
    if (out.size() > 6) out.resize(6);
    return out;
  }

  // 1. Where the P&L came from.
  const double spread_cash = player_.edge * sc;
  const double fee_cash = -player_.fees * sc;
  const double moves_cash = pnl - spread_cash - fee_cash;
  out.push_back("You finished at " + money(pnl) + " from " +
                plural(static_cast<long long>(player_.fills), "fill", "fills") + " (" +
                plural(player_.volume, "lot", "lots") + "): spread capture " + money(spread_cash) +
                ", fees and rebates " + money(fee_cash) + ", and price moves after your fills " + money(moves_cash) +
                ".");

  // 2. Adverse selection.
  const double vol = static_cast<double>(player_.volume);
  const double maker_share = vol > 0 ? static_cast<double>(player_.maker_volume) / vol : 0.0;
  int h = player_.markout_qty[1] > 0 ? 1 : (player_.markout_qty[0] > 0 ? 0 : -1);
  if (h < 0) {
    out.push_back(
        "Your fills came too close to the end for their markouts to complete, so adverse selection could not be "
        "measured.");
  } else {
    const auto hs = static_cast<std::size_t>(h);
    const double m = player_.markout_sum[hs] / player_.markout_qty[hs];
    const std::string label = h == 1 ? "5-second" : "1-second";
    std::string line;
    if (m <= -0.25) {
      line = maker_share >= 0.5
                 ? "Your fills were followed by adverse moves: the " + label + " markout was " + ticks(m) +
                       " ticks per lot. Informed traders were picking off your quotes; quote wider or lean with the "
                       "order-book imbalance."
                 : "Prices kept moving against you after your fills: the " + label + " markout was " + ticks(m) +
                       " ticks per lot. Your aggressive orders arrived after the move had happened; wait for the "
                       "imbalance to confirm a direction, or trade passively.";
    } else if (m >= 0.25) {
      const double edge = vol > 0 ? player_.edge / vol : 0.0;
      const double fee = vol > 0 ? player_.fees / vol : 0.0;
      if (edge < 0 && edge + m - fee < 0) {
        line = "Prices moved your way after your fills (" + label + " markout " + ticks(m) +
               " ticks per lot), but crossing the spread cost " + unsigned_ticks(-edge) + " ticks per lot plus " +
               unsigned_ticks(fee) + " in fees, so the signal did not pay for its execution.";
      } else {
        line = "Prices moved your way after your fills: the " + label + " markout was " + ticks(m) +
               " ticks per lot, so you traded ahead of the next move instead of being picked off.";
      }
    } else {
      line = "Prices barely moved after your fills (" + label + " markout " + ticks(m) +
             " ticks per lot), so adverse selection cost you little and the result came down to spread, fees and "
             "inventory.";
    }
    out.push_back(line);
  }

  // 3. Inventory risk.
  const Qty peak = player_.max_abs_position;
  const double dd = player_.max_drawdown * sc;
  if (peak >= 40 || (peak >= 20 && dd > 0.5 * std::fabs(pnl) && dd > 0)) {
    out.push_back("Your position reached " + plural(peak, "lot", "lots") + ", where each tick is worth " +
                  amount(static_cast<double>(peak) * sc) + ", and your marked P&L fell " + amount(dd) +
                  " below its peak. Skew your quotes away from your position or flatten earlier to cap inventory "
                  "risk.");
  } else {
    out.push_back("You kept inventory small (at most " + plural(peak, "lot", "lots") +
                  "), which limited your exposure to price swings; your largest drawdown was " + amount(dd) + ".");
  }

  // 4. Fees against rebates.
  const Qty maker_lots = player_.maker_volume, taker_lots = player_.volume - player_.maker_volume;
  const double rebates = player_.rebates * sc, fees = player_.taker_fees * sc;
  if (taker_lots == 0) {
    out.push_back("All " + plural(player_.volume, "lot was", "lots were") + " passive and earned " + amount(rebates) +
                  " in maker rebates: resting limit orders are paid to provide liquidity.");
  } else if (maker_lots == 0) {
    out.push_back("All " + plural(player_.volume, "lot", "lots") + " crossed the spread and paid " + amount(fees) +
                  " in taker fees; each aggressive lot costs the " + unsigned_ticks(cfg_.taker_fee_ticks) +
                  "-tick fee plus half the spread, so rest limit orders when you are not in a hurry.");
  } else {
    out.push_back("You earned " + amount(rebates) + " in rebates on " + plural(maker_lots, "passive lot", "passive lots") +
                  " and paid " + amount(fees) + " in fees on " + plural(taker_lots, "aggressive lot", "aggressive lots") +
                  " (maker share " + percent(maker_share) + ").");
  }

  // 5. The bot, 6. the scenario.
  if (!bot_line.empty()) out.push_back(bot_line);
  if (!scenario_line.empty()) out.push_back(scenario_line);
  if (out.size() > 6) out.resize(6);
  return out;
}

}  // namespace qm::app
