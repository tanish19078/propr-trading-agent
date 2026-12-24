include(GoogleTest)

set(TEST_FAKES_HEADERS fakes/fake_clock.h)

function(add_quicktrade_test name path)
  add_executable(${name} ${path} ${TEST_FAKES_HEADERS})
  target_link_libraries(${name} PRIVATE quicktrade_core GTest::gtest GTest::gtest_main)
  target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  gtest_discover_tests(${name})
endfunction()

# Foundation
add_quicktrade_test(test_ulid              unit/test_ulid.cpp)
add_quicktrade_test(test_clock             unit/test_clock.cpp)
add_quicktrade_test(test_decimal           unit/test_decimal.cpp)
add_quicktrade_test(test_rate_limiter      unit/test_rate_limiter.cpp)
add_quicktrade_test(test_sizing_policy     unit/test_sizing_policy.cpp)
add_quicktrade_test(test_account_equity    unit/test_account_equity.cpp)
add_quicktrade_test(test_kill_switch       unit/test_kill_switch.cpp)
add_quicktrade_test(test_journal_replay    unit/test_journal_replay.cpp)

# Architecture
add_quicktrade_test(test_state_machine     unit/test_state_machine.cpp)
add_quicktrade_test(test_preflight         unit/test_preflight.cpp)
add_quicktrade_test(test_schemas_roundtrip unit/test_schemas_roundtrip.cpp)
add_quicktrade_test(test_signed_command    unit/test_signed_command.cpp)
add_quicktrade_test(test_risk_engine       unit/test_risk_engine.cpp)
add_quicktrade_test(test_invariants        unit/test_invariants.cpp)

# Integration / drills
add_quicktrade_test(test_kill_switch_drill integration/test_kill_switch_drill.cpp)
add_quicktrade_test(test_simulator_drill   integration/test_simulator_drill.cpp)

if(TARGET quicktrade_hyperliquid)
  add_executable(test_hyperliquid unit/test_hyperliquid.cpp ${TEST_FAKES_HEADERS})
  target_link_libraries(test_hyperliquid PRIVATE quicktrade_hyperliquid GTest::gtest GTest::gtest_main)
  target_include_directories(test_hyperliquid PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  gtest_discover_tests(test_hyperliquid)

  add_executable(test_hyperliquid_ws unit/test_hyperliquid_ws.cpp ${TEST_FAKES_HEADERS})
  target_link_libraries(test_hyperliquid_ws PRIVATE quicktrade_hyperliquid GTest::gtest GTest::gtest_main)
  target_include_directories(test_hyperliquid_ws PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  gtest_discover_tests(test_hyperliquid_ws)
endif()

if(TARGET quicktrade_control)
  add_executable(test_control_server unit/test_control_server.cpp ${TEST_FAKES_HEADERS})
  target_link_libraries(test_control_server PRIVATE quicktrade_control GTest::gtest GTest::gtest_main)
  if(WIN32)
    target_link_libraries(test_control_server PRIVATE ws2_32)
  endif()
  target_include_directories(test_control_server PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  gtest_discover_tests(test_control_server)
endif()

add_executable(test_strategy_sim integration/test_strategy_sim.cpp
  integration/sim_harness.h ${TEST_FAKES_HEADERS})
target_link_libraries(test_strategy_sim PRIVATE quicktrade_core GTest::gtest GTest::gtest_main)
target_include_directories(test_strategy_sim PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(test_strategy_sim PRIVATE
  STRATEGIES_DIR="${CMAKE_SOURCE_DIR}/config/strategies"
)
gtest_discover_tests(test_strategy_sim)
