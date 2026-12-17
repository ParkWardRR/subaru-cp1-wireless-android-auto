#!/bin/bash
# extract-symbols.sh — dump the mangled symbol names we need from the CP1 binaries
#
# Run this on the live CP1 (via SSH) or on copies of the shared libraries.
# Compare the output against the #define SYM_* values in wifi_transport.cpp.
#
# Usage:
#   ssh adit-service@<cp1-ip> -p 5657 < extract-symbols.sh
#   # or copy the script to the unit and run it there

set -euo pipefail

echo "=== AoapTransport constructor (from libaauto-aoap-transport.so) ==="
TRANSPORT_LIB=$(find /usr/lib /lib -name 'libaauto-aoap-transport.so*' 2>/dev/null | head -1)
if [ -n "$TRANSPORT_LIB" ]; then
    echo "Library: $TRANSPORT_LIB"
    nm -D "$TRANSPORT_LIB" 2>/dev/null | grep -i 'AoapTransport' || \
        readelf -Ws "$TRANSPORT_LIB" | grep -i 'AoapTransport'
else
    echo "NOT FOUND — search manually: find / -name '*aoap*transport*' -type f"
fi

echo ""
echo "=== AoapDevice::switchDevice (from libaauto-aoap-device.so) ==="
DEVICE_LIB=$(find /usr/lib /lib -name 'libaauto-aoap-device.so*' 2>/dev/null | head -1)
if [ -n "$DEVICE_LIB" ]; then
    echo "Library: $DEVICE_LIB"
    nm -D "$DEVICE_LIB" 2>/dev/null | grep -i 'switchDevice' || \
        readelf -Ws "$DEVICE_LIB" | grep -i 'switchDevice'
else
    echo "NOT FOUND — search manually: find / -name '*aoap*device*' -type f"
fi

echo ""
echo "=== androidauto_ps PLT imports (the symbols we interpose) ==="
AA_BIN=$(find /usr/bin /opt -name 'androidauto_ps' 2>/dev/null | head -1)
if [ -n "$AA_BIN" ]; then
    echo "Binary: $AA_BIN"
    echo "--- AoapTransport ---"
    readelf -Wr "$AA_BIN" | grep -i 'AoapTransport' || echo "(none in relocs)"
    echo "--- switchDevice ---"
    readelf -Wr "$AA_BIN" | grep -i 'switchDevice' || echo "(none in relocs)"
else
    echo "NOT FOUND — check: ps aux | grep android"
fi

echo ""
echo "=== System info ==="
uname -a
cat /etc/os-release 2>/dev/null || echo "(no os-release)"
