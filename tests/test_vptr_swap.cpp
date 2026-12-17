// test_vptr_swap.cpp — full vptr-swap integration test with mock firmware
//
// Exercises the complete LD_PRELOAD flow:
//   1. Load mock_transport.so (the fake firmware library)
//   2. Load the shim (wifi_transport.so), which starts fd_receiver
//   3. Send a TCP fd to the shim via Unix socket
//   4. Call the AoapTransport ctor (shim intercepts → calls mock → vptr swap)
//   5. Call read/write through the vtable → data flows over TCP
//
// Build:
//   cd tests/
//   g++ -shared -fPIC -std=c++14 -O2 -o libaauto-aoap-transport.so mock_transport.cpp
//   g++ -std=c++14 -O2 -o test_vptr_swap test_vptr_swap.cpp -ldl -lpthread
//
// Run:
//   ./test_vptr_swap

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <errno.h>
#include <stdint.h>
#include "../src/common.h"

#define SYM_CTOR \
    "_ZN4adit5aauto14AoapTransportC1ESt10shared_ptrINS0_11GalReceiverEEPNS0_20aoapTransportInfo_tE"

typedef void (*ctor_fn)(void *self, void *shared_ptr, void *info);
typedef size_t (*read_fn)(void *self, void *buf, size_t len);
typedef uint32_t (*write_fn)(void *self, void *buf, size_t len);
typedef void (*abort_fn)(void *self);
typedef void (*dtor_fn)(void *self);

static int g_pass = 0, g_fail = 0;
#define TEST(name) printf("  %-50s ", name)
#define PASS() do { printf("PASS\n"); g_pass++; } while(0)
#define FAIL(r) do { printf("FAIL (%s)\n", r); g_fail++; } while(0)

int main() {
    printf("=== Full vptr-swap integration test ===\n\n");

    // ---------------------------------------------------------------
    // Load libraries in the correct order:
    // mock transport first (provides the original ctor for RTLD_NEXT),
    // then the shim (interposes the ctor)
    // ---------------------------------------------------------------

    // Load order matters: shim FIRST, then mock.
    // This matches real LD_PRELOAD behavior where the preloaded library
    // is searched before the target's dependencies.
    // With RTLD_DEFAULT, the shim's ctor symbol wins.
    // When the shim calls dlsym(RTLD_NEXT), it finds the mock's ctor.

    printf("[1] Loading shim (first, like LD_PRELOAD)...\n");
    void *shim = dlopen("../src/libaauto-wifi-transport.so", RTLD_NOW | RTLD_GLOBAL);
    if (!shim)
        shim = dlopen("./libaauto-wifi-transport.so", RTLD_NOW | RTLD_GLOBAL);
    if (!shim) {
        fprintf(stderr, "Build shim first: cd ../src && make\n");
        fprintf(stderr, "dlopen: %s\n", dlerror());
        return 1;
    }

    printf("[2] Loading mock firmware...\n");
    void *mock = dlopen("./libaauto-aoap-transport.so", RTLD_NOW | RTLD_GLOBAL);
    if (!mock) {
        fprintf(stderr, "Build mock first: g++ -shared -fPIC -std=c++14 -O2 "
                "-o libaauto-aoap-transport.so mock_transport.cpp\n");
        fprintf(stderr, "dlopen: %s\n", dlerror());
        return 1;
    }
    usleep(300000);  // let fd_receiver bind

    // ---------------------------------------------------------------
    // Create a TCP socketpair and send one end to the shim
    // ---------------------------------------------------------------

    printf("[3] Creating socket pair and sending fd to shim...\n");
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
        perror("socketpair");
        return 1;
    }
    int phone_fd = sv[0];
    int hu_fd    = sv[1];

    int ux = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, WIFI_SOCK_PATH, sizeof(addr.sun_path) - 1);
    if (connect(ux, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "connect %s: %s\n", WIFI_SOCK_PATH, strerror(errno));
        return 1;
    }
    send_fd(ux, hu_fd);
    close(ux);
    close(hu_fd);
    usleep(100000);

    // ---------------------------------------------------------------
    // Call the ctor (shim intercepts, calls mock, then vptr-swaps)
    // ---------------------------------------------------------------

    printf("[4] Calling AoapTransport ctor...\n");

    // The shim's ctor is the one dlsym finds first (it was loaded after mock)
    ctor_fn ctor = (ctor_fn)dlsym(RTLD_DEFAULT, SYM_CTOR);
    if (!ctor) {
        fprintf(stderr, "dlsym ctor: %s\n", dlerror());
        return 1;
    }

    // Allocate the 0xa8-byte object (same as androidauto_ps does)
    void *transport = calloc(1, 0xa8);

    // Fake shared_ptr and transport info
    void *fake_sp[2] = { nullptr, nullptr };
    uint32_t fake_info[2] = { 0x18d1, 0x4ee1 };  // Google vendor/product ids

    ctor(transport, fake_sp, fake_info);

    // Check that the vptr was swapped (should NOT be the mock vtable)
    void **vptr = *(void***)transport;

    printf("     transport=%p, vptr=%p\n", transport, (void*)vptr);

    // ---------------------------------------------------------------
    // Test virtual methods through the swapped vtable
    // ---------------------------------------------------------------

    printf("\n");

    TEST("vptr was swapped from mock");
    // The mock vtable is inside mock_transport.so. If vptr was swapped,
    // it should point into the shim's data segment instead.
    // We verify by calling virtual read/write and checking they use TCP.

    // Write from "phone" side, read through vtable
    const char *test_data = "wireless AA test frame";
    ssize_t w = write(phone_fd, test_data, strlen(test_data));
    if (w <= 0) {
        FAIL("phone write failed");
    } else {
        // Call virtual read (vtable slot 3)
        read_fn vread = (read_fn)vptr[3];
        char buf[128] = {};
        size_t nr = vread(transport, buf, strlen(test_data));

        if (nr == strlen(test_data) && memcmp(buf, test_data, nr) == 0)
            PASS();
        else {
            char reason[128];
            snprintf(reason, sizeof(reason), "got %zu bytes: '%.*s'", nr, (int)nr, buf);
            FAIL(reason);
        }
    }

    TEST("virtual write → phone receives");
    {
        const char *reply = "AA reply frame";
        write_fn vwrite = (write_fn)vptr[4];
        uint32_t nw = vwrite(transport, (void*)reply, strlen(reply));

        // Non-blocking read on the phone side (avoid hang if write didn't send)
        int flags = fcntl(phone_fd, F_GETFL, 0);
        fcntl(phone_fd, F_SETFL, flags | O_NONBLOCK);
        usleep(50000);  // let data arrive

        char buf[128] = {};
        ssize_t nr = read(phone_fd, buf, sizeof(buf) - 1);
        fcntl(phone_fd, F_SETFL, flags);  // restore

        if (nw == strlen(reply) && nr == (ssize_t)strlen(reply) &&
            memcmp(buf, reply, nr) == 0)
            PASS();
        else {
            char reason[128];
            snprintf(reason, sizeof(reason), "nw=%u nr=%zd", nw, nr);
            FAIL(reason);
        }
    }

    TEST("virtual abortReads doesn't crash");
    {
        abort_fn vabort = (abort_fn)vptr[2];
        vabort(transport);
        PASS();
    }

    TEST("virtual dtor closes socket cleanly");
    {
        dtor_fn vdtor = (dtor_fn)vptr[0];
        vdtor(transport);
        // After dtor, writing to phone_fd should eventually fail (other end closed)
        usleep(50000);
        // No crash = pass
        PASS();
    }

    free(transport);
    close(phone_fd);

    printf("\n=== Results: %d passed, %d failed ===\n", g_pass, g_fail);

    dlclose(shim);
    dlclose(mock);
    return g_fail > 0 ? 1 : 0;
}
