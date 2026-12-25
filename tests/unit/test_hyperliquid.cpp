#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "fakes/fake_clock.h"
#include "quicktrade/account/account.h"
#include "quicktrade/account/challenge_rules.h"
#include "quicktrade/app/state_machine.h"
#include "quicktrade/core/decimal.h"
#include "quicktrade/core/ulid.h"
#include "quicktrade/exec/order_manager.h"
#include "quicktrade/persist/journal.h"
#include "quicktrade/risk/kill_switch.h"
#include "quicktrade/risk/leverage_cap.h"
#include "quicktrade/risk/rate_limiter.h"
#include "quicktrade/risk/risk_engine.h"
#include "quicktrade/risk/sizing_policy.h"
#include "quicktrade/venue/http_transport.h"
#include "quicktrade/venue/hyperliquid_crypto.h"
#include "quicktrade/venue/hyperliquid_executor.h"

namespace {

using namespace quicktrade;
using namespace quicktrade::venue;

// Standard Foundry/Anvil Account #0 test key (publicly known, never used on mainnet).
constexpr std::string_view kTestPrivKey =
    "0xac0974bec39a17e36ba4a6b4d238ff944bacb478cbed5efcae784d7bf4f2ff80";
constexpr std::string_view kTestAddress = "0xf39fd6e51aad88f6f4ce6ab8827279cfffb92266";

struct RecordedRequest {
  std::string url;
  std::string body;
};

class MockHttpTransport final : public HttpTransport {
 public:
  std::vector<RecordedRequest> requests;
  std::string meta_response =
      R"({"universe":[{"name":"BTC","szDecimals":5,"maxLeverage":50},{"name":"ETH","szDecimals":4,"maxLeverage":50}]})";
  std::string mids_response = R"({"BTC":"65000.5","ETH":"3200.25","kPEPE":"0.000012345678"})";
  std::string clearinghouse_response = R"({
    "marginSummary": {
      "accountValue": "10000.50",
      "totalNtlPos": "6500.00",
      "totalRawUsd": "3500.50"
    },
    "withdrawable": "8000.25",
    "assetPositions": [
      {
        "position": {
          "coin": "BTC",
          "szi": "0.1",
          "entryPx": "64500.0",
          "unrealizedPnl": "50.05",
          "marginUsed": "1300.00",
          "leverage": {"type": "cross", "value": 5}
        }
      }
    ]
  })";
  std::string open_orders_response =
      R"([{"coin":"BTC","oid":123456789,"side":"B","limitPx":"64000","sz":"0.05"}])";
  std::string frontend_open_orders_response =
      R"([{"coin":"BTC","oid":999001,"side":"A","limitPx":"63000","sz":"0.01","reduceOnly":true,"isTrigger":true,"triggerPx":"64000","orderType":"Stop Market","cloid":"0x11111111111111111111111111111111"}])";
  std::string candles_response =
      R"([{"t":1700000000000,"T":1700000299999,"s":"BTC","i":"5m","o":"65000.0","h":"65250.5","l":"64900.25","c":"65123.75","v":"12.345","n":87},{"t":1700000300000,"T":1700000599999,"s":"BTC","i":"5m","o":"65123.75","h":"65300.0","l":"65100.0","c":"65280.5","v":"9.5","n":64}])";
  std::string exchange_order_response =
      R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"filled":{"totalSz":"0.01","avgPx":"65010.0","oid":987654321}}]}}})";
  std::string exchange_cancel_response =
      R"({"status":"ok","response":{"type":"cancel","data":{"statuses":["success"]}}})";
  std::string exchange_modify_response =
      R"({"status":"ok","response":{"type":"default"}})";

  int exchange_post_count = 0;

  HttpResponse post_json(std::string_view url, std::string_view body, long /*timeout_ms*/) override {
    requests.push_back({std::string(url), std::string(body)});
    if (url.ends_with("/info")) {
      const auto j = nlohmann::json::parse(body);
      const std::string t = j.value("type", "");
      if (t == "meta") return {200, meta_response, ""};
      if (t == "allMids") return {200, mids_response, ""};
      if (t == "clearinghouseState") return {200, clearinghouse_response, ""};
      if (t == "openOrders") return {200, open_orders_response, ""};
      if (t == "frontendOpenOrders") return {200, frontend_open_orders_response, ""};
      if (t == "candleSnapshot") return {200, candles_response, ""};
      return {400, R"({"error":"unknown info type"})", ""};
    }
    if (url.ends_with("/exchange")) {
      ++exchange_post_count;
      const auto j = nlohmann::json::parse(body);
      const std::string t = j["action"].value("type", "");
      if (t == "order") return {200, exchange_order_response, ""};
      if (t == "cancel") return {200, exchange_cancel_response, ""};
      if (t == "modify") return {200, exchange_modify_response, ""};
    }
    return {404, "", "not found"};
  }
};

TEST(HyperliquidCryptoTest, Keccak256MatchesEthereumVectors) {
  const auto empty = keccak256("");
  EXPECT_EQ(bytes_to_hex_0x(empty.data(), empty.size()),
            "0xc5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470");

  const auto abc = keccak256("abc");
  EXPECT_EQ(bytes_to_hex_0x(abc.data(), abc.size()),
            "0x4e03657aea45a94fc7d47ba826c8d667c0d1e6e33a64a036ec44f58fa12d6c45");

  const auto agent = keccak256("Agent(string source,bytes32 connectionId)");
  EXPECT_NE(bytes_to_hex_0x(agent.data(), agent.size()),
            bytes_to_hex_0x(empty.data(), empty.size()));
}

TEST(HyperliquidCryptoTest, MsgPackOrderAndCancelMatchHyperliquidSchema) {
  HlOrderWire ord;
  ord.asset = 0;
  ord.is_buy = true;
  ord.price = "65000";
  ord.size = "0.01";
  ord.reduce_only = false;
  ord.is_trigger = false;
  ord.tif = "Ioc";

  const auto mp = pack_order_action({ord}, "na");
  ASSERT_FALSE(mp.empty());
  // Top-level fixmap(3): "type":"order", "orders":[...], "grouping":"na"
  EXPECT_EQ(mp[0], 0x83);
  EXPECT_EQ(mp[1], 0xA4);  // fixstr(4) "type"
  EXPECT_EQ(std::string(reinterpret_cast<const char*>(mp.data() + 2), 4), "type");
  EXPECT_EQ(mp[6], 0xA5);  // fixstr(5) "order"
  EXPECT_EQ(std::string(reinterpret_cast<const char*>(mp.data() + 7), 5), "order");
  // Trailing field must be "grouping":"na"
  ASSERT_GE(mp.size(), 12u);
  const std::string tail(reinterpret_cast<const char*>(mp.data() + mp.size() - 12), 12);
  EXPECT_EQ(tail.substr(1, 8), "grouping");
  EXPECT_EQ(tail.substr(10, 2), "na");

  const auto cancel_mp = pack_cancel_action({HlCancelWire{.asset = 1, .oid = 42}});
  ASSERT_FALSE(cancel_mp.empty());
  EXPECT_EQ(cancel_mp[0], 0x82);  // fixmap(2): "type":"cancel", "cancels":[...]
}

TEST(HyperliquidCryptoTest, SignerDerivesKnownEthereumAddressAndRecoversEip712) {
  auto signer_res = HyperliquidSigner::from_hex_key(kTestPrivKey);
  ASSERT_TRUE(signer_res.has_value()) << signer_res.error().message;
  const auto& signer = *signer_res;
  EXPECT_EQ(signer.address_hex(), kTestAddress);

  HlOrderWire ord;
  ord.asset = 0;
  ord.is_buy = true;
  ord.price = "65000";
  ord.size = "0.01";
  ord.tif = "Ioc";
  ord.cloid = cloid_from_id("intent-001");
  EXPECT_EQ(ord.cloid->size(), 34u);  // "0x" + 32 hex chars

  const auto mp = pack_order_action({ord}, "na");
  constexpr std::uint64_t kNonce = 1700000000123ULL;

  auto sig_test_1 = signer.sign_l1_action(mp, kNonce, /*is_mainnet=*/false);
  auto sig_test_2 = signer.sign_l1_action(mp, kNonce, /*is_mainnet=*/false);
  auto sig_main = signer.sign_l1_action(mp, kNonce, /*is_mainnet=*/true);
  ASSERT_TRUE(sig_test_1.has_value());
  ASSERT_TRUE(sig_test_2.has_value());
  ASSERT_TRUE(sig_main.has_value());

  // RFC 6979 determinism.
  EXPECT_EQ(sig_test_1->r, sig_test_2->r);
  EXPECT_EQ(sig_test_1->s, sig_test_2->s);
  EXPECT_EQ(sig_test_1->v, sig_test_2->v);
  EXPECT_EQ(sig_test_1->r.size(), 66u);
  EXPECT_EQ(sig_test_1->s.size(), 66u);
  EXPECT_TRUE(sig_test_1->v == 27 || sig_test_1->v == 28);
  // EIP-2 low-S check: most-significant nibble of s must be <= 7.
  EXPECT_LE(sig_test_1->s[2], '7');

  // Testnet ("b") and mainnet ("a") signatures MUST differ.
  EXPECT_NE(sig_test_1->r, sig_main->r);

  // Full ECDSA recovery check for both testnet and mainnet phantom-agent digests.
  const Bytes32 conn_id = l1_action_hash(mp, kNonce);
  const Bytes32 test_digest = eip712_phantom_agent_digest(conn_id, false);
  const Bytes32 main_digest = eip712_phantom_agent_digest(conn_id, true);
  EXPECT_TRUE(HyperliquidSigner::verify_digest(test_digest, *sig_test_1, kTestAddress));
  EXPECT_TRUE(HyperliquidSigner::verify_digest(main_digest, *sig_main, kTestAddress));

  // Cross-network and tamper verification MUST fail.
  EXPECT_FALSE(HyperliquidSigner::verify_digest(main_digest, *sig_test_1, kTestAddress));
  EXPECT_FALSE(HyperliquidSigner::verify_digest(
      test_digest, *sig_test_1, "0x000000000000000000000000000000000000dead"));
  Bytes32 mutated = test_digest;
  mutated[0] ^= 0x01;
  EXPECT_FALSE(HyperliquidSigner::verify_digest(mutated, *sig_test_1, kTestAddress));

  // Vault address alters action_hash & digest.
  auto vault = parse_eth_address("0x1111111111111111111111111111111111111111");
  ASSERT_TRUE(vault.has_value());
  EXPECT_NE(l1_action_hash(mp, kNonce, *vault), conn_id);
}

TEST(HyperliquidCryptoTest, WireFormattingEnforcesSigFigsAndSzDecimals) {
  // Size truncates DOWN to szDecimals and trims trailing zeros.
  EXPECT_EQ(format_hl_size(123'456'789LL, 5), "0.12345");
  EXPECT_EQ(format_hl_size(500'000'000LL, 4), "0.5");
  EXPECT_EQ(format_hl_size(2'000'000'000LL, 2), "2");
  EXPECT_EQ(format_hl_size(1'000LL, 5), "0");

  // BTC perp (szDecimals=5 -> max_dec=1, >=5 int digits -> integer price).
  EXPECT_EQ(format_hl_price(65'000'500'000LL, 5, false), "65000");
  EXPECT_EQ(format_hl_price(65'000'500'000LL, 5, true), "65001");
  EXPECT_EQ(format_hl_price(123'456'000'000LL, 5, false), "123456");

  // ETH perp (szDecimals=4 -> max_dec=2, 4 int digits -> max 1 decimal for 5 sig figs).
  EXPECT_EQ(format_hl_price(3'215'670'000LL, 4, false), "3215.6");
  EXPECT_EQ(format_hl_price(3'215'670'000LL, 4, true), "3215.7");

  // SOL perp (szDecimals=2 -> max_dec=4, 3 int digits -> max 2 decimals for 5 sig figs).
  EXPECT_EQ(format_hl_price(145'678'000LL, 2, false), "145.67");
  EXPECT_EQ(format_hl_price(145'678'000LL, 2, true), "145.68");

  // Sub-$1 perp (szDecimals=0 -> max_dec=6, max 5 sig figs).
  EXPECT_EQ(format_hl_price(123'456LL, 0, false), "0.12345");
  EXPECT_EQ(format_hl_price(123'456LL, 0, true), "0.12346");
  EXPECT_EQ(format_hl_price(1'234LL, 0, false), "0.001234");
}

TEST(HyperliquidExecutorTest, MainnetGuardBlocksWithoutExplicitOptIn) {
  MockHttpTransport http;
  test_support::FakeClock clock{1'700'000'000LL * 1'000'000'000LL};

  // Mainnet without allow_mainnet MUST be rejected.
  {
    auto signer = HyperliquidSigner::from_hex_key(kTestPrivKey);
    ASSERT_TRUE(signer.has_value());
    HyperliquidConfig cfg;
    cfg.mainnet = true;
    cfg.allow_mainnet = false;
    auto res = HyperliquidExecutor::create(cfg, std::move(*signer), http, clock);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, core::Error::Code::StateError);
  }

  // Mainnet WITH allow_mainnet succeeds and points to mainnet URL.
  {
    auto signer = HyperliquidSigner::from_hex_key(kTestPrivKey);
    ASSERT_TRUE(signer.has_value());
    HyperliquidConfig cfg;
    cfg.mainnet = true;
    cfg.allow_mainnet = true;
    auto res = HyperliquidExecutor::create(cfg, std::move(*signer), http, clock);
    ASSERT_TRUE(res.has_value()) << res.error().message;
    EXPECT_TRUE((*res)->is_mainnet());
    EXPECT_EQ((*res)->base_url(), kHyperliquidMainnetUrl);
  }

  // Default config targets testnet.
  {
    auto signer = HyperliquidSigner::from_hex_key(kTestPrivKey);
    ASSERT_TRUE(signer.has_value());
    HyperliquidConfig cfg;
    auto res = HyperliquidExecutor::create(cfg, std::move(*signer), http, clock);
    ASSERT_TRUE(res.has_value()) << res.error().message;
    EXPECT_FALSE((*res)->is_mainnet());
    EXPECT_EQ((*res)->base_url(), kHyperliquidTestnetUrl);
  }
}

TEST(HyperliquidExecutorTest, MockHttpOrderFlowPlaceNormalTpslCancelCloseAndDryRun) {
  MockHttpTransport http;
  test_support::FakeClock clock{1'700'000'000LL * 1'000'000'000LL};
  auto signer = HyperliquidSigner::from_hex_key(kTestPrivKey);
  ASSERT_TRUE(signer.has_value());

  HyperliquidConfig cfg;
  auto exec_res = HyperliquidExecutor::create(cfg, std::move(*signer), http, clock);
  ASSERT_TRUE(exec_res.has_value()) << exec_res.error().message;
  auto& exec = **exec_res;

  // 1. Refresh universe meta and live mids (ignores >6-decimal meme dust gracefully).
  auto meta_n = exec.refresh_meta();
  ASSERT_TRUE(meta_n.has_value());
  EXPECT_EQ(*meta_n, 2u);
  auto mids = exec.fetch_all_mids();
  ASSERT_TRUE(mids.has_value());
  EXPECT_EQ(mids->at("BTC"), 65'000'500'000LL);

  // 2. Clearinghouse sync matches Hyperliquid accountValue exactly.
  account::Account acct;
  auto ch = exec.fetch_clearinghouse_state(acct);
  ASSERT_TRUE(ch.has_value()) << ch.error().message;
  EXPECT_EQ(ch->account_value_micro, 10'000'500'000LL);
  EXPECT_EQ(acct.equity(), 10'000'500'000LL);
  EXPECT_EQ(ch->open_positions, 1u);
  EXPECT_TRUE(acct.has_open_position("BTC"));

  // Clear position so RiskEngine approves a fresh entry.
  acct.clear_positions();

  // 3. Full RiskEngine -> OrderManager -> HyperliquidExecutor flow with normalTpsl brackets.
  account::ChallengeRules rules;
  rules.initial_balance = acct.equity();
  rules.max_overall_dd_abs = core::usdc(600);
  rules.max_daily_loss_abs = core::usdc(300);

  app::StateMachine sm;
  sm.transition(app::AppState::Reconciling);
  sm.transition(app::AppState::Live);

  risk::KillSwitch kill({}, clock);
  risk::RateLimiter rate(600, 300, clock);
  risk::LeverageCap lev(3, 2);
  risk::SizingPolicy sizing;
  core::Ulid ulid{99};
  const std::string hmac_secret = "test-hmac-secret";
  risk::RiskEngine risk_engine(acct, rules, sm, kill, rate, lev, sizing, ulid, clock, hmac_secret);
  risk_engine.set_daily_snapshot(acct.equity());

  persist::Journal journal(":memory:");
  exec::OrderManager om(exec, journal, sm, clock, hmac_secret);

  schemas::v1::IntentV1 intent;
  intent.intent_uuid = ulid.next();
  intent.strategy_name = "adaptive";
  intent.kind = schemas::v1::IntentKindV1::OpenLong;
  intent.asset_base = "BTC";
  intent.quantity_nano = 10'000'000LL;  // 0.01 BTC
  intent.suggested_entry_price_micro = 65'000'000'000LL;
  intent.stop_loss_price_micro = 64'000'000'000LL;
  intent.take_profit_price_micro = 67'000'000'000LL;
  intent.emitted_at_ns = clock.now_ns();

  auto dec = risk_engine.evaluate(intent);
  ASSERT_NE(dec.outcome, schemas::v1::RiskOutcomeV1::Reject) << dec.detail;
  ASSERT_TRUE(dec.command.has_value());

  const auto rep = om.execute(*dec.command);
  EXPECT_EQ(rep.status, schemas::v1::ExecutionStatusV1::Filled);
  EXPECT_EQ(rep.filled_quantity_nano, 10'000'000LL);
  EXPECT_EQ(rep.average_fill_price_micro, 65'010'000'000LL);
  EXPECT_EQ(http.exchange_post_count, 1);

  // Verify wire JSON structure + cryptographic signature recovery of the posted /exchange payload.
  const auto& last_req = http.requests.back();
  EXPECT_TRUE(last_req.url.ends_with("/exchange"));
  const auto posted = nlohmann::json::parse(last_req.body);
  EXPECT_EQ(posted["action"]["type"], "order");
  EXPECT_EQ(posted["action"]["grouping"], "normalTpsl");
  ASSERT_EQ(posted["action"]["orders"].size(), 3u);
  EXPECT_EQ(posted["action"]["orders"][0]["r"], false);
  EXPECT_EQ(posted["action"]["orders"][1]["r"], true);
  EXPECT_EQ(posted["action"]["orders"][1]["t"]["trigger"]["tpsl"], "sl");
  EXPECT_EQ(posted["action"]["orders"][2]["r"], true);
  EXPECT_EQ(posted["action"]["orders"][2]["t"]["trigger"]["tpsl"], "tp");
  EXPECT_TRUE(posted["vaultAddress"].is_null());

  // Reconstruct the exact wire vector from the posted JSON and recover signer address!
  std::vector<HlOrderWire> wires;
  for (const auto& oj : posted["action"]["orders"]) {
    HlOrderWire w;
    w.asset = oj["a"].get<std::uint32_t>();
    w.is_buy = oj["b"].get<bool>();
    w.price = oj["p"].get<std::string>();
    w.size = oj["s"].get<std::string>();
    w.reduce_only = oj["r"].get<bool>();
    if (oj["t"].contains("limit")) {
      w.is_trigger = false;
      w.tif = oj["t"]["limit"]["tif"].get<std::string>();
    } else {
      w.is_trigger = true;
      w.trigger_is_market = oj["t"]["trigger"]["isMarket"].get<bool>();
      w.trigger_px = oj["t"]["trigger"]["triggerPx"].get<std::string>();
      w.tpsl = oj["t"]["trigger"]["tpsl"].get<std::string>();
    }
    if (oj.contains("c")) w.cloid = oj["c"].get<std::string>();
    wires.push_back(std::move(w));
  }
  const auto expected_mp = pack_order_action(wires, "normalTpsl");
  const auto nonce = posted["nonce"].get<std::uint64_t>();
  const Bytes32 expected_digest =
      eip712_phantom_agent_digest(l1_action_hash(expected_mp, nonce), /*is_mainnet=*/false);
  HlSignature posted_sig{
      .r = posted["signature"]["r"].get<std::string>(),
      .s = posted["signature"]["s"].get<std::string>(),
      .v = posted["signature"]["v"].get<int>(),
  };
  EXPECT_TRUE(HyperliquidSigner::verify_digest(expected_digest, posted_sig, kTestAddress));

  // 4. cancel_all fetches openOrders and sends signed batch cancel.
  const auto cancel_rep = exec.cancel_all();
  EXPECT_EQ(cancel_rep.status, schemas::v1::ExecutionStatusV1::Cancelled);
  EXPECT_EQ(http.exchange_post_count, 2);
  const auto cancel_body = nlohmann::json::parse(http.requests.back().body);
  EXPECT_EQ(cancel_body["action"]["type"], "cancel");
  ASSERT_EQ(cancel_body["action"]["cancels"].size(), 1u);
  EXPECT_EQ(cancel_body["action"]["cancels"][0]["o"], 123456789u);

  // 5. close() sends aggressive reduce-only IOC sell order.
  const auto close_rep = exec.close("BTC", "long", 10'000'000LL);
  EXPECT_EQ(close_rep.status, schemas::v1::ExecutionStatusV1::Filled);
  EXPECT_EQ(http.exchange_post_count, 3);
  const auto close_body = nlohmann::json::parse(http.requests.back().body);
  EXPECT_EQ(close_body["action"]["orders"][0]["b"], false);
  EXPECT_EQ(close_body["action"]["orders"][0]["r"], true);

  // 6. dry_run mode signs locally and NEVER sends POST /exchange.
  auto dry_signer = HyperliquidSigner::from_hex_key(kTestPrivKey);
  ASSERT_TRUE(dry_signer.has_value());
  HyperliquidConfig dry_cfg;
  dry_cfg.dry_run = true;
  auto dry_exec = HyperliquidExecutor::create(dry_cfg, std::move(*dry_signer), http, clock);
  ASSERT_TRUE(dry_exec.has_value());
  const int before_posts = http.exchange_post_count;
  const auto dry_rep = (*dry_exec)->place(*dec.command);
  EXPECT_EQ(dry_rep.status, schemas::v1::ExecutionStatusV1::Accepted);
  EXPECT_EQ(dry_rep.detail, "dry_run");
  EXPECT_EQ(http.exchange_post_count, before_posts);
}

TEST(HyperliquidExecutorTest, FetchCandlesParsesFixedPointOhlcvAndValidatesRequest) {
  MockHttpTransport http;
  auto res = HyperliquidExecutor::fetch_candles(
      http, "BTC", "5m", 1'700'000'000'000LL, 1'700'000'600'000LL, /*mainnet=*/false);
  ASSERT_TRUE(res.has_value()) << res.error().message;
  ASSERT_EQ(res->size(), 2u);

  EXPECT_EQ((*res)[0].coin, "BTC");
  EXPECT_EQ((*res)[0].open_ms, 1'700'000'000'000LL);
  EXPECT_EQ((*res)[0].close_ms, 1'700'000'299'999LL);
  EXPECT_EQ((*res)[0].open_micro, 65'000'000'000LL);
  EXPECT_EQ((*res)[0].high_micro, 65'250'500'000LL);
  EXPECT_EQ((*res)[0].low_micro, 64'900'250'000LL);
  EXPECT_EQ((*res)[0].close_micro, 65'123'750'000LL);
  EXPECT_EQ((*res)[0].volume_nano, 12'345'000'000LL);
  EXPECT_EQ((*res)[0].trades, 87);
  EXPECT_EQ((*res)[1].close_micro, 65'280'500'000LL);

  ASSERT_EQ(http.requests.size(), 1u);
  const auto req = nlohmann::json::parse(http.requests[0].body);
  EXPECT_EQ(req["type"], "candleSnapshot");
  EXPECT_EQ(req["req"]["coin"], "BTC");
  EXPECT_EQ(req["req"]["interval"], "5m");

  // Invalid time window must fail fast without hitting transport.
  auto bad = HyperliquidExecutor::fetch_candles(http, "BTC", "5m", 2000, 1000, false);
  EXPECT_FALSE(bad.has_value());
}

TEST(HyperliquidExecutorTest, AmendStopLossSignsModifyActionAndResolvesFrontendOpenOrders) {
  MockHttpTransport http;
  test_support::FakeClock clock{1'700'000'000LL * 1'000'000'000LL};
  auto signer = HyperliquidSigner::from_hex_key(kTestPrivKey);
  ASSERT_TRUE(signer.has_value());

  auto exec_res = HyperliquidExecutor::create(HyperliquidConfig{}, std::move(*signer), http, clock);
  ASSERT_TRUE(exec_res.has_value());
  auto& exec = **exec_res;
  ASSERT_TRUE(exec.refresh_meta().has_value());

  // 1. Detailed frontendOpenOrders parses triggerPx, reduceOnly, orderType, and cloid.
  auto det = exec.fetch_open_orders_detailed();
  ASSERT_TRUE(det.has_value());
  ASSERT_EQ(det->size(), 1u);
  EXPECT_EQ((*det)[0].oid, 999001ULL);
  EXPECT_TRUE((*det)[0].reduce_only);
  EXPECT_TRUE((*det)[0].is_trigger);
  EXPECT_EQ((*det)[0].trigger_px_micro, 64'000'000'000LL);
  EXPECT_EQ((*det)[0].order_type, "Stop Market");

  // 2. amend_stop_loss resolves oid via frontendOpenOrders and signs L1 `modify` action.
  auto oid_res = exec.amend_stop_loss("BTC", core::PositionSide::Long, 10'000'000LL,
                                      65'200'000'000LL);
  ASSERT_TRUE(oid_res.has_value()) << oid_res.error().message;
  EXPECT_EQ(*oid_res, 999001ULL);
  EXPECT_EQ(http.exchange_post_count, 1);

  const auto posted = nlohmann::json::parse(http.requests.back().body);
  EXPECT_EQ(posted["action"]["type"], "modify");
  EXPECT_EQ(posted["action"]["oid"], 999001ULL);
  EXPECT_EQ(posted["action"]["order"]["r"], true);
  EXPECT_EQ(posted["action"]["order"]["b"], false);
  EXPECT_EQ(posted["action"]["order"]["t"]["trigger"]["tpsl"], "sl");
  EXPECT_EQ(posted["action"]["order"]["t"]["trigger"]["triggerPx"], "65200");

  // Cryptographically verify EIP-712 signature over pack_modify_action bytes!
  HlOrderWire wire;
  wire.asset = posted["action"]["order"]["a"].get<std::uint32_t>();
  wire.is_buy = posted["action"]["order"]["b"].get<bool>();
  wire.price = posted["action"]["order"]["p"].get<std::string>();
  wire.size = posted["action"]["order"]["s"].get<std::string>();
  wire.reduce_only = posted["action"]["order"]["r"].get<bool>();
  wire.is_trigger = true;
  wire.trigger_is_market = posted["action"]["order"]["t"]["trigger"]["isMarket"].get<bool>();
  wire.trigger_px = posted["action"]["order"]["t"]["trigger"]["triggerPx"].get<std::string>();
  wire.tpsl = posted["action"]["order"]["t"]["trigger"]["tpsl"].get<std::string>();
  const auto mp = pack_modify_action(999001ULL, wire);
  const auto nonce = posted["nonce"].get<std::uint64_t>();
  const auto digest = eip712_phantom_agent_digest(l1_action_hash(mp, nonce), /*is_mainnet=*/false);
  HlSignature sig{posted["signature"]["r"], posted["signature"]["s"], posted["signature"]["v"]};
  EXPECT_TRUE(HyperliquidSigner::verify_digest(digest, sig, kTestAddress));
}

TEST(HyperliquidExecutorTest, CloseUsesLiveWsUpdatedMidAndRefreshesStaleMark) {
  MockHttpTransport http;
  test_support::FakeClock clock{1'700'000'000LL * 1'000'000'000LL};
  auto signer = HyperliquidSigner::from_hex_key(kTestPrivKey);
  ASSERT_TRUE(signer.has_value());

  auto exec_res = HyperliquidExecutor::create(HyperliquidConfig{}, std::move(*signer), http, clock);
  ASSERT_TRUE(exec_res.has_value());
  auto& exec = **exec_res;
  ASSERT_TRUE(exec.refresh_meta().has_value());
  ASSERT_TRUE(exec.fetch_all_mids().has_value());  // boot BTC mid = 65000

  // 1. Live WS tick moves BTC +15% to 74,750: emergency close must price off 74,750,
  //    NOT the stale boot mid of 65,000, and needs zero extra /info call.
  exec.update_mid("BTC", 74'750'000'000LL, clock.now_ns());
  const std::size_t reqs_before = http.requests.size();
  const auto close1 = exec.close("BTC", "long", 10'000'000LL);
  EXPECT_EQ(close1.status, schemas::v1::ExecutionStatusV1::Filled);
  EXPECT_EQ(http.requests.size(), reqs_before + 1);  // only POST /exchange, no /info fetch
  const auto posted1 = nlohmann::json::parse(http.requests.back().body);
  // 74,750 * (1 - 0.03) = 72,507.5 -> 5 sig figs floor = "72507"
  EXPECT_EQ(posted1["action"]["orders"][0]["p"], "72507");

  // 2. Clearinghouse reconcile also stamps open positions with live WS mid (74,750).
  account::Account acct;
  ASSERT_TRUE(exec.fetch_clearinghouse_state(acct).has_value());
  const auto pos = acct.open_positions();
  ASSERT_EQ(pos.size(), 1u);
  EXPECT_EQ(pos[0].mark_price, 74'750'000'000LL);

  // 3. Advance clock past 5s staleness window: close() must automatically refresh allMids!
  clock.advance(6'000'000'000LL);
  const std::size_t reqs_before_stale = http.requests.size();
  const auto close2 = exec.close("BTC", "long", 10'000'000LL);
  EXPECT_EQ(close2.status, schemas::v1::ExecutionStatusV1::Filled);
  EXPECT_EQ(http.requests.size(), reqs_before_stale + 2);  // /info allMids + /exchange
  const auto posted2 = nlohmann::json::parse(http.requests.back().body);
  // Fresh allMids mock returns 65000; 65000 * 0.97 = 63050.
  EXPECT_EQ(posted2["action"]["orders"][0]["p"], "63050");
}

TEST(HyperliquidCryptoTest, ConcurrentMultiThreadedSigningIsDeterministicAndThreadSafe) {
  auto signer = HyperliquidSigner::from_hex_key(kTestPrivKey);
  ASSERT_TRUE(signer.has_value());
  const Bytes32 digest = keccak256("concurrent-secp256k1-vector");
  const auto ref = signer->sign_digest(digest);
  ASSERT_TRUE(ref.has_value());
  ASSERT_TRUE(HyperliquidSigner::verify_digest(digest, *ref, kTestAddress));

  std::atomic<int> failures{0};
  std::vector<std::thread> workers;
  for (int t = 0; t < 4; ++t) {
    workers.emplace_back([&, t]() {
      for (int i = 0; i < 40; ++i) {
        const auto sig = signer->sign_digest(digest);
        if (!sig.has_value() || sig->r != ref->r || sig->s != ref->s || sig->v != ref->v ||
            !HyperliquidSigner::verify_digest(digest, *sig, kTestAddress)) {
          failures.fetch_add(1, std::memory_order_relaxed);
        }
        const Bytes32 unique_d = keccak256("thread-" + std::to_string(t) + "-" + std::to_string(i));
        const auto usig = signer->sign_digest(unique_d);
        if (!usig.has_value() || !HyperliquidSigner::verify_digest(unique_d, *usig, kTestAddress)) {
          failures.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }
  for (auto& w : workers) w.join();
  EXPECT_EQ(failures.load(), 0);
}

}  // namespace
