#pragma once

#include <cstdint>
#include <string>

#include "propr/config/config.h"

namespace propr::control {

// Launches LocalHttpServer + SessionController + embedded one-click Web UI
// until SIGINT/SIGTERM is received.
class ControlRunner {
 public:
  struct Config {
    std::string bind_addr{"127.0.0.1"};
    std::uint16_t port{8080};
    bool allow_mainnet{false};
  };

  ControlRunner(config::RuntimeConfig cfg, Config rc);
  int run();

 private:
  config::RuntimeConfig cfg_;
  Config rc_;
};

}  // namespace propr::control
