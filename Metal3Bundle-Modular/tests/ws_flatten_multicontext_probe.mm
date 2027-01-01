/*
 * ws_flatten_multicontext_probe.mm — Gate G3 (6.1.1)
 *
 * Proves the 6.1.1 root-cause stop for the WindowServer login crash-loop:
 *   __assert_rtn "found != slist->end ()"  (ogl-context.cpp:0x4a2)
 *   CA::OGL::Context::push_surface+630
 *   CA::OGL::FlattenNode::retain_surface+1421
 *   CA::OGL::Renderer::render -> CARenderOGLRender -> CGLayerKitFetch
 * with log "context(%u) transient surface %p not found".
 *
 * Disassembly facts used (macOS 26.7.5 25G450, QuartzCore 1195.17.4, x86_64):
 *   CA::OGL::Context::track_surface (0x7ff80d33ffde):
 *     +29 cmp qword [rsi+0x10],0 ; jne +111 (assert if already linked)
 *     +42 mov r12d,[rsi+0x5c]              ; surface flags
 *     +46 shr eax,7 ; and eax,8            ; bit10 selects slist head
 *     +55 mov rcx,[rax+rdi+0x58]           ; 0x58 transient / 0x60 persistent
 *     +60 mov [rsi+0x10],rcx ; mov [rax+rdi+0x58],rsi
 *   CA::OGL::Context::push_surface (0x7ff80d2021c0):
 *     - head selected the same way by [surf+0x5c] bit10
 *     - linear walk node = node->next ([node+0x10]) looking for surf
 *     - not found -> os_log "context(%u) %s surface %p not found" (ctx+0x8 is
 *       the context id, "transient"/"persistent") -> dump_tracked_surfaces()
 *       -> __assert_rtn("found != slist->end ()", "ogl-context.cpp", 0x4a2)
 *     - found -> [surf+0x8] = old current, [ctx+0x2d8] = surf, sets
 *       [surf+0x90] bits (bits 0..5 from r8; Path C call passes r8=0)
 *   CA::OGL::FlattenNode::retain_surface (0x7ff80d30f496):
 *     - calls flattened_cache_retain_surface at +603 / +727 / +1328
 *     - non-NULL result is passed straight to push_surface at +1416
 *     - NULL result takes the imaging/closure fallback (+1592) and never
 *       pushes the flatten surface
 *   CA::Render::FlattenManager::flattened_cache_retain_surface (0x7ff80d306e84):
 *     - process-global cache; hands back the cached flattened surface wrapper
 *       without checking membership in the calling context's slist. If that
 *       wrapper is tracked in a DIFFERENT context (or was already untracked),
 *       retain_surface's push_surface asserts ("surface ... not found").
 *
 * 6.1.1 mitigation (src/Core/WSRenderLock.mm):
 *   Patch the entry of flattened_cache_retain_surface to `31 C0 C3`
 *   (xor eax,eax; ret) in-process, so every flatten attempt returns NULL and
 *   routes through the safe imaging fallback (no cross-context push_surface).
 *
 * This probe has two parts:
 *   Part 1 (parent, no OS state): byte-accurate model of the disassembled
 *     Context/Surface slist contract. Reproduces the pre-fix "transient/
 *     persistent surface ... not found" symptom across contexts, then proves
 *     the 6.1.1 NULL-return behavior yields 0 failures over 4000 cross-context
 *     attempts across 8 contexts (ids including the live 1,6,10,22,7).
 *   Part 2 (child, isolated with alarm): patches the real loaded QuartzCore
 *     via MyIntelWSPatchFlattenCacheRetainForTesting(1), verifies the bytes,
 *     that the patched function returns NULL, that the address lives in
 *     QuartzCore __TEXT, that >=3 E8 call sites target it (retain_surface paths
 *     A/B/C), then drives real multi-context CGL/CA::OGL CARenderer rendering
 *     (sequential churn + concurrent contexts) under the patch.
 *
 * Usage:
 *   ws_flatten_multicontext_probe            normal gate (forks child)
 *   ws_flatten_multicontext_probe --child    internal
 */

#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <CoreGraphics/CoreGraphics.h>
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl.h>

#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern "C" {
int   MyIntelWSPatchFlattenCacheRetainForTesting(int force);
void *MyIntelWSFlattenRetainPatchAddress(void);
}

/* ───────────────────────────── Part 1: model ───────────────────────────── */

/* Byte offsets from the lldb disassembly (see header comment). */
enum : size_t {
    kCtxIdOff          = 0x08,  /* u32 context id printed in "context(%u)" */
    kCtxTransientHead  = 0x58,  /* slist head for (surf+0x5c) bit10 == 0 */
    kCtxPersistentHead = 0x60,  /* slist head for bit10 == 1 */
    kCtxCurrentSurface = 0x2d8, /* _current_surface */
    kCtxSize           = 0x300,

    kSurfPrevCurrent   = 0x08,  /* [surf+0x8] = previous current in push */
    kSurfSlistNext     = 0x10,  /* [surf+0x10] = slist link (next) */
    kSurfFlags         = 0x5c,  /* u32 flags; bit10 = persistent */
    kSurfStateBits     = 0x90,  /* push_surface state bits */
    kSurfSize          = 0x100,
};

static inline uint32_t sim_ld32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline void     sim_st32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static inline uint64_t sim_ld64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline void     sim_st64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static size_t sim_head_off(uint32_t flags) {
    /* push_surface/track_surface: eax = (flags >> 7) & 8; head = [ctx + 0x58 + eax] */
    return ((flags >> 7) & 8u) ? kCtxPersistentHead : kCtxTransientHead;
}
static const char *sim_surf_class(uint32_t flags) {
    return ((flags >> 7) & 8u) ? "persistent" : "transient";
}

/* Mirrors CA::OGL::Context::track_surface(CA::OGL::Surface*). */
static bool sim_track_surface(uint8_t *ctx, uint8_t *surf) {
    if (sim_ld64(surf + kSurfSlistNext) != 0) return false; /* +29 jne +111 */
    uint32_t flags = sim_ld32(surf + kSurfFlags);
    size_t off = sim_head_off(flags);
    sim_st64(surf + kSurfSlistNext, sim_ld64(ctx + off));
    sim_st64(ctx + off, (uint64_t)(uintptr_t)surf);
    return true;
}

struct SimPushResult {
    bool found;
    uint32_t ctx_id;
    const char *surf_class;
};

/* Mirrors CA::OGL::Context::push_surface (Path C call: arg r8 = 0). */
static SimPushResult sim_push_surface(uint8_t *ctx, uint8_t *surf, uint32_t arg_bits) {
    SimPushResult r = { false, sim_ld32(ctx + kCtxIdOff), "unknown" };
    if (!surf) return r; /* "surf != nullptr" */
    if (sim_ld64(ctx + kCtxCurrentSurface) == (uint64_t)(uintptr_t)surf)
        return r; /* "_current_surface != surf" */
    uint32_t flags = sim_ld32(surf + kSurfFlags);
    r.surf_class = sim_surf_class(flags);
    size_t off = sim_head_off(flags);
    uintptr_t node = (uintptr_t)sim_ld64(ctx + off);
    uintptr_t target = (uintptr_t)surf;
    bool found = false;
    while (node) {
        if (node == target) { found = true; break; }
        node = (uintptr_t)sim_ld64((const uint8_t *)node + kSurfSlistNext);
    }
    r.found = found;
    if (!found) return r; /* os_log + __assert_rtn "found != slist->end ()" */
    sim_st64(surf + kSurfPrevCurrent, sim_ld64(ctx + kCtxCurrentSurface));
    sim_st64(ctx + kCtxCurrentSurface, target);
    sim_st32(surf + kSurfStateBits,
             sim_ld32(surf + kSurfStateBits) | (arg_bits & 0x3Fu));
    return r;
}

static void sim_pop_surface(uint8_t *ctx, uint8_t *surf) {
    sim_st64(ctx + kCtxCurrentSurface, sim_ld64(surf + kSurfPrevCurrent));
}

/* Process-global flatten cache: the surface wrapper lives on one layerNode and
 * is tracked in whichever context created it; retain_surface does not require
 * that this equals the current context. */
struct SimFlattenManager {
    uint8_t *cached_surface;
};

/* 6.1.1 patch emulation: flattened_cache_retain_surface returns NULL. */
static uint8_t *sim_flattened_cache_retain_surface(const SimFlattenManager *fm,
                                                   bool patched) {
    if (patched) return NULL;          /* 31 C0 C3 = xor eax,eax; ret */
    return fm->cached_surface;         /* pre-fix: global cache, any context */
}

struct SimStats {
    int attempts;
    int cache_hits;
    int push_calls;
    int not_found;
    int fallbacks;
    int fallback_renders;
};

static void sim_stats_reset(SimStats *st) { memset(st, 0, sizeof(*st)); }

/* Mirrors CA::OGL::FlattenNode::retain_surface's flatten-surface decision. */
static bool sim_retain_surface(SimStats *st, uint8_t *ctx,
                               const SimFlattenManager *fm,
                               bool patched, bool verbose) {
    st->attempts++;
    uint8_t *s = sim_flattened_cache_retain_surface(fm, patched);
    if (s) {
        st->cache_hits++;
        st->push_calls++;
        SimPushResult pr = sim_push_surface(ctx, s, 0);
        if (!pr.found) {
            st->not_found++;
            if (verbose) {
                fprintf(stderr,
                    "[gate-g3] SIMULATED: context(%u) %s surface %p not found "
                    "-> assert \"found != slist->end ()\" (ogl-context.cpp:0x4a2)\n",
                    pr.ctx_id, pr.surf_class, (void *)s);
            }
            return false;
        }
        sim_pop_surface(ctx, s);
        return true;
    }
    /* 6.1.1 fallback (+1592): renders the imaging closure through
     * [ctx.vptr+0x88]; the flatten surface is never pushed. */
    st->fallbacks++;
    st->fallback_renders++;
    return true;
}

static int run_model_tests(int *out_fail) {
    int fails = 0;
    *out_fail = 0;

    /* Layout sanity: bit10 selects persistent head 0x60, else transient 0x58. */
    if (sim_head_off(0) != kCtxTransientHead ||
        sim_head_off(1u << 10) != kCtxPersistentHead) {
        fprintf(stderr, "[gate-g3] FAIL: slist head selection mismatch\n");
        fails++;
    }
    fprintf(stderr,
            "[gate-g3] model: ctx{id=+0x%zx, transient=+0x%zx, persistent=+0x%zx, "
            "current=+0x%zx} surf{prev=+0x%zx, next=+0x%zx, flags=+0x%zx, bits=+0x%zx}\n",
            (size_t)kCtxIdOff, (size_t)kCtxTransientHead,
            (size_t)kCtxPersistentHead, (size_t)kCtxCurrentSurface,
            (size_t)kSurfPrevCurrent, (size_t)kSurfSlistNext,
            (size_t)kSurfFlags, (size_t)kSurfStateBits);

    /* Case 1 — legal same-context use succeeds (model sanity). */
    {
        alignas(16) uint8_t ctx[kCtxSize] = {0};
        alignas(16) uint8_t surf[kSurfSize] = {0};
        alignas(16) uint8_t surf2[kSurfSize] = {0};
        sim_st32(ctx + kCtxIdOff, 1);
        sim_st32(surf + kSurfFlags, 0);  /* transient */
        sim_st32(surf2 + kSurfFlags, 0); /* transient, inserted above surf */
        bool tracked = sim_track_surface(ctx, surf);
        bool tracked2 = sim_track_surface(ctx, surf2);
        /* surf2 is now head with [surf2+0x10]=surf != 0, so re-tracking it must
         * be rejected exactly like track_surface +29 jne +111. */
        bool doubleTrack = sim_track_surface(ctx, surf2);
        SimPushResult pr = sim_push_surface(ctx, surf, 0);
        uintptr_t cur = (uintptr_t)sim_ld64(ctx + kCtxCurrentSurface);
        if (!tracked || !tracked2 || doubleTrack || !pr.found ||
            cur != (uintptr_t)surf) {
            fprintf(stderr, "[gate-g3] FAIL: same-context transient control\n");
            fails++;
        }
        sim_pop_surface(ctx, surf);
        if ((uintptr_t)sim_ld64(ctx + kCtxCurrentSurface) != 0) {
            fprintf(stderr, "[gate-g3] FAIL: pop_surface did not restore current\n");
            fails++;
        }
        SimPushResult pr2 = sim_push_surface(ctx, surf2, 0);
        if (!pr2.found) {
            fprintf(stderr, "[gate-g3] FAIL: same-context head push control\n");
            fails++;
        }
        sim_pop_surface(ctx, surf2);
        /* persistent surface uses ctx+0x60 list */
        alignas(16) uint8_t surfP[kSurfSize] = {0};
        sim_st32(surfP + kSurfFlags, 1u << 10);
        if (!sim_track_surface(ctx, surfP) || sim_push_surface(ctx, surfP, 0).found == false) {
            fprintf(stderr, "[gate-g3] FAIL: same-context persistent control\n");
            fails++;
        }
        fprintf(stderr, "[gate-g3] model control: same-context transient+persistent push OK\n");
    }

    /* Case 2 — reproduce the live symptom pre-fix: context(7) calls
     * retain_surface on a layerNode whose flatten surface is tracked in
     * context(1)'s slist (global cache) -> push_surface cannot find it. */
    {
        alignas(16) uint8_t ctxA[kCtxSize] = {0};
        alignas(16) uint8_t ctxB[kCtxSize] = {0};
        alignas(16) uint8_t surfT[kSurfSize] = {0};
        alignas(16) uint8_t surfP[kSurfSize] = {0};
        sim_st32(ctxA + kCtxIdOff, 1);
        sim_st32(ctxB + kCtxIdOff, 7);
        sim_st32(surfT + kSurfFlags, 0);        /* transient */
        sim_st32(surfP + kSurfFlags, 1u << 10); /* persistent */
        sim_track_surface(ctxA, surfT);
        sim_track_surface(ctxA, surfP);

        SimStats same, crossT, crossP;
        sim_stats_reset(&same);
        sim_stats_reset(&crossT);
        sim_stats_reset(&crossP);

        SimFlattenManager fmT = { surfT };
        SimFlattenManager fmP = { surfP };

        /* Same context (owner) pre-fix is legal and succeeds. */
        bool okSame = sim_retain_surface(&same, ctxA, &fmT, false, true);

        /* Cross-context pre-fix reproduces "transient/persistent surface not found". */
        bool okCrossT = sim_retain_surface(&crossT, ctxB, &fmT, false, true);
        bool okCrossP = sim_retain_surface(&crossP, ctxB, &fmP, false, true);

        bool reproOk = okSame && same.not_found == 0 && same.cache_hits == 1 &&
                       !okCrossT && crossT.not_found == 1 && crossT.push_calls == 1 &&
                       !okCrossP && crossP.not_found == 1 && crossP.push_calls == 1;
        if (!reproOk) {
            fprintf(stderr,
                "[gate-g3] FAIL: pre-fix reproduction unexpected "
                "(same.ok=%d same.nf=%d crossT.ok=%d nf=%d crossP.ok=%d nf=%d)\n",
                okSame, same.not_found, okCrossT, crossT.not_found,
                okCrossP, crossP.not_found);
            fails++;
        } else {
            fprintf(stderr,
                "[gate-g3] REPRODUCED pre-fix cross-context slist failure: "
                "context(7) transient/persistent surface not found (2 asserts)\n");
        }
    }

    /* Case 3 — 6.1.1 patched (flattened_cache_retain_surface -> NULL):
     * 8 contexts x 2 surface classes x 250 rounds = 4000 cross-context
     * attempts, all routed to fallback, 0 push_surface, 0 "not found". */
    {
        enum { NCTX = 8, ROUNDS = 250 };
        const uint32_t ids[NCTX] = { 1, 6, 10, 22, 7, 3, 12, 18 };
        alignas(16) uint8_t ctxs[NCTX][kCtxSize];
        memset(ctxs, 0, sizeof(ctxs));
        for (int i = 0; i < NCTX; ++i) sim_st32(ctxs[i] + kCtxIdOff, ids[i]);

        alignas(16) uint8_t surfT[kSurfSize] = {0};
        alignas(16) uint8_t surfP[kSurfSize] = {0};
        sim_st32(surfT + kSurfFlags, 0);
        sim_st32(surfP + kSurfFlags, 1u << 10);
        /* tracked in ctx 0 only, like a flatten surface cached by the first
         * context that rendered the layer */
        sim_track_surface(ctxs[0], surfT);
        sim_track_surface(ctxs[0], surfP);
        SimFlattenManager fmT = { surfT };
        SimFlattenManager fmP = { surfP };

        SimStats st;
        sim_stats_reset(&st);
        int ret_fail = 0;
        for (int round = 0; round < ROUNDS; ++round) {
            for (int i = 0; i < NCTX; ++i) {
                if (!sim_retain_surface(&st, ctxs[i], &fmT, true, true)) ret_fail++;
                if (!sim_retain_surface(&st, ctxs[i], &fmP, true, true)) ret_fail++;
            }
        }
        int expected = NCTX * 2 * ROUNDS;
        bool patchedOk = ret_fail == 0 &&
                         st.attempts == expected &&
                         st.cache_hits == 0 &&
                         st.push_calls == 0 &&
                         st.not_found == 0 &&
                         st.fallbacks == expected &&
                         st.fallback_renders == expected;
        if (!patchedOk) {
            fprintf(stderr,
                "[gate-g3] FAIL: 6.1.1 patched loop attempts=%d/%d hits=%d push=%d "
                "nf=%d fallback=%d retfail=%d\n",
                st.attempts, expected, st.cache_hits, st.push_calls,
                st.not_found, st.fallbacks, ret_fail);
            fails++;
        } else {
            fprintf(stderr,
                "MULTI-CONTEXT MODEL PASS: 6.1.1 patched %d attempts across %d contexts "
                "(ids 1,6,10,22,7,3,12,18) -> %d fallbacks, 0 push_surface, "
                "0 transient/persistent surface not found\n",
                st.attempts, NCTX, st.fallbacks);
        }
    }

    *out_fail = fails;
    return fails ? 1 : 0;
}

/* ─────────────────────── Part 2: real QuartzCore/CGL ─────────────────────── */

static volatile sig_atomic_t g_child_crash_stage = 0;
static void child_alarm(int sig) {
    (void)sig;
    const char m[] = "\n[gate-g3] CHILD TIMEOUT (alarm)\n";
    (void)write(2, m, sizeof(m) - 1);
    _exit(124);
}

static CALayer *g_g3_build_tree(CGFloat W, CGFloat H, unsigned seed) {
    CALayer *root = [CALayer layer];
    root.frame = CGRectMake(0, 0, W, H);
    root.bounds = CGRectMake(0, 0, W, H);
    root.backgroundColor = CGColorCreateGenericRGB(0.08f, 0.10f, 0.16f, 1.0f);
    int n = 4 + (int)(seed % 3);
    for (int i = 0; i < n; ++i) {
        CALayer *l = [CALayer layer];
        CGFloat ins = 4.0f + i * 6.0f;
        l.frame = CGRectMake(ins, ins, W - 2 * ins, H - 2 * ins);
        l.bounds = CGRectMake(0, 0, W - 2 * ins, H - 2 * ins);
        l.opacity = 0.55f + 0.05f * (i % 4);
        l.shouldRasterize = YES;
        l.rasterizationScale = 1.0f;
        l.backgroundColor = CGColorCreateGenericRGB(0.15f + 0.10f * i, 0.20f,
                                                      0.80f - 0.07f * i, 1.0f);
        if (i % 2 == 0) {
            l.shadowOpacity = 0.7f;
            l.shadowRadius = 3.0f + (seed % 4);
            l.shadowOffset = CGSizeMake(2, 2);
            l.shadowColor = CGColorCreateGenericRGB(0, 0, 0, 1);
        }
        CALayer *g = [CALayer layer];
        g.frame = CGRectMake(6, 6, l.bounds.size.width - 12, l.bounds.size.height - 12);
        g.opacity = 0.85f;
        g.shouldRasterize = YES;
        g.backgroundColor = CGColorCreateGenericRGB(0.9f, 0.5f, 0.1f, 1.0f);
        [l addSublayer:g];
        [root addSublayer:l];
    }
    return root;
}

static CGLContextObj g_g3_make_context(GLint Wd, GLint Hd, void *buf) {
    CGLPixelFormatAttribute at[] = {
        kCGLPFAColorSize, (CGLPixelFormatAttribute)32,
        (CGLPixelFormatAttribute)0
    };
    CGLPixelFormatObj pf = NULL;
    GLint npix = 0;
    if (CGLChoosePixelFormat(at, &pf, &npix) != kCGLNoError || !pf) return NULL;
    CGLContextObj ctx = NULL;
    CGLError e = CGLCreateContext(pf, NULL, &ctx);
    CGLDestroyPixelFormat(pf);
    if (e != kCGLNoError || !ctx) return NULL;
    CGLSetCurrentContext(ctx);
    (void)CGLSetOffScreen(ctx, Wd, Hd, Wd * 4, buf);
    return ctx;
}

static void g_g3_render(CGLContextObj ctx, CALayer *root, GLint Wd, GLint Hd, int frames) {
    CARenderer *r = [CARenderer rendererWithCGLContext:ctx options:nil];
    if (!r) return;
    r.layer = root;
    r.bounds = CGRectMake(0, 0, Wd, Hd);
    for (int f = 0; f < frames; ++f) {
        @autoreleasepool {
            [r beginFrameAtTime:CACurrentMediaTime() + f * 0.016 timeStamp:NULL];
            [r addUpdateRect:r.bounds];
            [r render];
            [r endFrame];
        }
    }
    glFinish();
    r.layer = nil;
}

typedef struct {
    int idx;
    int frames;
    int rc;
} G3Worker;

static void *g3_worker(void *p) {
    G3Worker *w = (G3Worker *)p;
    @autoreleasepool {
        const GLint Wd = 320, Hd = 180;
        void *buf = calloc((size_t)Wd * Hd, 4);
        CALayer *root = g_g3_build_tree(Wd, Hd, 50u + (unsigned)w->idx);
        CGLContextObj ctx = g_g3_make_context(Wd, Hd, buf);
        if (!ctx) { free(buf); w->rc = 11; return NULL; }
        g_g3_render(ctx, root, Wd, Hd, w->frames);
        CGLDestroyContext(ctx);
        free(buf);
        w->rc = 0;
    }
    return NULL;
}

/* Count E8 rel32 call instructions in QuartzCore __TEXT that target `target`. */
static int scan_calls_to(const void *target, uint32_t *out_first_sites,
                         int max_sites) {
    uintptr_t tgt = (uintptr_t)target;
    int count = 0;
    uint32_t nimg = _dyld_image_count();
    for (uint32_t ii = 0; ii < nimg; ++ii) {
        const char *iname = _dyld_get_image_name(ii);
        if (!iname || !strstr(iname, "QuartzCore.framework") ||
            !strstr(iname, "/QuartzCore"))
            continue;
        const struct mach_header_64 *hdr =
            (const struct mach_header_64 *)_dyld_get_image_header(ii);
        intptr_t slide = _dyld_get_image_vmaddr_slide(ii);
        if (!hdr || hdr->magic != MH_MAGIC_64) continue;
        const uint8_t *p = (const uint8_t *)(hdr + 1);
        for (uint32_t c = 0; c < hdr->ncmds; ++c) {
            const struct load_command *lc = (const struct load_command *)p;
            if (lc->cmd == LC_SEGMENT_64) {
                const struct segment_command_64 *sg =
                    (const struct segment_command_64 *)p;
                if (strcmp(sg->segname, "__TEXT") == 0) {
                    const uint8_t *base =
                        (const uint8_t *)((uintptr_t)slide + sg->vmaddr);
                    for (uint64_t off = 0; off + 5 <= sg->vmsize; ++off) {
                        if (base[off] != 0xE8) continue;
                        int32_t rel;
                        memcpy(&rel, base + off + 1, 4);
                        uint64_t t = (uint64_t)((int64_t)(off + 5) + (int64_t)rel);
                        if ((uintptr_t)base + t == tgt) {
                            if (count < max_sites && out_first_sites)
                                out_first_sites[count] = (uint32_t)off;
                            count++;
                        }
                    }
                }
            }
            p += lc->cmdsize;
        }
    }
    return count;
}

static int g3_child_main(void) {
    signal(SIGALRM, child_alarm);
    alarm(90);
    @autoreleasepool {
        void *qc = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore",
                          RTLD_NOW);
        if (!qc) qc = dlopen("QuartzCore.framework/QuartzCore", RTLD_NOW);
        if (!qc) {
            fprintf(stderr, "[gate-g3] FAIL: QuartzCore dlopen\n");
            return 1;
        }

        int rc = MyIntelWSPatchFlattenCacheRetainForTesting(1);
        void *addr = MyIntelWSFlattenRetainPatchAddress();
        fprintf(stderr, "[gate-g3] flatten retain patch rc=%d addr=%p\n", rc, addr);
        if (rc != 1 || !addr) {
            fprintf(stderr, "[gate-g3] FAIL: patch not applied\n");
            return 1;
        }
        const volatile uint8_t *pb = (const volatile uint8_t *)addr;
        fprintf(stderr, "[gate-g3] patched bytes: %02x %02x %02x\n",
                (unsigned)pb[0], (unsigned)pb[1], (unsigned)pb[2]);
        if (pb[0] != 0x31 || pb[1] != 0xC0 || pb[2] != 0xC3) {
            fprintf(stderr, "[gate-g3] FAIL: expected 31 C0 C3\n");
            return 1;
        }

        Dl_info di;
        memset(&di, 0, sizeof(di));
        if (!dladdr(addr, &di) || !di.dli_fname || !strstr(di.dli_fname, "QuartzCore")) {
            fprintf(stderr, "[gate-g3] FAIL: patch addr not in QuartzCore (%s)\n",
                    di.dli_fname ? di.dli_fname : "(null)");
            return 1;
        }
        fprintf(stderr, "[gate-g3] patch lives in %s (base %p)\n", di.dli_fname, di.dli_fbase);

        /* Patched function must return NULL without touching its arguments. */
        typedef void *(*retain_fn_t)(void *, void *, uint32_t, uint32_t);
        retain_fn_t fn = (retain_fn_t)addr;
        void *r1 = fn(NULL, NULL, 64, 64);
        void *r2 = fn((void *)0x10, (void *)0x20, 1, 2);
        fprintf(stderr, "[gate-g3] patched fn(NULL,NULL)->%p fn(0x10,0x20)->%p\n", r1, r2);
        if (r1 != NULL || r2 != NULL) {
            fprintf(stderr, "[gate-g3] FAIL: patched fn did not return NULL\n");
            return 1;
        }

        /* The 3 retain_surface call sites (+603/+727/+1328) call this entry. */
        uint32_t sites[8];
        memset(sites, 0, sizeof(sites));
        int calls = scan_calls_to(addr, sites, 8);
        fprintf(stderr, "[gate-g3] E8 call sites to patch addr in QuartzCore __TEXT: %d\n",
                calls);
        for (int i = 0; i < calls && i < 8; ++i)
            fprintf(stderr, "[gate-g3]   call site #%d vmoff=0x%x\n", i, sites[i]);
        if (calls < 3) {
            fprintf(stderr, "[gate-g3] FAIL: expected >=3 retain_surface call sites\n");
            return 1;
        }

        /* Real CA::OGL multi-context rendering under the patch. */
        const GLint Wd = 320, Hd = 180;
        void *buf = calloc((size_t)Wd * Hd, 4);
        CALayer *shared = g_g3_build_tree(Wd, Hd, 7);
        int seq_ok = 0;
        for (int i = 0; i < 4; ++i) {
            @autoreleasepool {
                CGLContextObj ctx = g_g3_make_context(Wd, Hd, buf);
                if (!ctx) break;
                g_g3_render(ctx, shared, Wd, Hd, 3);
                CGLDestroyContext(ctx);
                [CATransaction flush];
                seq_ok++;
            }
        }
        free(buf);
        fprintf(stderr, "[gate-g3] real CGL sequential context churn: %d/4\n", seq_ok);
        if (seq_ok != 4) {
            fprintf(stderr, "[gate-g3] FAIL: CGL sequential render under patch\n");
            return 1;
        }

        enum { NT = 3 };
        pthread_t th[NT];
        G3Worker ws[NT];
        for (int i = 0; i < NT; ++i) {
            ws[i].idx = i; ws[i].frames = 3; ws[i].rc = 99;
            pthread_create(&th[i], NULL, g3_worker, &ws[i]);
        }
        for (int i = 0; i < NT; ++i) pthread_join(th[i], NULL);
        int conc_ok = 0;
        for (int i = 0; i < NT; ++i) if (ws[i].rc == 0) conc_ok++;
        fprintf(stderr, "[gate-g3] real CGL concurrent contexts under patch: %d/%d\n",
                conc_ok, NT);
        if (conc_ok != NT) {
            fprintf(stderr, "[gate-g3] FAIL: concurrent CGL render under patch\n");
            return 1;
        }

        fprintf(stderr, "REAL QUARTZCORE/CGL PASS: patch active, %d call sites, "
                        "4 churn + 3 concurrent CA::OGL contexts rendered\n", calls);
        fprintf(stderr, "GATE G3 CHILD PASS\n");
        return 0;
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc >= 2 && strcmp(argv[1], "--child") == 0)
            return g3_child_main();

        int modelFail = 0;
        run_model_tests(&modelFail);
        if (modelFail) {
            printf("RESULT: GATE G3 FAIL (model fail=%d)\n", modelFail);
            return 1;
        }

        fflush(stdout); fflush(stderr);
        pid_t pid = fork();
        if (pid == 0) {
            char *const args[] = { (char *)argv[0], (char *)"--child", NULL };
            execv(argv[0], args);
            _exit(127);
        }
        if (pid < 0) {
            perror("fork");
            printf("RESULT: GATE G3 FAIL (fork)\n");
            return 1;
        }
        int status = 0;
        if (waitpid(pid, &status, 0) < 0) {
            perror("waitpid");
            printf("RESULT: GATE G3 FAIL (waitpid)\n");
            return 1;
        }
        int childFail = 0;
        if (WIFSIGNALED(status)) {
            int sig = WTERMSIG(status);
            printf("CHILD killed by signal %d (%s)%s\n", sig, strsignal(sig),
                   sig == SIGABRT ? "  <-- SIGABRT in QuartzCore/CA::OGL" : "");
            childFail = 1;
        } else if (WIFEXITED(status)) {
            printf("CHILD exit=%d\n", WEXITSTATUS(status));
            if (WEXITSTATUS(status) != 0) childFail = 1;
        } else {
            printf("CHILD abnormal status=0x%x\n", status);
            childFail = 1;
        }
        printf("RESULT: GATE G3 %s (multi-context model + live QuartzCore patch + CGL, childFail=%d)\n",
               childFail ? "FAIL" : "PASS", childFail);
        return childFail ? 1 : 0;
    }
}
