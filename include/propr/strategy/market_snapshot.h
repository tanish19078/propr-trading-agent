#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "propr/core/types.h"

namespace propr::strategy {

// Double-mapped (mirrored) contiguous ring buffer of fixed-point marks.
// Any slice within the active window is a SINGLE contiguous pointer range in L1 cache:
// zero wrap-around branches, zero std::deque chunk indirection, auto-vectorizable by AVX2.
class PriceRing {
 public:
  explicit PriceRing(std::size_t cap = 500) { reset_capacity(cap); }

  void reset_capacity(std::size_t cap) {
    if (cap == 0) cap = 1;
    if (cap == cap_) return;
    std::vector<core::Price> next(cap * 2, 0);
    const std::size_t keep = std::min(size_, cap);
    const core::Price* cur = data() + (size_ - keep);
    for (std::size_t i = 0; i < keep; ++i) {
      next[i] = cur[i];
      if (keep == cap) next[i + cap] = cur[i];
    }
    buf_ = std::move(next);
    cap_ = cap;
    size_ = keep;
    head_ = (keep == cap) ? 0 : keep;
  }

  void push(core::Price p) noexcept {
    if (size_ < cap_) {
      buf_[size_] = p;
      buf_[size_ + cap_] = p;
      ++size_;
      if (size_ == cap_) head_ = 0;
    } else {
      buf_[head_] = p;
      buf_[head_ + cap_] = p;
      if (++head_ == cap_) head_ = 0;
    }
  }

  std::size_t size() const noexcept { return size_; }
  std::size_t capacity() const noexcept { return cap_; }
  bool empty() const noexcept { return size_ == 0; }

  // Contiguous pointer to [oldest .. newest] of length size().
  const core::Price* data() const noexcept {
    return buf_.data() + (size_ < cap_ ? 0 : head_);
  }

  core::Price operator[](std::size_t i) const noexcept { return data()[i]; }

  std::span<const core::Price> span() const noexcept { return {data(), size_}; }

  std::span<const core::Price> span_last(std::size_t n) const noexcept {
    return {data() + (size_ - n), n};
  }

 private:
  std::vector<core::Price> buf_;
  std::size_t cap_{0};
  std::size_t size_{0};
  std::size_t head_{0};
};

struct TransparentStringHash {
  using is_transparent = void;
  std::size_t operator()(std::string_view sv) const noexcept {
    return std::hash<std::string_view>{}(sv);
  }
};

struct MarketSnapshot {
  struct AssetState {
    core::Price mark{0};
    core::Price bid{0};
    core::Price ask{0};
    core::Nanos at_ns{0};
    PriceRing recent_marks{500};
    std::size_t window_size{500};

    void push(core::Price p, core::Nanos t) {
      if (recent_marks.capacity() != window_size) {
        recent_marks.reset_capacity(window_size);
      }
      mark = p;
      at_ns = t;
      recent_marks.push(p);
    }
  };

  std::unordered_map<std::string, AssetState, TransparentStringHash, std::equal_to<>> by_base;
  core::Money equity{0};
  core::Money daily_headroom{0};
  core::Money overall_headroom{0};
  core::Nanos at_ns{0};

  // Zero-allocation lookup/insert by string_view when key already exists.
  AssetState& asset(std::string_view base) {
    auto it = by_base.find(base);
    if (it != by_base.end()) return it->second;
    return by_base.emplace(std::string(base), AssetState{}).first->second;
  }
};

}  // namespace propr::strategy
