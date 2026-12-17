// wifi_transport.cpp — LD_PRELOAD shim for wireless Android Auto on Subaru CP1
//
// Interposes two symbols imported by androidauto_ps through its PLT:
//   1. AoapDevice::switchDevice  → return 0 (skip USB AOA negotiation)
//   2. AoapTransport ctor        → call original, then vptr-swap to WifiTransport
//
// The orchestrator daemon sends connected TCP socket fds to this library
// over a Unix domain socket using SCM_RIGHTS fd passing.
//
// Build (on the CP1 or cross-compile for x86_64 linux / kernel 4.9+ / glibc):
//   g++ -shared -fPIC -O2 -o libaauto-wifi-transport.so wifi_transport.cpp -ldl -lpthread
//
// Use:
//   LD_PRELOAD=/opt/wifi-aa/libaauto-wifi-transport.so androidauto_ps [original args]
//
// BEFORE BUILDING: verify mangled symbol names against the actual binaries.
// See src/extract-symbols.sh or run:
//   nm -D /usr/lib/libaauto-aoap-transport.so | grep AoapTransport
//   nm -D /usr/lib/libaauto-aoap-device.so    | grep switchDevice

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include "common.h"

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------

#define TAG "WifiAA"
#define LOG(fmt, ...) fprintf(stderr, TAG ": " fmt "\n", ##__VA_ARGS__)

// ---------------------------------------------------------------------------
// Mangled symbol names (from Ghidra decompilation of the CP1 firmware)
//
// Constructed per Itanium C++ ABI mangling rules.
// MUST be verified against nm -D output from the live unit's shared libs.
// If they don't match, extract-symbols.sh will tell you the correct ones.
// ---------------------------------------------------------------------------

// adit::aauto::AoapTransport::AoapTransport(
//     std::shared_ptr<adit::aauto::GalReceiver>,
//     adit::aauto::aoapTransportInfo_t*)
#define SYM_CTOR_C1 \
    "_ZN4adit5aauto14AoapTransportC1ESt10shared_ptrINS0_11GalReceiverEEPNS0_20aoapTransportInfo_tE"
#define SYM_CTOR_C2 \
    "_ZN4adit5aauto14AoapTransportC2ESt10shared_ptrINS0_11GalReceiverEEPNS0_20aoapTransportInfo_tE"

// adit::aauto::AoapDevice::switchDevice(
//     adit::aauto::aoapDeviceInfo_t*,
//     adit::aauto::aoapTransportInfo_t*,
//     int*)
// NOTE: param types inferred from startAoap decompilation. Verify on live unit.
#define SYM_SWITCH \
    "_ZN4adit5aauto10AoapDevice12switchDeviceEPNS0_18aoapDeviceInfo_tEPNS0_20aoapTransportInfo_tEPi"

// ---------------------------------------------------------------------------
// Side table: AoapTransport* → TCP socket fd
//
// Object is allocated by androidauto_ps as operator_new(0xa8) — cannot grow it.
// ---------------------------------------------------------------------------

static std::mutex                          g_table_lock;
static std::unordered_map<void*, int>      g_socket_table;
static std::atomic<int>                    g_pending_fd{-1};

// ---------------------------------------------------------------------------
// WifiTransport virtual methods
//
// vtable layout (8 bytes per slot, from Ghidra):
//   [0] +0x00  dtor_complete   — ~Transport() (no delete)
//   [1] +0x08  dtor_deleting   — ~Transport() + operator delete
//   [2] +0x10  abortReads
//   [3] +0x18  read(void*, size_t) → size_t
//   [4] +0x20  write(void*, size_t) → uint32_t
//
// GalReaderThread::run calls readOrFail → virtual read (slot 3).
//   readOrFail interprets: >0 = bytes read, -1 = fatal, -2 = retry.
// GalWriterThread::run calls writeOrFail → virtual write (slot 4).
//   writeOrFail interprets: >0 = bytes written, -1 = fatal.
// ---------------------------------------------------------------------------

static int get_fd(void *self) {
    std::lock_guard<std::mutex> lk(g_table_lock);
    auto it = g_socket_table.find(self);
    return it != g_socket_table.end() ? it->second : -1;
}

static size_t wifi_read(void *self, void *buf, size_t len) {
    int fd = get_fd(self);
    if (fd < 0)
        return (size_t)-1;

    ssize_t n = recv(fd, buf, len, 0);
    if (n > 0)
        return (size_t)n;
    if (n == 0) {
        LOG("read: peer closed");
        return (size_t)-1;
    }
    if (errno == EINTR || errno == EAGAIN)
        return (size_t)-2;
    LOG("read: %s", strerror(errno));
    return (size_t)-1;
}

static uint32_t wifi_write(void *self, void *buf, size_t len) {
    int fd = get_fd(self);
    if (fd < 0)
        return (uint32_t)-1;

    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, (char*)buf + sent, len - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += n;
            continue;
        }
        if (n == 0 || (errno != EINTR && errno != EAGAIN)) {
            LOG("write: %s", strerror(errno));
            return (uint32_t)-1;
        }
    }
    return (uint32_t)sent;
}

static void wifi_abort_reads(void *self) {
    int fd = get_fd(self);
    if (fd >= 0)
        shutdown(fd, SHUT_RD);
}

typedef void (*dtor_fn)(void*);
static dtor_fn g_orig_dtor_complete = nullptr;
static dtor_fn g_orig_dtor_deleting = nullptr;

static void wifi_dtor_complete(void *self) {
    LOG("dtor %p", self);
    {
        std::lock_guard<std::mutex> lk(g_table_lock);
        auto it = g_socket_table.find(self);
        if (it != g_socket_table.end()) {
            close(it->second);
            g_socket_table.erase(it);
        }
    }
    if (g_orig_dtor_complete)
        g_orig_dtor_complete(self);
}

static void wifi_dtor_deleting(void *self) {
    wifi_dtor_complete(self);
    if (g_orig_dtor_deleting)
        g_orig_dtor_deleting(self);
}

static void *g_wifi_vtable[5] = {
    (void*)wifi_dtor_complete,
    (void*)wifi_dtor_deleting,
    (void*)wifi_abort_reads,
    (void*)wifi_read,
    (void*)wifi_write,
};

// ---------------------------------------------------------------------------
// Unix-socket listener: receives TCP fds from the orchestrator
// ---------------------------------------------------------------------------

static void *fd_receiver_thread(void *) {
    unlink(WIFI_SOCK_PATH);

    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) {
        LOG("fd_receiver: socket: %s", strerror(errno));
        return nullptr;
    }

    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, WIFI_SOCK_PATH, sizeof(addr.sun_path) - 1);

    if (bind(srv, (struct sockaddr*)&addr, sizeof(addr)) < 0 ||
        listen(srv, 1) < 0) {
        LOG("fd_receiver: bind/listen: %s", strerror(errno));
        close(srv);
        return nullptr;
    }

    LOG("listening on %s", WIFI_SOCK_PATH);

    for (;;) {
        int conn = accept(srv, nullptr, nullptr);
        if (conn < 0) {
            if (errno == EINTR) continue;
            LOG("fd_receiver: accept: %s", strerror(errno));
            break;
        }

        int fd = recv_fd(conn);
        close(conn);

        if (fd >= 0) {
            int prev = g_pending_fd.exchange(fd);
            if (prev >= 0) {
                LOG("replacing unconsumed fd %d with %d", prev, fd);
                close(prev);
            }
            LOG("got TCP fd %d from orchestrator", fd);
        }
    }

    close(srv);
    return nullptr;
}

// ---------------------------------------------------------------------------
// AoapTransport constructor interposition
//
// ABI (System V AMD64):
//   rdi = this  (AoapTransport*, 0xa8 bytes, allocated by caller)
//   rsi = pointer to shared_ptr<GalReceiver> (invisible reference)
//   rdx = aoapTransportInfo_t* (vendorId at +0, productId at +4)
//
// Recipe:
//   1. Call the real ctor → builds Transport base, embedded reader/writer
//      threads, copies shared_ptr, seeds status (400/410).
//   2. If a wifi socket fd is pending, overwrite the vptr at +0.
//   3. Transport::start() — called by androidauto_ps AFTER us — starts the
//      I/O threads, which call read/write through the (now swapped) vtable.
// ---------------------------------------------------------------------------

typedef void (*ctor_fn_t)(void *self, void *shared_ptr_ref, void *info);
static ctor_fn_t g_real_ctor = nullptr;

static void do_interpose_ctor(void *self, void *shared_ptr_ref, void *info) {
    if (!g_real_ctor) {
        // Try RTLD_NEXT first (works with LD_PRELOAD)
        g_real_ctor = (ctor_fn_t)dlsym(RTLD_NEXT, SYM_CTOR_C1);
        if (!g_real_ctor)
            g_real_ctor = (ctor_fn_t)dlsym(RTLD_NEXT, SYM_CTOR_C2);

        // Fallback: dlopen the library by name (works with dlopen-based loading
        // and when the library is in a non-standard path)
        if (!g_real_ctor) {
            static const char *search[] = {
                "libaauto-aoap-transport.so",
                "./libaauto-aoap-transport.so",
                "/usr/lib/libaauto-aoap-transport.so",
                "/usr/lib64/libaauto-aoap-transport.so",
                nullptr
            };
            for (const char **p = search; *p && !g_real_ctor; p++) {
                void *lib = dlopen(*p, RTLD_NOW | RTLD_NOLOAD);
                if (!lib)
                    lib = dlopen(*p, RTLD_NOW);
                if (lib) {
                    g_real_ctor = (ctor_fn_t)dlsym(lib, SYM_CTOR_C1);
                    if (!g_real_ctor)
                        g_real_ctor = (ctor_fn_t)dlsym(lib, SYM_CTOR_C2);
                    if (g_real_ctor)
                        LOG("found original ctor via dlopen(%s)", *p);
                }
            }
        }

        if (!g_real_ctor) {
            LOG("FATAL: cannot find original AoapTransport ctor");
            LOG("Tried RTLD_NEXT and dlopen for: %s", SYM_CTOR_C1);
            LOG("Run extract-symbols.sh on the live unit to get correct names");
            abort();
        }
    }

    g_real_ctor(self, shared_ptr_ref, info);

    int fd = g_pending_fd.exchange(-1);
    if (fd < 0) {
        LOG("ctor %p: no wifi fd, using stock USB transport", self);
        return;
    }

    LOG("ctor %p: vptr-swap, wifi fd %d", self, fd);

    // Save original vtable for destructor chaining
    void **orig_vtable = *(void***)self;
    if (!g_orig_dtor_complete) {
        g_orig_dtor_complete = (dtor_fn)orig_vtable[0];
        g_orig_dtor_deleting = (dtor_fn)orig_vtable[1];
    }

    // Store socket fd
    {
        std::lock_guard<std::mutex> lk(g_table_lock);
        g_socket_table[self] = fd;
    }

    // Overwrite vptr
    *(void**)self = g_wifi_vtable;
}

// Export under both C1 and C2 mangled names using asm labels.
// Only one will match the PLT import; the other is harmless.
extern "C" {

void __attribute__((visibility("default")))
wifi_ctor_c1(void *self, void *rx, void *info)
    __asm__(SYM_CTOR_C1);

void __attribute__((visibility("default")))
wifi_ctor_c2(void *self, void *rx, void *info)
    __asm__(SYM_CTOR_C2);

void wifi_ctor_c1(void *self, void *rx, void *info) {
    do_interpose_ctor(self, rx, info);
}

void wifi_ctor_c2(void *self, void *rx, void *info) {
    do_interpose_ctor(self, rx, info);
}

// ---------------------------------------------------------------------------
// switchDevice interposition — return 0 (skip USB AOA negotiation)
// ---------------------------------------------------------------------------

int __attribute__((visibility("default")))
wifi_switch(void *dev_info, void *transport_info, int *result)
    __asm__(SYM_SWITCH);

int wifi_switch(void * /*dev_info*/, void * /*transport_info*/, int *result) {
    LOG("switchDevice intercepted, returning 0");
    if (result)
        *result = 0;
    return 0;
}

} // extern "C"

// ---------------------------------------------------------------------------
// Library constructor — runs when LD_PRELOAD loads us into androidauto_ps
// ---------------------------------------------------------------------------

__attribute__((constructor))
static void wifi_transport_init() {
    LOG("loaded into pid %d", getpid());

    pthread_t tid;
    if (pthread_create(&tid, nullptr, fd_receiver_thread, nullptr) != 0) {
        LOG("cannot start fd_receiver: %s", strerror(errno));
        return;
    }
    pthread_detach(tid);
}
