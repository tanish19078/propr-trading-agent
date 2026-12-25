#include "quicktrade/log/logger.h"

#include <spdlog/pattern_formatter.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>

#include <memory>
#include <mutex>

namespace quicktrade::log {
namespace {
std::shared_ptr<spdlog::logger> g_logger;
std::once_flag g_init_flag;
}  // namespace

void init(const std::string& path, spdlog::level::level_enum lvl) {
  std::call_once(g_init_flag, [&]() {
    constexpr std::size_t kRotateSize = 100ull * 1024 * 1024;
    constexpr std::size_t kMaxFiles = 5;
    auto file = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
        path, kRotateSize, kMaxFiles);
    auto console = std::make_shared<spdlog::sinks::stderr_color_sink_mt>();
    file->set_formatter(std::make_unique<spdlog::pattern_formatter>(
        R"({"ts":"%Y-%m-%dT%H:%M:%S.%fZ","lvl":"%l","msg":%v})",
        spdlog::pattern_time_type::utc));
    console->set_formatter(std::make_unique<spdlog::pattern_formatter>(
        "%H:%M:%S.%e %^%l%$ %v", spdlog::pattern_time_type::utc));
    g_logger = std::make_shared<spdlog::logger>(
        "quicktrade", spdlog::sinks_init_list{file, console});
    g_logger->set_level(lvl);
    g_logger->flush_on(spdlog::level::warn);
    spdlog::register_logger(g_logger);
  });
}

std::shared_ptr<spdlog::logger> logger() {
  std::call_once(g_init_flag, [&]() {
    if (!g_logger) {
      g_logger = spdlog::get("quicktrade");
      if (!g_logger) {
        g_logger = spdlog::stderr_color_mt("quicktrade");
      }
    }
  });
  return g_logger;
}

}  // namespace quicktrade::log
