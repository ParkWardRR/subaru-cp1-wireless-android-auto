// orchestrator.cpp — wireless Android Auto daemon for Subaru CP1
//
// Lifecycle:
//   1. Register Android Auto Bluetooth profile via BlueZ D-Bus
//   2. Advertise as an AA head unit; phone discovers us over BT
//   3. Phone connects RFCOMM → exchange WifiStartRequest/WifiInfoResponse
//   4. Start hostapd (2.4 GHz AP) + DHCP
//   5. Phone joins Wi-Fi, connects TCP to port 5277
//   6. Send the connected TCP fd to libaauto-wifi-transport.so via Unix socket
//   7. The LD_PRELOAD shim vptr-swaps the AoapTransport → AA session starts
//
// This daemon runs alongside androidauto_ps (which must be started with
// LD_PRELOAD pointing to libaauto-wifi-transport.so).
//
// Build:
//   g++ -O2 -o aa-wifi-orchestrator orchestrator.cpp -lpthread
//   (protobuf dependency only needed for the RFCOMM credential exchange;
//    for now we hand-encode the two small messages)
//
// The BT profile UUIDs and RFCOMM protocol are adapted from the open-source
// WirelessAndroidAutoDongle (aawgd) and aa-proxy-rs projects.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <pthread.h>
#include "common.h"

#define TAG "aa-orch"
#define LOG(fmt, ...) fprintf(stderr, TAG ": " fmt "\n", ##__VA_ARGS__)

// ---------------------------------------------------------------------------
// Android Auto Bluetooth profile UUIDs
// ---------------------------------------------------------------------------

// AA head unit service UUID (registered via BlueZ SDP)
#define AA_HU_UUID   "4de17a00-52cb-11e6-bdf4-0800200c9a66"
// Fake HSP AG UUID (some phones require a hands-free profile to initiate pairing)
#define HSP_AG_UUID  "00001112-0000-1000-8000-00805f9b34fb"

// ---------------------------------------------------------------------------
// Configuration (can be overridden via environment)
// ---------------------------------------------------------------------------

struct Config {
    const char *wlan_iface;    // Wi-Fi interface for AP mode
    const char *bt_adapter;    // BlueZ adapter path
    const char *ap_ssid;       // Wi-Fi AP SSID
    const char *ap_password;   // Wi-Fi AP WPA2 passphrase
    const char *ap_channel;    // Wi-Fi channel (1, 6, or 11)
    const char *ap_ip;         // AP gateway IP
    const char *dhcp_start;    // DHCP pool start
    const char *dhcp_end;      // DHCP pool end
    int         tcp_port;      // TCP listen port for AA
};

static Config g_config;

static void load_config() {
    auto env = [](const char *name, const char *def) {
        const char *v = getenv(name);
        return (v && *v) ? v : def;
    };

    g_config.wlan_iface  = env("AA_WLAN",       "wlan0");
    g_config.bt_adapter  = env("AA_BT_ADAPTER",  "/org/bluez/hci0");
    g_config.ap_ssid     = env("AA_AP_SSID",     "SubaruAA");
    g_config.ap_password = env("AA_AP_PASSWORD",  "androidauto");
    g_config.ap_channel  = env("AA_AP_CHANNEL",   "6");
    g_config.ap_ip       = env("AA_AP_IP",        "10.0.0.1");
    g_config.dhcp_start  = env("AA_DHCP_START",   "10.0.0.100");
    g_config.dhcp_end    = env("AA_DHCP_END",     "10.0.0.199");
    g_config.tcp_port    = AA_TCP_PORT;
}

// ---------------------------------------------------------------------------
// hostapd management
// ---------------------------------------------------------------------------

static pid_t g_hostapd_pid = -1;

static const char *HOSTAPD_CONF = "/tmp/aa-wifi-hostapd.conf";
static const char *DNSMASQ_CONF = "/tmp/aa-wifi-dnsmasq.conf";

static void write_hostapd_conf() {
    FILE *f = fopen(HOSTAPD_CONF, "w");
    if (!f) { LOG("cannot write %s: %s", HOSTAPD_CONF, strerror(errno)); return; }
    fprintf(f,
        "interface=%s\n"
        "driver=nl80211\n"
        "ssid=%s\n"
        "hw_mode=g\n"
        "channel=%s\n"
        "wmm_enabled=1\n"
        "auth_algs=1\n"
        "wpa=2\n"
        "wpa_passphrase=%s\n"
        "wpa_key_mgmt=WPA-PSK\n"
        "rsn_pairwise=CCMP\n",
        g_config.wlan_iface,
        g_config.ap_ssid,
        g_config.ap_channel,
        g_config.ap_password);
    fclose(f);
}

static void write_dnsmasq_conf() {
    FILE *f = fopen(DNSMASQ_CONF, "w");
    if (!f) { LOG("cannot write %s: %s", DNSMASQ_CONF, strerror(errno)); return; }
    fprintf(f,
        "interface=%s\n"
        "bind-interfaces\n"
        "dhcp-range=%s,%s,24h\n"
        "dhcp-option=3,%s\n"
        "dhcp-option=6,%s\n",
        g_config.wlan_iface,
        g_config.dhcp_start, g_config.dhcp_end,
        g_config.ap_ip, g_config.ap_ip);
    fclose(f);
}

static int run_cmd(const char *fmt, ...) {
    char cmd[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(cmd, sizeof(cmd), fmt, ap);
    va_end(ap);
    LOG("exec: %s", cmd);
    return system(cmd);
}

static int start_wifi_ap() {
    LOG("starting Wi-Fi AP: ssid=%s ch=%s iface=%s",
        g_config.ap_ssid, g_config.ap_channel, g_config.wlan_iface);

    write_hostapd_conf();
    write_dnsmasq_conf();

    // Bring interface down, set IP, bring up
    run_cmd("ip link set %s down 2>/dev/null", g_config.wlan_iface);
    run_cmd("ip addr flush dev %s 2>/dev/null", g_config.wlan_iface);
    run_cmd("ip addr add %s/24 dev %s", g_config.ap_ip, g_config.wlan_iface);
    run_cmd("ip link set %s up", g_config.wlan_iface);

    // Kill any existing hostapd/dnsmasq
    run_cmd("killall hostapd 2>/dev/null");
    run_cmd("killall dnsmasq 2>/dev/null");
    usleep(200000);

    // Start hostapd
    g_hostapd_pid = fork();
    if (g_hostapd_pid == 0) {
        execlp("hostapd", "hostapd", HOSTAPD_CONF, (char*)nullptr);
        _exit(127);
    }
    if (g_hostapd_pid < 0) {
        LOG("fork hostapd failed: %s", strerror(errno));
        return -1;
    }

    // Start dnsmasq for DHCP
    run_cmd("dnsmasq -C %s --no-daemon &", DNSMASQ_CONF);

    usleep(500000);  // let hostapd initialize
    LOG("Wi-Fi AP started");
    return 0;
}

static void stop_wifi_ap() {
    if (g_hostapd_pid > 0) {
        kill(g_hostapd_pid, SIGTERM);
        waitpid(g_hostapd_pid, nullptr, 0);
        g_hostapd_pid = -1;
    }
    run_cmd("killall dnsmasq 2>/dev/null");
    LOG("Wi-Fi AP stopped");
}

// ---------------------------------------------------------------------------
// TCP server for Android Auto (port 5277)
// ---------------------------------------------------------------------------

static int start_tcp_listener() {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(g_config.tcp_port);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 ||
        listen(fd, 1) < 0) {
        LOG("TCP bind/listen on %d: %s", g_config.tcp_port, strerror(errno));
        close(fd);
        return -1;
    }

    LOG("TCP listening on port %d", g_config.tcp_port);
    return fd;
}

static int accept_aa_connection(int listener) {
    struct sockaddr_in peer = {};
    socklen_t len = sizeof(peer);
    int fd = accept(listener, (struct sockaddr*)&peer, &len);
    if (fd < 0) return -1;

    int yes = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));

    LOG("TCP connection from %s:%d (fd %d)",
        inet_ntoa(peer.sin_addr), ntohs(peer.sin_port), fd);
    return fd;
}

// ---------------------------------------------------------------------------
// Pass TCP fd to the LD_PRELOAD shim via Unix socket
// ---------------------------------------------------------------------------

static int send_fd_to_shim(int tcp_fd) {
    int sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0) {
        LOG("unix socket: %s", strerror(errno));
        return -1;
    }

    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, WIFI_SOCK_PATH, sizeof(addr.sun_path) - 1);

    if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        LOG("connect to shim at %s: %s", WIFI_SOCK_PATH, strerror(errno));
        LOG("(is androidauto_ps running with LD_PRELOAD?)");
        close(sock);
        return -1;
    }

    int rc = send_fd(sock, tcp_fd);
    close(sock);

    if (rc == 0)
        LOG("sent fd %d to transport shim", tcp_fd);
    else
        LOG("send_fd failed: %s", strerror(errno));

    return rc;
}

// ---------------------------------------------------------------------------
// Bluetooth profile registration (BlueZ D-Bus)
//
// TODO: Full implementation requires libdbus or sdbus-c++.
// For now, shell out to bluetoothctl / sdptool as a proof of concept.
// A production version should use D-Bus Profile1 API directly.
// ---------------------------------------------------------------------------

static int register_bt_profile() {
    LOG("registering BT Android Auto profile");

    // Set discoverable and pairable
    run_cmd("bluetoothctl discoverable on 2>/dev/null");
    run_cmd("bluetoothctl pairable on 2>/dev/null");

    // Register SDP records for the AA profile
    // The proper way is via org.bluez.ProfileManager1.RegisterProfile on D-Bus.
    // For prototyping, sdptool can register service records:
    run_cmd("sdptool add --channel=8 SP 2>/dev/null");

    LOG("BT profile registered (prototype — use D-Bus ProfileManager1 for production)");
    return 0;
}

// ---------------------------------------------------------------------------
// RFCOMM credential exchange
//
// When the phone connects over BT RFCOMM, the head unit sends:
//   WifiInfoResponse { ssid, password, bssid, ip_address, port }
// encoded as a protobuf message.
//
// For now, we hand-encode this small message. The protobuf field numbers
// are from the aa-proxy-rs / aawgd implementations:
//   field 1 (string): IP address
//   field 2 (uint32): TCP port
//   field 3 (bytes):  BSSID (6 bytes)
//   field 4 (string): SSID
//   field 5 (string): WPA2 passphrase
//
// TODO: Use actual protobuf for robustness. The wire format is simple
// enough to hand-encode for the 5-field message we send.
// ---------------------------------------------------------------------------

// Minimal protobuf encoder for WifiInfoResponse
static size_t encode_wifi_info(uint8_t *buf, size_t /*cap*/) {
    uint8_t *p = buf;
    auto put_varint = [&](uint64_t v) {
        while (v > 0x7f) { *p++ = (v & 0x7f) | 0x80; v >>= 7; }
        *p++ = v;
    };
    auto put_string = [&](int field, const char *s) {
        size_t len = strlen(s);
        put_varint((field << 3) | 2);  // wire type 2 = length-delimited
        put_varint(len);
        memcpy(p, s, len);
        p += len;
    };
    auto put_uint32 = [&](int field, uint32_t v) {
        put_varint((field << 3) | 0);  // wire type 0 = varint
        put_varint(v);
    };
    // field 6 = bssid (bytes) — we'll leave this empty for now
    // The phone doesn't strictly need the BSSID to connect.

    put_string(1, g_config.ap_ip);
    put_uint32(2, g_config.tcp_port);
    put_string(4, g_config.ap_ssid);
    put_string(5, g_config.ap_password);

    return p - buf;
}

// ---------------------------------------------------------------------------
// Main loop
// ---------------------------------------------------------------------------

static volatile sig_atomic_t g_running = 1;

static void sighandler(int) { g_running = 0; }

int main(int /*argc*/, char ** /*argv*/) {
    signal(SIGINT,  sighandler);
    signal(SIGTERM, sighandler);
    signal(SIGPIPE, SIG_IGN);

    LOG("starting (pid %d)", getpid());
    load_config();

    // Phase 1: Register BT profile
    if (register_bt_profile() < 0) {
        LOG("BT registration failed (continuing — phone can still connect via Wi-Fi)");
    }

    // Phase 2: Start Wi-Fi AP
    if (start_wifi_ap() < 0) {
        LOG("FATAL: cannot start Wi-Fi AP");
        return 1;
    }

    // Phase 3: Listen for AA TCP connections
    int tcp_listener = start_tcp_listener();
    if (tcp_listener < 0) {
        LOG("FATAL: cannot start TCP listener");
        stop_wifi_ap();
        return 1;
    }

    LOG("ready — waiting for phone connection on %s:%d",
        g_config.ap_ip, g_config.tcp_port);

    while (g_running) {
        int aa_fd = accept_aa_connection(tcp_listener);
        if (aa_fd < 0) {
            if (errno == EINTR) continue;
            LOG("accept: %s", strerror(errno));
            break;
        }

        // Hand the connected socket to the LD_PRELOAD shim
        if (send_fd_to_shim(aa_fd) < 0) {
            LOG("shim not ready — closing connection");
            close(aa_fd);
            continue;
        }

        // The shim now owns the fd; don't close it here.
        // Wait for this session to end (the shim will close the fd when
        // the AoapTransport is destroyed), then loop back for the next.
        LOG("fd handed off — AA session active");

        // TODO: Monitor the connection and re-advertise on disconnect.
        // For now, just loop and accept the next connection.
    }

    close(tcp_listener);
    stop_wifi_ap();
    LOG("shutdown");
    return 0;
}
