#pragma once

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace quicktrade::app {

// Ordered green-check list. Bootstrap runs this before transitioning
// RECONCILING -> LIVE. Stops at the first failing gate.
class Preflight {
 public:
  struct Gate {
    std::string name;
    std::function<bool()> check;
    std::function<std::string()> diagnose;
  };

  struct Failure {
    std::string gate;
    std::string detail;
  };

  void add(std::string name,
           std::function<bool()> check,
           std::function<std::string()> diagnose = nullptr) {
    gates_.push_back({std::move(name), std::move(check), std::move(diagnose)});
  }

  std::optional<Failure> run() const {
    for (const auto& g : gates_) {
      if (!g.check()) {
        return Failure{g.name, g.diagnose ? g.diagnose() : std::string{}};
      }
    }
    return std::nullopt;
  }

  const std::vector<Gate>& gates() const { return gates_; }

 private:
  std::vector<Gate> gates_;
};

}  // namespace quicktrade::app
