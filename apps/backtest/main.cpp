// Backtest CLI driver over the unified SimRunner + ExchangeSimulator stack.
// Supports single-strategy backtests, --compare-all strategy sweeps,
// --walk-forward K chronological out-of-sample validation, and perp funding overrides.

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "historical_feeder.h"
#include "quicktrade/app/sim_runner.h"
#include "quicktrade/config/config.h"
#include "quicktrade/core/clock.h"
#include "quicktrade/log/logger.h"

namespace {

void usage() {
  std::cout <<
      "usage: quicktrade_backtest (--strategy NAME [--params PATH] | --compare-all) --data CSV\n"
      "                           [--config PATH] [--journal PATH] [--walk-forward K]\n"
      "                           [--funding-ppm N] [--funding-interval-s S]\n"
      "                           [--close-at-end] [--out PATH]\n"
      "       quicktrade_backtest --gen-sample TICKS OUT.csv\n"
      "\n"
      "  --strategy NAME        Built-in strategy (adaptive, momentum, range_mr, donchian, ma_cross)\n"
      "  --params PATH          Optional strategy YAML params override\n"
      "  --compare-all          Run and rank all configured strategies on the same dataset\n"
      "  --walk-forward K       Split data into K chronological OOS folds and evaluate each fold\n"
      "  --data CSV             Historical tick CSV (ts_ns,base,mark_price; single or multi-asset)\n"
      "  --config PATH          Runtime config YAML (default: config/runtime.yaml)\n"
      "  --funding-ppm N        Override perp funding rate in ppm/interval (100 ppm = 1 bp)\n"
      "  --funding-interval-s S Override funding accrual interval in seconds (default: 3600)\n"
      "  --close-at-end         Mark-to-market close remaining positions at final tick\n"
      "  --out PATH             Explicit JSON report output path (default: logs/backtest_<ts>.json)\n"
      "  --gen-sample N OUT     Write deterministic synthetic CSV ticks\n";
}

nlohmann::json summary_to_json(const quicktrade::app::SimRunner::Summary& s) {
  return {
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
      {"net_return_pct", s.net_return_pct()},
      {"low_equity_micro", s.low_equity_micro},
      {"high_water_mark_micro", s.high_water_mark_micro},
      {"max_drawdown_micro", s.max_drawdown_micro},
      {"max_drawdown_pct", s.max_drawdown_pct()},
      {"total_fees_micro", s.total_fees_micro},
      {"total_funding_micro", s.total_funding_micro},
      {"gross_profit_micro", s.gross_profit_micro},
      {"gross_loss_micro", s.gross_loss_micro},
      {"profit_factor", s.profit_factor()},
      {"avg_win_usd", s.avg_win_usd()},
      {"avg_loss_usd", s.avg_loss_usd()},
      {"payoff_ratio", s.payoff_ratio()},
      {"expectancy_usd", s.expectancy_usd()},
      {"return_to_dd", s.return_to_dd()},
      {"sharpe_per_trade", s.sharpe_per_trade()},
      {"sortino_per_trade", s.sortino_per_trade()},
  };
}

nlohmann::json wf_to_json(const quicktrade::app::SimRunner::WalkForwardSummary& wf) {
  nlohmann::json fold_arr = nlohmann::json::array();
  for (std::size_t i = 0; i < wf.folds.size(); ++i) {
    auto fj = summary_to_json(wf.folds[i]);
    fj["fold"] = static_cast<int>(i + 1);
    fold_arr.push_back(std::move(fj));
  }
  return {
      {"strategy", wf.strategy},
      {"folds_requested", wf.folds_requested},
      {"folds_survived", wf.folds_survived},
      {"profitable_folds", wf.profitable_folds},
      {"survival_rate", wf.survival_rate()},
      {"consistency_rate", wf.consistency_rate()},
      {"total_net_pnl_micro", wf.total_net_pnl_micro},
      {"total_net_pnl_usd",
       static_cast<double>(wf.total_net_pnl_micro) / quicktrade::core::kMicroPerUnit},
      {"worst_fold_dd_micro", wf.worst_fold_dd_micro},
      {"worst_fold_dd_usd",
       static_cast<double>(wf.worst_fold_dd_micro) / quicktrade::core::kMicroPerUnit},
      {"total_funding_micro", wf.total_funding_micro},
      {"total_closes", wf.total_closes},
      {"avg_profit_factor", wf.avg_profit_factor},
      {"folds", std::move(fold_arr)},
  };
}

std::string fmt_usd(quicktrade::core::Money m, bool sign = false) {
  char buf[40];
  const double v = static_cast<double>(m) / quicktrade::core::kMicroPerUnit;
  if (sign) std::snprintf(buf, sizeof(buf), "%+.2f", v);
  else std::snprintf(buf, sizeof(buf), "%.2f", v);
  return buf;
}

void write_report(const nlohmann::json& report, const std::string& out_override, bool print_json) {
  quicktrade::core::SystemClock wall;
  std::string out_path = out_override;
  if (out_path.empty()) {
    std::error_code ec;
    std::filesystem::create_directories("logs", ec);
    out_path = "logs/backtest_" + std::to_string(wall.now_s()) + ".json";
  } else {
    const auto parent = std::filesystem::path(out_path).parent_path();
    if (!parent.empty()) {
      std::error_code ec;
      std::filesystem::create_directories(parent, ec);
    }
  }
  std::ofstream out(out_path);
  const std::string dumped = report.dump(2);
  out << dumped;
  if (print_json) std::cout << dumped << "\n";
  std::cout << "report -> " << out_path << "\n";
}

}  // namespace

int main(int argc, char** argv) {
  std::string strategy_name, params_path, data_path, out_path;
  std::string config_path = "config/runtime.yaml";
  std::string journal_path = ":memory:";
  bool compare_all = false;
  bool close_at_end = false;
  int walk_forward_folds = 0;
  std::optional<int> funding_ppm;
  std::optional<int> funding_interval_s;
  long long gen_ticks = 0;
  std::string gen_out;

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--strategy" && i + 1 < argc) strategy_name = argv[++i];
    else if (a == "--params" && i + 1 < argc) params_path = argv[++i];
    else if (a == "--data" && i + 1 < argc) data_path = argv[++i];
    else if (a == "--config" && i + 1 < argc) config_path = argv[++i];
    else if (a == "--journal" && i + 1 < argc) journal_path = argv[++i];
    else if (a == "--compare-all") compare_all = true;
    else if (a == "--close-at-end") close_at_end = true;
    else if (a == "--walk-forward" && i + 1 < argc) walk_forward_folds = std::stoi(argv[++i]);
    else if (a == "--funding-ppm" && i + 1 < argc) funding_ppm = std::stoi(argv[++i]);
    else if (a == "--funding-interval-s" && i + 1 < argc) funding_interval_s = std::stoi(argv[++i]);
    else if (a == "--out" && i + 1 < argc) out_path = argv[++i];
    else if (a == "--gen-sample" && i + 2 < argc) {
      gen_ticks = std::stoll(argv[++i]);
      gen_out = argv[++i];
    } else if (a == "--help" || a == "-h") {
      usage();
      return 0;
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

  if ((!compare_all && strategy_name.empty()) || data_path.empty()) {
    usage();
    return 2;
  }

  auto cfg = quicktrade::config::load(config_path);
  quicktrade::log::init(cfg.paths.log_path);

  quicktrade::backtest::HistoricalFeeder feeder;
  if (!feeder.load(data_path)) {
    std::cerr << "failed to load " << data_path << "\n";
    return 1;
  }

  if (compare_all) {
    struct Row {
      std::string name;
      quicktrade::app::SimRunner::Summary full;
      std::optional<quicktrade::app::SimRunner::WalkForwardSummary> wf;
      std::string error;
    };
    const std::size_t n_strats = cfg.strategies.size();
    std::vector<Row> rows(n_strats);

    auto run_strategy_idx = [&](std::size_t idx) {
      const auto& entry = cfg.strategies[idx];
      quicktrade::app::SimRunner::Config rc{
          .strategy_name = entry.name,
          .params_path = entry.params_path,
          .journal_path = ":memory:",
          .funding_interval_s = funding_interval_s,
          .funding_rate_ppm = funding_ppm,
          .close_at_end = true,
          .parallel_walk_forward = false,
      };
      quicktrade::app::SimRunner runner(cfg, rc);
      bool ok = false;
      Row r;
      r.name = entry.name;
      r.full = runner.run_ticks(feeder.ticks(), &ok);
      if (!ok) {
        r.error = "failed to load strategy " + entry.name;
        rows[idx] = std::move(r);
        return;
      }
      if (walk_forward_folds >= 2) {
        bool wf_ok = false;
        r.wf = runner.run_walk_forward(feeder.ticks(), walk_forward_folds, &wf_ok);
        if (!wf_ok) {
          r.error = "walk-forward failed for strategy " + entry.name;
          rows[idx] = std::move(r);
          return;
        }
      }
      rows[idx] = std::move(r);
    };

    if (feeder.size() >= 50'000 && n_strats >= 2) {
      const unsigned hw = std::max(1u, std::min(4u, std::thread::hardware_concurrency()));
      const unsigned n_threads = std::min<unsigned>(static_cast<unsigned>(n_strats), hw);
      std::atomic<std::size_t> next_idx{0};
      std::vector<std::thread> workers;
      workers.reserve(n_threads);
      for (unsigned t = 0; t < n_threads; ++t) {
        workers.emplace_back([&]() {
          while (true) {
            const std::size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
            if (idx >= n_strats) break;
            run_strategy_idx(idx);
          }
        });
      }
      for (auto& w : workers) w.join();
    } else {
      for (std::size_t i = 0; i < n_strats; ++i) {
        run_strategy_idx(i);
      }
    }

    for (const auto& r : rows) {
      if (!r.error.empty()) {
        std::cerr << r.error << "\n";
        return 1;
      }
    }

    // Rank: survival first, then return-to-DD, then net PnL (stable for deterministic ties).
    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
      if (a.full.kill_switch_tripped != b.full.kill_switch_tripped) {
        return !a.full.kill_switch_tripped;
      }
      if (a.full.return_to_dd() != b.full.return_to_dd()) {
        return a.full.return_to_dd() > b.full.return_to_dd();
      }
      return a.full.net_pnl_micro() > b.full.net_pnl_micro();
    });

    std::cout << "\n=== QuickTrade Strategy Comparison (" << feeder.size() << " ticks | "
              << data_path << ") ===\n";
    std::printf("%-18s %9s %8s %7s %6s %6s %7s %7s %8s %8s\n",
                "strategy", "net_pnl", "max_dd", "ret/dd", "PF", "win%",
                "trades", "sharpe", "funding", "status");
    std::cout << std::string(96, '-') << "\n";
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& r : rows) {
      std::printf("%-18s %9s %8s %7.2f %6.2f %5.0f%% %7d %7.2f %8s %8s\n",
                  r.full.strategy.c_str(),
                  fmt_usd(r.full.net_pnl_micro(), true).c_str(),
                  fmt_usd(r.full.max_drawdown_micro).c_str(),
                  r.full.return_to_dd(),
                  r.full.profit_factor(),
                  r.full.win_rate() * 100.0,
                  r.full.closes,
                  r.full.sharpe_per_trade(),
                  fmt_usd(r.full.total_funding_micro, true).c_str(),
                  r.full.kill_switch_tripped ? "HALTED" : "LIVE");
      auto item = summary_to_json(r.full);
      if (r.wf.has_value()) {
        item["walk_forward"] = wf_to_json(*r.wf);
      }
      arr.push_back(std::move(item));
    }

    if (walk_forward_folds >= 2) {
      std::cout << "\n=== Walk-Forward Out-of-Sample (" << walk_forward_folds
                << " folds) ===\n";
      std::printf("%-18s %9s %9s %10s %10s %7s %8s\n",
                  "strategy", "survived", "prof_fld", "wf_pnl", "worst_dd", "avg_PF", "closes");
      std::cout << std::string(78, '-') << "\n";
      for (const auto& r : rows) {
        const auto& wf = *r.wf;
        std::printf("%-18s %4d/%-4d %4d/%-4d %10s %10s %7.2f %8d\n",
                    wf.strategy.c_str(),
                    wf.folds_survived, static_cast<int>(wf.folds.size()),
                    wf.profitable_folds, static_cast<int>(wf.folds.size()),
                    fmt_usd(wf.total_net_pnl_micro, true).c_str(),
                    fmt_usd(wf.worst_fold_dd_micro).c_str(),
                    wf.avg_profit_factor,
                    wf.total_closes);
      }
    }
    std::cout << "\n";

    nlohmann::json report = {
        {"mode", "compare_all"},
        {"data", data_path},
        {"ticks", feeder.size()},
        {"walk_forward_folds", walk_forward_folds},
        {"funding_rate_ppm", funding_ppm.value_or(cfg.limits.funding_rate_ppm)},
        {"results", std::move(arr)},
    };
    write_report(report, out_path, /*print_json=*/false);
    return 0;
  }

  // Single-strategy mode (with optional --walk-forward K).
  if (params_path.empty()) {
    for (const auto& e : cfg.strategies) {
      if (e.name == strategy_name ||
          (strategy_name == "donchian" && e.name == "donchian_breakout")) {
        params_path = e.params_path;
        break;
      }
    }
  }

  quicktrade::app::SimRunner::Config rc{
      .strategy_name = strategy_name,
      .params_path = params_path,
      .journal_path = journal_path,
      .funding_interval_s = funding_interval_s,
      .funding_rate_ppm = funding_ppm,
      .close_at_end = close_at_end || (walk_forward_folds >= 2),
  };
  quicktrade::app::SimRunner runner(std::move(cfg), std::move(rc));

  bool ok = false;
  const auto s = runner.run_ticks(feeder.ticks(), &ok);
  if (!ok) {
    std::cerr << "failed to load strategy " << strategy_name << "\n";
    return 1;
  }

  nlohmann::json report = summary_to_json(s);
  if (walk_forward_folds >= 2) {
    bool wf_ok = false;
    const auto wf = runner.run_walk_forward(feeder.ticks(), walk_forward_folds, &wf_ok);
    if (!wf_ok) {
      std::cerr << "walk-forward failed for strategy " << strategy_name << "\n";
      return 1;
    }
    report["walk_forward"] = wf_to_json(wf);
  }

  write_report(report, out_path, /*print_json=*/true);
  return s.kill_switch_tripped ? 1 : 0;
}
