# Standalone M0/M1 qualification; no change to the normal DuckDB build.
CXX ?= c++
CPPFLAGS += $(shell pkg-config --cflags openssl)
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++17 -Wall -Wextra -Wpedantic -Werror
LDLIBS += $(shell pkg-config --libs openssl)
BUILD ?= build
.PHONY: test clean
test: $(BUILD)/store_test $(BUILD)/manifest_test
	$(BUILD)/store_test
	$(BUILD)/manifest_test
$(BUILD)/store_test: store.cpp store.hpp store_test.cpp
	mkdir -p $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) store.cpp store_test.cpp $(LDFLAGS) $(LDLIBS) -o $@
$(BUILD)/manifest_test: store.cpp store.hpp block_manifest.cpp block_manifest.hpp manifest_test.cpp
	mkdir -p $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) store.cpp block_manifest.cpp manifest_test.cpp $(LDFLAGS) $(LDLIBS) -o $@
clean:
	rm -rf $(BUILD)
