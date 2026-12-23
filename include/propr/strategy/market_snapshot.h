#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "propr/core/types.h"

namespace propr::strategy {

// Double-mapped (mirrored) contiguous ring buffer of fixed-point marks with O(1)
// cumulative prefix sums for exact integer SMA, ATR, and Kaufman Efficiency Ratio.
// Any window slice is a single contiguous pointer range in L1 cache.
class PriceRing {
 public:
  explicit PriceRing(std::size_t cap = 500) { reset_capacity(cap); }

  void reset_capacity(std::size_t cap) {
    if (cap == 0) cap = 1;
    if (cap == cap_) return;
    const std::size_t keep = std::min(size_, cap);
    std::vector<core::Price> saved(keep);
    if (keep > 0) {
      const core::Price* cur = data() + (size_ - keep);
      std::copy_n(cur, keep, saved.data());
    }
    buf_.assign(cap * 2, 0);
    psum_.assign(cap * 2, 0);
    pabs_.assign(cap * 2, 0);
    cap_ = cap;
    size_ = 0;
    head_ = 0;
    cum_sum_ = 0;
    cum_abs_ = 0;
    last_price_ = 0;
    for (core::Price p : saved) push(p);
  }

  void push(core::Price p) noexcept {
    const std::uint64_t diff =
        size_ > 0
            ? static_cast<std::uint64_t>(p >= last_price_ ? (p - last_price_)
                                                          : (last_price_ - p))
            : 0ULL;
    cum_sum_ += static_cast<std::uint64_t>(p);
    cum_abs_ += diff;
    last_price_ = p;

    if (size_ < cap_) {
      buf_[size_] = p;
      buf_[size_ + cap_] = p;
      psum_[size_] = cum_sum_;
      psum_[size_ + cap_] = cum_sum_;
      pabs_[size_] = cum_abs_;
      pabs_[size_ + cap_] = cum_abs_;
      ++size_;
      if (size_ == cap_) head_ = 0;
    } else {
      buf_[head_] = p;
      buf_[head_ + cap_] = p;
      psum_[head_] = cum_sum_;
      psum_[head_ + cap_] = cum_sum_;
      pabs_[head_] = cum_abs_;
      pabs_[head_ + cap_] = cum_abs_;
      if (++head_ == cap_) head_ = 0;
    }
  }

  std::size_t size() const noexcept { return size_; }
  std::size_t capacity() const noexcept { return cap_; }
  bool empty() const noexcept { return size_ == 0; }

  const core::Price* data() const noexcept {
    return buf_.data() + (size_ < cap_ ? 0 : head_);
  }

  core::Price operator[](std::size_t i) const noexcept { return data()[i]; }

  std::span<const core::Price> span() const noexcept { return {data(), size_}; }

  std::span<const core::Price> span_last(std::size_t n) const noexcept {
    return {data() + (size_ - n), n};
  }

  // O(1) exact integer sum of the last `n` marks (requires 1 <= n < size() or n == size()).
  std::int64_t sum_last(std::size_t n) const noexcept {
    if (n == 0) return 0;
    const std::uint64_t* ps = psum_.data() + (size_ < cap_ ? 0 : head_);
    const std::uint64_t newest = ps[size_ - 1];
    if (n < size_) {
      return static_cast<std::int64_t>(newest - ps[size_ - 1 - n]);
    }
    // Exact full-window fallback when n == size() == cap_ (no prior prefix slot).
    if (size_ < cap_) return static_cast<std::int64_t>(newest);
    std::int64_t sum = 0;
    for (core::Price v : span()) sum += v;
    return sum;
  }

  // O(1) exact integer sum of |p[i] - p[i-1]| over the last `n` steps (requires size() >= n + 1).
  std::int64_t abs_diff_sum_last(std::size_t n) const noexcept {
    if (n == 0 || size_ <= n) return 0;
    const std::uint64_t* pa = pabs_.data() + (size_ < cap_ ? 0 : head_);
    return static_cast<std::int64_t>(pa[size_ - 1] - pa[size_ - 1 - n]);
  }

  // O(1) Kaufman Efficiency Ratio over the last `n` steps: |net move| / path length in [0, 1].
  double efficiency_ratio(std::size_t n) const noexcept {
    if (n == 0 || size_ <= n) return 0.0;
    const core::Price* d = data();
    const core::Price net = d[size_ - 1] - d[size_ - 1 - n];
    const std::int64_t abs_net = net >= 0 ? net : -net;
    const std::int64_t path = abs_diff_sum_last(n);
    return path > 0 ? static_cast<double>(abs_net) / static_cast<double>(path) : 0.0;
  }

 private:
  std::vector<core::Price> buf_;
  std::vector<std::uint64_t> psum_;
  std::vector<std::uint64_t> pabs_;
  std::size_t cap_{0};
  std::size_t size_{0};
  std::size_t head_{0};
  std::uint64_t cum_sum_{0};
  std::uint64_t cum_abs_{0};
  core::Price last_price_{0};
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

  AssetState& asset(std::string_view base) {
    auto it = by_base.find(base);
    if (it != by_base.end()) return it->second;
    return by_base.emplace(std::string(base), AssetState{}).first->second;
  }
};

}  // namespace propr::strategy
