/*
 * ca_ogl_flatten_probe.mm — Gate F
 *
 * Targets the exact WindowServer 2026-12-30 crash signature:
 *   SIGABRT __assert_rtn "found != slist->end ()"
 *   CA::OGL::Context::push_surface(CA::OGL::Surface*, bool, uint, uint)+630
 *   CA::OGL::FlattenNode::retain_surface(float&, unsigned int)+1421
 *   CA::OGL::FlattenManager::flattened_cache_retain_surface
 *   CA::OGL::MetalContext::create_surface_from_iosurface
 *
 * Two layers of defence, both against the STAGED bundle (argv[1]) only:
 *
 *  (1) CONTRACT — the CA::OGL/Metal/IOSurface surface contract that
 *      create_surface_from_iosurface + push_surface rely on. Measured on
 *      5.0.470: -[MTLDevice maxTextureSize] == 0 (forwarded zero), which is the
 *      same "width 256 > maximum allowed size of 0" defect recorded 2026-12-16.
 *
 *  (2) FLATTEN STRESS — a clean re-exec'd child (no fork-after-ObjC) that runs
 *      many CARenderer contexts with shouldRasterize/shadow/mask/opacity flatten
 *      trees into BGRA8 + RGhA(RGBA16Float) IOSurface targets, sequentially
 *      across context churn and concurrently on several threads. This drives the
 *      real QuartzCore CA::OGL FlattenNode -> flattened_cache_retain_surface ->
 *      create_surface_from_iosurface -> track_surface -> push_surface path
 *      outside WindowServer. A SIGABRT (the slist assert) fails the gate.
 *
 * Usage: ca_ogl_flatten_probe <bundlePath>
 *        ca_ogl_flatten_probe <bundlePath> --stress-child <resultFile>
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>
#import <CoreGraphics/CoreGraphics.h>
#import <objc/runtime.h>
#import <objc/message.h>

#include <dlfcn.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <pthread.h>

extern char **environ;

/* ── device loading (same proven pattern as Gate E) ─────────────────────── */

static id<MTLDevice> gatef_load_device(const char *bundlePath) {
    @autoreleasepool {
        NSBundle *b = [NSBundle bundleWithPath:@(bundlePath)];
        NSError *err = nil;
        if (!b || ![b loadAndReturnError:&err]) {
            fprintf(stderr, "[gatef] bundle load FAILED: %s\n", err ? err.description.UTF8String : "nil");
            return nil;
        }
        Class devCls = nil;
        unsigned int ncls = 0;
        Class *clist = objc_copyClassList(&ncls);
        for (unsigned int i = 0; i < ncls; ++i) {
            if (clist[i] && strcmp(class_getName(clist[i]), "MyIntelGPUMTLDevice") == 0) {
                devCls = clist[i];
                break;
            }
        }
        if (clist) free(clist);
        if (!devCls) { fprintf(stderr, "[gatef] MyIntelGPUMTLDevice class not found\n"); return nil; }
        SEL sel = sel_registerName("createDevice");
        Method m = class_getClassMethod(devCls, sel);
        if (!m) { fprintf(stderr, "[gatef] +createDevice missing\n"); return nil; }
        id dev = ((id (*)(id, SEL))method_getImplementation(m))(devCls, sel);
        if (!dev) fprintf(stderr, "[gatef] createDevice -> nil (reject/circuit?)\n");
        return dev;
    }
}

static NSUInteger gatef_max_texture_size(id<MTLDevice> dev) {
    SEL s = sel_registerName("maxTextureSize");
    if (![dev respondsToSelector:s]) return 0;
    return ((NSUInteger (*)(id, SEL))objc_msgSend)(dev, s);
}

/* ── (1) contract checks ────────────────────────────────────────────────── */

static int gatef_contract(const char *bundlePath) {
    int fails = 0;
    id<MTLDevice> dev = gatef_load_device(bundlePath);
    if (!dev) { printf("CONTRACT device=nil FAIL\n"); return 10; }

    printf("CONTRACT class=%s registryID=%llu\n", object_getClassName(dev),
           (unsigned long long)dev.registryID);

    NSUInteger mts = gatef_max_texture_size(dev);
    printf("CONTRACT maxTextureSize=%lu (require >=4096)\n", (unsigned long)mts);
    if (mts < 4096) { printf("CONTRACT FAIL: maxTextureSize %lu < 4096 (CA dimension gating / clients abort)\n",
                            (unsigned long)mts); fails++; }

    BOOL sc1 = [dev supportsTextureSampleCount:1];
    printf("CONTRACT supportsTextureSampleCount:1=%d (require YES)\n", sc1);
    if (!sc1) { printf("CONTRACT FAIL: sampleCount 1 unsupported\n"); fails++; }

    /* BGRA8 IOSurface texture — the compositor workhorse. */
    const NSUInteger W = 128, H = 96;
    IOSurfaceRef io = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H),
        (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfacePixelFormat: @(0x42475241u) /* BGRA */ });
    if (!io) { printf("CONTRACT FAIL: IOSurfaceCreate BGRA\n"); return fails + 1; }

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tex = ((id (*)(id, SEL, id, IOSurfaceRef, NSUInteger))objc_msgSend)(dev,
        sel_registerName("newTextureWithDescriptor:iosurface:plane:"), td, io, 0);
    if (!tex) { printf("CONTRACT FAIL: BGRA IOSurface texture nil\n"); fails++; }
    else {
        /* 6.1.0 invariant (WORK_MEMORY 2026-12-31): isShareable must be NO to
         * match the known-good pre-zerocopy wrapper. Independently-created
         * IOSurface wrappers advertising isShareable=YES break CA/WS slist
         * tracking; sharing goes through the IOSurface object itself. */
        BOOL ok = tex.width == W && tex.height == H && tex.sampleCount == 1 &&
                  tex.iosurface == io && tex.iosurfacePlane == 0 &&
                  tex.isShareable == NO && tex.storageMode == MTLStorageModeShared;
        printf("CONTRACT BGRA tex=%p %lux%lu sample=%lu storage=%ld shareable=%d iosurfMatch=%d\n",
               tex, (unsigned long)tex.width, (unsigned long)tex.height,
               (unsigned long)tex.sampleCount, (long)tex.storageMode, tex.isShareable,
               tex.iosurface == io);
        if (!ok) { printf("CONTRACT FAIL: BGRA texture property mismatch\n"); fails++; }
    }

    /* RGhA / RGBA16Float — IconServices/Dock dynamic icons. */
    IOSurfaceRef io16 = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @32,
        (id)kIOSurfaceBytesPerElement: @8, (id)kIOSurfaceBytesPerRow: @512,
        (id)kIOSurfacePixelFormat: @(0x52476841u) /* 'RGhA' */ });
    MTLTextureDescriptor *td16 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                    width:64 height:32 mipmapped:NO];
    td16.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tex16 = ((id (*)(id, SEL, id, IOSurfaceRef, NSUInteger))objc_msgSend)(dev,
        sel_registerName("newTextureWithDescriptor:iosurface:plane:"), td16, io16, 0);
    if (!tex16) { printf("CONTRACT FAIL: RGhA IOSurface texture nil\n"); fails++; }
    else {
        BOOL ok = tex16.pixelFormat == MTLPixelFormatRGBA16Float && tex16.iosurface == io16 &&
                  tex16.width == 64 && tex16.height == 32;
        printf("CONTRACT RGhA tex=%p pf=%lu storage=%ld iosurfMatch=%d\n",
               tex16, (unsigned long)tex16.pixelFormat, (long)tex16.storageMode, tex16.iosurface == io16);
        if (!ok) { printf("CONTRACT FAIL: RGhA texture property mismatch\n"); fails++; }
    }

    /* Plain (non-IOSurface) texture must still work and honour Private. */
    MTLTextureDescriptor *tp = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:64 height:64 mipmapped:NO];
    tp.storageMode = MTLStorageModePrivate;
    id<MTLTexture> plain = [dev newTextureWithDescriptor:tp];
    if (!plain) { printf("CONTRACT FAIL: plain texture nil\n"); fails++; }
    else if (plain.storageMode != MTLStorageModePrivate) {
        printf("CONTRACT FAIL: plain texture storage %ld != Private\n", (long)plain.storageMode); fails++;
    }

    if (fails == 0) printf("CONTRACT ALL OK\n");
    CFRelease(io);
    if (io16) CFRelease(io16);
    return fails;
}

/* ── (2) flatten stress child ────────────────────────────────────────────── */

static CALayer *gatef_build_flatten_tree(CGFloat W, CGFloat H, unsigned seed) {
    CALayer *root = [CALayer layer];
    root.frame = CGRectMake(0, 0, W, H);
    root.bounds = CGRectMake(0, 0, W, H);
    root.backgroundColor = CGColorCreateGenericRGB(0.08f, 0.10f, 0.16f, 1.0f);

    for (int i = 0; i < 5; ++i) {
        CALayer *l = [CALayer layer];
        CGFloat inset = 6.0f + i * 9.0f;
        l.frame = CGRectMake(inset, inset, W - inset * 2, H - inset * 2);
        l.bounds = CGRectMake(0, 0, W - inset * 2, H - inset * 2);
        l.opacity = 0.55f + 0.07f * (i % 3);
        l.shouldRasterize = YES;                 /* forces FlattenNode */
        l.rasterizationScale = 1.0f;
        l.backgroundColor = CGColorCreateGenericRGB(0.2f + 0.12f * i, 0.15f, 0.85f - 0.1f * i, 1.0f);
        if (i == 1 || i == 3) {
            l.shadowOpacity = 0.7f;
            l.shadowRadius = 6.0f + (seed % 5);
            l.shadowOffset = CGSizeMake(2, 2);
            l.shadowColor = CGColorCreateGenericRGB(0, 0, 0, 1);
        }
        if (i == 2) {
            l.cornerRadius = 10.0f;
            l.masksToBounds = YES;
        }
        if (i == 4) {
            CAShapeLayer *mask = [CAShapeLayer layer];
            mask.frame = l.bounds;
            CGMutablePathRef p = CGPathCreateMutable();
            CGPathAddRoundedRect(p, NULL, CGRectMake(0, 0, l.bounds.size.width, l.bounds.size.height), 12, 12);
            mask.path = p;
            l.mask = mask;
            CGPathRelease(p);
        }
        [root addSublayer:l];
    }

    /* Nested opacity group + rasterized child to deepen LayerNode recursion
     * (the live crash stack is ~6 nested LayerNode::apply frames). */
    CALayer *group = [CALayer layer];
    group.frame = CGRectMake(W * 0.18f, H * 0.18f, W * 0.64f, H * 0.64f);
    group.opacity = 0.85f;
    group.shouldRasterize = YES;
    CALayer *inner = [CALayer layer];
    inner.frame = group.bounds;
    inner.bounds = group.bounds;
    inner.shouldRasterize = YES;
    inner.backgroundColor = CGColorCreateGenericRGB(0.9f, 0.5f, 0.1f, 1.0f);
    [group addSublayer:inner];
    [root addSublayer:group];
    return root;
}

typedef struct {
    id<MTLDevice> dev;
    int frames;
    int useHalf;
    unsigned seed;
    int rc;
} GateFWorker;

static void gatef_run_one_context(GateFWorker *w) {
    @autoreleasepool {
        const NSUInteger W = 160, H = 120;
        OSType fcc = w->useHalf ? 0x52476841u : 0x42475241u;
        unsigned bpe = w->useHalf ? 8 : 4;
        IOSurfaceRef io = IOSurfaceCreate((__bridge CFDictionaryRef)@{
            (id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H),
            (id)kIOSurfaceBytesPerElement: @(bpe),
            (id)kIOSurfacePixelFormat: @(fcc) });
        if (!io) { w->rc = 20; return; }

        MTLPixelFormat pf = w->useHalf ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> tex = ((id (*)(id, SEL, id, IOSurfaceRef, NSUInteger))objc_msgSend)(w->dev,
            sel_registerName("newTextureWithDescriptor:iosurface:plane:"), td, io, 0);
        if (!tex) { CFRelease(io); w->rc = 21; return; }

        CALayer *root = gatef_build_flatten_tree(W, H, w->seed);
        Class RC = NSClassFromString(@"CARenderer");
        id renderer = [RC respondsToSelector:@selector(rendererWithMTLTexture:options:)]
            ? ((id (*)(id, SEL, id, id))objc_msgSend)(RC, sel_registerName("rendererWithMTLTexture:options:"), tex, nil)
            : nil;
        if (!renderer) { CFRelease(io); w->rc = 22; return; }
        ((void (*)(id, SEL, id))objc_msgSend)(renderer, sel_registerName("setLayer:"), root);
        ((void (*)(id, SEL, CGRect))objc_msgSend)(renderer, sel_registerName("setBounds:"), CGRectMake(0, 0, W, H));

        for (int f = 0; f < w->frames; ++f) {
            @autoreleasepool {
                /* Mutate the tree each frame to force flatten cache retain/rebuild. */
                root.sublayers[0].opacity = 0.4f + 0.4f * fmaxf(0.0f, sinf((f + w->seed) * 0.7f));
                if (root.sublayers.count > 2)
                    root.sublayers[2].transform = CATransform3DMakeScale(1.0f + 0.02f * (f % 5), 1.0f, 1.0f);
                [CATransaction flush];
                double t = CACurrentMediaTime() + f * 0.016;
                if ([renderer respondsToSelector:@selector(beginFrameAtTime:timeStamp:)])
                    ((void (*)(id, SEL, double, void *))objc_msgSend)(renderer,
                        sel_registerName("beginFrameAtTime:timeStamp:"), t, NULL);
                if ([renderer respondsToSelector:@selector(addUpdateRect:)])
                    ((void (*)(id, SEL, CGRect))objc_msgSend)(renderer,
                        sel_registerName("addUpdateRect:"), CGRectMake(0, 0, W, H));
                if ([renderer respondsToSelector:@selector(render)])
                    ((void (*)(id, SEL))objc_msgSend)(renderer, sel_registerName("render"));
                if ([renderer respondsToSelector:@selector(endFrame)])
                    ((void (*)(id, SEL))objc_msgSend)(renderer, sel_registerName("endFrame"));
                [CATransaction flush];
            }
        }
        CFRelease(io);
        w->rc = 0;
    }
}

static void *gatef_thread_main(void *p) {
    GateFWorker *w = (GateFWorker *)p;
    gatef_run_one_context(w);
    return NULL;
}

static void gatef_alarm(int sig) {
    (void)sig;
    const char m[] = "\n[gatef] STRESS TIMEOUT (alarm)\n";
    write(2, m, sizeof(m) - 1);
    _exit(124);
}

static int gatef_stress_child(const char *bundlePath, const char *resultPath) {
    signal(SIGALRM, gatef_alarm);
    alarm(150);
    int rc = 0;
    @autoreleasepool {
        id<MTLDevice> dev = gatef_load_device(bundlePath);
        if (!dev) {
            FILE *rf = fopen(resultPath, "w"); if (rf) { fprintf(rf, "STRESS FAIL no-device\n"); fclose(rf); }
            return 2;
        }

        /* Phase 1: sequential context churn on one render tree shape. This is the
         * closest offline analogue to WindowServer recreating CA::OGL contexts
         * while the process-global FlattenManager/IOSurface cache persists. */
        for (int c = 0; c < 6; ++c) {
            GateFWorker w = { dev, 14, (c & 1), 100u + c, 0 };
            gatef_run_one_context(&w);
            if (w.rc) { rc = w.rc; break; }
        }

        /* Phase 2: concurrent contexts/threads (WindowServer renders on several
         * CA render threads; the slist lists are per-context but the flatten
         * cache + our device connection are shared). */
        if (rc == 0) {
            enum { NT = 3 };
            pthread_t th[NT];
            GateFWorker ws[NT];
            for (int i = 0; i < NT; ++i) {
                ws[i] = (GateFWorker){ dev, 10, (i == 1), 200u + i, 0 };
                pthread_create(&th[i], NULL, gatef_thread_main, &ws[i]);
            }
            for (int i = 0; i < NT; ++i) pthread_join(th[i], NULL);
            for (int i = 0; i < NT; ++i) if (ws[i].rc) rc = ws[i].rc;
        }

        FILE *rf = fopen(resultPath, "w");
        if (rf) {
            if (rc == 0) fprintf(rf, "STRESS PASS contexts=6seq+3thr frames~114\n");
            else fprintf(rf, "STRESS FAIL worker_rc=%d\n", rc);
            fclose(rf);
        }
    }
    return rc;
}

/* ── parent: spawn clean stress child ───────────────────────────────────── */

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) { fprintf(stderr, "usage: %s <bundlePath>\n", argv[0]); return 2; }
        const char *bundle = argv[1];

        if (argc >= 4 && strcmp(argv[2], "--stress-child") == 0) {
            return gatef_stress_child(bundle, argv[3]);
        }

        int contractFails = gatef_contract(bundle);

        const char *tmp = getenv("TMPDIR");
        char resultPath[1024];
        snprintf(resultPath, sizeof(resultPath), "%sgatef_stress_%d.txt",
                 (tmp && *tmp) ? tmp : "/tmp/", (int)getpid());
        unlink(resultPath);

        pid_t pid = fork();
        if (pid == 0) {
            /* child: exec a clean copy of ourselves (no inherited ObjC/Metal state) */
            char *const args[] = { (char *)argv[0], (char *)bundle,
                                   (char *)"--stress-child", resultPath, NULL };
            execv(argv[0], args);
            _exit(127);
        }
        if (pid < 0) { perror("fork"); printf("RESULT: GATE F FAIL (fork)\n"); return 1; }

        int status = 0;
        if (waitpid(pid, &status, 0) < 0) { perror("waitpid"); return 1; }

        char detail[1024] = {0};
        FILE *rf = fopen(resultPath, "r");
        if (rf) { if (!fgets(detail, sizeof(detail), rf)) detail[0] = 0; fclose(rf); }
        unlink(resultPath);

        int stressFail = 0;
        if (WIFSIGNALED(status)) {
            int sig = WTERMSIG(status);
            printf("STRESS child killed by signal %d (%s)%s\n", sig, strsignal(sig),
                   sig == SIGABRT ? "  <-- SIGABRT: CA assert/crash reproduced" : "");
            stressFail = 1;
        } else if (WIFEXITED(status)) {
            printf("STRESS child exit=%d %s", WEXITSTATUS(status), detail);
            if (WEXITSTATUS(status) != 0) stressFail = 1;
        } else {
            printf("STRESS child abnormal status=0x%x %s\n", status, detail);
            stressFail = 1;
        }
        if (detail[0] && !strstr(detail, "STRESS PASS")) stressFail = 1;

        int gateFail = contractFails || stressFail;
        printf("RESULT: GATE F %s (contractFails=%d stressFail=%d)\n",
               gateFail ? "FAIL" : "PASS", contractFails, stressFail);
        return gateFail ? 1 : 0;
    }
}
