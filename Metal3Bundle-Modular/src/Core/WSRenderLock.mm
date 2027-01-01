// WSRenderLock.mm — 6.1.2 WindowServer-only flatten-cache safety + render lock.
//
// The live Tahoe WindowServer crash is a cross-context CA::OGL FlattenManager /
// slist race reached through SkyLight's CARenderOGLRender call sites.  This
// module decodes the real __TEXT,__stubs FF25 disp32 entries in SkyLight,
// redirects their GOT slots to one recursive mutex wrapper, and also covers
// CARenderOGLRenderDisplayWithOptions.
//
// 6.0.8 evidence (QuartzCore 26.7.5 disassembly): the per-update bit48 setter
// runs at CARenderOGLRender time, AFTER Updater::prepare_layer0 has already
// consulted the flatten cache.  The authoritative reuse gate is
// CA::Render::FlattenedSurface::can_reuse_surface, whose first instruction
// reads CA debug option index 166 (CA_DISABLE_FLATTEN_SURFACE_REUSE).  We set
// that Apple-owned option through CASetDebugOption in WindowServer before the
// first frame; the bit48 update mark remains as a secondary render-time guard.
//
// Safety gates:
//   * Production automatic install only in a process named WindowServer.
//   * /var/tmp/myintel_no_ogl_hook disables.
//   * /Users/Shared/myintel_nomtl is honoured as the global Metal brake.
//   * MYINTEL_FORCE_WSLOCK_TEST=1 permits the explicit QA/probe install path.
//   * The constructor never honours FORCE outside WindowServer; the probe must
//     exercise the env path explicitly after its negative gate check.

#import <Foundation/Foundation.h>

#include <dlfcn.h>
#include <dispatch/dispatch.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern "C" {
__attribute__((visibility("hidden"))) pthread_mutex_t g_myintel_ogl_mutex =
    PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
__attribute__((visibility("hidden"))) void *g_orig_CARenderOGLRender = NULL;
__attribute__((visibility("hidden"))) void *g_orig_CARenderOGLRenderDisplayWithOptions = NULL;
}

static _Atomic(uint32_t) g_myintel_hook_rebound = 0;
static _Atomic(int) g_myintel_install_succeeded = 0;
static pthread_mutex_t g_myintel_install_lock = PTHREAD_MUTEX_INITIALIZER;

typedef void (*MyIntelIgnoreFlattenCacheFn)(void *update, bool ignore);
static MyIntelIgnoreFlattenCacheFn g_myintel_flatten_spi = NULL;
static _Atomic(uint64_t) g_myintel_render_calls = 0;
static _Atomic(uint32_t) g_myintel_flatten_spi_missing_logged = 0;

/* ── 6.1.1: hard stop for CA::OGL flatten-surface cross-context crash ───────
 * Evidence (lldb disasm, macOS 26.7.5 25G450 QuartzCore 1195.17.4, this host):
 *   - CA::Render::FlattenManager::flattened_cache_retain_surface(...) returns an
 *     OGL surface wrapper created for the passed context (vtable+0x2d8) but the
 *     global FlattenManager cache is process-wide. CA::OGL::FlattenNode::
 *     retain_surface() then calls CA::OGL::Context::push_surface() which asserts
 *     "found != slist->end()" (ogl-context.cpp:0x4a2) when that wrapper is not in
 *     the target context's transient/persistent slist.
 *   - Observed live: WindowServer PIDs 215/417/691/920/1166 crash-loop with
 *     "context(N) transient surface %p not found" (N varies 1/6/10/22/7) after
 *     6.1.0 set option165/166 + bit48. Stack always .../CGLayerKitFetch/
 *     CARenderOGLRender -> ImagingNode::render -> FlattenNode::retain_surface
 *     +1421 -> Context::push_surface+630.
 *   - retain_surface() has a safe fallback at +1592 that renders via the
 *     original imaging path when no flatten surface is available; forcing
 *     flattened_cache_retain_surface() to return NULL routes every flatten
 *     attempt through that fallback (no push_surface on flatten surface).
 *
 * Patch is applied in-process only (WindowServer / explicit test gate), never on
 * disk. The prologue signature below matches exactly one __TEXT location on this
 * host (verified offline by scanpat3.c against the loaded QuartzCore image). */
static _Atomic(int) g_myintel_flatten_retain_patch_state = 0; /* 0 no, 1 yes, -1 fail */
static pthread_mutex_t g_myintel_patch_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_myintel_flatten_retain_addr = NULL;
static bool myintel_should_install(bool honor_force);

static void *myintel_find_quartzcore_text_pattern(const uint8_t *pat, size_t patlen) {
    uint32_t nimg = _dyld_image_count();
    void *hit = NULL;
    uint32_t hits = 0;
    for (uint32_t ii = 0; ii < nimg; ii++) {
        const char *iname = _dyld_get_image_name(ii);
        if (!iname || !strstr(iname, "QuartzCore.framework") ||
            !strstr(iname, "/QuartzCore"))
            continue;
        const struct mach_header_64 *hdr =
            (const struct mach_header_64 *)_dyld_get_image_header(ii);
        intptr_t slide = _dyld_get_image_vmaddr_slide(ii);
        if (!hdr || hdr->magic != MH_MAGIC_64) continue;
        const uint8_t *p = (const uint8_t *)(hdr + 1);
        for (uint32_t c = 0; c < hdr->ncmds; c++) {
            const struct load_command *lc = (const struct load_command *)p;
            if (lc->cmd == LC_SEGMENT_64) {
                const struct segment_command_64 *sg =
                    (const struct segment_command_64 *)p;
                if (strcmp(sg->segname, "__TEXT") == 0) {
                    const uint8_t *base =
                        (const uint8_t *)((uintptr_t)slide + sg->vmaddr);
                    for (uint64_t off = 0; off + patlen <= sg->vmsize; off++) {
                        if (memcmp(base + off, pat, patlen) == 0) {
                            hit = (void *)(base + off);
                            hits++;
                        }
                    }
                }
            }
            p += lc->cmdsize;
        }
    }
    if (hits != 1) {
        NSLog(@"[MyIntelGPU][WSRenderLock] flatten retain_surface patch: expected 1 hit, got %u", hits);
        fprintf(stderr, "[MyIntelGPU][WSRenderLock] flatten retain_surface patch: expected 1 hit, got %u\n", hits);
        return NULL;
    }
    return hit;
}

extern "C" int MyIntelWSPatchFlattenCacheRetainForTesting(int force) {
    if (!force && !myintel_should_install(true)) return 0;

    pthread_mutex_lock(&g_myintel_patch_lock);
    int state = atomic_load_explicit(&g_myintel_flatten_retain_patch_state,
                                     memory_order_relaxed);
    if (state == 1) {
        pthread_mutex_unlock(&g_myintel_patch_lock);
        return 1;
    }
    if (state == -1) {
        pthread_mutex_unlock(&g_myintel_patch_lock);
        return -1;
    }

    static const uint8_t kRetainPrologue[] = {
        0x55,0x48,0x89,0xE5,             /* push rbp; mov rbp,rsp */
        0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54, /* push r15..r12 */
        0x53,                             /* push rbx */
        0x48,0x83,0xEC,0x18,              /* sub rsp,0x18 */
        0x89,0xCB,                        /* mov ebx,ecx */
        0x41,0x89,0xD6,                   /* mov r14d,edx */
        0x49,0x89,0xF7,                   /* mov r15,rsi */
        0x49,0x89,0xFC                    /* mov r12,rdi */
    };
    void *addr = myintel_find_quartzcore_text_pattern(kRetainPrologue,
                                                      sizeof(kRetainPrologue));
    if (!addr) {
        atomic_store_explicit(&g_myintel_flatten_retain_patch_state, -1,
                              memory_order_relaxed);
        pthread_mutex_unlock(&g_myintel_patch_lock);
        return -1;
    }

    // Require addr 4-byte aligned and patch 3 bytes not to cross a page
    if (((uintptr_t)addr & 3) != 0) {
        NSLog(@"[MyIntelGPU][WSRenderLock] flatten patch error: address %p is not 4-byte aligned", addr);
        fprintf(stderr, "[MyIntelGPU][WSRenderLock] flatten patch error: address %p is not 4-byte aligned\n", addr);
        atomic_store_explicit(&g_myintel_flatten_retain_patch_state, -1,
                              memory_order_relaxed);
        pthread_mutex_unlock(&g_myintel_patch_lock);
        return -1;
    }

    if ((((uintptr_t)addr & 0xFFF) + 3) > 4096) {
        NSLog(@"[MyIntelGPU][WSRenderLock] flatten patch error: address %p crosses page boundary for 3-byte patch", addr);
        fprintf(stderr, "[MyIntelGPU][WSRenderLock] flatten patch error: address %p crosses page boundary for 3-byte patch\n", addr);
        atomic_store_explicit(&g_myintel_flatten_retain_patch_state, -1,
                              memory_order_relaxed);
        pthread_mutex_unlock(&g_myintel_patch_lock);
        return -1;
    }

    // Protect full span from pageStart to pageEnd for 3-byte patch
    mach_vm_address_t pageStart = (mach_vm_address_t)((uintptr_t)addr & ~((uintptr_t)0xFFF));
    mach_vm_address_t pageEnd = (mach_vm_address_t)(((uintptr_t)addr + 3 + 0xFFF) & ~((uintptr_t)0xFFF));
    mach_vm_size_t len = pageEnd - pageStart;

    kern_return_t kr = mach_vm_protect(mach_task_self(), pageStart, len, FALSE,
                                       VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
    if (kr != KERN_SUCCESS) {
        kr = mach_vm_protect(mach_task_self(), pageStart, len, FALSE,
                             VM_PROT_READ | VM_PROT_WRITE);
    }
    if (kr != KERN_SUCCESS) {
        NSLog(@"[MyIntelGPU][WSRenderLock] flatten retain_surface patch vm_protect failed kr=%d addr=%p", (int)kr, addr);
        fprintf(stderr, "[MyIntelGPU][WSRenderLock] flatten retain_surface patch vm_protect failed kr=%d addr=%p\n", (int)kr, addr);
        atomic_store_explicit(&g_myintel_flatten_retain_patch_state, -1,
                              memory_order_relaxed);
        pthread_mutex_unlock(&g_myintel_patch_lock);
        return -1;
    }

    // Replace memcpy with one 4-byte atomic store preserving original byte3
    uint32_t *ptr = (uint32_t *)addr;
    uint32_t old_word = __atomic_load_n(ptr, __ATOMIC_RELAXED);
    uint32_t new_word = (old_word & 0xFF000000u) | 0x00C3C031u;
    __atomic_store_n(ptr, new_word, __ATOMIC_RELEASE);
    __builtin___clear_cache((char *)addr, (char *)addr + 4);

    kern_return_t kr_restore = mach_vm_protect(mach_task_self(), pageStart, len, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
    if (kr_restore != KERN_SUCCESS) {
        NSLog(@"[MyIntelGPU][WSRenderLock] flatten retain_surface patch restore RX failed kr=%d addr=%p", (int)kr_restore, addr);
        fprintf(stderr, "[MyIntelGPU][WSRenderLock] flatten retain_surface patch restore RX failed kr=%d addr=%p\n", (int)kr_restore, addr);
    }

    g_myintel_flatten_retain_addr = addr;
    atomic_store_explicit(&g_myintel_flatten_retain_patch_state, 1,
                          memory_order_relaxed);
    pthread_mutex_unlock(&g_myintel_patch_lock);

    fprintf(stderr, "[MyIntelGPU][WSRenderLock] flatten retain_surface patch applied addr=%p (return NULL)\n", addr);
    NSLog(@"[MyIntelGPU][WSRenderLock] flattened_cache_retain_surface patched to return NULL at %p", addr);
    return 1;
}

extern "C" void *MyIntelWSFlattenRetainPatchAddress(void) {
    return g_myintel_flatten_retain_addr;
}

extern "C" int MyIntelWSFlattenPatchState(void) {
    return atomic_load_explicit(&g_myintel_flatten_retain_patch_state, memory_order_relaxed);
}


/* Resolved while installing hooks (outside the render mutex) so the hot
 * wrapper never calls dlsym with the recursive render lock held. */
static void myintel_resolve_flatten_spi(void) {
    if (!g_myintel_flatten_spi) {
        g_myintel_flatten_spi = (MyIntelIgnoreFlattenCacheFn)dlsym(
            RTLD_DEFAULT, "CARenderUpdateSetIgnoreFlattenCache");
    }
}

/* ── 6.0.8: Apple QuartzCore debug-option flatten reuse kill-switch ─────────
 * Indexes are discovered by name through CAGetDebugOptionEnvVariableName; do
 * not hard-code 165/166 outside this file.  CASetDebugOption is Apple's own
 * setter for the same bytes init_debug() loads from CA_* environment variables,
 * so this works even when the bundle loads after QuartzCore's dispatch_once. */
typedef const char *(*MyIntelCADebugOptionNameFn)(unsigned int);
typedef unsigned char (*MyIntelCADebugOptionGetFn)(unsigned int);
typedef void (*MyIntelCADebugOptionSetFn)(unsigned int, unsigned int);

static MyIntelCADebugOptionNameFn g_myintel_ca_option_name = NULL;
static MyIntelCADebugOptionGetFn g_myintel_ca_option_get = NULL;
static MyIntelCADebugOptionSetFn g_myintel_ca_option_set = NULL;

static pthread_mutex_t g_myintel_flatten_policy_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_myintel_flatten_policy_state = 0; /* 0 untried, 1 applied, -1 unavailable, -2 readback */
static uint32_t g_myintel_flatten_policy_mask = 0;
static _Atomic(int) g_myintel_flatten_policy_ready = 0;
static _Atomic(uint32_t) g_myintel_flatten_policy_render_hits = 0;

#define MYINTEL_FLATTEN_POLICY_SURFACE_REUSE 0x1u
#define MYINTEL_FLATTEN_POLICY_WINDOW_FLATTEN 0x2u

static bool myintel_window_flatten_disabled_by_default(void) {
    /* 6.1.2 perf: 6.1.1 hard patch (flattened_cache_retain_surface->NULL) is the
     * real cross-context crash stop. Keep coarse window-flatten disable as opt-in
     * only; defaulting it ON caused extra per-frame compositing/CPU load. */
    return access("/var/tmp/myintel_window_flatten_disable", F_OK) == 0;
}

static void myintel_resolve_ca_debug_options(void) {
    if (g_myintel_ca_option_name && g_myintel_ca_option_get &&
        g_myintel_ca_option_set)
        return;

    const char *qcPath =
        "/System/Library/Frameworks/QuartzCore.framework/QuartzCore";
    void *qc = dlopen(qcPath, RTLD_NOW | RTLD_NOLOAD);
    if (!qc) qc = dlopen(qcPath, RTLD_NOW);
    if (!qc) return;

    if (!g_myintel_ca_option_name)
        g_myintel_ca_option_name = (MyIntelCADebugOptionNameFn)dlsym(
            qc, "CAGetDebugOptionEnvVariableName");
    if (!g_myintel_ca_option_get)
        g_myintel_ca_option_get =
            (MyIntelCADebugOptionGetFn)dlsym(qc, "CAGetDebugOption");
    if (!g_myintel_ca_option_set)
        g_myintel_ca_option_set =
            (MyIntelCADebugOptionSetFn)dlsym(qc, "CASetDebugOption");
}

static uint32_t myintel_apply_flatten_policy_locked(void) {
    if (g_myintel_flatten_policy_state == 1)
        return g_myintel_flatten_policy_mask;

    myintel_resolve_ca_debug_options();
    if (!g_myintel_ca_option_name || !g_myintel_ca_option_get ||
        !g_myintel_ca_option_set) {
        g_myintel_flatten_policy_state = -1;
        NSLog(@"[MyIntelGPU][WSRenderLock] flatten policy unavailable: "
              "CA debug option SPI missing");
        return 0;
    }

    int surfaceIdx = -1;
    int windowIdx = -1;
    for (unsigned int i = 0; i <= 257; ++i) {
        const char *name = g_myintel_ca_option_name(i);
        if (!name) continue;
        if (strcmp(name, "CA_DISABLE_FLATTEN_SURFACE_REUSE") == 0)
            surfaceIdx = (int)i;
        else if (strcmp(name, "CA_DISABLE_WINDOW_FLATTENING") == 0)
            windowIdx = (int)i;
    }

    if (surfaceIdx < 0) {
        g_myintel_flatten_policy_state = -1;
        NSLog(@"[MyIntelGPU][WSRenderLock] flatten policy unavailable: "
              "surface-reuse option index not found");
        return 0;
    }

    /* 6.0.9: the precise surface-reuse gate is always on; the coarser
     * window-level flattening disable is also on unless explicitly opted out. */
    const bool disableWindowFlatten =
        (windowIdx >= 0) && myintel_window_flatten_disabled_by_default();

    /* Set env first as well: if init_debug has not run yet, its own
     * CADefaultsGetFloat/getenv path sees the same policy. */
    setenv("CA_DISABLE_FLATTEN_SURFACE_REUSE", "1", 1);
    if (disableWindowFlatten)
        setenv("CA_DISABLE_WINDOW_FLATTENING", "1", 1);

    g_myintel_ca_option_set((unsigned int)surfaceIdx, 1);
    if (disableWindowFlatten)
        g_myintel_ca_option_set((unsigned int)windowIdx, 1);

    unsigned char surfaceReadback =
        g_myintel_ca_option_get((unsigned int)surfaceIdx);
    unsigned char windowReadback = disableWindowFlatten
        ? g_myintel_ca_option_get((unsigned int)windowIdx)
        : 1;

    uint32_t mask = 0;
    if (surfaceReadback) mask |= MYINTEL_FLATTEN_POLICY_SURFACE_REUSE;
    if (disableWindowFlatten && windowReadback)
        mask |= MYINTEL_FLATTEN_POLICY_WINDOW_FLATTEN;

    g_myintel_flatten_policy_mask = mask;
    if (!surfaceReadback || (disableWindowFlatten && !windowReadback)) {
        g_myintel_flatten_policy_state = -2;
        atomic_store_explicit(&g_myintel_flatten_policy_ready, 0,
                              memory_order_relaxed);
        NSLog(@"[MyIntelGPU][WSRenderLock] flatten policy readback failed "
              "surface_idx=%d surface=%u window_idx=%d window=%u mask=0x%x",
              surfaceIdx, (unsigned)surfaceReadback, windowIdx,
              (unsigned)windowReadback, mask);
        return mask;
    }

    g_myintel_flatten_policy_state = 1;
    atomic_store_explicit(&g_myintel_flatten_policy_ready, 1,
                          memory_order_relaxed);
    NSLog(@"[MyIntelGPU][WSRenderLock] flatten policy applied "
          "surface_reuse_idx=%d window_flatten_idx=%d window_flatten=%d "
          "mask=0x%x",
          surfaceIdx, windowIdx, disableWindowFlatten ? 1 : 0, mask);
    return mask;
}

extern "C" uint32_t MyIntelWSApplyFlattenPolicy(void) {
    pthread_mutex_lock(&g_myintel_flatten_policy_lock);
    uint32_t mask = myintel_apply_flatten_policy_locked();
    pthread_mutex_unlock(&g_myintel_flatten_policy_lock);
    return mask;
}

/* The constructor normally applies this before the first frame.  Keep a short
 * render-time retry so a late-loaded QuartzCore cannot leave the first WS
 * generations unprotected; successful calls take the atomic fast path. */
static void myintel_flatten_policy_note_render(void) {
    if (atomic_load_explicit(&g_myintel_flatten_policy_ready,
                             memory_order_relaxed) == 1)
        return;
    uint32_t n = atomic_fetch_add_explicit(
                     &g_myintel_flatten_policy_render_hits, 1,
                     memory_order_relaxed) +
                 1;
    if (n <= 64)
        (void)MyIntelWSApplyFlattenPolicy();
}

/* Called from the x86_64 assembly wrappers after taking the recursive render
 * mutex.  Disassembly of macOS 26.7.5 QuartzCore confirms:
 *   CARenderOGLRender(rdi=Renderer*, rsi=CA::Render::Update*)
 *   CARenderOGLRenderDisplayWithOptions(rdi=Renderer*, rsi=Update*, ...)
 * and CARenderUpdateSetIgnoreFlattenCache(rdi=Update*, rsi=bool) sets bit 48
 * in the update flags qword at +0x4c0. */
extern "C" __attribute__((visibility("hidden")))
void myintel_ws_pre_render_update(void *update) {
    myintel_flatten_policy_note_render();
    if (!update) return;

    MyIntelIgnoreFlattenCacheFn fn = g_myintel_flatten_spi;
    uint64_t call_no =
        atomic_fetch_add_explicit(&g_myintel_render_calls, 1,
                                  memory_order_relaxed) + 1;
    if (fn) {
        fn(update, true);
        if (call_no <= 16) {
            NSLog(@"[MyIntelGPU][WSRenderLock] ignore-flatten-cache applied "
                  "call=%llu update=%p",
                  (unsigned long long)call_no, update);
        }
    } else {
        uint32_t expected = 0;
        if (atomic_compare_exchange_strong_explicit(
                &g_myintel_flatten_spi_missing_logged, &expected, 1,
                memory_order_relaxed, memory_order_relaxed)) {
            NSLog(@"[MyIntelGPU][WSRenderLock] CARenderUpdateSetIgnoreFlattenCache "
                  "not resolved; cross-context flatten cache remains enabled");
        }
    }
}

static bool myintel_force_test(void) {
    const char *e = getenv("MYINTEL_FORCE_WSLOCK_TEST");
    return e && strcmp(e, "1") == 0;
}

static bool myintel_is_window_server(void) {
    const char *p = getprogname();
    return p && (strcmp(p, "WindowServer") == 0);
}

static bool myintel_switch_blocks_install(void) {
    if (access("/var/tmp/myintel_no_ogl_hook", F_OK) == 0) return true;
    if (access("/Users/Shared/myintel_nomtl", F_OK) == 0) return true;
    return false;
}

/* honor_force=false is used by the Mach-O constructor: environment variables
 * must never turn an automatic constructor into a cross-process hook. */
static bool myintel_should_install(bool honor_force) {
    if (myintel_switch_blocks_install()) return false;
    if (myintel_is_window_server()) return true;
    return honor_force && myintel_force_test();
}

static void myintel_hook_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void myintel_hook_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char buf[512];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fprintf(stderr, "[MyIntelGPU][WSRenderLock] %s\n", buf);
    /* stderr from WindowServer is not reliably retained by unified logging;
     * NSLog makes install/rebind evidence visible in `log show`. */
    NSLog(@"[MyIntelGPU][WSRenderLock] %s", buf);
}

static const char *myintel_image_basename(const struct mach_header_64 *hdr) {
    Dl_info info;
    if (dladdr((void *)hdr, &info) && info.dli_fname) {
        const char *base = strrchr(info.dli_fname, '/');
        return base ? base + 1 : info.dli_fname;
    }
    return "<unknown>";
}

static bool myintel_name_matches(const char *n, const char *want) {
    if (!n || !want) return false;
    if (strcmp(n, want) == 0) return true;
    /* Accept both "_Name" and "Name". */
    if (want[0] == '_' && n[0] == '_' && strcmp(n + 1, want + 1) == 0) return true;
    if (want[0] != '_' && n[0] == '_' && strcmp(n + 1, want) == 0) return true;
    return false;
}

static bool myintel_indirect_range_ok(const struct dysymtab_command *dysym,
                                      uint32_t first, uint32_t count) {
    if (!dysym || count == 0) return false;
    if (first >= dysym->nindirectsyms) return false;
    if (count > dysym->nindirectsyms - first) return false;
    return true;
}

static const char *myintel_indirect_name(const struct symtab_command *symtab,
                                         const struct dysymtab_command *dysym,
                                         const uint32_t *indsyms,
                                         const struct nlist_64 *syms,
                                         const char *strs,
                                         uint32_t slot_index) {
    if (slot_index >= dysym->nindirectsyms) return NULL;
    uint32_t sym_index = indsyms[slot_index];
    if (sym_index == INDIRECT_SYMBOL_ABS || sym_index == INDIRECT_SYMBOL_LOCAL ||
        sym_index == (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS) ||
        sym_index >= symtab->nsyms)
        return NULL;
    uint32_t strx = syms[sym_index].n_un.n_strx;
    if (strx >= symtab->strsize) return NULL;
    return strs + strx;
}

/* x86_64 SysV wrapper.  CARenderOGLRender(DisplayWithOptions) use integer
 * register arguments and no stack arguments on this OS.  We still preserve the
 * full integer/vector argument set so the same trampoline serves both entry
 * points.  The recursive mutex makes same-thread re-entry safe. */
__asm__(R"ASM(
    .text
    .globl _myintel_wrapped_CARenderOGLRender
_myintel_wrapped_CARenderOGLRender:
    pushq   %rbp
    movq    %rsp, %rbp
    subq    $0xE0, %rsp
    movq    %rdi, 0x00(%rsp)
    movq    %rsi, 0x08(%rsp)
    movq    %rdx, 0x10(%rsp)
    movq    %rcx, 0x18(%rsp)
    movq    %r8,  0x20(%rsp)
    movq    %r9,  0x28(%rsp)
    movq    %rax, 0x30(%rsp)
    movdqu  %xmm0, 0x40(%rsp)
    movdqu  %xmm1, 0x50(%rsp)
    movdqu  %xmm2, 0x60(%rsp)
    movdqu  %xmm3, 0x70(%rsp)
    movdqu  %xmm4, 0x80(%rsp)
    movdqu  %xmm5, 0x90(%rsp)
    movdqu  %xmm6, 0xA0(%rsp)
    movdqu  %xmm7, 0xB0(%rsp)
    leaq    _g_myintel_ogl_mutex(%rip), %rdi
    callq   _pthread_mutex_lock
    movq    0x08(%rsp), %rdi
    callq   _myintel_ws_pre_render_update
    movq    0x00(%rsp), %rdi
    movq    0x08(%rsp), %rsi
    movq    0x10(%rsp), %rdx
    movq    0x18(%rsp), %rcx
    movq    0x20(%rsp), %r8
    movq    0x28(%rsp), %r9
    movq    0x30(%rsp), %rax
    movdqu  0x40(%rsp), %xmm0
    movdqu  0x50(%rsp), %xmm1
    movdqu  0x60(%rsp), %xmm2
    movdqu  0x70(%rsp), %xmm3
    movdqu  0x80(%rsp), %xmm4
    movdqu  0x90(%rsp), %xmm5
    movdqu  0xA0(%rsp), %xmm6
    movdqu  0xB0(%rsp), %xmm7
    movq    _g_orig_CARenderOGLRender(%rip), %r11
    callq   *%r11
    movq    %rax, 0xB0(%rsp)
    movq    %rdx, 0xB8(%rsp)
    movdqu  %xmm0, 0x40(%rsp)
    leaq    _g_myintel_ogl_mutex(%rip), %rdi
    callq   _pthread_mutex_unlock
    movdqu  0x40(%rsp), %xmm0
    movq    0xB8(%rsp), %rdx
    movq    0xB0(%rsp), %rax
    addq    $0xE0, %rsp
    popq    %rbp
    retq
)ASM");

__asm__(R"ASM(
    .text
    .globl _myintel_wrapped_CARenderOGLRenderDisplayWithOptions
_myintel_wrapped_CARenderOGLRenderDisplayWithOptions:
    pushq   %rbp
    movq    %rsp, %rbp
    subq    $0xE0, %rsp
    movq    %rdi, 0x00(%rsp)
    movq    %rsi, 0x08(%rsp)
    movq    %rdx, 0x10(%rsp)
    movq    %rcx, 0x18(%rsp)
    movq    %r8,  0x20(%rsp)
    movq    %r9,  0x28(%rsp)
    movq    %rax, 0x30(%rsp)
    movdqu  %xmm0, 0x40(%rsp)
    movdqu  %xmm1, 0x50(%rsp)
    movdqu  %xmm2, 0x60(%rsp)
    movdqu  %xmm3, 0x70(%rsp)
    movdqu  %xmm4, 0x80(%rsp)
    movdqu  %xmm5, 0x90(%rsp)
    movdqu  %xmm6, 0xA0(%rsp)
    movdqu  %xmm7, 0xB0(%rsp)
    leaq    _g_myintel_ogl_mutex(%rip), %rdi
    callq   _pthread_mutex_lock
    movq    0x08(%rsp), %rdi
    callq   _myintel_ws_pre_render_update
    movq    0x00(%rsp), %rdi
    movq    0x08(%rsp), %rsi
    movq    0x10(%rsp), %rdx
    movq    0x18(%rsp), %rcx
    movq    0x20(%rsp), %r8
    movq    0x28(%rsp), %r9
    movq    0x30(%rsp), %rax
    movdqu  0x40(%rsp), %xmm0
    movdqu  0x50(%rsp), %xmm1
    movdqu  0x60(%rsp), %xmm2
    movdqu  0x70(%rsp), %xmm3
    movdqu  0x80(%rsp), %xmm4
    movdqu  0x90(%rsp), %xmm5
    movdqu  0xA0(%rsp), %xmm6
    movdqu  0xB0(%rsp), %xmm7
    movq    _g_orig_CARenderOGLRenderDisplayWithOptions(%rip), %r11
    callq   *%r11
    movq    %rax, 0xB0(%rsp)
    movq    %rdx, 0xB8(%rsp)
    movdqu  %xmm0, 0x40(%rsp)
    leaq    _g_myintel_ogl_mutex(%rip), %rdi
    callq   _pthread_mutex_unlock
    movdqu  0x40(%rsp), %xmm0
    movq    0xB8(%rsp), %rdx
    movq    0xB0(%rsp), %rax
    addq    $0xE0, %rsp
    popq    %rbp
    retq
)ASM");

extern "C" void myintel_wrapped_CARenderOGLRender(void);
extern "C" void myintel_wrapped_CARenderOGLRenderDisplayWithOptions(void);

typedef struct {
    const char *sym;
    void *wrapper;
    void **orig;
} myintel_hook_def_t;

static const myintel_hook_def_t kHooks[] = {
    { "_CARenderOGLRender",
      (void *)myintel_wrapped_CARenderOGLRender,
      &g_orig_CARenderOGLRender },
    { "_CARenderOGLRenderDisplayWithOptions",
      (void *)myintel_wrapped_CARenderOGLRenderDisplayWithOptions,
      &g_orig_CARenderOGLRenderDisplayWithOptions },
};

static uint32_t myintel_rebind_slot(void **slot, void *replacement, void **orig_out,
                                    const char *sym, const struct mach_header_64 *hdr,
                                    mach_vm_address_t protect_base,
                                    mach_vm_size_t protect_size) {
    if (!slot) return 0;
    if (!*orig_out) *orig_out = *slot;
    if (*slot == replacement) return 0;

    kern_return_t kr = mach_vm_protect(mach_task_self(), protect_base, protect_size,
                                       FALSE,
                                       VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
    if (kr != KERN_SUCCESS) {
        /* Some shared-cache pages reject COPY but accept plain RW. */
        kr = mach_vm_protect(mach_task_self(), protect_base, protect_size,
                             FALSE, VM_PROT_READ | VM_PROT_WRITE);
    }
    if (kr != KERN_SUCCESS) {
        myintel_hook_log("vm_protect kr=%d sym=%s slot=%p img=%s",
                         (int)kr, sym, (void *)slot, myintel_image_basename(hdr));
        return 0;
    }

    void *old = *slot;
    *slot = replacement;
    mach_vm_protect(mach_task_self(), protect_base, protect_size,
                    FALSE, VM_PROT_READ | VM_PROT_WRITE);
    atomic_fetch_add_explicit(&g_myintel_hook_rebound, 1, memory_order_relaxed);
    myintel_hook_log("rebound %s slot=%p old=%p new=%p img=%s",
                     sym, (void *)slot, old, replacement,
                     myintel_image_basename(hdr));
    return 1;
}

static uint32_t myintel_rebind_symbol_in_image(const struct mach_header_64 *hdr,
                                               intptr_t slide,
                                               const char *want_sym,
                                               void *replacement,
                                               void **orig_out) {
    if (!hdr || hdr->magic != MH_MAGIC_64) return 0;

    const uint8_t *p = (const uint8_t *)(hdr + 1);
    const struct symtab_command *symtab = NULL;
    const struct dysymtab_command *dysym = NULL;
    const struct segment_command_64 *linkedit = NULL;
    const struct segment_command_64 *text_seg = NULL;
    const struct segment_command_64 *data_segs[16];
    uint32_t ndata = 0;

    for (uint32_t i = 0; i < hdr->ncmds; i++) {
        const struct load_command *lc = (const struct load_command *)p;
        if (lc->cmd == LC_SYMTAB) {
            symtab = (const struct symtab_command *)p;
        } else if (lc->cmd == LC_DYSYMTAB) {
            dysym = (const struct dysymtab_command *)p;
        } else if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *sg = (const struct segment_command_64 *)p;
            if (strcmp(sg->segname, "__LINKEDIT") == 0) linkedit = sg;
            if (strcmp(sg->segname, "__TEXT") == 0) text_seg = sg;
            if (strncmp(sg->segname, "__DATA", 6) == 0 && ndata < 16)
                data_segs[ndata++] = sg;
        }
        p += lc->cmdsize;
    }

    if (!symtab || !dysym || !linkedit || symtab->nsyms == 0) return 0;

    uintptr_t linkedit_base =
        (uintptr_t)slide + (uintptr_t)linkedit->vmaddr - linkedit->fileoff;
    const struct nlist_64 *syms =
        (const struct nlist_64 *)(linkedit_base + symtab->symoff);
    const char *strs = (const char *)(linkedit_base + symtab->stroff);
    const uint32_t *indsyms =
        (const uint32_t *)(linkedit_base + dysym->indirectsymoff);

    uint32_t rebound = 0;

    /* Pass 1: classic __got / __la_symbol_ptr sections. */
    for (uint32_t si = 0; si < ndata; si++) {
        const struct segment_command_64 *sg = data_segs[si];
        const uint8_t *sectbase = (const uint8_t *)(sg + 1);
        for (uint32_t j = 0; j < sg->nsects; j++) {
            const struct section_64 *sec =
                (const struct section_64 *)(sectbase + j * sizeof(struct section_64));
            uint32_t type = sec->flags & SECTION_TYPE;
            if (type != S_LAZY_SYMBOL_POINTERS &&
                type != S_NON_LAZY_SYMBOL_POINTERS)
                continue;

            uint32_t slot_count = (uint32_t)(sec->size / sizeof(void *));
            if (!myintel_indirect_range_ok(dysym, sec->reserved1, slot_count))
                continue;

            void **slots = (void **)((uintptr_t)slide + sec->addr);
            for (uint32_t k = 0; k < slot_count; k++) {
                const char *n = myintel_indirect_name(symtab, dysym, indsyms,
                                                      syms, strs,
                                                      sec->reserved1 + k);
                if (!myintel_name_matches(n, want_sym)) continue;
                rebound += myintel_rebind_slot(
                    &slots[k], replacement, orig_out, want_sym, hdr,
                    (mach_vm_address_t)(uintptr_t)slots,
                    (mach_vm_size_t)sec->size);
            }
        }
    }

    /* Pass 2: __TEXT,__stubs.  SkyLight's only CARenderOGLRender call is an
     * FF25 disp32 jump whose GOT slot is outside SkyLight's own __got. */
    if (text_seg) {
        const uint8_t *sectbase = (const uint8_t *)(text_seg + 1);
        for (uint32_t j = 0; j < text_seg->nsects; j++) {
            const struct section_64 *sec =
                (const struct section_64 *)(sectbase + j * sizeof(struct section_64));
            uint32_t type = sec->flags & SECTION_TYPE;
            bool is_stubs =
                (type == S_SYMBOL_STUBS) ||
                (strncmp(sec->sectname, "__stubs", 7) == 0) ||
                (strncmp(sec->sectname, "__auth_stubs", 12) == 0);
            if (!is_stubs) continue;

            uint32_t stub_size = sec->reserved2 ? sec->reserved2 : 6;
            if (stub_size < 5) continue;
            uint32_t stub_count = (uint32_t)(sec->size / stub_size);
            if (!myintel_indirect_range_ok(dysym, sec->reserved1, stub_count))
                continue;

            for (uint32_t k = 0; k < stub_count; k++) {
                const char *n = myintel_indirect_name(symtab, dysym, indsyms,
                                                      syms, strs,
                                                      sec->reserved1 + k);
                if (!myintel_name_matches(n, want_sym)) continue;

                uintptr_t stub_addr =
                    (uintptr_t)slide + (uintptr_t)sec->addr +
                    (uintptr_t)k * stub_size;
                uint8_t *stub = (uint8_t *)stub_addr;

                if (stub_size >= 6 && stub[0] == 0xFF && stub[1] == 0x25) {
                    int32_t disp = 0;
                    memcpy(&disp, stub + 2, sizeof(disp));
                    void **slot = (void **)(stub_addr + 6 + (intptr_t)disp);
                    mach_vm_address_t page =
                        (mach_vm_address_t)((uintptr_t)slot & ~((uintptr_t)0xFFF));
                    rebound += myintel_rebind_slot(
                        slot, replacement, orig_out, want_sym, hdr,
                        page, (mach_vm_size_t)0x1000);
                } else if (stub_size >= 5 && stub[0] == 0xE9) {
                    int32_t rel = 0;
                    memcpy(&rel, stub + 1, sizeof(rel));
                    void *target = (void *)(stub_addr + 5 + (intptr_t)rel);
                    myintel_hook_log("E9 stub for %s img=%s target=%p (no GOT slot)",
                                     want_sym, myintel_image_basename(hdr), target);
                } else {
                    myintel_hook_log("unsupported stub for %s img=%s bytes=%02x %02x",
                                     want_sym, myintel_image_basename(hdr),
                                     stub[0], stub[1]);
                }
            }
        }
    }

    return rebound;
}

static uint32_t myintel_install_all_images(void) {
    /* Resolve before publishing any GOT replacement to the render wrapper. */
    myintel_resolve_flatten_spi();

    uint32_t total = 0;
    uint32_t images = _dyld_image_count();

    for (uint32_t i = 0; i < images; i++) {
        const struct mach_header_64 *hdr =
            (const struct mach_header_64 *)_dyld_get_image_header(i);
        intptr_t slide = _dyld_get_image_vmaddr_slide(i);
        if (!hdr) continue;

        for (size_t h = 0; h < sizeof(kHooks) / sizeof(kHooks[0]); h++) {
            total += myintel_rebind_symbol_in_image(
                hdr, slide, kHooks[h].sym, kHooks[h].wrapper, kHooks[h].orig);
        }
    }

    for (size_t h = 0; h < sizeof(kHooks) / sizeof(kHooks[0]); h++) {
        if (!*kHooks[h].orig) {
            const char *dlsym_name = kHooks[h].sym;
            if (dlsym_name[0] == '_') dlsym_name++;
            *kHooks[h].orig = dlsym(RTLD_DEFAULT, dlsym_name);
            myintel_hook_log("dlsym fallback %s -> %p",
                             kHooks[h].sym, *kHooks[h].orig);
        }
    }

    myintel_hook_log("scan complete images=%u newly_rebound=%u total=%u",
                     images, total,
                     atomic_load_explicit(&g_myintel_hook_rebound,
                                          memory_order_relaxed));
    return total;
}

extern "C" void MyIntelInstallWSRenderLockIfNeeded(void) {
    if (!myintel_should_install(true)) return;
    (void)MyIntelWSApplyFlattenPolicy();
    (void)MyIntelWSPatchFlattenCacheRetainForTesting(1);
    if (atomic_load_explicit(&g_myintel_install_succeeded, memory_order_relaxed))
        return;

    pthread_mutex_lock(&g_myintel_install_lock);
    if (!atomic_load_explicit(&g_myintel_install_succeeded, memory_order_relaxed)) {
        uint32_t n = myintel_install_all_images();
        if (n > 0)
            atomic_store_explicit(&g_myintel_install_succeeded, 1,
                                  memory_order_relaxed);
    }
    pthread_mutex_unlock(&g_myintel_install_lock);
}

extern "C" int MyIntelWSRenderLockInstallForTesting(int force) {
    if (!force && !myintel_should_install(true)) return 0;

    (void)MyIntelWSApplyFlattenPolicy();
    (void)MyIntelWSPatchFlattenCacheRetainForTesting(force ? 1 : 0);
    pthread_mutex_lock(&g_myintel_install_lock);
    uint32_t n = myintel_install_all_images();
    if (n > 0)
        atomic_store_explicit(&g_myintel_install_succeeded, 1,
                              memory_order_relaxed);
    pthread_mutex_unlock(&g_myintel_install_lock);

    return (int)atomic_load_explicit(&g_myintel_hook_rebound,
                                     memory_order_relaxed);
}

extern "C" uint32_t MyIntelWSRenderLockHookedCount(void) {
    return atomic_load_explicit(&g_myintel_hook_rebound, memory_order_relaxed);
}

extern "C" void *MyIntelWSRenderLockWrapperAddress(void) {
    return (void *)myintel_wrapped_CARenderOGLRender;
}

extern "C" void *MyIntelWSRenderLockDisplayWrapperAddress(void) {
    return (void *)myintel_wrapped_CARenderOGLRenderDisplayWithOptions;
}

extern "C" void MyIntelWSRenderLockSetOriginalForTesting(void *orig) {
    g_orig_CARenderOGLRender = orig;
}

extern "C" void MyIntelWSRenderLockSetDisplayOriginalForTesting(void *orig) {
    g_orig_CARenderOGLRenderDisplayWithOptions = orig;
}

/* Test/discovery helper: find a Mach-O __stubs entry for sym in an image whose
 * path contains imageNeedle (NULL = any image). */
extern "C" int MyIntelWSRenderLockDiscover(const char *imageNeedle,
                                           const char *sym,
                                           void **outStub,
                                           void **outSlot,
                                           uint32_t *outCount) {
    if (outStub) *outStub = NULL;
    if (outSlot) *outSlot = NULL;
    if (outCount) *outCount = 0;
    if (!sym || !*sym) return 0;

    char want[160];
    if (sym[0] == '_') snprintf(want, sizeof(want), "%s", sym);
    else snprintf(want, sizeof(want), "_%s", sym);

    uint32_t matches = 0;
    uint32_t nimg = _dyld_image_count();

    for (uint32_t ii = 0; ii < nimg; ii++) {
        const char *iname = _dyld_get_image_name(ii);
        if (imageNeedle && (!iname || !strstr(iname, imageNeedle))) continue;

        const struct mach_header_64 *hdr =
            (const struct mach_header_64 *)_dyld_get_image_header(ii);
        intptr_t slide = _dyld_get_image_vmaddr_slide(ii);
        if (!hdr || hdr->magic != MH_MAGIC_64) continue;

        const struct symtab_command *symtab = NULL;
        const struct dysymtab_command *dysym = NULL;
        const struct segment_command_64 *linkedit = NULL;
        const struct segment_command_64 *textseg = NULL;
        const uint8_t *cp = (const uint8_t *)(hdr + 1);

        for (uint32_t c = 0; c < hdr->ncmds; c++) {
            const struct load_command *lc = (const struct load_command *)cp;
            if (lc->cmd == LC_SYMTAB) symtab = (const struct symtab_command *)lc;
            else if (lc->cmd == LC_DYSYMTAB) dysym = (const struct dysymtab_command *)lc;
            else if (lc->cmd == LC_SEGMENT_64) {
                const struct segment_command_64 *sg =
                    (const struct segment_command_64 *)lc;
                if (strcmp(sg->segname, "__LINKEDIT") == 0) linkedit = sg;
                if (strcmp(sg->segname, "__TEXT") == 0) textseg = sg;
            }
            cp += lc->cmdsize;
        }

        if (!symtab || !dysym || !linkedit || !textseg) continue;

        uintptr_t lebase =
            (uintptr_t)slide + (uintptr_t)linkedit->vmaddr - linkedit->fileoff;
        const struct nlist_64 *syms =
            (const struct nlist_64 *)(lebase + symtab->symoff);
        const char *strs = (const char *)(lebase + symtab->stroff);
        const uint32_t *inds =
            (const uint32_t *)(lebase + dysym->indirectsymoff);
        const uint8_t *sb = (const uint8_t *)(textseg + 1);

        for (uint32_t j = 0; j < textseg->nsects; j++) {
            const struct section_64 *sec =
                (const struct section_64 *)(sb + j * sizeof(struct section_64));
            uint32_t type = sec->flags & SECTION_TYPE;
            bool stubs =
                (type == S_SYMBOL_STUBS) ||
                strncmp(sec->sectname, "__stubs", 7) == 0 ||
                strncmp(sec->sectname, "__auth_stubs", 12) == 0;
            if (!stubs) continue;

            uint32_t stubsz = sec->reserved2 ? sec->reserved2 : 6;
            if (stubsz < 5) continue;
            uint32_t count = (uint32_t)(sec->size / stubsz);
            if (!myintel_indirect_range_ok(dysym, sec->reserved1, count))
                continue;

            for (uint32_t k = 0; k < count; k++) {
                const char *nm = myintel_indirect_name(
                    symtab, dysym, inds, syms, strs, sec->reserved1 + k);
                if (!myintel_name_matches(nm, want)) continue;

                uintptr_t stubaddr =
                    (uintptr_t)slide + (uintptr_t)sec->addr +
                    (uintptr_t)k * stubsz;
                uint8_t *stub = (uint8_t *)stubaddr;
                void **slot = NULL;
                if (stubsz >= 6 && stub[0] == 0xFF && stub[1] == 0x25) {
                    int32_t disp = 0;
                    memcpy(&disp, stub + 2, sizeof(disp));
                    slot = (void **)(stubaddr + 6 + (intptr_t)disp);
                }

                matches++;
                if (outCount) *outCount = matches;
                if (outStub && !*outStub) *outStub = (void *)stubaddr;
                if (outSlot && !*outSlot) *outSlot = slot;
            }
        }
    }

    return (int)matches;
}

__attribute__((constructor))
static void myintel_ws_render_lock_constructor(void) {
    /* Automatic constructor install is deliberately limited to real
     * WindowServer; QA forcing must go through the explicit test entrypoint or
     * the env-aware IfNeeded call. */
    if (myintel_should_install(false))
        MyIntelInstallWSRenderLockIfNeeded();
}
