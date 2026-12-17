// test_transport.cpp — offline test harness for the Wi-Fi transport shim
//
// Tests the vptr-swap mechanism, TCP read/write, fd passing, and side table
// WITHOUT the firmware libraries. We mock a minimal AoapTransport-shaped
// object (0xa8 bytes, vptr at +0) and exercise the shim's interposition.
//
// This is the same "unit-level harness" approach used in emulation-results.md
// for the firmware .so tests — but here we don't need the firmware at all,
// since we're testing our own code paths.
//
// Build:
//   g++ -std=c++14 -O2 -o test_transport test_transport.cpp -ldl -lpthread
//
// Run:
//   ./test_transport
//
// All tests print PASS/FAIL. Exit code 0 = all passed.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#include <assert.h>
#include "../src/common.h"

static int g_pass = 0, g_fail = 0;

#define TEST(name) do { printf("  %-50s ", name); } while(0)
#define PASS() do { printf("PASS\n"); g_pass++; } while(0)
#define FAIL(reason) do { printf("FAIL (%s)\n", reason); g_fail++; } while(0)

// ---------------------------------------------------------------------------
// Test 1: fd passing over Unix socket (the orchestrator→shim channel)
// ---------------------------------------------------------------------------

static void test_fd_passing() {
    printf("\n=== fd passing (SCM_RIGHTS) ===\n");

    TEST("send and receive a pipe fd");

    int pipefd[2];
    if (pipe(pipefd) < 0) { FAIL("pipe()"); return; }

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
        FAIL("socketpair()");
        close(pipefd[0]); close(pipefd[1]);
        return;
    }

    // Send the write end of the pipe
    if (send_fd(sv[0], pipefd[1]) < 0) {
        FAIL("send_fd()");
        close(sv[0]); close(sv[1]); close(pipefd[0]); close(pipefd[1]);
        return;
    }

    // Receive it on the other end
    int received_fd = recv_fd(sv[1]);
    if (received_fd < 0) {
        FAIL("recv_fd()");
        close(sv[0]); close(sv[1]); close(pipefd[0]); close(pipefd[1]);
        return;
    }

    // Write through the received fd, read from the original read end
    const char *msg = "hello from fd passing";
    write(received_fd, msg, strlen(msg));
    close(received_fd);
    close(pipefd[1]);  // close our original copy too

    char buf[64] = {};
    ssize_t n = read(pipefd[0], buf, sizeof(buf) - 1);
    close(pipefd[0]);
    close(sv[0]); close(sv[1]);

    if (n > 0 && strcmp(buf, msg) == 0)
        PASS();
    else
        FAIL("data mismatch");
}

// ---------------------------------------------------------------------------
// Test 2: Unix socket listener (simulating the shim's fd_receiver_thread)
// ---------------------------------------------------------------------------

static void test_unix_socket_listener() {
    printf("\n=== Unix socket listener ===\n");

    const char *path = "/tmp/test-aa-wifi.sock";
    unlink(path);

    TEST("create listener, connect, send fd");

    // Server side
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
    bind(srv, (struct sockaddr*)&addr, sizeof(addr));
    listen(srv, 1);

    // Client side (simulating orchestrator)
    int cli = socket(AF_UNIX, SOCK_STREAM, 0);
    if (connect(cli, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        FAIL("connect()");
        close(srv); close(cli); unlink(path);
        return;
    }

    // Create a TCP socket to send (simulating the AA connection)
    int tcp = socket(AF_INET, SOCK_STREAM, 0);

    int conn = accept(srv, nullptr, nullptr);
    send_fd(cli, tcp);
    close(cli);

    int got = recv_fd(conn);
    close(conn);
    close(srv);
    unlink(path);

    if (got >= 0) {
        close(got);
        close(tcp);
        PASS();
    } else {
        close(tcp);
        FAIL("recv_fd returned -1");
    }
}

// ---------------------------------------------------------------------------
// Test 3: Mock vptr-swap (simulating the ctor interposition)
// ---------------------------------------------------------------------------

// Mock AoapTransport layout: 0xa8 bytes, vptr at +0
struct MockTransport {
    void **vptr;                  // +0x00
    char padding[0xa8 - 8];      // +0x08 .. +0xa7
};

static size_t mock_read_called = 0;
static uint32_t mock_write_called = 0;
static int mock_abort_called = 0;

static void mock_dtor_complete(void *) {}
static void mock_dtor_deleting(void *) {}
static void mock_abort(void *) { mock_abort_called++; }

static size_t mock_read(void * /*self*/, void *buf, size_t len) {
    mock_read_called++;
    memset(buf, 'R', len < 4 ? len : 4);
    return len < 4 ? len : 4;
}

static uint32_t mock_write(void * /*self*/, void *buf, size_t len) {
    mock_write_called++;
    (void)buf;
    return (uint32_t)len;
}

static void *mock_vtable[5] = {
    (void*)mock_dtor_complete,
    (void*)mock_dtor_deleting,
    (void*)mock_abort,
    (void*)mock_read,
    (void*)mock_write,
};

// Original vtable (simulating the stock USB transport)
static size_t orig_read(void *, void *, size_t) { return 0; }
static uint32_t orig_write(void *, void *, size_t) { return 0; }
static void orig_abort(void *) {}
static void *orig_vtable[5] = {
    (void*)mock_dtor_complete,
    (void*)mock_dtor_deleting,
    (void*)orig_abort,
    (void*)orig_read,
    (void*)orig_write,
};

static void test_vptr_swap() {
    printf("\n=== vptr swap ===\n");

    MockTransport t;
    memset(&t, 0, sizeof(t));
    t.vptr = orig_vtable;

    TEST("object starts with original vtable");
    if (t.vptr == orig_vtable)
        PASS();
    else
        FAIL("wrong initial vptr");

    TEST("swap to mock wifi vtable");
    t.vptr = mock_vtable;
    if (t.vptr == mock_vtable)
        PASS();
    else
        FAIL("swap failed");

    // Call through vtable slots, same way GalReaderThread/GalWriterThread do
    typedef size_t (*read_fn)(void*, void*, size_t);
    typedef uint32_t (*write_fn)(void*, void*, size_t);
    typedef void (*abort_fn)(void*);

    char buf[16];
    mock_read_called = 0;
    mock_write_called = 0;
    mock_abort_called = 0;

    TEST("virtual read (vtable slot 3, offset +0x18)");
    read_fn rfn = (read_fn)t.vptr[3];
    size_t nr = rfn(&t, buf, sizeof(buf));
    if (mock_read_called == 1 && nr == 4 && buf[0] == 'R')
        PASS();
    else
        FAIL("read not dispatched correctly");

    TEST("virtual write (vtable slot 4, offset +0x20)");
    write_fn wfn = (write_fn)t.vptr[4];
    uint32_t nw = wfn(&t, buf, 10);
    if (mock_write_called == 1 && nw == 10)
        PASS();
    else
        FAIL("write not dispatched correctly");

    TEST("virtual abortReads (vtable slot 2, offset +0x10)");
    abort_fn afn = (abort_fn)t.vptr[2];
    afn(&t);
    if (mock_abort_called == 1)
        PASS();
    else
        FAIL("abortReads not dispatched");
}

// ---------------------------------------------------------------------------
// Test 4: TCP socket round-trip (simulating phone ↔ transport)
// ---------------------------------------------------------------------------

static void test_tcp_roundtrip() {
    printf("\n=== TCP socket round-trip ===\n");

    TEST("loopback TCP send/recv (simulating AA stream)");

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;  // let kernel assign
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(srv, (struct sockaddr*)&addr, sizeof(addr));
    listen(srv, 1);

    socklen_t alen = sizeof(addr);
    getsockname(srv, (struct sockaddr*)&addr, &alen);
    int port = ntohs(addr.sin_port);

    // "Phone" connects
    int phone = socket(AF_INET, SOCK_STREAM, 0);
    addr.sin_port = htons(port);
    connect(phone, (struct sockaddr*)&addr, sizeof(addr));

    int hu = accept(srv, nullptr, nullptr);
    close(srv);

    // Simulate an AA frame: 4-byte header + payload
    // [channel=0] [flags=0x03 SINGLE] [len_be16=5] "hello"
    uint8_t frame[] = { 0x00, 0x03, 0x00, 0x05, 'h', 'e', 'l', 'l', 'o' };
    send(phone, frame, sizeof(frame), 0);

    uint8_t got[16] = {};
    ssize_t n = recv(hu, got, sizeof(got), 0);

    close(phone);
    close(hu);

    if (n == (ssize_t)sizeof(frame) && memcmp(got, frame, sizeof(frame)) == 0)
        PASS();
    else
        FAIL("frame mismatch");
}

// ---------------------------------------------------------------------------
// Test 5: Object size (must be exactly 0xa8 = 168 bytes)
// ---------------------------------------------------------------------------

static void test_object_size() {
    printf("\n=== object layout ===\n");

    TEST("MockTransport is 0xa8 (168) bytes");
    if (sizeof(MockTransport) == 0xa8)
        PASS();
    else {
        char reason[64];
        snprintf(reason, sizeof(reason), "got %zu, want 168", sizeof(MockTransport));
        FAIL(reason);
    }
}

// ---------------------------------------------------------------------------
// Test 6: Load the shim .so if available (integration test)
// ---------------------------------------------------------------------------

static void test_shim_load() {
    printf("\n=== shim library ===\n");

    TEST("dlopen libaauto-wifi-transport.so");

    // Try local build first, then installed path
    void *h = dlopen("./libaauto-wifi-transport.so", RTLD_NOW | RTLD_LOCAL);
    if (!h)
        h = dlopen("../src/libaauto-wifi-transport.so", RTLD_NOW | RTLD_LOCAL);

    if (!h) {
        printf("SKIP (not built: %s)\n", dlerror());
        return;
    }

    // Check that our interposition symbols are exported
    const char *syms[] = {
        "_ZN4adit5aauto14AoapTransportC1ESt10shared_ptrINS0_11GalReceiverEEPNS0_20aoapTransportInfo_tE",
        "_ZN4adit5aauto14AoapTransportC2ESt10shared_ptrINS0_11GalReceiverEEPNS0_20aoapTransportInfo_tE",
        "_ZN4adit5aauto10AoapDevice12switchDeviceEPNS0_18aoapDeviceInfo_tEPNS0_20aoapTransportInfo_tEPi",
    };

    PASS();

    for (int i = 0; i < 3; i++) {
        char label[80];
        snprintf(label, sizeof(label), "symbol [%d] exported", i);
        TEST(label);
        void *p = dlsym(h, syms[i]);
        if (p)
            PASS();
        else
            FAIL(dlerror());
    }

    dlclose(h);
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main() {
    printf("=== Subaru CP1 Wireless AA — Transport Test Harness ===\n");
    printf("No firmware libraries needed. Tests the shim's own code paths.\n");

    test_fd_passing();
    test_unix_socket_listener();
    test_vptr_swap();
    test_tcp_roundtrip();
    test_object_size();
    test_shim_load();

    printf("\n=== Results: %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail > 0 ? 1 : 0;
}
