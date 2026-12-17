#!/bin/sh
# aa-wifi.sh — start wireless Android Auto on the CP1
#
# This script:
#   1. Starts the orchestrator daemon (BT + Wi-Fi AP + TCP listener)
#   2. Restarts androidauto_ps with LD_PRELOAD pointing to our shim
#
# Run as root on the CP1:
#   /opt/wifi-aa/aa-wifi.sh
#
# To stop:
#   /opt/wifi-aa/aa-wifi.sh stop

INSTALL_DIR="${INSTALL_DIR:-/opt/wifi-aa}"
SHIM="$INSTALL_DIR/libaauto-wifi-transport.so"
ORCH="$INSTALL_DIR/aa-wifi-orchestrator"

# Find the original androidauto_ps binary
AA_BIN=$(which androidauto_ps 2>/dev/null || find /usr/bin /opt -name androidauto_ps -type f 2>/dev/null | head -1)

stop_all() {
    echo "Stopping wireless AA..."
    killall aa-wifi-orchestrator 2>/dev/null
    # Restart stock androidauto_ps without LD_PRELOAD
    killall androidauto_ps 2>/dev/null
    sleep 1
    if [ -n "$AA_BIN" ]; then
        "$AA_BIN" &
        echo "Stock androidauto_ps restarted"
    fi
}

if [ "$1" = "stop" ]; then
    stop_all
    exit 0
fi

# Preflight checks
if [ ! -f "$SHIM" ]; then
    echo "ERROR: $SHIM not found. Run 'make install' first."
    exit 1
fi

if [ ! -f "$ORCH" ]; then
    echo "ERROR: $ORCH not found. Run 'make install' first."
    exit 1
fi

if [ -z "$AA_BIN" ]; then
    echo "ERROR: androidauto_ps not found in PATH"
    exit 1
fi

echo "=== Wireless Android Auto for Subaru CP1 ==="
echo "Shim:         $SHIM"
echo "Orchestrator: $ORCH"
echo "AA binary:    $AA_BIN"

# Stop existing processes
killall aa-wifi-orchestrator 2>/dev/null
killall androidauto_ps 2>/dev/null
sleep 1

# Start orchestrator (backgrounds itself via &)
echo "Starting orchestrator..."
"$ORCH" &
ORCH_PID=$!
sleep 1

if ! kill -0 "$ORCH_PID" 2>/dev/null; then
    echo "ERROR: orchestrator failed to start"
    exit 1
fi

# Restart androidauto_ps with our LD_PRELOAD shim
echo "Starting androidauto_ps with Wi-Fi transport shim..."
LD_PRELOAD="$SHIM" "$AA_BIN" &

echo "Wireless AA active. Stop with: $0 stop"
echo "Orchestrator PID: $ORCH_PID"
