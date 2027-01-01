// wsrenderlock_probe.mm — Gate G2 for 6.0.9.
// Proves the real SkyLight __stubs -> GOT entries for CARenderOGLRender and
// CARenderOGLRenderDisplayWithOptions are found, patched to recursive-mutex
// wrappers, forward calls, and re-enter safely.
#import <Foundation/Foundation.h>

#include <dlfcn.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern "C" {
void MyIntelInstallWSRenderLockIfNeeded(void);
int  MyIntelWSRenderLockInstallForTesting(int force);
uint32_t MyIntelWSApplyFlattenPolicy(void);
uint32_t MyIntelWSRenderLockHookedCount(void);
void *MyIntelWSRenderLockWrapperAddress(void);
void *MyIntelWSRenderLockDisplayWrapperAddress(void);
void MyIntelWSRenderLockSetOriginalForTesting(void *orig);
void MyIntelWSRenderLockSetDisplayOriginalForTesting(void *orig);
int  MyIntelWSRenderLockDiscover(const char *imageNeedle, const char *sym,
                                 void **outStub, void **outSlot, uint32_t *outCount);
int  MyIntelWSPatchFlattenCacheRetainForTesting(int force);
void *MyIntelWSFlattenRetainPatchAddress(void);
}

typedef long (*six_arg_fn)(long, long, long, long, long, long);

static atomic_uint g_dummy_calls = 0;
static long dummy_render(long a, long b, long c, long d, long e, long f) {
    atomic_fetch_add_explicit(&g_dummy_calls, 1, memory_order_relaxed);
    return a + b + c + d + e + f;
}

static void *g_recursive_stub = NULL;
static void *g_fake_update = NULL;
static _Atomic int g_recursion_depth = 0;
static long recursive_render(long a, long b, long c, long d, long e, long f) {
    int depth = atomic_fetch_add_explicit(&g_recursion_depth, 1, memory_order_relaxed);
    if (depth < 4) {
        six_arg_fn fn = (six_arg_fn)g_recursive_stub;
        return fn(a, b, c, d, e, f);
    }
    /* The recursive path is testing lock re-entry, not arithmetic. */
    return 21;
}

static int fail(const char *stage, const char *msg) {
    fprintf(stderr, "FAIL [%s]: %s\n", stage, msg ? msg : "unknown");
    return 1;
}

static int discover_required(const char *sym, void **stub, void **slot, uint32_t *count) {
    *stub = NULL; *slot = NULL; *count = 0;
    int matches = MyIntelWSRenderLockDiscover("SkyLight", sym, stub, slot, count);
    fprintf(stderr, "[g2] %-40s matches=%d stub=%p slot=%p\n",
            sym, matches, *stub, *slot);
    return matches;
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    @autoreleasepool {
        /* C0: load the real frameworks from the dyld shared cache. */
        void *qc = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_NOW);
        if (!qc) qc = dlopen("QuartzCore.framework/QuartzCore", RTLD_NOW);
        void *sky = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_NOW);
        if (!sky) sky = dlopen("SkyLight.framework/SkyLight", RTLD_NOW);
        void *real = dlsym(RTLD_DEFAULT, "CARenderOGLRender");
        fprintf(stderr, "[g2] QuartzCore=%p SkyLight=%p CARenderOGLRender=%p\n", qc, sky, real);
        if (!real) return fail("C0-RESOLVE", "CARenderOGLRender not found");

        /* C0b: 6.0.8 Apple debug-option flatten reuse gate.  The probe process
         * is not WindowServer, but this explicit test entrypoint is allowed to
         * exercise the same CASetDebugOption resolver/readback path. */
        uint32_t policyMask = MyIntelWSApplyFlattenPolicy();
        fprintf(stderr, "[g2] flatten policy mask=0x%x (bit0=surface reuse off, bit1=window flatten off)\n",
                policyMask);
        if ((policyMask & 0x3u) != 0x3u)
            return fail("C0-FLATTEN-POLICY",
                        "CA_DISABLE_FLATTEN_SURFACE_REUSE/WINDOW_FLATTENING were not set/read back");
        fprintf(stderr, "FLATTEN POLICY PASS: QuartzCore surface-reuse + window flattening disabled\n");

        /* The 6.0.7 wrapper treats rsi as CA::Render::Update* and writes the
         * flatten-cache flag at +0x4c0.  Give the SPI a real zeroed object
         *-sized scratch buffer instead of the old integer argument 2. */
        g_fake_update = calloc(1, 16384);
        if (!g_fake_update) return fail("C0-UPDATE", "calloc fake update failed");

        /* C1: discover actual SkyLight __stubs FF25 entries and GOT slots. */
        void *stubR = NULL, *slotR = NULL;
        uint32_t countR = 0;
        if (discover_required("CARenderOGLRender", &stubR, &slotR, &countR) < 1 ||
            !stubR || !slotR)
            return fail("C1-DISCOVERY", "CARenderOGLRender stub/GOT not found");

        void *stubD = NULL, *slotD = NULL;
        uint32_t countD = 0;
        int display_matches = discover_required("CARenderOGLRenderDisplayWithOptions",
                                                &stubD, &slotD, &countD);
        fprintf(stderr, "DISCOVERY PASS: Render stub located; DisplayWithOptions=%d\n",
                display_matches);

        /* C2a: without force env, a non-WindowServer CLI must not install.
         * The constructor intentionally ignores FORCE for automatic install. */
        unsetenv("MYINTEL_FORCE_WSLOCK_TEST");
        MyIntelInstallWSRenderLockIfNeeded();
        if (MyIntelWSRenderLockHookedCount() != 0)
            return fail("C2-WS-GATE", "hook installed outside WindowServer without force");
        fprintf(stderr, "WS-GATE PASS: CLI process is not hooked by production entrypoint\n");

        /* C2b: env-aware retry path must install after the negative check. */
        setenv("MYINTEL_FORCE_WSLOCK_TEST", "1", 1);
        MyIntelInstallWSRenderLockIfNeeded();
        void *wrapperR = MyIntelWSRenderLockWrapperAddress();
        void *wrapperD = MyIntelWSRenderLockDisplayWrapperAddress();
        fprintf(stderr, "[g2] hooked=%u wrapperR=%p slotR=%p wrapperD=%p slotD=%p\n",
                MyIntelWSRenderLockHookedCount(), wrapperR,
                slotR ? *(void **)slotR : NULL, wrapperD,
                slotD ? *(void **)slotD : NULL);

        if (MyIntelWSRenderLockHookedCount() < 1 || !wrapperR ||
            *(void **)slotR != wrapperR)
            return fail("C2-HOOK", "Render GOT slot was not redirected to wrapper");
        if (display_matches > 0 && slotD && *(void **)slotD != wrapperD)
            return fail("C2-HOOK-DISPLAY", "DisplayWithOptions GOT slot not redirected");
        fprintf(stderr, "HOOK PASS: SkyLight stub GOT slot(s) redirected to wrappers\n");

        /* C3a: call through the REAL Render stub: stub -> GOT -> wrapper -> dummy. */
        MyIntelWSRenderLockSetOriginalForTesting((void *)dummy_render);
        atomic_store_explicit(&g_dummy_calls, 0, memory_order_relaxed);
        six_arg_fn via_render = (six_arg_fn)stubR;
        const long fakeUpdateArg = (long)g_fake_update;
        const long expectedForward = 1 + fakeUpdateArg + 3 + 4 + 5 + 6;
        long result = via_render(1, fakeUpdateArg, 3, 4, 5, 6);
        unsigned calls = atomic_load_explicit(&g_dummy_calls, memory_order_relaxed);
        uint64_t updateFlags = *(volatile uint64_t *)((uint8_t *)g_fake_update + 0x4c0);
        fprintf(stderr, "[g2] Render forward result=%ld expected=%ld calls=%u updateFlags=0x%llx\n",
                result, expectedForward, calls, (unsigned long long)updateFlags);
        if (result != expectedForward || calls != 1)
            return fail("C3-FORWARD", "Render wrapper did not forward args/return correctly");
        if ((updateFlags & (1ULL << 48)) == 0)
            return fail("C3-FLATTEN", "CARenderUpdateSetIgnoreFlattenCache bit was not set");

        /* C3b: DisplayWithOptions uses the same ABI class and same mutex. */
        if (display_matches > 0 && stubD) {
            MyIntelWSRenderLockSetDisplayOriginalForTesting((void *)dummy_render);
            atomic_store_explicit(&g_dummy_calls, 0, memory_order_relaxed);
            six_arg_fn via_display = (six_arg_fn)stubD;
            long dresult = via_display(1, fakeUpdateArg, 3, 4, 5, 6);
            unsigned dcalls = atomic_load_explicit(&g_dummy_calls, memory_order_relaxed);
            uint64_t dFlags = *(volatile uint64_t *)((uint8_t *)g_fake_update + 0x4c0);
            fprintf(stderr, "[g2] Display forward result=%ld expected=%ld calls=%u updateFlags=0x%llx\n",
                    dresult, expectedForward, dcalls, (unsigned long long)dFlags);
            if (dresult != expectedForward || dcalls != 1)
                return fail("C3-FORWARD-DISPLAY", "Display wrapper forwarding failed");
            if ((dFlags & (1ULL << 48)) == 0)
                return fail("C3-FLATTEN-DISPLAY", "Display update flatten-cache bit was not set");
        }
        fprintf(stderr, "FORWARD PASS: real stub calls reached originals with args/return preserved\n");

        /* C4: recursive re-entry through the same Render stub must not deadlock. */
        fflush(stdout); fflush(stderr);
        pid_t pid = fork();
        if (pid == 0) {
            alarm(5);
            g_recursive_stub = stubR;
            atomic_store_explicit(&g_recursion_depth, 0, memory_order_relaxed);
            MyIntelWSRenderLockSetOriginalForTesting((void *)recursive_render);
            long rr = via_render(1, (long)g_fake_update, 3, 4, 5, 6);
            _exit(rr == 21 ? 0 : 2);
        }
        if (pid < 0) return fail("C4-RECURSION", "fork failed");
        int status = 0;
        if (waitpid(pid, &status, 0) < 0) return fail("C4-RECURSION", "waitpid failed");
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            fprintf(stderr, "[g2] recursion child status=0x%x\n", status);
            return fail("C4-RECURSION", "recursive mutex deadlock or bad recursive result");
        }
        fprintf(stderr, "RECURSION PASS: nested wrapper re-entry completed under 5s alarm\n");

        /* C5: 6.1.1 — patch CA::Render::FlattenManager::flattened_cache_retain_surface
         * to return NULL. This is the root-cause stop for the WS crash:
         *   FlattenNode::retain_surface() -> flattened_cache_retain_surface()
         *   -> context vtable+0x2d8 wrapper -> Context::push_surface() assert
         *      "found != slist->end()" (ogl-context.cpp:0x4a2) when the wrapper
         * is not in the target context slist (cross-context/global-cache case).
         * Patched entry becomes: xor eax,eax; ret. */
        int patchRc = MyIntelWSPatchFlattenCacheRetainForTesting(1);
        void *patchAddr = MyIntelWSFlattenRetainPatchAddress();
        fprintf(stderr, "[g2] flatten_retain patch rc=%d addr=%p\n", patchRc, patchAddr);
        if (patchRc != 1 || !patchAddr)
            return fail("C5-FLATTEN-PATCH", "flattened_cache_retain_surface was not patched");
        {
            const volatile uint8_t *pb = (const volatile uint8_t *)patchAddr;
            fprintf(stderr, "[g2] flatten_retain bytes: %02x %02x %02x\n",
                    (unsigned)pb[0], (unsigned)pb[1], (unsigned)pb[2]);
            if (pb[0] != 0x31 || pb[1] != 0xC0 || pb[2] != 0xC3)
                return fail("C5-FLATTEN-PATCH-BYTES", "expected 31 C0 C3 (xor eax,eax; ret)");
            /* Call patched function with NULL args — must return NULL immediately
             * without touching args (proves safe no-lock/no-side-effect stub). */
            typedef void *(*retain_fn_t)(void *, void *, uint32_t, uint32_t);
            retain_fn_t fn = (retain_fn_t)patchAddr;
            void *pret = fn((void *)0x1, (void *)0x2, 123, 456);
            fprintf(stderr, "[g2] patched retain_surface(NULL-ish args) returned %p\n", pret);
            if (pret != NULL)
                return fail("C5-FLATTEN-PATCH-CALL", "patched function did not return NULL");
        }
        fprintf(stderr, "FLATTEN-RETAIN PATCH PASS: flattened_cache_retain_surface returns NULL (no cross-context slist push)\n");

        fprintf(stderr, "RESULT: GATE G2 PASS\n");
        return 0;
    }
}
