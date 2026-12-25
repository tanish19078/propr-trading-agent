#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_set>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "fakes/fake_clock.h"
#include "quicktrade/app/state_machine.h"
#include "quicktrade/exec/order_executor.h"
#include "quicktrade/exec/order_manager.h"
#include "quicktrade/persist/journal.h"
#include "quicktrade/risk/trailing_stop.h"

namespace fs = std::filesystem;
using quicktrade::persist::Journal;
using quicktrade::core::Money;

namespace {
struct ScopedTempDb {
  std::string path;

  ScopedTempDb() {
    static std::atomic<std::uint64_t> counter{0};
    const auto seq = counter.fetch_add(1, std::memory_order_relaxed);
#ifdef _WIN32
    const auto pid = static_cast<unsigned long>(_getpid());
#else
    const auto pid = static_cast<unsigned long>(getpid());
#endif
    std::string test_tag = "journal";
    if (const auto* info = ::testing::UnitTest::GetInstance()->current_test_info()) {
      test_tag = info->name();
    }
    const auto p = fs::temp_directory_path() /
                   ("quicktrade_test_" + test_tag + "_" + std::to_string(pid) + "_" +
                    std::to_string(seq) + ".db");
    path = p.string();
    cleanup();
  }

  ~ScopedTempDb() { cleanup(); }

  ScopedTempDb(const ScopedTempDb&) = delete;
  ScopedTempDb& operator=(const ScopedTempDb&) = delete;

  void cleanup() const {
    std::error_code ec;
    fs::remove(path, ec);
    fs::remove(path + "-wal", ec);
    fs::remove(path + "-shm", ec);
  }
};
}  // namespace

TEST(JournalTest, EventsRoundtripAndTailReturnsRecent) {
  ScopedTempDb db;
  {
    Journal j(db.path);
    j.write_event(100, "kind_a", "{\"x\":1}");
    j.write_event(200, "kind_b", "{\"x\":2}");
    j.write_event(300, "kind_a", "{\"x\":3}");
  }
  {
    Journal j(db.path);
    auto t = j.tail(2);
    ASSERT_EQ(t.size(), 2u);
    EXPECT_EQ(t[0].at_ns, 300);
    EXPECT_EQ(t[1].at_ns, 200);
  }
}

TEST(JournalTest, IntentsAreIdempotentByUuid) {
  ScopedTempDb db;
  {
    Journal j(db.path);

    Journal::IntentRecord r1{
        .intent_uuid = "abc",
        .order_group_id = "GROUP1",
        .intent_ids_json = "{\"entry\":\"E1\"}",
        .status = "pending",
        .created_at_ns = 100,
        .resolved_at_ns = std::nullopt,
    };
    j.write_intent(r1);
    // Re-write with same UUID — must replace, not insert duplicate.
    j.write_intent(r1);

    auto open = j.unresolved_intents();
    ASSERT_EQ(open.size(), 1u);
    EXPECT_EQ(open[0].intent_uuid, "abc");
    EXPECT_EQ(open[0].order_group_id, "GROUP1");

    j.update_intent_status("abc", "sent", 200);
    EXPECT_TRUE(j.unresolved_intents().empty());
  }
}

TEST(JournalTest, SnapshotRoundtrip) {
  ScopedTempDb db;
  {
    Journal j(db.path);
    Journal::AccountSnapshot s{
        .at_ns = 500,
        .balance = 1000,
        .unrealized_pnl = 50,
        .isolated_margin = 0,
        .equity = 1050,
        .high_water_mark = 1100,
        .reason = "daily_reset",
    };
    j.write_snapshot(s);
    auto last = j.last_snapshot("daily_reset");
    ASSERT_TRUE(last.has_value());
    EXPECT_EQ(last->equity, 1050);
    EXPECT_EQ(last->high_water_mark, 1100);
  }
}

TEST(JournalTest, CrashRecoveryReconstructsHwmDailyBaselineLossStreakTrailingStopsAndIntents) {
  ScopedTempDb db;
  constexpr quicktrade::core::Nanos kDay0 = 20'000LL * 86'400LL * 1'000'000'000LL;
  constexpr quicktrade::core::Nanos kBootNs = kDay0 + 3600LL * 1'000'000'000LL;

  // Session 1: write daily reset, higher HWM checkpoint, trade history, trailing stops, and 2 unresolved intents.
  {
    Journal j(db.path);
    j.write_snapshot({kDay0 + 60'000'000'000LL, 5'000'000'000LL, 0, 0,
                      5'000'000'000LL, 5'000'000'000LL, "daily_reset"});
    j.write_snapshot({kDay0 + 1800LL * 1'000'000'000LL, 5'120'000'000LL, 0, 0,
                      5'120'000'000LL, 5'180'000'000LL, "checkpoint"});

    j.record_trade_outcome({"BTC", "long", 45'000'000LL, 1'000'000LL, "tp_hit",
                            kDay0 + 600LL * 1'000'000'000LL});
    j.record_trade_outcome({"ETH", "long", -20'000'000LL, 800'000LL, "sl_hit",
                            kDay0 + 1200LL * 1'000'000'000LL});
    j.record_trade_outcome({"SOL", "short", -15'000'000LL, 700'000LL, "sl_hit",
                            kDay0 + 2400LL * 1'000'000'000LL});

    quicktrade::risk::TrailingStopTracker tr;
    tr.register_position("BTC", quicktrade::core::PositionSide::Long, 10'000'000LL,
                         60'000'000'000LL, 59'000'000'000LL, 77777ULL, "0xdeadbeef");
    (void)tr.evaluate_mark("BTC", 61'500'000'000LL);
    tr.confirm_stop_amended("BTC", 60'156'000'000LL, 77778ULL);
    j.put_strategy_state("trailing_stops", tr.serialize_json(), kDay0 + 3000LL * 1'000'000'000LL);

    j.write_intent({"cmd_live", "grp1", R"({"entry":"e1","stop":"0xcloid_live"})",
                    "issued", kDay0 + 3100LL * 1'000'000'000LL, std::nullopt});
    j.write_intent({"cmd_stale", "grp2", R"({"entry":"e2","stop":"0xcloid_gone"})",
                    "issued", kDay0 + 3200LL * 1'000'000'000LL, std::nullopt});
  }

  // Session 2 (post-crash restart): reopen WAL and verify full reconstruction + intent reconciliation.
  {
    Journal j(db.path);
    const auto rec = j.reconstruct_state(kBootNs);
    EXPECT_EQ(rec.max_hwm_micro, 5'180'000'000LL);
    EXPECT_TRUE(rec.daily_reset_matches_utc_day(kBootNs));
    ASSERT_TRUE(rec.last_daily_reset.has_value());
    EXPECT_EQ(rec.last_daily_reset->equity, 5'000'000'000LL);
    EXPECT_EQ(rec.total_trades, 3);
    EXPECT_EQ(rec.wins, 1);
    EXPECT_EQ(rec.losses, 2);
    EXPECT_EQ(rec.consecutive_losses, 2);
    EXPECT_EQ(rec.last_loss_ns, kDay0 + 2400LL * 1'000'000'000LL);
    EXPECT_EQ(rec.total_realized_pnl_micro, 10'000'000LL);
    EXPECT_EQ(rec.total_fees_micro, 2'500'000LL);
    EXPECT_TRUE(rec.has_trailing_stop_state);
    EXPECT_EQ(rec.unresolved_intents.size(), 2u);

    auto blob = j.get_strategy_state("trailing_stops");
    ASSERT_TRUE(blob.has_value());
    quicktrade::risk::TrailingStopTracker restored;
    ASSERT_TRUE(restored.deserialize_json(*blob));
    auto btc = restored.get("BTC");
    ASSERT_TRUE(btc.has_value());
    EXPECT_EQ(btc->current_stop_micro, 60'156'000'000LL);
    EXPECT_EQ(btc->best_mark_micro, 61'500'000'000LL);
    EXPECT_TRUE(btc->breakeven_armed);
    EXPECT_EQ(btc->sl_oid, 77778ULL);

    struct NoopExec final : public quicktrade::exec::OrderExecutor {
      quicktrade::schemas::v1::ExecutionReportV1 place(
          const quicktrade::schemas::v1::OrderCommandV1&) override { return {}; }
      quicktrade::schemas::v1::ExecutionReportV1 cancel_all() override { return {}; }
      quicktrade::schemas::v1::ExecutionReportV1 close(
          const std::string&, const std::string&, quicktrade::core::Qty) override { return {}; }
    } noop_exec;
    quicktrade::app::StateMachine sm;
    quicktrade::test_support::FakeClock clock{kBootNs};
    quicktrade::exec::OrderManager om(noop_exec, j, sm, clock, "sec");

    const auto sum = om.reconcile_unresolved({"0xcloid_live"});
    EXPECT_EQ(sum.reconciled_live, 1u);
    EXPECT_EQ(sum.abandoned, 1u);
    EXPECT_TRUE(j.unresolved_intents().empty());
  }
}

TEST(JournalTest, IndexedRecoveryHandlesSpecialCharsMalformedPayloadsAndEmptyBlobs) {
  ScopedTempDb db;
  constexpr quicktrade::core::Nanos kBase = 20'000LL * 86'400LL * 1'000'000'000LL;
  {
    Journal j(db.path);
    j.begin_batch();
    for (int i = 0; i < 500; ++i) {
      j.write_event(kBase + i, (i % 2 == 0) ? "order_command" : "execution_report",
                    R"({"seq":1})");
    }
    j.write_event(kBase + 600, "kill_switch_trip", R"({"reason":"dd"})");
    j.write_event(kBase + 601, "reconcile_divergence", R"({"diff":1})");
    j.write_event(kBase + 602, "reconcile_divergence", R"({"diff":2})");
    // Malformed trade_outcome payload must be ignored without corrupting valid outcomes.
    j.write_event(kBase + 603, "trade_outcome", "{broken-json");
    // Special characters in exit_reason must round-trip cleanly via JSON escaping.
    j.record_trade_outcome({"BTC", "long", 30'000'000LL, 500'000LL, "tp\"\\hit\n1", kBase + 700});
    j.record_trade_outcome({"ETH", "short", 0, 100'000LL, "flat", kBase + 701});
    j.record_trade_outcome({"SOL", "long", -12'000'000LL, 400'000LL, "sl_hit", kBase + 702});
    // Empty strategy state blob must not violate NOT NULL and must report has_trailing_stop_state=false.
    j.put_strategy_state("trailing_stops", {}, kBase + 800);
    j.commit_batch();
  }
  {
    Journal j(db.path);
    const auto rec = j.reconstruct_state(kBase + 900);
    EXPECT_EQ(rec.kill_switch_trips, 1);
    EXPECT_EQ(rec.reconcile_divergences, 2);
    EXPECT_EQ(rec.total_trades, 3);
    EXPECT_EQ(rec.wins, 1);
    EXPECT_EQ(rec.losses, 1);
    EXPECT_EQ(rec.consecutive_losses, 1);
    EXPECT_EQ(rec.last_loss_ns, kBase + 702);
    EXPECT_EQ(rec.total_realized_pnl_micro, 18'000'000LL);
    EXPECT_EQ(rec.total_fees_micro, 1'000'000LL);
    EXPECT_FALSE(rec.has_trailing_stop_state);
    auto empty_blob = j.get_strategy_state("trailing_stops");
    ASSERT_TRUE(empty_blob.has_value());
    EXPECT_TRUE(empty_blob->empty());
  }
}
