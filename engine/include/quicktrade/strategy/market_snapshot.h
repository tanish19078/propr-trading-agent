#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "quicktrade/core/types.h"

namespace quicktrade::strategy {

// Double-mapped (mirrored) contiguous ring buffer of fixed-point marks with O(1)
// cumulative prefix sums for exact integer SMA, ATR, Kaufman Efficiency Ratio,
// and cancellation-free __int128 rolling variance/stdev.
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
    psum_.assign(cap, 0);
    pabs_.assign(cap, 0);
    psq_.assign(cap, 0);
    cap_ = cap;
    size_ = 0;
    head_ = 0;
    cum_sum_ = 0;
    cum_abs_ = 0;
    cum_sq_ = 0;
    origin_ = 0;
    last_price_ = 0;
    total_pushes_ = 0;
    for (core::Price p : saved) push(p);
  }

  void push(core::Price p) noexcept {
    if (total_pushes_ == 0) origin_ = p;
    const std::uint64_t diff =
        size_ > 0
            ? static_cast<std::uint64_t>(p >= last_price_ ? (p - last_price_)
                                                          : (last_price_ - p))
            : 0ULL;
    const __int128 delta = static_cast<__int128>(p) - static_cast<__int128>(origin_);
    cum_sum_ += static_cast<std::uint64_t>(p);
    cum_abs_ += diff;
    cum_sq_ += static_cast<unsigned __int128>(delta * delta);
    last_price_ = p;
    ++total_pushes_;

    const std::size_t slot = (size_ < cap_) ? size_ : head_;
    buf_[slot] = p;
    buf_[slot + cap_] = p;
    psum_[slot] = cum_sum_;
    pabs_[slot] = cum_abs_;
    psq_[slot] = cum_sq_;

    if (size_ < cap_) {
      ++size_;
      if (size_ == cap_) head_ = 0;
    } else {
      if (++head_ == cap_) head_ = 0;
    }
  }

  std::size_t size() const noexcept { return size_; }
  std::size_t capacity() const noexcept { return cap_; }
  bool empty() const noexcept { return size_ == 0; }
  std::uint64_t total_pushes() const noexcept { return total_pushes_; }

  const core::Price* data() const noexcept {
    return buf_.data() + (size_ < cap_ ? 0 : head_);
  }

  core::Price operator[](std::size_t i) const noexcept { return data()[i]; }

  std::span<const core::Price> span() const noexcept { return {data(), size_}; }

  std::span<const core::Price> span_last(std::size_t n) const noexcept {
    return {data() + (size_ - n), n};
  }

  // O(1) exact integer sum of the last `n` marks.
  std::int64_t sum_last(std::size_t n) const noexcept {
    if (n == 0) return 0;
    const std::size_t last = last_slot_();
    const std::uint64_t newest = psum_[last];
    if (n < size_) {
      return static_cast<std::int64_t>(newest - psum_[prev_slot_(last, n)]);
    }
    if (size_ < cap_) return static_cast<std::int64_t>(newest);
    std::int64_t sum = 0;
    for (core::Price v : span()) sum += v;
    return sum;
  }

  // O(1) exact integer sum of |p[i] - p[i-1]| over the last `n` steps (requires size() >= n + 1).
  std::int64_t abs_diff_sum_last(std::size_t n) const noexcept {
    if (n == 0 || size_ <= n) return 0;
    const std::size_t last = last_slot_();
    return static_cast<std::int64_t>(pabs_[last] - pabs_[prev_slot_(last, n)]);
  }

  // O(1) population variance over the last `n` marks via shifted-origin __int128
  // sum of squares (zero catastrophic cancellation even at large price levels).
  double variance_last(std::size_t n) const noexcept {
    if (n <= 1 || size_ < n) return 0.0;
    unsigned __int128 sum_sq = 0;
    const std::size_t last = last_slot_();
    if (n < size_) {
      sum_sq = psq_[last] - psq_[prev_slot_(last, n)];
    } else if (size_ < cap_) {
      sum_sq = psq_[last];
    } else {
      for (core::Price v : span()) {
        const __int128 d = static_cast<__int128>(v) - static_cast<__int128>(origin_);
        sum_sq += static_cast<unsigned __int128>(d * d);
      }
    }
    const __int128 sum_delta =
        static_cast<__int128>(sum_last(n)) -
        static_cast<__int128>(n) * static_cast<__int128>(origin_);
    const unsigned __int128 n_sum_sq = static_cast<unsigned __int128>(n) * sum_sq;
    const unsigned __int128 sq_sum =
        static_cast<unsigned __int128>(sum_delta * sum_delta);
    if (n_sum_sq <= sq_sum) return 0.0;
    const double dn = static_cast<double>(n);
    return static_cast<double>(n_sum_sq - sq_sum) / (dn * dn);
  }

  // O(1) population standard deviation over the last `n` marks.
  double stdev_last(std::size_t n) const noexcept {
    return std::sqrt(variance_last(n));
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

  // Zero-division exact integer ER threshold checks (ER * 10000 >= / <= bps).
  bool efficiency_at_least(std::size_t n, int min_bps) const noexcept {
    if (min_bps <= 0) return true;
    if (n == 0 || size_ <= n) return false;
    const core::Price* d = data();
    const core::Price net = d[size_ - 1] - d[size_ - 1 - n];
    const std::int64_t abs_net = net >= 0 ? net : -net;
    const std::int64_t path = abs_diff_sum_last(n);
    return path > 0 &&
           static_cast<__int128>(abs_net) * 10000 >=
               static_cast<__int128>(path) * static_cast<__int128>(min_bps);
  }

  bool efficiency_at_most(std::size_t n, int max_bps) const noexcept {
    if (max_bps >= 10000) return true;
    if (n == 0 || size_ <= n) return true;
    const core::Price* d = data();
    const core::Price net = d[size_ - 1] - d[size_ - 1 - n];
    const std::int64_t abs_net = net >= 0 ? net : -net;
    const std::int64_t path = abs_diff_sum_last(n);
    return path <= 0 ||
           static_cast<__int128>(abs_net) * 10000 <=
               static_cast<__int128>(path) * static_cast<__int128>(max_bps);
  }

 private:
  std::size_t last_slot_() const noexcept {
    return (size_ < cap_) ? (size_ - 1) : (head_ == 0 ? cap_ - 1 : head_ - 1);
  }
  std::size_t prev_slot_(std::size_t last, std::size_t n) const noexcept {
    return (last >= n) ? (last - n) : (last + cap_ - n);
  }

  std::vector<core::Price> buf_;
  std::vector<std::uint64_t> psum_;
  std::vector<std::uint64_t> pabs_;
  std::vector<unsigned __int128> psq_;
  std::size_t cap_{0};
  std::size_t size_{0};
  std::size_t head_{0};
  std::uint64_t cum_sum_{0};
  std::uint64_t cum_abs_{0};
  unsigned __int128 cum_sq_{0};
  core::Price origin_{0};
  core::Price last_price_{0};
  std::uint64_t total_pushes_{0};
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

  // Zero-hash single-asset fast path with seamless fallback for multi-asset books.
  const AssetState* find_asset(std::string_view base) const noexcept {
    if (by_base.size() == 1) {
      const auto& kv = *by_base.begin();
      return kv.first == base ? &kv.second : nullptr;
    }
    const auto it = by_base.find(base);
    return it != by_base.end() ? &it->second : nullptr;
  }

  AssetState& asset(std::string_view base) {
    if (by_base.size() == 1) {
      auto it = by_base.begin();
      if (it->first == base) return it->second;
    }
    auto it = by_base.find(base);
    if (it != by_base.end()) return it->second;
    return by_base.emplace(std::string(base), AssetState{}).first->second;
  }
};

}  // namespace quicktrade::strategy
