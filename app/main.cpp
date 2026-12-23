#include <cstdlib>
#include <iostream>
#include <string>

#include "propr/app/sim_runner.h"
#include "propr/config/config.h"
#include "propr/log/logger.h"

namespace {

void usage() {
  std::cout <<
      "usage: propr_agent [--config PATH] [--sim] [--ticks N] [--seed S]\n"
      "                   [--strategy NAME] [--params PATH] [--journal PATH]\n"
      "                   [--gen-sample TICKS OUT.csv]\n"
      "\n"
      "  --config PATH            YAML config file (default: config/runtime.yaml)\n"
      "  --sim                    Run offline simulator session (default mode)\n"
      "  --ticks N                Synthetic ticks (default: 2000; 30s logical step)\n"
      "  --seed S                 Seed for synthetic market & simulator RNG\n"
      "  --strategy NAME          Built-in strategy (range_mr, momentum, donchian, ma_cross)\n"
      "  --params PATH            Strategy YAML params override\n"
      "  --journal PATH           SQLite journal path (default: :memory:)\n"
      "  --gen-sample TICKS PATH  Generate deterministic synthetic CSV data\n";
}

}  // namespace

int main(int argc, char** argv) {
  std::string config_path = "config/runtime.yaml";
  std::string strategy_override, params_override;
  std::string journal_path = ":memory:";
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
