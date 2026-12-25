#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <string>
#include <thread>

#include "quicktrade/config/config.h"
#include "quicktrade/control/dashboard_html.h"
#include "quicktrade/control/http_server.h"
#include "quicktrade/control/session_controller.h"

namespace {

using namespace quicktrade;
using namespace quicktrade::control;

config::RuntimeConfig make_test_config() {
  config::RuntimeConfig cfg;
  cfg.rules.initial_balance = core::usdc(5000);
  cfg.rules.profit_target = core::usdc(500);
  cfg.rules.max_overall_dd = core::usdc(300);
  cfg.rules.max_daily_loss = core::usdc(200);
  cfg.strategies = {
      {.name = "adaptive", .params_path = "", .enabled = true},
      {.name = "ma_cross", .params_path = "", .enabled = false},
  };
  return cfg;
}

std::string raw_tcp_get(std::uint16_t port, const std::string& path) {
#ifdef _WIN32
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == INVALID_SOCKET) return {};
#else
  int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s < 0) return {};
#endif
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
  if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
#ifdef _WIN32
    closesocket(s);
#else
    ::close(s);
#endif
    return {};
  }
  const std::string req =
      "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
  ::send(s, req.data(), static_cast<int>(req.size()), 0);
  std::string out;
  char buf[4096];
  while (true) {
    const int n = static_cast<int>(::recv(s, buf, sizeof(buf), 0));
    if (n <= 0) break;
    out.append(buf, static_cast<std::size_t>(n));
  }
#ifdef _WIN32
  closesocket(s);
#else
  ::close(s);
#endif
  return out;
}

TEST(ControlHttpTest, ParsesRequestsAndSerializesReplies) {
  auto r1 = parse_http_request(
      "GET /api/status?foo=1 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1->method, "GET");
  EXPECT_EQ(r1->path, "/api/status");
  EXPECT_EQ(r1->query, "foo=1");
  EXPECT_TRUE(r1->body.empty());

  auto r2 = parse_http_request(
      "POST /api/start HTTP/1.1\r\nContent-Length: 14\r\n\r\n{\"mode\":\"sim\"}");
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2->method, "POST");
  EXPECT_EQ(r2->path, "/api/start");
  EXPECT_EQ(r2->body, R"({"mode":"sim"})");

  EXPECT_FALSE(parse_http_request("INCOMPLETE").has_value());

  const std::string wire = serialize_http_reply(HttpReply::json(200, R"({"ok":true})"));
  EXPECT_NE(wire.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
  EXPECT_NE(wire.find("Content-Length: 11\r\n"), std::string::npos);
  EXPECT_NE(wire.find("Cache-Control: no-store\r\n"), std::string::npos);
  EXPECT_TRUE(wire.ends_with(R"({"ok":true})"));
}

TEST(ControlApiTest, ServesDashboardStrategiesAndBlocksMainnetWithoutOptIn) {
  SessionController ctrl(make_test_config(), /*allow_mainnet=*/false);

  const auto root = ctrl.handle_request({"GET", "/", "", ""}, kDashboardHtml);
  EXPECT_EQ(root.status, 200);
  EXPECT_NE(root.content_type.find("text/html"), std::string::npos);
  EXPECT_NE(root.body.find("QuickTrade"), std::string::npos);

  const auto strats = ctrl.handle_request({"GET", "/api/strategies", "", ""}, kDashboardHtml);
  EXPECT_EQ(strats.status, 200);
  const auto sj = nlohmann::json::parse(strats.body);
  EXPECT_TRUE(sj["ok"].get<bool>());
  EXPECT_FALSE(sj["mainnet_allowed"].get<bool>());
  ASSERT_EQ(sj["strategies"].size(), 2u);

  // Mainnet MUST be blocked when server was not launched with explicit opt-in.
  const auto blocked = ctrl.handle_request(
      {"POST", "/api/start", "", R"({"mode":"hyperliquid","mainnet":true,"strategy":"adaptive"})"},
      kDashboardHtml);
  EXPECT_EQ(blocked.status, 403);
  EXPECT_FALSE(nlohmann::json::parse(blocked.body)["ok"].get<bool>());

  // Invalid strategy rejected with 400.
  const auto bad_strat = ctrl.handle_request(
      {"POST", "/api/start", "", R"({"mode":"sim","strategy":"does_not_exist"})"},
      kDashboardHtml);
  EXPECT_EQ(bad_strat.status, 400);

  // Unknown route -> 404.
  EXPECT_EQ(ctrl.handle_request({"GET", "/api/nope", "", ""}, kDashboardHtml).status, 404);
}

TEST(ControlApiTest, StartsRunsKillsAndBenchmarksSimSession) {
  SessionController ctrl(make_test_config(), /*allow_mainnet=*/false);

  // 1. Fast sim run to completion.
  const auto started = ctrl.handle_request(
      {"POST", "/api/start", "",
       R"({"mode":"sim","strategy":"adaptive","ticks":600,"ticks_per_step":100,"step_delay_ms":0})"},
      kDashboardHtml);
  ASSERT_EQ(started.status, 200);

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (ctrl.is_running() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_FALSE(ctrl.is_running());

  const auto st = ctrl.status_json();
  EXPECT_EQ(st["ticks"].get<std::uint64_t>(), 600u);
  EXPECT_EQ(st["app_state"].get<std::string>(), "LIVE");
  EXPECT_FALSE(st["equity_history"].empty());

  // 2. Start paced sim session and fire EMERGENCY KILL & FLATTEN.
  const auto started2 = ctrl.handle_request(
      {"POST", "/api/start", "",
       R"({"mode":"sim","strategy":"ma_cross","ticks":5000,"ticks_per_step":25,"step_delay_ms":20})"},
      kDashboardHtml);
  ASSERT_EQ(started2.status, 200);
  std::this_thread::sleep_for(std::chrono::milliseconds(30));

  const auto killed = ctrl.handle_request({"POST", "/api/kill", "", "{}"}, kDashboardHtml);
  EXPECT_EQ(killed.status, 200);

  const auto kdeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (ctrl.is_running() && std::chrono::steady_clock::now() < kdeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  const auto after_kill = ctrl.status_json();
  EXPECT_TRUE(after_kill["kill_switch_armed"].get<bool>());
  EXPECT_EQ(after_kill["app_state"].get<std::string>(), "HALTED");

  // 3. On-demand quick benchmark endpoint.
  const auto bench = ctrl.handle_request({"POST", "/api/bench", "", "{}"}, kDashboardHtml);
  EXPECT_EQ(bench.status, 200);
  const auto bj = nlohmann::json::parse(bench.body);
  EXPECT_TRUE(bj["ok"].get<bool>());
  ASSERT_EQ(bj["results"].size(), 2u);
  EXPECT_GT(bj["results"][0]["m_ticks_per_sec"].get<double>(), 0.0);
}

TEST(ControlApiTest, RunsMultiAssetPortfolioSimulationAndReportsPerCoinPrices) {
  SessionController ctrl(make_test_config(), /*allow_mainnet=*/false);

  const auto started = ctrl.handle_request(
      {"POST", "/api/start", "",
       R"({"mode":"sim","strategy":"adaptive","assets":["BTC","ETH","SOL"],"ticks":400,"ticks_per_step":100,"step_delay_ms":0})"},
      kDashboardHtml);
  ASSERT_EQ(started.status, 200);

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (ctrl.is_running() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_FALSE(ctrl.is_running());

  const auto st = ctrl.status_json();
  EXPECT_EQ(st["asset"].get<std::string>(), "BTC,ETH,SOL");
  ASSERT_EQ(st["assets"].size(), 3u);
  EXPECT_EQ(st["ticks"].get<std::uint64_t>(), 1200u);
  ASSERT_TRUE(st["asset_prices"].is_object());
  EXPECT_GT(st["asset_prices"]["BTC"].get<double>(), 1000.0);
  EXPECT_GT(st["asset_prices"]["ETH"].get<double>(), 100.0);
  EXPECT_GT(st["asset_prices"]["SOL"].get<double>(), 10.0);
}

TEST(ControlServerTest, RealLoopbackTcpRoundTripOnEphemeralPort) {
  SessionController ctrl(make_test_config(), /*allow_mainnet=*/false);
  LocalHttpServer server("127.0.0.1", 0, [&](const HttpRequest& req) {
    return ctrl.handle_request(req, kDashboardHtml);
  });
  ASSERT_TRUE(server.start());
  ASSERT_GT(server.bound_port(), 0u);

  const std::string resp = raw_tcp_get(server.bound_port(), "/api/status");
  server.stop();

  EXPECT_NE(resp.find("HTTP/1.1 200 OK"), std::string::npos);
  const std::size_t sep = resp.find("\r\n\r\n");
  ASSERT_NE(sep, std::string::npos);
  const auto body = nlohmann::json::parse(resp.substr(sep + 4));
  EXPECT_TRUE(body["ok"].get<bool>());
  EXPECT_EQ(body["app_state"].get<std::string>(), "IDLE");
}

TEST(ControlServerTest, ConcurrentRequestsDoNotBlockEmergencyKill) {
  std::atomic<bool> slow_entered{false};
  LocalHttpServer server("127.0.0.1", 0, [&](const HttpRequest& req) -> HttpReply {
    if (req.path == "/api/slow") {
      slow_entered.store(true, std::memory_order_release);
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
      return HttpReply::json(200, R"({"ok":true,"route":"slow"})");
    }
    if (req.path == "/api/kill") {
      return HttpReply::json(200, R"({"ok":true,"route":"kill"})");
    }
    return HttpReply::error(404, "not found");
  });
  ASSERT_TRUE(server.start());
  const std::uint16_t port = server.bound_port();

  std::string slow_resp;
  std::thread slow_client([&] { slow_resp = raw_tcp_get(port, "/api/slow"); });
  struct JoinGuard {
    std::thread& t;
    ~JoinGuard() {
      if (t.joinable()) t.join();
    }
  } join_guard{slow_client};

  const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!slow_entered.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < wait_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  ASSERT_TRUE(slow_entered.load(std::memory_order_acquire));

  const auto t0 = std::chrono::steady_clock::now();
  const std::string kill_resp = raw_tcp_get(port, "/api/kill");
  const auto kill_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
          .count();

  slow_client.join();
  server.stop();

  EXPECT_NE(kill_resp.find(R"("route":"kill")"), std::string::npos);
  EXPECT_NE(slow_resp.find(R"("route":"slow")"), std::string::npos);
  EXPECT_LT(kill_ms, 150) << "emergency kill must not be blocked by slow requests (" << kill_ms
                          << " ms)";
}

}  // namespace
