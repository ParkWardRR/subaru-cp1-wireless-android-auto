# Test harness for the Subaru CP1 wireless AA transport shim
#
# Tests run on any x86_64 Linux or macOS — no firmware libraries needed
# for test_transport. test_vptr_swap needs the shim and mock transport built.
#
# Usage:
#   make           — build everything
#   make test      — build and run all tests
#   make test-unit — just the unit tests (no shim needed)
#   make test-e2e  — end-to-end (needs shim built in ../src/)

CXX      ?= g++
CXXFLAGS ?= -O2 -Wall -Wextra -std=c++14

.PHONY: all test test-unit test-e2e clean

all: test_transport test_e2e test_vptr_swap libaauto-aoap-transport.so

# Unit tests (no shim dependency)
test_transport: test_transport.cpp ../src/common.h
	$(CXX) $(CXXFLAGS) -o $@ $< -ldl -lpthread

# End-to-end test (needs shim)
test_e2e: test_e2e.cpp ../src/common.h
	$(CXX) $(CXXFLAGS) -o $@ $< -ldl -lpthread

# Full vptr-swap test (needs shim + mock transport)
test_vptr_swap: test_vptr_swap.cpp ../src/common.h
	$(CXX) $(CXXFLAGS) -o $@ $< -ldl -lpthread

# Mock firmware library (stands in for the real libaauto-aoap-transport.so)
libaauto-aoap-transport.so: mock_transport.cpp
	$(CXX) $(CXXFLAGS) -shared -fPIC -o $@ $<

# Build the shim if not already built
../src/libaauto-wifi-transport.so:
	$(MAKE) -C ../src libaauto-wifi-transport.so

test: test-unit test-e2e test-vptr

test-unit: test_transport
	@echo ""
	@echo "=== Running unit tests ==="
	./test_transport

test-e2e: test_e2e ../src/libaauto-wifi-transport.so
	@echo ""
	@echo "=== Running e2e test ==="
	./test_e2e ../src/libaauto-wifi-transport.so

test-vptr: test_vptr_swap libaauto-aoap-transport.so ../src/libaauto-wifi-transport.so
	@echo ""
	@echo "=== Running vptr-swap test ==="
	./test_vptr_swap

clean:
	rm -f test_transport test_e2e test_vptr_swap libaauto-aoap-transport.so
