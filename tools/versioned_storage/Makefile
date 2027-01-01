# Standalone M0/M1/M2 qualification; no change to the normal DuckDB build.
CXX ?= c++
CPPFLAGS += $(shell pkg-config --cflags openssl)
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++17 -Wall -Wextra -Wpedantic -Werror
LDLIBS += $(shell pkg-config --libs openssl)
BUILD ?= build
.PHONY: test clean
test: $(BUILD)/store_test $(BUILD)/manifest_test $(BUILD)/checkpoint_test $(BUILD)/checkpoint_overlay_test
	$(BUILD)/store_test
	$(BUILD)/manifest_test
	$(BUILD)/checkpoint_test
	$(BUILD)/checkpoint_overlay_test
$(BUILD)/store_test: store.cpp store.hpp store_test.cpp
	mkdir -p $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) store.cpp store_test.cpp $(LDFLAGS) $(LDLIBS) -o $@
$(BUILD)/manifest_test: store.cpp store.hpp block_manifest.cpp block_manifest.hpp manifest_test.cpp
	mkdir -p $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) store.cpp block_manifest.cpp manifest_test.cpp $(LDFLAGS) $(LDLIBS) -o $@
clean:
	rm -rf $(BUILD)

# Native qualification uses an independently supplied DuckDB Python wheel.
PYTHON ?= python3
.PHONY: test-native
test-native: $(BUILD)/checkpoint_tool
	$(PYTHON) native_checkpoint_test.py $(BUILD)/checkpoint_tool
$(BUILD)/checkpoint_tool: store.cpp store.hpp block_manifest.cpp block_manifest.hpp checkpoint_archive.cpp checkpoint_archive.hpp checkpoint_tool.cpp
	mkdir -p $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) store.cpp block_manifest.cpp checkpoint_archive.cpp checkpoint_tool.cpp $(LDFLAGS) $(LDLIBS) -o $@
$(BUILD)/checkpoint_test: store.cpp store.hpp block_manifest.cpp block_manifest.hpp checkpoint_archive.cpp checkpoint_archive.hpp checkpoint_test.cpp
	mkdir -p $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) store.cpp block_manifest.cpp checkpoint_archive.cpp checkpoint_test.cpp $(LDFLAGS) $(LDLIBS) -o $@

$(BUILD)/checkpoint_overlay_test: store.cpp store.hpp block_manifest.cpp block_manifest.hpp checkpoint_archive.cpp checkpoint_archive.hpp checkpoint_overlay.cpp checkpoint_overlay.hpp checkpoint_overlay_test.cpp
	mkdir -p $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) store.cpp block_manifest.cpp checkpoint_archive.cpp checkpoint_overlay.cpp checkpoint_overlay_test.cpp $(LDFLAGS) $(LDLIBS) -o $@

.PHONY: test-overlay-native
test-overlay-native: $(BUILD)/checkpoint_overlay_test
	$(PYTHON) native_overlay_test.py $(BUILD)/checkpoint_overlay_test

# Declaration and signature-ledger checks: no native link or VCS impl needed.
# Each downstream milestone adds its own check_*.cpp and SQL ledger.
.PHONY: test-contract
test-contract:
	@set -e; for source in contract/check_*.cpp; do \
		echo "Checking $$source"; \
		$(CXX) -std=c++17 -I. -I../../src/include -I../../third_party/fmt/include -fsyntax-only $$source; \
	done
	cd mvp_tests && PYTHONDONTWRITEBYTECODE=1 $(PYTHON) -m unittest test_contract_spec.ContractSpec -v
