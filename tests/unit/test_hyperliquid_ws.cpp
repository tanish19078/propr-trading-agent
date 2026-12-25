#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "fakes/fake_clock.h"
#include "quicktrade/core/event_bus.h"
#include "quicktrade/venue/hyperliquid_ws_feed.h"
#include "quicktrade/venue/ws_client.h"

namespace {

using namespace quicktrade;
using namespace quicktrade::venue;

class MockWsTransport final : public WsTransport {
 public:
  mutable std::mutex mu;
  std::vector<std::string> connect_urls;
  std::vector<std::string> sent_messages;
  std::deque<WsPollResult> scripted;
  std::atomic<bool> connected{false};

  core::Result<bool> connect(std::string_view url, int /*connect_timeout_ms*/) override {
    std::lock_guard<std::mutex> lock(mu);
    connect_urls.emplace_back(url);
    connected.store(true, std::memory_order_release);
    return true;
  }

  core::Result<bool> send_text(std::string_view text) override {
    std::lock_guard<std::mutex> lock(mu);
    if (!connected.load(std::memory_order_acquire)) {
      return core::make_error(core::Error::Code::StateError, "not connected");
    }
    sent_messages.emplace_back(text);
    return true;
  }

  WsPollResult poll_message(int timeout_ms) override {
    {
      std::lock_guard<std::mutex> lock(mu);
      if (!scripted.empty()) {
        WsPollResult r = std::move(scripted.front());
        scripted.pop_front();
        if (r.status == WsPollResult::Status::Closed || r.status == WsPollResult::Status::Error) {
          connected.store(false, std::memory_order_release);
        }
        return r;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(std::min(timeout_ms, 10)));
    return {WsPollResult::Status::Timeout, {}, {}};
  }

  void close() override { connected.store(false, std::memory_order_release); }
  bool is_connected() const noexcept override { return connected.load(std::memory_order_acquire); }
};

TEST(WsClientTest, AcceptKeyMatchesRfc6455Vector) {
  // RFC 6455 Section 1.3 canonical handshake example.
  EXPECT_EQ(ws_accept_key("dGhlIHNhbXBsZSBub25jZQ=="), "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
}

TEST(WsClientTest, UrlParserHandlesSchemesPortsAndErrors) {
  auto u1 = parse_ws_url("wss://api.hyperliquid-testnet.xyz/ws");
  ASSERT_TRUE(u1.has_value());
  EXPECT_TRUE(u1->tls);
  EXPECT_EQ(u1->host, "api.hyperliquid-testnet.xyz");
  EXPECT_EQ(u1->port, 443);
  EXPECT_EQ(u1->path, "/ws");

  auto u2 = parse_ws_url("ws://127.0.0.1:8080/stream");
  ASSERT_TRUE(u2.has_value());
  EXPECT_FALSE(u2->tls);
  EXPECT_EQ(u2->host, "127.0.0.1");
  EXPECT_EQ(u2->port, 8080);
  EXPECT_EQ(u2->path, "/stream");

  auto u3 = parse_ws_url("wss://example.com");
  ASSERT_TRUE(u3.has_value());
  EXPECT_EQ(u3->port, 443);
  EXPECT_EQ(u3->path, "/");

  EXPECT_FALSE(parse_ws_url("https://api.hyperliquid.xyz/ws").has_value());
  EXPECT_FALSE(parse_ws_url("wss://").has_value());
  EXPECT_FALSE(parse_ws_url("wss://host:70000/ws").has_value());
}

TEST(WsClientTest, FrameCodecRoundTripsShortMediumAndLargePayloads) {
  const std::uint8_t mask[4] = {0x37, 0xFA, 0x21, 0x3D};

  for (std::size_t sz : {std::size_t{5}, std::size_t{300}, std::size_t{70000}}) {
    std::string payload(sz, 'x');
    for (std::size_t i = 0; i < sz; ++i) payload[i] = static_cast<char>('a' + (i % 26));

    for (bool masked : {false, true}) {
      auto encoded = ws_encode_frame(WsOpcode::Text, payload, masked, masked ? mask : nullptr);
      // Partial prefix must return nullopt without mutating buffer.
      std::vector<std::uint8_t> partial(encoded.begin(), encoded.begin() + 1);
      auto p_res = ws_decode_frame(partial);
      ASSERT_TRUE(p_res.has_value());
      EXPECT_FALSE(p_res->has_value());
      EXPECT_EQ(partial.size(), 1u);

      // Full decode recovers exact payload and empties buffer.
      auto d_res = ws_decode_frame(encoded);
      ASSERT_TRUE(d_res.has_value());
      ASSERT_TRUE(d_res->has_value());
      EXPECT_TRUE((*d_res)->fin);
      EXPECT_EQ((*d_res)->opcode, WsOpcode::Text);
      EXPECT_EQ((*d_res)->payload, payload);
      EXPECT_TRUE(encoded.empty());
    }
  }

  auto ping = ws_encode_frame(WsOpcode::Ping, "hb", true, mask);
  auto decoded_ping = ws_decode_frame(ping);
  ASSERT_TRUE(decoded_ping.has_value() && decoded_ping->has_value());
  EXPECT_EQ((*decoded_ping)->opcode, WsOpcode::Ping);
  EXPECT_EQ((*decoded_ping)->payload, "hb");
}

TEST(HyperliquidWsFeedTest, ParsesAllMidsUserFillsAndSkipsSnapshotsAndDuplicates) {
  core::EventBus bus;
  std::unordered_set<std::uint64_t> seen_tids;
  constexpr core::Nanos kNow = 1'700'000'000LL * 1'000'000'000LL;

  // 1. allMids with BTC filter emits only BTC.
  const auto st_mids = parse_hl_ws_message(
      R"({"channel":"allMids","data":{"mids":{"BTC":"65123.5","ETH":"3200.1","kPEPE":"0.0000123456"}}})",
      "BTC", kNow, bus, &seen_tids);
  EXPECT_EQ(st_mids.ticks_emitted, 1u);
  EXPECT_EQ(st_mids.fills_emitted, 0u);

  // 2. Historical userFills snapshot MUST be ignored.
  const auto st_snap = parse_hl_ws_message(
      R"({"channel":"userFills","data":{"isSnapshot":true,"user":"0xabc","fills":[{"coin":"BTC","px":"64000","sz":"0.1","side":"B","time":1700000000000,"oid":1,"tid":100,"fee":"0.2"}]}})",
      "BTC", kNow, bus, &seen_tids);
  EXPECT_EQ(st_snap.fills_emitted, 0u);

  // 3. Live userFills message emits FillV1 with exact integer decimals & side mapping.
  const std::string live_fills =
      R"({"channel":"userFills","data":{"isSnapshot":false,"user":"0xabc","fills":[{"coin":"BTC","px":"65100.25","sz":"0.05","side":"B","time":1700000001234,"oid":999,"tid":555,"fee":"0.81"},{"coin":"ETH","px":"3200.5","sz":"0.2","side":"A","time":1700000002000,"oid":1000,"tid":556,"fee":"0.32"}]}})";
  const auto st_live = parse_hl_ws_message(live_fills, "BTC", kNow, bus, &seen_tids);
  EXPECT_EQ(st_live.fills_emitted, 2u);

  // 4. Replaying the same message deduplicates both tids cleanly.
  const auto st_dup = parse_hl_ws_message(live_fills, "BTC", kNow, bus, &seen_tids);
  EXPECT_EQ(st_dup.fills_emitted, 0u);

  // 5. Pong & subscriptionResponse flags.
  EXPECT_TRUE(parse_hl_ws_message(R"({"channel":"pong"})", "BTC", kNow, bus).is_pong);
  EXPECT_TRUE(parse_hl_ws_message(R"({"channel":"subscriptionResponse","data":{}})",
                                  "BTC", kNow, bus)
                  .is_subscription_ack);

  std::vector<schemas::v1::TickV1> ticks;
  std::vector<schemas::v1::FillV1> fills;
  bus.drain([&](core::Event& ev) {
    if (auto* t = std::get_if<schemas::v1::TickV1>(&ev)) ticks.push_back(*t);
    if (auto* f = std::get_if<schemas::v1::FillV1>(&ev)) fills.push_back(*f);
  });

  ASSERT_EQ(ticks.size(), 1u);
  EXPECT_EQ(ticks[0].base, "BTC");
  EXPECT_EQ(ticks[0].mark_micro, 65'123'500'000LL);

  ASSERT_EQ(fills.size(), 2u);
  EXPECT_EQ(fills[0].asset_base, "BTC");
  EXPECT_EQ(fills[0].side, "buy");
  EXPECT_EQ(fills[0].price_micro, 65'100'250'000LL);
  EXPECT_EQ(fills[0].quantity_nano, 50'000'000LL);
  EXPECT_EQ(fills[0].fee_micro, 810'000LL);
  EXPECT_EQ(fills[0].at_ns, 1'700'000'001'234LL * 1'000'000LL);
  EXPECT_EQ(fills[1].asset_base, "ETH");
  EXPECT_EQ(fills[1].side, "sell");
}

TEST(HyperliquidWsFeedTest, ParsesMultiAssetListAndFiltersMultipleCoins) {
  const auto coins = parse_asset_list(" btc, ETH , sol , BTC ");
  ASSERT_EQ(coins.size(), 3u);
  EXPECT_EQ(coins[0], "BTC");
  EXPECT_EQ(coins[1], "ETH");
  EXPECT_EQ(coins[2], "SOL");
  EXPECT_TRUE(parse_asset_list(" ,  ").empty());

  core::EventBus bus;
  constexpr core::Nanos kNow = 1'700'000'000LL * 1'000'000'000LL;
  const std::vector<std::string> filter = {"BTC", "SOL"};
  const auto st = parse_hl_ws_message(
      R"({"channel":"allMids","data":{"mids":{"BTC":"65000.5","ETH":"3200.25","SOL":"152.75"}}})",
      filter, kNow, bus);
  EXPECT_EQ(st.ticks_emitted, 2u);

  std::vector<schemas::v1::TickV1> ticks;
  bus.drain([&](core::Event& ev) {
    if (auto* t = std::get_if<schemas::v1::TickV1>(&ev)) ticks.push_back(*t);
  });
  ASSERT_EQ(ticks.size(), 2u);
  EXPECT_EQ(ticks[0].base, "BTC");
  EXPECT_EQ(ticks[0].mark_micro, 65'000'500'000LL);
  EXPECT_EQ(ticks[1].base, "SOL");
  EXPECT_EQ(ticks[1].mark_micro, 152'750'000LL);
}

TEST(HyperliquidWsFeedTest, ParsesOrderUpdatesArrayIntoEventBus) {
  core::EventBus bus;
  constexpr core::Nanos kNow = 1'700'000'000LL * 1'000'000'000LL;
  const std::string msg =
      R"({"channel":"orderUpdates","data":[{"order":{"coin":"BTC","side":"A","limitPx":"63500.0","sz":"0.01","origSz":"0.01","oid":555001,"timestamp":1700000010000,"reduceOnly":true,"cloid":"0xabc123"},"status":"open","statusTimestamp":1700000010500},{"order":{"coin":"ETH","side":"B","limitPx":"3100.5","sz":"0.0","origSz":"0.2","oid":555002,"timestamp":1700000011000,"reduceOnly":false},"status":"filled","statusTimestamp":1700000011200}]})";

  const auto st = parse_hl_ws_message(msg, "BTC", kNow, bus);
  EXPECT_EQ(st.order_updates_emitted, 2u);

  std::vector<schemas::v1::OrderUpdateV1> updates;
  bus.drain([&](core::Event& ev) {
    if (auto* u = std::get_if<schemas::v1::OrderUpdateV1>(&ev)) updates.push_back(*u);
  });
  ASSERT_EQ(updates.size(), 2u);
  EXPECT_EQ(updates[0].asset_base, "BTC");
  EXPECT_EQ(updates[0].side, "sell");
  EXPECT_EQ(updates[0].oid, 555001ULL);
  EXPECT_EQ(updates[0].cloid, "0xabc123");
  EXPECT_EQ(updates[0].status, "open");
  EXPECT_TRUE(updates[0].reduce_only);
  EXPECT_EQ(updates[0].limit_px_micro, 63'500'000'000LL);
  EXPECT_EQ(updates[0].at_ns, 1'700'000'010'500LL * 1'000'000LL);

  EXPECT_EQ(updates[1].asset_base, "ETH");
  EXPECT_EQ(updates[1].side, "buy");
  EXPECT_EQ(updates[1].status, "filled");
  EXPECT_EQ(updates[1].orig_qty_nano, 200'000'000LL);
  EXPECT_EQ(updates[1].remaining_qty_nano, 0LL);
}

TEST(HyperliquidWsFeedTest, StreamsLifecycleReconnectAndShutdownOverEventBus) {
  MockWsTransport mock_ws;
  {
    std::lock_guard<std::mutex> lock(mock_ws.mu);
    mock_ws.scripted.push_back(
        {WsPollResult::Status::Message,
         R"({"channel":"allMids","data":{"mids":{"BTC":"66000.0"}}})",
         ""});
    mock_ws.scripted.push_back(
        {WsPollResult::Status::Message,
         R"({"channel":"userFills","data":{"isSnapshot":false,"fills":[{"coin":"BTC","px":"66000.0","sz":"0.01","side":"B","time":1700000005000,"oid":7,"tid":88,"fee":"0.15"}]}})",
         ""});
    mock_ws.scripted.push_back({WsPollResult::Status::Closed, "", "simulated drop"});
    mock_ws.scripted.push_back(
        {WsPollResult::Status::Message,
         R"({"channel":"allMids","data":{"mids":{"BTC":"66100.0"}}})",
         ""});
  }

  core::EventBus bus;
  test_support::FakeClock clock{1'700'000'000LL * 1'000'000'000LL};
  HyperliquidWsConfig cfg;
  cfg.mainnet = false;
  cfg.asset_filter = "BTC";
  cfg.user_address = "0xf39fd6e51aad88f6f4ce6ab8827279cfffb92266";
  cfg.poll_slice_ms = 10;
  cfg.reconnect_min_ms = 50;
  cfg.reconnect_max_ms = 100;

  HyperliquidWsFeed feed(cfg, mock_ws, bus, clock);
  EXPECT_EQ(feed.url(), kHyperliquidTestnetWsUrl);
  feed.start();

  int connects = 0;
  int disconnects = 0;
  std::vector<core::Price> seen_prices;
  int fills_seen = 0;

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (std::chrono::steady_clock::now() < deadline &&
         (seen_prices.size() < 2 || fills_seen < 1 || disconnects < 1 || connects < 2)) {
    bus.wait_and_drain(
        [&](core::Event& ev) {
          if (auto* s = std::get_if<schemas::v1::WsStatusV1>(&ev)) {
            if (s->connected) ++connects;
            else ++disconnects;
          } else if (auto* t = std::get_if<schemas::v1::TickV1>(&ev)) {
            seen_prices.push_back(t->mark_micro);
          } else if (std::holds_alternative<schemas::v1::FillV1>(ev)) {
            ++fills_seen;
          }
        },
        std::chrono::milliseconds(50));
  }

  feed.stop();

  EXPECT_GE(connects, 2);
  EXPECT_GE(disconnects, 1);
  EXPECT_GE(feed.reconnects(), 1u);
  ASSERT_EQ(seen_prices.size(), 2u);
  EXPECT_EQ(seen_prices[0], 66'000'000'000LL);
  EXPECT_EQ(seen_prices[1], 66'100'000'000LL);
  EXPECT_EQ(fills_seen, 1);

  std::lock_guard<std::mutex> lock(mock_ws.mu);
  ASSERT_GE(mock_ws.connect_urls.size(), 2u);
  EXPECT_EQ(mock_ws.connect_urls[0], kHyperliquidTestnetWsUrl);
  // allMids, userFills, and orderUpdates subscriptions must have been transmitted.
  ASSERT_GE(mock_ws.sent_messages.size(), 6u);
  EXPECT_NE(mock_ws.sent_messages[0].find("\"allMids\""), std::string::npos);
  EXPECT_NE(mock_ws.sent_messages[1].find("\"userFills\""), std::string::npos);
  EXPECT_NE(mock_ws.sent_messages[2].find("\"orderUpdates\""), std::string::npos);
}

TEST(HyperliquidWsFeedTest, AllMidsFastPathHandlesAdversarialJsonEdgeCases) {
  core::EventBus bus;
  constexpr core::Nanos kNow = 1'700'000'000LL * 1'000'000'000LL;
  const std::vector<std::string> filter = {"SOL", "BTC"};

  // 1. Substring coins ("WBTC", "kBTC", "BTC-PERP") must NOT match "BTC";
  //    output must follow filter order ("SOL" then "BTC"), not wire order.
  {
    const auto st = parse_hl_ws_message(
        R"({ "data" : { "mids" : { "WBTC":"1.0", "BTC":"95000.5", "kBTC":"2.0", "BTC-PERP":"3.0", "SOL":"180.25" } } , "channel" : "allMids" })",
        filter, kNow, bus);
    EXPECT_EQ(st.ticks_emitted, 2u);
    std::vector<schemas::v1::TickV1> ticks;
    bus.drain([&](core::Event& ev) {
      if (auto* t = std::get_if<schemas::v1::TickV1>(&ev)) ticks.push_back(*t);
    });
    ASSERT_EQ(ticks.size(), 2u);
    EXPECT_EQ(ticks[0].base, "SOL");
    EXPECT_EQ(ticks[0].mark_micro, 180'250'000LL);
    EXPECT_EQ(ticks[1].base, "BTC");
    EXPECT_EQ(ticks[1].mark_micro, 95'000'500'000LL);
  }

  // 2. Duplicate coin keys must follow last-wins parity with nlohmann::json (1 tick emitted).
  {
    const auto st = parse_hl_ws_message(
        R"({"channel":"allMids","data":{"mids":{"BTC":"91000.0","BTC":"92500.5"}}})",
        std::vector<std::string>{"BTC"}, kNow, bus);
    EXPECT_EQ(st.ticks_emitted, 1u);
    std::vector<schemas::v1::TickV1> ticks;
    bus.drain([&](core::Event& ev) {
      if (auto* t = std::get_if<schemas::v1::TickV1>(&ev)) ticks.push_back(*t);
    });
    ASSERT_EQ(ticks.size(), 1u);
    EXPECT_EQ(ticks[0].mark_micro, 92'500'500'000LL);
  }

  // 3. Truncated / malformed trailing JSON MUST emit 0 ticks (no partial publish).
  {
    const auto st = parse_hl_ws_message(
        R"({"channel":"allMids","data":{"mids":{"BTC":"95000.0","SOL":"180.0",BROKEN)",
        filter, kNow, bus);
    EXPECT_EQ(st.ticks_emitted, 0u);
    EXPECT_EQ(bus.drain([](core::Event&) {}), 0u);
  }

  // 4. Escaped key (\u0042TC -> "BTC") and non-string values fall back cleanly to DOM parser.
  {
    const auto st = parse_hl_ws_message(
        R"({"channel":"allMids","data":{"mids":{"\u0042TC":"96000.25","SOL":null,"ETH":3400}}})",
        filter, kNow, bus);
    EXPECT_EQ(st.ticks_emitted, 1u);
    std::vector<schemas::v1::TickV1> ticks;
    bus.drain([&](core::Event& ev) {
      if (auto* t = std::get_if<schemas::v1::TickV1>(&ev)) ticks.push_back(*t);
    });
    ASSERT_EQ(ticks.size(), 1u);
    EXPECT_EQ(ticks[0].base, "BTC");
    EXPECT_EQ(ticks[0].mark_micro, 96'000'250'000LL);
  }

  // 5. Empty filter falls back and emits all valid coins.
  {
    const auto st = parse_hl_ws_message(
        R"({"channel":"allMids","data":{"mids":{"BTC":"95000.0","ETH":"3200.0"}}})",
        std::vector<std::string>{}, kNow, bus);
    EXPECT_EQ(st.ticks_emitted, 2u);
    EXPECT_EQ(bus.drain([](core::Event&) {}), 2u);
  }
}

}  // namespace
