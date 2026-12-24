// Backtest CLI driver over the unified SimRunner + ExchangeSimulator stack.

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "historical_feeder.h"
#include "quicktrade/app/sim_runner.h"
#include "quicktrade/config/config.h"
#include "quicktrade/core/clock.h"
#include "quicktrade/log/logger.h"

int main(int argc, char** argv) {
  std::string strategy_name, params_path, data_path;
  std::string config_path = "config/runtime.yaml";
  std::string journal_path = ":memory:";
  long long gen_ticks = 0;
  std::string gen_out;

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--strategy" && i + 1 < argc) strategy_name = argv[++i];
    else if (a == "--params" && i + 1 < argc) params_path = argv[++i];
    else if (a == "--data" && i + 1 < argc) data_path = argv[++i];
    else if (a == "--config" && i + 1 < argc) config_path = argv[++i];
    else if (a == "--journal" && i + 1 < argc) journal_path = argv[++i];
    else if (a == "--gen-sample" && i + 2 < argc) {
      gen_ticks = std::stoll(argv[++i]);
      gen_out = argv[++i];
    }
  }

  if (gen_ticks > 0) {
    const auto parent = std::filesystem::path(gen_out).parent_path();
    if (!parent.empty()) {
      std::error_code ec;
      std::filesystem::create_directories(parent, ec);
    }
    if (!quicktrade::app::SimRunner::write_sample_csv(gen_ticks, 0, gen_out)) {
      std::cerr << "failed to write " << gen_out << "\n";
      return 1;
    }
    std::cout << "wrote " << gen_ticks << " ticks -> " << gen_out << "\n";
    return 0;
  }

  if (strategy_name.empty() || data_path.empty()) {
    std::cerr << "usage: quicktrade_backtest --strategy NAME --params PATH --data CSV "
                 "[--config PATH] [--journal PATH]\n";
    return 2;
  }

  auto cfg = quicktrade::config::load(config_path);
  quicktrade::log::init(cfg.paths.log_path);

  quicktrade::backtest::HistoricalFeeder feeder;
  if (!feeder.load(data_path)) {
    std::cerr << "failed to load " << data_path << "\n";
    return 1;
  }

  quicktrade::app::SimRunner runner(
      std::move(cfg),
      {.strategy_name = strategy_name,
       .params_path = params_path,
       .journal_path = journal_path});
  bool ok = false;
  const auto s = runner.run_ticks(feeder.ticks(), &ok);
  if (!ok) {
    std::cerr << "failed to load strategy " << strategy_name << "\n";
    return 1;
  }

  nlohmann::json report = {
      {"strategy", s.strategy},
      {"ticks", s.ticks},
      {"intents_emitted", s.intents_emitted},
      {"intents_approved", s.intents_approved},
      {"intents_rejected", s.intents_rejected},
      {"stops_hit", s.stops_hit},
      {"tps_hit", s.tps_hit},
      {"breakeven_moves", s.breakeven_moves},
      {"trail_updates", s.trail_updates},
      {"closes", s.closes},
      {"wins", s.wins},
      {"losses", s.losses},
      {"max_consecutive_losses", s.max_consecutive_losses},
      {"win_rate", s.win_rate()},
      {"daily_resets", s.daily_resets},
      {"halted_by_kill_switch", s.kill_switch_tripped},
      {"final_balance_micro", s.final_balance_micro},
      {"final_equity_micro", s.final_equity_micro},
      {"net_pnl_micro", s.net_pnl_micro()},
      {"low_equity_micro", s.low_equity_micro},
      {"high_water_mark_micro", s.high_water_mark_micro},
      {"max_drawdown_micro", s.max_drawdown_micro},
      {"total_fees_micro", s.total_fees_micro},
      {"gross_profit_micro", s.gross_profit_micro},
      {"gross_loss_micro", s.gross_loss_micro},
      {"profit_factor", s.profit_factor()},
      {"avg_win_usd", s.avg_win_usd()},
      {"avg_loss_usd", s.avg_loss_usd()},
      {"payoff_ratio", s.payoff_ratio()},
      {"expectancy_usd", s.expectancy_usd()},
      {"return_to_dd", s.return_to_dd()},
  };

  quicktrade::core::SystemClock wall;
  std::error_code ec;
  std::filesystem::create_directories("logs", ec);
  const std::string out_path = "logs/backtest_" + std::to_string(wall.now_s()) + ".json";
  std::ofstream out(out_path);
  const std::string dumped = report.dump(2);
  out << dumped;
  std::cout << dumped << "\nreport -> " << out_path << "\n";
  return 0;
}
