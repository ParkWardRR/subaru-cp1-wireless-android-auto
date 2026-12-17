// mock_transport.cpp — fake libaauto-aoap-transport.so for testing
//
// Exports the AoapTransport constructor symbol with a minimal
// implementation that sets up the object layout the shim expects:
//   +0x00  vptr (points to our mock vtable)
//   +0x08  shared_ptr refcount (from param_2)
//   +0x10  shared_ptr object   (from param_2)
//   +0x74  write status = 400 (OK)
//   +0x7c  read status  = 410 (OK)
//
// This lets the shim's interposition work end-to-end:
//   1. Shim calls dlsym(RTLD_NEXT) → finds this mock ctor
//   2. Mock ctor sets up the object with a mock vptr
//   3. Shim overwrites vptr with WifiTransport vtable
//   4. read/write go through TCP instead of the mock
//
// Build:
//   g++ -shared -fPIC -std=c++14 -O2 -o libaauto-aoap-transport.so mock_transport.cpp
//
// The shim must be loaded FIRST (via LD_PRELOAD or dlopen with RTLD_GLOBAL).

#include <string.h>
#include <stdint.h>
#include <stdio.h>

// Mock vtable methods (what the "stock USB transport" would do)
static void mock_dtor(void *self) {
    fprintf(stderr, "mock: dtor %p\n", self);
}
static void mock_abort(void *) {}
static size_t mock_read(void *, void *, size_t) {
    fprintf(stderr, "mock: USB read (should not be called if vptr was swapped)\n");
    return (size_t)-1;
}
static uint32_t mock_write(void *, void *, size_t) {
    fprintf(stderr, "mock: USB write (should not be called if vptr was swapped)\n");
    return (uint32_t)-1;
}

static void *g_mock_vtable[5] = {
    (void*)mock_dtor,
    (void*)mock_dtor,
    (void*)mock_abort,
    (void*)mock_read,
    (void*)mock_write,
};

// The ctor symbol the shim looks up via dlsym(RTLD_NEXT).
// Match the mangled name exactly.

#define SYM_CTOR_C1 \
    "_ZN4adit5aauto14AoapTransportC1ESt10shared_ptrINS0_11GalReceiverEEPNS0_20aoapTransportInfo_tE"
#define SYM_CTOR_C2 \
    "_ZN4adit5aauto14AoapTransportC2ESt10shared_ptrINS0_11GalReceiverEEPNS0_20aoapTransportInfo_tE"

extern "C" {

void __attribute__((visibility("default")))
mock_ctor_c1(void *self, void *shared_ptr_ref, void *info)
    __asm__(SYM_CTOR_C1);

void __attribute__((visibility("default")))
mock_ctor_c2(void *self, void *shared_ptr_ref, void *info)
    __asm__(SYM_CTOR_C2);

static void do_mock_ctor(void *self, void *shared_ptr_ref, void *info) {
    fprintf(stderr, "mock: AoapTransport ctor self=%p\n", self);

    memset(self, 0, 0xa8);

    // Set vptr
    *(void**)self = g_mock_vtable;

    // Copy shared_ptr fields (refcount at +0x08, object at +0x10)
    if (shared_ptr_ref) {
        void **sp = (void**)shared_ptr_ref;
        *(void**)((char*)self + 0x08) = sp[0];
        *(void**)((char*)self + 0x10) = sp[1];
    }

    // Copy transport info (vendorId at +0x80, productId at +0x84)
    if (info) {
        *(uint32_t*)((char*)self + 0x80) = ((uint32_t*)info)[0];
        *(uint32_t*)((char*)self + 0x84) = ((uint32_t*)info)[1];
    }

    // Seed status: write OK = 400 (0x190), read OK = 410 (0x19a)
    *(uint32_t*)((char*)self + 0x74) = 400;
    *(uint32_t*)((char*)self + 0x7c) = 410;

    fprintf(stderr, "mock: ctor done, vptr=%p\n", *(void**)self);
}

void mock_ctor_c1(void *self, void *sp, void *info) { do_mock_ctor(self, sp, info); }
void mock_ctor_c2(void *self, void *sp, void *info) { do_mock_ctor(self, sp, info); }

} // extern "C"
