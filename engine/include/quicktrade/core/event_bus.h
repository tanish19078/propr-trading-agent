#pragma once

#if __has_include(<moodycamel/concurrentqueue.h>)
#include <moodycamel/concurrentqueue.h>
#else
#include <concurrentqueue.h>
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <variant>

#include "quicktrade/schemas/v1.h"

namespace quicktrade::core {

using Event = std::variant<
    schemas::v1::AccountSnapshotV1,
    schemas::v1::PositionUpdateV1,
    schemas::v1::FillV1,
    schemas::v1::TickV1,
    schemas::v1::KillSwitchTripV1,
    schemas::v1::ReconcileDivergenceV1,
    schemas::v1::DailyResetV1,
    schemas::v1::WsStatusV1,
    schemas::v1::OrderUpdateV1>;

// Lock-free MPSC bus with optional event-driven wakeup (eliminates polling sleep).
class EventBus {
 public:
  EventBus() = default;
  EventBus(const EventBus&) = delete;
  EventBus& operator=(const EventBus&) = delete;

  void publish(Event ev) {
    queue_.enqueue(std::move(ev));
    pending_.fetch_add(1, std::memory_order_release);
    if (waiters_.load(std::memory_order_acquire) > 0) {
      std::lock_guard<std::mutex> g(wake_mu_);
      wake_cv_.notify_one();
    }
  }

  template <typename F>
  std::size_t drain(F&& fn, std::size_t max = 256) {
    std::size_t drained = 0;
    Event ev;
    while (drained < max && queue_.try_dequeue(ev)) {
      fn(ev);
      ++drained;
    }
    if (drained > 0) {
      pending_.fetch_sub(drained, std::memory_order_release);
    }
    return drained;
  }

  template <typename F>
  std::size_t wait_and_drain(F&& fn,
                             std::chrono::microseconds timeout,
                             std::size_t max = 256) {
    std::size_t n = drain(fn, max);
    if (n > 0) return n;
    waiters_.fetch_add(1, std::memory_order_acq_rel);
    {
      std::unique_lock<std::mutex> lk(wake_mu_);
      wake_cv_.wait_for(lk, timeout, [this] {
        return pending_.load(std::memory_order_acquire) > 0;
      });
    }
    waiters_.fetch_sub(1, std::memory_order_acq_rel);
    return drain(fn, max);
  }

  std::size_t pending() const { return pending_.load(std::memory_order_acquire); }

 private:
  moodycamel::ConcurrentQueue<Event> queue_;
  std::atomic<std::size_t> pending_{0};
  std::atomic<int> waiters_{0};
  std::mutex wake_mu_;
  std::condition_variable wake_cv_;
};

}  // namespace quicktrade::core
