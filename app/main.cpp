#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <string>

#include "propr/app/sim_runner.h"
#include "propr/config/config.h"
#include "propr/core/clock.h"
#include "propr/core/ulid.h"
#include "propr/log/logger.h"
#include "propr/schemas/sign.h"
#include "propr/strategy/market_snapshot.h"

namespace {

void usage() {
  std::cout <<
      "usage: propr_agent [--config PATH] [--sim] [--bench] [--ticks N] [--seed S]\n"
      "                   [--strategy NAME] [--params PATH] [--journal PATH]\n"
      "                   [--gen-sample TICKS OUT.csv]\n"
      "\n"
      "  --config PATH            YAML config file (default: config/runtime.yaml)\n"
      "  --sim                    Run offline simulator session (default mode)\n"
      "  --bench                  Run hot-path microbenchmarks + 100k-tick throughput\n"
      "  --ticks N                Synthetic ticks (default: 2000; 30s logical step)\n"
      "  --seed S                 Seed for synthetic market & simulator RNG\n"
      "  --strategy NAME          Built-in strategy (adaptive, range_mr, momentum, donchian, ma_cross)\n"
      "  --params PATH            Strategy YAML params override\n"
      "  --journal PATH           SQLite journal path (default: :memory:)\n"
      "  --gen-sample TICKS PATH  Generate deterministic synthetic CSV data\n";
}

int run_benchmarks(const propr::config::RuntimeConfig& cfg) {
  using Clock = std::chrono::steady_clock;
  std::cout << std::fixed << std::setprecision(1);

  // 1. PriceRing push + O(1) prefix-sum SMA/ATR/ER
  {
    constexpr int N = 1'000'000;
    propr::strategy::PriceRing ring(500);
    volatile std::int64_t sink = 0;
    const auto t0 = Clock::now();
    for (int i = 0; i < N; ++i) {
      ring.push(60'000'000'000LL + (i & 1023) * 1000LL);
      if (i >= 201) {
        sink += ring.sum_last(50) + ring.sum_last(200) + ring.abs_diff_sum_last(100);
      }
    }
    const double ns = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
    (void)sink;
    std::cout << "PriceRing push+SMA50+SMA200+ATR100 : " << (ns / N) << " ns/tick\n";
  }

  // 2. ULID batch + canonical HMAC sign + verify
  {
    constexpr int N = 50'000;
    propr::core::Ulid ulid{42};
    propr::schemas::v1::OrderCommandV1 cmd;
    cmd.asset_base = "BTC";
    cmd.entry_side = "buy";
    cmd.position_side = "long";
    cmd.quantity_nano = 1'000'000;
    cmd.entry_limit_price_micro = 60'000'000'000LL;
    cmd.stop_trigger_price_micro = 59'500'000'000LL;
    cmd.tp_price_micro = 61'000'000'000LL;
    int verified = 0;
    const auto t0 = Clock::now();
    for (int i = 0; i < N; ++i) {
      std::string ids[5];
      ulid.next_batch(ids, 5);
      cmd.command_uuid = std::move(ids[0]);
      cmd.order_group_id = std::move(ids[1]);
      cmd.entry_intent_id = std::move(ids[2]);
      cmd.stop_intent_id = std::move(ids[3]);
      cmd.tp_intent_id = std::move(ids[4]);
      auto signed_cmd = propr::schemas::sign(cmd, "bench-secret");
      verified += propr::schemas::verify(signed_cmd, "bench-secret") ? 1 : 0;
    }
    const double ns = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
    std::cout << "ULID(x5) + HMAC sign + verify      : " << (ns / N)
              << " ns/order (ok=" << verified << ")\n";
  }

  // 3. Full end-to-end 100k-tick pipeline per strategy (RiskEngine + HMAC + SQLite + Sim)
  auto ticks = propr::app::SimRunner::make_synthetic_ticks(100'000, 7);
  for (const auto& s : cfg.strategies) {
    const auto t0 = Clock::now();
    propr::app::SimRunner runner(
        cfg, {.strategy_name = s.name,
              .params_path = s.params_path,
              .journal_path = ":memory:",
              .close_at_end = true});
    const auto sum = runner.run_ticks(ticks);
    const double ms =
        static_cast<double>(
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count()) /
        1000.0;
    const double tps = (100'000.0 / ms) * 1000.0;
    std::cout << "100k ticks [" << std::left << std::setw(17) << s.name << "] : "
              << std::right << std::setw(6) << ms << " ms  ("
              << std::setw(9) << (tps / 1e6) << " M ticks/s, "
              << (ms * 1e6 / 100'000.0) << " ns/tick, trades=" << sum.intents_approved
              << ")\n";
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  std::string config_path = "config/runtime.yaml";
  std::string strategy_override, params_override;
  std::string journal_path = ":memory:";
  bool bench = false;
  int sim_ticks = 2000;
  std::uint64_t sim_seed = 42;
  long long gen_ticks = 0;
  std::string gen_out;

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--config" && i + 1 < argc) {
      config_path = argv[++i];
    } else if (a == "--sim") {
      // default offline mode
    } else if (a == "--bench") {
      bench = true;
    } else if (a == "--ticks" && i + 1 < argc) {
      sim_ticks = std::stoi(argv[++i]);
    } else if (a == "--seed" && i + 1 < argc) {
      sim_seed = std::stoull(argv[++i]);
    } else if (a == "--strategy" && i + 1 < argc) {
      strategy_override = argv[++i];
    } else if (a == "--params" && i + 1 < argc) {
      params_override = argv[++i];
    } else if (a == "--journal" && i + 1 < argc) {
      journal_path = argv[++i];
    } else if (a == "--gen-sample" && i + 2 < argc) {
      gen_ticks = std::stoll(argv[++i]);
      gen_out = argv[++i];
    } else if (a == "--help" || a == "-h") {
      usage();
      return 0;
    }
  }

  if (gen_ticks > 0) {
    if (!propr::app::SimRunner::write_sample_csv(gen_ticks, sim_seed, gen_out)) {
      std::cerr << "failed to write sample CSV: " << gen_out << "\n";
      return 1;
    }
    std::cout << "wrote " << gen_ticks << " ticks -> " << gen_out << "\n";
    return 0;
  }

  propr::config::RuntimeConfig cfg;
  try {
    cfg = propr::config::load(config_path);
  } catch (const std::exception& e) {
    std::cerr << "config error: " << e.what() << "\n";
    return 2;
  }

  propr::log::init(cfg.paths.log_path);
  if (bench) return run_benchmarks(cfg);

  propr::app::SimRunner::Config rc{
      .ticks = sim_ticks,
      .seed = sim_seed,
      .strategy_name = strategy_override,
      .params_path = params_override,
      .journal_path = journal_path,
  };
  propr::app::SimRunner runner(std::move(cfg), std::move(rc));
  return runner.run();
}
