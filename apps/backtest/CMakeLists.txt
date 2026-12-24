add_executable(quicktrade_backtest
  main.cpp
  historical_feeder.cpp
)
target_link_libraries(quicktrade_backtest PRIVATE quicktrade_core)
