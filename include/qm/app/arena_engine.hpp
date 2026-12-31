#pragma once
// The Arena game engine: one simulated market, one player account and an
// optional market-making bot, driven in simulated time. Single-threaded and
// deterministic; ArenaSession adds locking, connections and the wall clock.
//
// Market. A sim::MarketSimulator configured per scenario runs warmup_s of
// background flow before the session clock starts at t = 0, so the book has
// its stationary shape. Session time is simulator time minus the warmup.
//
// Orders. Player and bot orders rest in the simulator's own L3 book, exactly
// as the backtester injects strategy orders: they carry distinct owner tags
// (background 0, player 1, bot 2) and id ranges above the background ids,
// every fill and cancel is observed through sim::BookObserver, and after
// each injected action the simulator re-arms its state-dependent clocks
// (MarketSimulator::on_external_event). Queue position, partial fills,
// fills of resting orders by background flow and trades between the player
// and the bot are therefore all exact. Self-trade prevention cancels a
// resting order that an order of the same owner would hit.
//
// Clock. advance(dt) processes, in time order, background events, actions
// whose arrival time has come (requests are stamped with the current
// session time plus latency_s), bot decisions, markout read-outs and 1-second
// samples. The simulator is only ever driven by step(), never by a clock
// jump, so the market's evolution does not depend on how advance() calls
// are chunked: the seed and the player's actions (with their stamps)
// determine the session.
//
// Player messages (docs/DESK_API.md, "Arena"). Pre-trade checks happen when
// a request is received and produce an immediate `reject`:
//   bad_request    malformed JSON, unknown type, bad side, kind or qty type
//   session_ended  any request after the end
//   order_size     qty < 1 or > max_order_qty
//   bad_price      limit price missing, not an integer, out of the band, or
//                  more than kPriceCollar ticks from the mid
//   open_orders    a resting-capable order (limit, post_only) while
//                  max_open_orders such orders are pending or resting
//   position_limit |position + open same-side qty + qty| > max_position and
//                  larger than |position| (orders that reduce exposure pass)
//   unknown_order  cancel of an id that is not open
// At arrival the venue may still reject: post_only_would_cross, or
// unknown_order for a cancel that lost the race with a fill. An accepted
// order gets an `ack` whose status is resting (rested, nothing filled),
// partial (some filled; the rest rests, or for market/ioc was cancelled),
// filled, or cancelled (market/ioc that found nothing), followed by its
// `fill` messages and, for a market/ioc remainder, a `cancelled`. Fills of
// resting orders arrive as `fill` with maker liquidity. `flatten` cancels
// every working order at arrival and sends a market order for the position
// at that moment; it is exempt from the size and position checks.
//
// Accounting. Cash and P&L are in ticks x lots internally and reported in
// currency (x tick_size x lot_shares). Fills earn maker_rebate_ticks or pay
// taker_fee_ticks per lot. P&L is marked to the mid (the last two-sided mid
// when the book is one-sided). Edge is side x (pre-fill mid - price) per
// lot; the markout at horizon h is side x (mid(t + h) - pre-fill mid) per
// lot, quantity-weighted over fills whose window completed before the end.
// Hence P&L = edge + post-fill moves - fees, which the insights use. Edge,
// maker share and markouts are 0 when they have no data.
//
// The fundamental is never sent before the `end` report.
//
// Journal and replay. Every client message handled before the end is kept
// with the session time at which it was handled. Because the market depends
// only on the seed and on those stamped messages, a new engine with the same
// configuration reproduces the session exactly. It is driven with
// advance_to(t) and handle(text) for each entry, then advanced to the end
// time (arena_replay.hpp). pause, resume and speed controls move no simulated
// time and are skipped on replay. digest() fingerprints the outcome, so a
// replay can prove it matched the recording.

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "qm/app/arena_bot.hpp"
#include "qm/lob/snapshot.hpp"
#include "qm/net/json.hpp"
#include "qm/sim/market_simulator.hpp"

namespace qm::app {

enum class ArenaScenario : std::uint8_t { Calm, Normal, Volatile, News };
enum class ArenaState : std::uint8_t { Waiting, Running, Paused, Ended };
/// Why a session ended; only Completed and Player sessions are ranked.
enum class EndReason : std::uint8_t { Completed, Player, Deleted, Abandoned, Shutdown };

std::optional<ArenaScenario> parse_scenario(std::string_view s) noexcept;
const char* scenario_name(ArenaScenario s) noexcept;
const char* state_name(ArenaState s) noexcept;
const char* end_reason_name(EndReason r) noexcept;

/// Simulator configuration of a scenario (seed included).
///   calm:     fundamental vol 0.6 ticks/sqrt(s), half the informed intensity
///   normal:   the library defaults
///   volatile: vol 2.0, informed intensity 5, more and larger market orders
///   news:     normal plus fundamental jumps of 3-8 ticks, one per minute on average
sim::MarketSimConfig scenario_config(ArenaScenario s, std::uint64_t seed);

/// Bot model for a scenario: calibrated once per process on a fixed-seed
/// calibration session and cached (thread-safe).
std::shared_ptr<const ArenaBotModel> scenario_bot_model(ArenaScenario s);

struct ArenaLimits {
  Qty max_position = 100;
  Qty max_order_qty = 50;
  int max_open_orders = 20;
};

struct ArenaConfig {
  ArenaScenario scenario = ArenaScenario::Normal;
  std::uint64_t seed = 1;
  double duration_s = 300.0;  // simulated seconds
  double speed = 1.0;         // simulated seconds per wall second
  bool bot = true;
  std::string player = "anon";
  double tick_size = 0.01;
  double lot_shares = 100.0;
  double maker_rebate_ticks = 0.2;
  double taker_fee_ticks = 0.3;
  double latency_s = 0.05;
  double warmup_s = 60.0;
  ArenaLimits limits;
  ArenaBotParams bot_params;
  /// A fork continues a recorded session from `forked_at`: the market and the
  /// player's state up to then are rebuilt from that record's journal. Empty
  /// for a fresh session. Forks are never ranked.
  std::string forked_from;
  double forked_at = 0.0;
};

/// Summary of an ended session (leaderboard input).
struct ArenaResult {
  std::string player;
  double t = 0.0;  // session time at the end
  ArenaScenario scenario = ArenaScenario::Normal;
  std::uint64_t seed = 0;
  double pnl = 0.0;  // currency
  std::size_t fills = 0;
  double markout_5s = 0.0;  // ticks per lot
  EndReason reason = EndReason::Completed;
  bool forked = false;
  /// Completed or ended by the player, with at least one fill, and not a fork.
  bool ranked() const noexcept {
    return (reason == EndReason::Completed || reason == EndReason::Player) && fills > 0 && !forked;
  }
};

class ArenaEngine final : private sim::BookObserver {
 public:
  /// Serialized JSON messages for the client, in order.
  using Outbox = std::vector<std::string>;

  static constexpr std::uint32_t kPlayerOwner = 1;
  static constexpr std::uint32_t kBotOwner = 2;
  static constexpr OrderId kPlayerIdBase = OrderId{1} << 62;
  static constexpr OrderId kBotIdBase = OrderId{1} << 61;
  static constexpr Price kPriceCollar = 1000;        // ticks from the mid
  static constexpr std::size_t kMaxTapePerTick = 200;  // trades kept between ticks
  static constexpr std::size_t kMaxFillRecords = 2000;
  static constexpr std::size_t kMaxMessageBytes = 8192;
  static constexpr std::size_t kMaxPendingActions = 256;  // player requests in flight
  static constexpr double kMarkoutHorizons[3] = {1.0, 5.0, 30.0};
  static constexpr std::size_t kMaxJournal = 20000;  // messages; a longer session is not replayable

  /// A handled client message and the session time at which it was handled.
  struct JournalEntry {
    double t = 0.0;
    std::string text;
  };
  /// One 1-second sample of the book (top levels) and the player's resting
  /// orders, recorded only after record_depth(true).
  struct DepthSample {
    double t = 0.0;
    std::vector<lob::BookLevel> bids, asks;
    struct Own {
      Side side;
      Price price;
      Qty qty;  // still resting
    };
    std::vector<Own> own;
  };

  explicit ArenaEngine(const ArenaConfig& cfg);
  ~ArenaEngine() override;
  ArenaEngine(const ArenaEngine&) = delete;
  ArenaEngine& operator=(const ArenaEngine&) = delete;

  /// Waiting or paused -> running.
  void start();
  void pause();
  /// Runs the clock by `sim_dt` simulated seconds when running (clamped to the
  /// duration); ends the session with Completed at the duration. Same as
  /// advance_to(t() + sim_dt).
  void advance(double sim_dt, Outbox& out);
  /// Runs the clock to session time T when running (clamped to [t(),
  /// duration]); the replay driver, which needs the recorded times exactly.
  void advance_to(double T, Outbox& out);
  /// One client message (text frame).
  void handle(std::string_view text, Outbox& out);
  /// Ends the session now: rejects actions still in flight, builds the report
  /// and appends the `end` message. No-op once ended.
  void end(EndReason why, Outbox& out);

  /// Serialized `tick` (book, trades since the previous tick, account, bot);
  /// once ended, always the closing tick.
  std::string tick_message();
  /// Serialized `hello`.
  std::string hello_message(std::string_view session_id) const;
  /// Serialized `end` (only once ended).
  std::string end_message() const;
  /// `config` object of the create response and of `hello`.
  net::Json config_json() const;

  ArenaState state() const noexcept { return state_; }
  double t() const noexcept { return t_; }
  double speed() const noexcept { return speed_; }
  void set_speed(double s) noexcept { speed_ = s; }
  double remaining() const noexcept;
  const ArenaConfig& config() const noexcept { return cfg_; }
  /// The `report` object once ended, null before.
  const net::Json& report() const noexcept { return report_; }
  ArenaResult result() const;
  std::optional<EndReason> end_reason() const noexcept { return end_reason_; }

  /// Messages handled before the end, oldest first (at most kMaxJournal).
  const std::vector<JournalEntry>& journal() const noexcept { return journal_; }
  /// False when more than kMaxJournal messages arrived: the journal is then
  /// incomplete and the session cannot be replayed.
  bool journal_complete() const noexcept { return !journal_overflow_; }
  /// 64-bit FNV-1a fingerprint of the session's outcome: every recorded player
  /// fill (time, side, price, quantity, liquidity), both accounts, the clock
  /// and the end reason. Equal digests mean a replay matched the recording.
  std::uint64_t digest() const;
  /// Capture the book's top levels and the player's resting orders in every
  /// 1-second sample (replays only; live sessions do not need it). Call it
  /// before the clock first moves: the t = 0 sample taken at construction is
  /// then captured from the unchanged book.
  void record_depth(bool on);
  const std::vector<DepthSample>& depth_samples() const noexcept { return depth_; }

  // Read-only views, mainly for tests.
  Qty position() const noexcept { return player_.position; }
  double pnl() const;  // currency, marked to the mid
  double bot_pnl() const;
  /// Markout at horizon index h (0: 1 s, 1: 5 s, 2: 30 s), ticks per lot; 0 without data.
  double markout(std::size_t h) const noexcept { return markout_of(player_, h); }
  double bot_markout(std::size_t h) const noexcept { return markout_of(bot_acct_, h); }
  std::size_t bot_fills() const noexcept { return bot_acct_.fills; }
  std::size_t open_orders() const noexcept { return orders_.size(); }
  std::uint64_t jumps() const noexcept { return jumps_; }
  double max_jump() const noexcept { return max_jump_; }
  const sim::MarketSimulator* simulator() const noexcept { return sim_.get(); }

 private:
  enum class Kind : std::uint8_t { Limit, Market, Ioc, PostOnly };
  enum class ActionType : std::uint8_t { PlayerNew, PlayerCancel, PlayerCancelAll, PlayerFlatten, BotNew, BotCancel };

  struct PlayerOrder {
    std::uint64_t id = 0;
    net::Json client_id;
    Side side = Side::Buy;
    Kind kind = Kind::Limit;
    Price price = 0;
    Qty qty = 0;
    Qty filled = 0;
    bool live = false;  // resting in the book
  };
  struct Action {
    double arrival;
    ActionType type;
    OrderId id;  // player public id, or bot book id
    Side side;
    Price price;
    Qty qty;
    net::Json client_id;
  };
  /// Fill statistics of one participant, in ticks x lots.
  struct Account {
    Qty position = 0;
    double cash = 0.0;  // includes fees and rebates
    double fees = 0.0;  // net, positive = paid
    double rebates = 0.0, taker_fees = 0.0;
    Qty volume = 0, maker_volume = 0;
    std::size_t fills = 0;
    double edge = 0.0;  // sum side * (pre-fill mid - price) * qty
    Qty max_abs_position = 0;
    double peak = 0.0, max_drawdown = 0.0;
    double markout_sum[3] = {0, 0, 0};
    double markout_qty[3] = {0, 0, 0};
    double value(double mid) const { return cash + static_cast<double>(position) * mid; }
  };
  struct PendingMarkout {
    double due;
    Account* account;
    int sign;
    double mid_pre;
    Qty qty;
    std::size_t fill;  // index into fills_, or kNoFill
  };
  static constexpr std::size_t kNoFill = static_cast<std::size_t>(-1);
  struct FillRecord {
    double t;
    Side side;
    Price price;
    Qty qty;
    bool maker;
    double markout[3];  // ticks per lot at each horizon; NaN until the window completes
  };
  struct TapeEntry {
    double t;
    int side;
    Price price;
    Qty qty;
    OrderId taker;
  };

  // sim::BookObserver
  void on_trade(const lob::Trade& tr) override;
  void on_cancel(const lob::Order& o, Qty cancelled) override;

  // message handling
  void handle_order(const net::Json& m, const net::Json& client_id, Outbox& out);
  void handle_cancel(const net::Json& m, const net::Json& client_id, Outbox& out);
  void handle_control(const net::Json& m, const net::Json& client_id, Outbox& out);
  void reject(const net::Json& client_id, std::string_view reason, Outbox& out) const;
  void push_action(Action a);

  // event loop
  void run_until(double T, Outbox& out);
  void process_action(const Action& a, Outbox& out);
  void submit_player(PlayerOrder& o, double arrival, Outbox& out);
  void bot_decide(double t);
  void sample(double t);
  void flush_aggressor();
  void after_event();
  void record_fill(Account& acc, Side side, Price price, Qty qty, bool maker);
  void finish(EndReason why, Outbox& out);
  net::Json build_report() const;
  std::vector<std::string> build_insights() const;

  double sim_time(double session_t) const noexcept { return session_t + cfg_.warmup_s; }
  /// Two-sided mid, or the last one when the book is one-sided.
  double mark_mid() const noexcept;
  double scale() const noexcept { return cfg_.tick_size * cfg_.lot_shares; }
  static double markout_of(const Account& a, std::size_t h) noexcept {
    return h < 3 && a.markout_qty[h] > 0 ? a.markout_sum[h] / a.markout_qty[h] : 0.0;
  }
  Qty open_qty(Side s) const;
  int open_resting_capable() const;
  net::Json account_json(const Account& a, double mid) const;

  ArenaConfig cfg_;
  ArenaState state_ = ArenaState::Waiting;
  double t_ = 0.0;
  double speed_ = 1.0;
  std::unique_ptr<sim::MarketSimulator> sim_;
  std::unique_ptr<ArenaBot> bot_;
  std::optional<EndReason> end_reason_;
  net::Json report_;
  std::string final_tick_;  // the closing tick, kept once ended
  std::string end_message_;

  // player
  Account player_;
  std::map<std::uint64_t, PlayerOrder> orders_;  // pending and resting
  std::uint64_t next_order_id_ = 1;
  std::vector<FillRecord> fills_;
  std::size_t fills_dropped_ = 0;

  // bot accounting
  Account bot_acct_;

  // actions in flight, ordered by arrival (FIFO for equal times)
  std::deque<Action> actions_;
  std::size_t player_actions_ = 0;  // player entries in actions_
  std::vector<ArenaBot::Command> bot_cmds_;
  double next_bot_ = 0.0;
  std::uint64_t bot_steps_ = 0;

  // per-event context
  bool in_player_submit_ = false;   // messages go to submit_buf_ until the ack is out
  std::vector<std::string> submit_buf_;
  Outbox* event_out_ = nullptr;   // outbox of the current advance/handle call
  double event_t_ = 0.0;          // session time of the event being processed
  double pre_mid_ = 0.0;          // mid before the current aggressive event
  double agg_depth_ = -1.0;       // deepest level reached by the current aggressor
  double last_mid_ = 0.0;         // last two-sided mid

  // markouts: one FIFO per horizon (due times are increasing)
  std::deque<PendingMarkout> markouts_[3];

  // sampled paths (1 s)
  double next_sample_ = 0.0;
  std::uint64_t sample_index_ = 0;
  std::vector<double> path_t_, path_mid_, path_fv_;
  std::vector<double> path_pos_, path_pnl_, path_bot_pnl_;  // lots; currency
  bool record_depth_ = false;
  std::vector<DepthSample> depth_;

  // journal of handled messages
  std::vector<JournalEntry> journal_;
  bool journal_overflow_ = false;

  // tape between ticks
  std::deque<TapeEntry> tape_;
  std::uint64_t seq_ = 0;

  // news
  std::uint64_t jumps_ = 0;
  double max_jump_ = 0.0;
  double fv_start_ = 0.0, mid_start_ = 0.0;
};

}  // namespace qm::app
