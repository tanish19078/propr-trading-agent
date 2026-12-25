#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "quicktrade/config/config.h"
#include "quicktrade/core/types.h"
#include "quicktrade/schemas/v1.h"

namespace quicktrade::app {

// Unified offline engine session: drives the full pipeline
// (Strategy -> RiskEngine signed OrderCommandV1 -> OrderManager HMAC/TTL/Journal ->
// ExchangeSimulator with brackets + fees + slippage) over either synthetic ticks
// or historical CSV tick series.
class SimRunner {
 public:
  struct Config {
    int ticks{2000};
    std::uint64_t seed{42};
    std::string strategy_name;  // empty = first enabled entry in RuntimeConfig
    std::string params_path;
    std::string journal_path{":memory:"};
    std::vector<std::string> assets;  // empty = {"BTC"}
    int taker_fee_bps{8};
    int slippage_bps{5};
    std::optional<int> funding_interval_s;  // defaults to cfg_.limits.funding_interval_s
    std::optional<int> funding_rate_ppm;    // defaults to cfg_.limits.funding_rate_ppm
    bool close_at_end{false};
    bool parallel_walk_forward{true};       // parallelizes memory-backed walk-forward folds
  };

  struct Summary {
    std::string strategy;
    std::size_t ticks{0};
    std::size_t intents_emitted{0};
    std::size_t intents_approved{0};
    std::size_t intents_rejected{0};
    int fills{0};
    int rejections{0};
    int closes{0};
    int wins{0};
    int losses{0};
    int max_consecutive_losses{0};
    int stops_hit{0};
    int tps_hit{0};
    int breakeven_moves{0};
    int trail_updates{0};
    int daily_resets{0};
    std::string final_state;
    bool kill_switch_tripped{false};
    std::string kill_reason;
    core::Money initial_equity_micro{0};
    core::Money final_balance_micro{0};
    core::Money final_equity_micro{0};
    core::Money low_equity_micro{0};
    core::Money high_water_mark_micro{0};
    core::Money max_drawdown_micro{0};
    core::Money total_fees_micro{0};
    core::Money total_funding_micro{0};
    core::Money gross_profit_micro{0};
    core::Money gross_loss_micro{0};
    double trade_pnl_mean_usd{0.0};
    double trade_pnl_stdev_usd{0.0};
    double trade_downside_stdev_usd{0.0};

    core::Money net_pnl_micro() const noexcept {
      return final_equity_micro - initial_equity_micro;
    }
    double net_return_pct() const noexcept {
      return initial_equity_micro > 0
                 ? (static_cast<double>(net_pnl_micro()) * 100.0) /
                       static_cast<double>(initial_equity_micro)
                 : 0.0;
    }
    double max_drawdown_pct() const noexcept {
      return initial_equity_micro > 0
                 ? (static_cast<double>(max_drawdown_micro) * 100.0) /
                       static_cast<double>(initial_equity_micro)
                 : 0.0;
    }
    double sharpe_per_trade() const noexcept {
      return (closes >= 2 && trade_pnl_stdev_usd > 1e-9)
                 ? (trade_pnl_mean_usd / trade_pnl_stdev_usd)
                 : 0.0;
    }
    double sortino_per_trade() const noexcept {
      return (closes >= 2 && trade_downside_stdev_usd > 1e-9)
                 ? (trade_pnl_mean_usd / trade_downside_stdev_usd)
                 : 0.0;
    }
    double win_rate() const noexcept {
      return closes > 0 ? static_cast<double>(wins) / static_cast<double>(closes) : 0.0;
    }
    double avg_win_usd() const noexcept {
      return wins > 0
                 ? static_cast<double>(gross_profit_micro) /
                       (static_cast<double>(wins) * core::kMicroPerUnit)
                 : 0.0;
    }
    double avg_loss_usd() const noexcept {
      return losses > 0
                 ? static_cast<double>(gross_loss_micro) /
                       (static_cast<double>(losses) * core::kMicroPerUnit)
                 : 0.0;
    }
    double payoff_ratio() const noexcept {
      const double al = avg_loss_usd();
      return al > 0.0 ? avg_win_usd() / al : 0.0;
    }
    double expectancy_usd() const noexcept {
      return closes > 0
                 ? static_cast<double>(net_pnl_micro()) /
                       (static_cast<double>(closes) * core::kMicroPerUnit)
                 : 0.0;
    }
    double return_to_dd() const noexcept {
      return max_drawdown_micro > 0
                 ? static_cast<double>(net_pnl_micro()) /
                       static_cast<double>(max_drawdown_micro)
                 : 0.0;
    }
    double profit_factor() const noexcept {
      if (gross_loss_micro <= 0) return gross_profit_micro > 0 ? 99.0 : 0.0;
      return static_cast<double>(gross_profit_micro) /
             static_cast<double>(gross_loss_micro);
    }
  };

  struct WalkForwardSummary {
    std::string strategy;
    int folds_requested{0};
    int folds_survived{0};
    int profitable_folds{0};
    core::Money total_net_pnl_micro{0};
    core::Money worst_fold_dd_micro{0};
    core::Money total_funding_micro{0};
    int total_closes{0};
    double avg_profit_factor{0.0};
    std::vector<Summary> folds;

    double survival_rate() const noexcept {
      return !folds.empty() ? static_cast<double>(folds_survived) / static_cast<double>(folds.size())
                            : 0.0;
    }
    double consistency_rate() const noexcept {
      return !folds.empty()
                 ? static_cast<double>(profitable_folds) / static_cast<double>(folds.size())
                 : 0.0;
    }
  };

  SimRunner(config::RuntimeConfig cfg, Config rc);

  // Run synthetic seeded session and print summary. Returns 0 on survival, 1 on trip/error.
  int run();

  // Execute over an explicit tick sequence and return structured metrics.
  Summary run_ticks(std::span<const schemas::v1::TickV1> ticks, bool* ok_out = nullptr);

  // Split a chronological tick sequence into K non-overlapping out-of-sample folds
  // and run the full strategy + risk + simulator pipeline independently on each fold.
  WalkForwardSummary run_walk_forward(std::span<const schemas::v1::TickV1> ticks,
                                      int folds,
                                      bool* ok_out = nullptr);

  // Generate a deterministic synthetic tick series.
  static std::vector<schemas::v1::TickV1> make_synthetic_ticks(
      int ticks, std::uint64_t seed, core::Nanos step_ns = 30LL * 1'000'000'000LL);

  // Generate an interleaved deterministic multi-asset tick series (e.g. BTC, ETH, SOL).
  static std::vector<schemas::v1::TickV1> make_multi_asset_ticks(
      int ticks_per_asset, std::uint64_t seed, const std::vector<std::string>& assets,
      core::Nanos step_ns = 30LL * 1'000'000'000LL);

  // Split comma-separated asset list (e.g. "BTC,ETH,SOL") into deduplicated uppercase symbols.
  static std::vector<std::string> parse_asset_list(std::string_view csv);

  // Write deterministic synthetic CSV (ts_ns,base,mark_price).
  static bool write_sample_csv(long long ticks, std::uint64_t seed,
                               const std::string& out_path);

 private:
  config::RuntimeConfig cfg_;
  Config rc_;
};

}  // namespace quicktrade::app
