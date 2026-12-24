#include <gtest/gtest.h>

#include <random>
#include <string>

#include "quicktrade/core/sha256.h"
#include "quicktrade/schemas/sign.h"
#include "quicktrade/schemas/v1.h"

using quicktrade::schemas::v1::OrderCommandV1;

namespace {
OrderCommandV1 sample(std::uint64_t seed) {
  std::mt19937_64 rng(seed);
  OrderCommandV1 c;
  c.command_uuid = "CMD" + std::to_string(rng());
  c.intent_uuid = "INT" + std::to_string(rng());
  c.order_group_id = "GRP" + std::to_string(rng());
  c.entry_intent_id = "EID" + std::to_string(rng());
  c.stop_intent_id = std::string("SID") + std::to_string(rng());
  c.tp_intent_id = std::string("TID") + std::to_string(rng());
  c.asset_base = (rng() & 1u) ? "BTC" : "ETH";
  c.entry_side = (rng() & 1u) ? "buy" : "sell";
  c.position_side = c.entry_side == "buy" ? "long" : "short";
  c.quantity_nano = static_cast<quicktrade::core::Qty>(rng() % 10'000'000ULL + 1);
  c.entry_limit_price_micro = static_cast<quicktrade::core::Price>(rng() % 100'000'000ULL + 1);
  c.stop_trigger_price_micro = static_cast<quicktrade::core::Price>(rng() % 100'000'000ULL + 1);
  c.tp_price_micro = static_cast<quicktrade::core::Price>(rng() % 100'000'000ULL + 1);
  c.expected_position_delta_micro =
      static_cast<quicktrade::core::Money>(rng() % 10'000'000ULL + 1);
  c.max_slippage_bps = static_cast<int>(rng() % 100);
  c.issued_at_ns = static_cast<quicktrade::core::Nanos>(rng());
  c.expires_at_ns = c.issued_at_ns + 5'000'000'000LL;
  return c;
}
}  // namespace

TEST(SignedCommandTest, SignThenVerifyRoundtrips) {
  for (std::uint64_t s = 1; s < 200; ++s) {
    auto c = quicktrade::schemas::sign(sample(s), "secret");
    EXPECT_TRUE(quicktrade::schemas::verify(c, "secret")) << "seed=" << s;
  }
}

TEST(SignedCommandTest, WrongSecretFails) {
  auto c = quicktrade::schemas::sign(sample(1), "secret-a");
  EXPECT_FALSE(quicktrade::schemas::verify(c, "secret-b"));
}

TEST(SignedCommandTest, AnyMutationBreaksHmac) {
  auto c = quicktrade::schemas::sign(sample(7), "shh");
  // Quantity tamper.
  auto t1 = c;
  t1.quantity_nano += 1;
  EXPECT_FALSE(quicktrade::schemas::verify(t1, "shh"));

  // Side tamper.
  auto t2 = c;
  t2.entry_side = (c.entry_side == "buy") ? "sell" : "buy";
  EXPECT_FALSE(quicktrade::schemas::verify(t2, "shh"));

  // Expiry tamper.
  auto t3 = c;
  t3.expires_at_ns += 1;
  EXPECT_FALSE(quicktrade::schemas::verify(t3, "shh"));

  // Slippage tamper.
  auto t4 = c;
  t4.max_slippage_bps += 1;
  EXPECT_FALSE(quicktrade::schemas::verify(t4, "shh"));
}

TEST(SignedCommandTest, EmptyHmacAlwaysFails) {
  auto c = sample(42);
  c.hmac_hex.clear();
  EXPECT_FALSE(quicktrade::schemas::verify(c, "x"));
}

TEST(SignedCommandTest, Sha256MatchesFips180_4Vectors) {
  EXPECT_EQ(quicktrade::core::Sha256::hex(""),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(quicktrade::core::Sha256::hex("abc"),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  EXPECT_EQ(
      quicktrade::core::Sha256::hex(
          "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
      "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  EXPECT_EQ(
      quicktrade::core::Sha256::hex(
          "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmno"
          "ijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu"),
      "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
}

TEST(SignedCommandTest, HmacSha256MatchesRfc4231Vectors) {
  // RFC 4231 Test Case 1
  const std::string k1(20, '\x0b');
  EXPECT_EQ(quicktrade::core::hmac_sha256_hex(k1, "Hi There"),
            "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");

  // RFC 4231 Test Case 2
  EXPECT_EQ(quicktrade::core::hmac_sha256_hex("Jefe", "what do ya want for nothing?"),
            "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");

  // RFC 4231 Test Case 6 (key length 131 > 64-byte block size)
  const std::string k6(131, '\xaa');
  EXPECT_EQ(
      quicktrade::core::hmac_sha256_hex(
          k6, "Test Using Larger Than Block-Size Key - Hash Key First"),
      "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
}
