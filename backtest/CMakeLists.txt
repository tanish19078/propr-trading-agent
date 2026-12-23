add_executable(propr_backtest
  main.cpp
  historical_feeder.cpp
)
target_link_libraries(propr_backtest PRIVATE propr_core)
