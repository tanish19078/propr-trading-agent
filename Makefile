.PHONY: configure build test sim bench serve backtest hl-info hl-ws hl-dry-run clean \
        kill-switch-drill simulator-drill strategy-sim hyperliquid-test control-test format tidy

BUILD_DIR ?= build
BUILD_TYPE ?= Release
JOBS ?= $(shell nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)
DATA ?= data/sample_btc.csv
STRATEGY ?= adaptive
PARAMS ?= config/strategies/$(STRATEGY).yaml
ASSET ?= BTC

ifneq ($(strip $(VCPKG_ROOT)),)
  CMAKE_TOOLCHAIN_ARG = -DCMAKE_TOOLCHAIN_FILE=$(VCPKG_ROOT)/scripts/buildsystems/vcpkg.cmake
endif

$(BUILD_DIR)/build.ninja:
	cmake -B $(BUILD_DIR) -S . -G Ninja -DCMAKE_BUILD_TYPE=$(BUILD_TYPE) -DQUICKTRADE_WERROR=ON $(CMAKE_TOOLCHAIN_ARG)

configure:
	cmake -B $(BUILD_DIR) -S . -G Ninja -DCMAKE_BUILD_TYPE=$(BUILD_TYPE) -DQUICKTRADE_WERROR=ON $(CMAKE_TOOLCHAIN_ARG)

build: $(BUILD_DIR)/build.ninja
	cmake --build $(BUILD_DIR) -j$(JOBS)

test: build
	ctest --test-dir $(BUILD_DIR) -j$(JOBS) --output-on-failure --no-tests=error

kill-switch-drill: build
	$(BUILD_DIR)/tests/test_kill_switch_drill

simulator-drill: build
	$(BUILD_DIR)/tests/test_simulator_drill

strategy-sim: build
	$(BUILD_DIR)/tests/test_strategy_sim

hyperliquid-test: build
	$(BUILD_DIR)/tests/test_hyperliquid
	$(BUILD_DIR)/tests/test_hyperliquid_ws

control-test: build
	$(BUILD_DIR)/tests/test_control_server

bench: build
	$(BUILD_DIR)/apps/agent/quicktrade_agent --bench

serve: build
	$(BUILD_DIR)/apps/agent/quicktrade_agent --serve --port 8080

sim: build
	$(BUILD_DIR)/apps/agent/quicktrade_agent --sim --ticks 3000 --seed 7 --strategy $(STRATEGY)

backtest: build
	$(BUILD_DIR)/apps/backtest/quicktrade_backtest \
	  --strategy $(STRATEGY) \
	  --params $(PARAMS) --data $(DATA)

hl-info: build
	$(BUILD_DIR)/apps/agent/quicktrade_agent --hl-info-check

hl-ws: build
	$(BUILD_DIR)/apps/agent/quicktrade_agent --hl-ws-check --asset $(ASSET)

hl-dry-run: build
	$(BUILD_DIR)/apps/agent/quicktrade_agent --live-hl --dry-run --asset $(ASSET) --strategy $(STRATEGY)

format:
	find engine adapters apps tests \( -name '*.h' -o -name '*.cpp' \) \
	  -print0 | xargs -0 clang-format -i

tidy: build
	find engine adapters \( -name '*.cpp' -o -name '*.h' \) \
	  | xargs clang-tidy -p $(BUILD_DIR)

clean:
	rm -rf $(BUILD_DIR)
