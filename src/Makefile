# Makefile for Subaru CP1 Wireless Android Auto
#
# Target: x86_64 Linux (Intel Atom, kernel 4.9+, glibc)
# The CP1's Linux guest is ADIT Genivi6 (mel-automotive-adit), x86_64.
#
# For native build on the CP1 itself (if toolchain available):
#   make
#
# For cross-compilation from another Linux host:
#   make CXX=x86_64-linux-gnu-g++
#
# For static linking (no glibc version dependency):
#   make STATIC=1 CXX=x86_64-linux-musl-g++

CXX      ?= g++
CXXFLAGS ?= -O2 -Wall -Wextra -std=c++14 -fPIC
LDFLAGS  ?=

ifdef STATIC
  LDFLAGS += -static
endif

.PHONY: all clean install

all: libaauto-wifi-transport.so aa-wifi-orchestrator

# The LD_PRELOAD shim — a shared library loaded into androidauto_ps
libaauto-wifi-transport.so: wifi_transport.cpp common.h
	$(CXX) $(CXXFLAGS) -shared -o $@ $< -ldl -lpthread

# The orchestrator daemon — a standalone binary
aa-wifi-orchestrator: orchestrator.cpp common.h
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $< -lpthread

clean:
	rm -f libaauto-wifi-transport.so aa-wifi-orchestrator

# Install to /opt/wifi-aa on the CP1
# (requires root or remount rw)
INSTALL_DIR ?= /opt/wifi-aa

install: all
	mkdir -p $(INSTALL_DIR)
	cp libaauto-wifi-transport.so aa-wifi-orchestrator $(INSTALL_DIR)/
	cp aa-wifi.sh $(INSTALL_DIR)/ 2>/dev/null || true
	@echo "Installed to $(INSTALL_DIR)"
	@echo "Start with: $(INSTALL_DIR)/aa-wifi.sh"
