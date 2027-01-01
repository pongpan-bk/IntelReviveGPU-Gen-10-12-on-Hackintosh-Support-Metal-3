/*
 * ca_ogl_cgl_flatten_probe.mm — Gate G
 *
 * Why Gate G exists (2026-12-31 WindowServer crash-loop investigation):
 *   The live crash signature is the *OpenGL* compositor path, NOT Metal
 *   CARenderer:
 *     SIGABRT __assert_rtn "found != slist->end ()"
 *     CA::OGL::Context::push_surface(...)+630
 *     CA::OGL::FlattenNode::retain_surface(...)+1421
 *     CA::OGL::Renderer::render -> CARenderOGLRender -> CGLayerKitFetch
 *     layer_blit_entry -> CompositorSW::CompositeLayersToDestination
 *
 *   Gate F (ca_ogl_flatten_probe) drives `CARenderer rendererWithMTLTexture`,
 *   which is the CA::Metal renderer and never instantiates CA::OGL::Context.
 *   Gate G therefore drives the real CA::OGL path through a CGL context with
 *   `CARenderer rendererWithCGLContext:options:` (CARenderOGLRender).
 *
 * Scope / honesty:
 *   The exact cross-context FlattenManager race in WindowServer is reached
 *   through SkyLight's private CGLayerKit/layer_blit worker pool and the
 *   GL-on-Metal `CA::OGL::MetalContext` bound to our IOAccelerator; the public
 *   CGL pixel-format path on this Hackintosh only exposes the Apple Software
 *   Renderer (CGLQueryRendererInfo -> rendererID 0x1020400 accelerated=0;
 *   kCGLPFAAccelerated -> 10002). A public CARenderer also forbids attaching
 *   one CALayer tree to multiple contexts at once
 *   ("cannot add layer to one context while visible in another"). So the
 *   WS-only slist assert is not expected to reproduce here (a spike confirmed
 *   14 sequential same-tree context churns + 8 concurrent own-tree contexts
 *   complete cleanly). Gate G is the legal-usage CA::OGL flatten/shadow/
 *   rasterize/context-churn stress guard for this crash class and a stable
 *   place to add a private MetalContext/CGLayerKit reproduction later.
 *
 *   The bundlePath argument (argv[1]) is accepted for verify.sh uniformity;
 *   the CGL stress itself is renderer/OS-level and does not submit to our
 *   driver. Driver IOSurface surface contracts remain covered by Gate F.
 *
 * Usage: ca_ogl_cgl_flatten_probe <bundlePath>
 *        ca_ogl_cgl_flatten_probe <bundlePath> --stress-child <resultFile>
 */

#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <CoreGraphics/CoreGraphics.h>
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl.h>

#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

/* ── layer tree (deep flatten/shadow/rasterize/mask/opacity) ─────────────── */

static CALayer *g_gateG_build_tree(CGFloat W, CGFloat H, unsigned seed) {
    CALayer *root = [CALayer layer];
    root.frame = CGRectMake(0, 0, W, H);
    root.bounds = CGRectMake(0, 0, W, H);
    root.backgroundColor = CGColorCreateGenericRGB(0.08f, 0.10f, 0.16f, 1.0f);

    int n = 6 + (int)(seed % 4);
    for (int i = 0; i < n; ++i) {
        CALayer *l = [CALayer layer];
        CGFloat ins = 4.0f + i * 6.0f;
        l.frame = CGRectMake(ins, ins, W - 2 * ins, H - 2 * ins);
        l.bounds = CGRectMake(0, 0, W - 2 * ins, H - 2 * ins);
        l.opacity = 0.50f + 0.06f * (i % 4);
        l.shouldRasterize = YES;
        l.rasterizationScale = 1.0f;
        l.backgroundColor = CGColorCreateGenericRGB(0.15f + 0.10f * i, 0.20f,
                                                      0.80f - 0.07f * i, 1.0f);
        if (i % 2 == 0) {
            l.shadowOpacity = 0.7f;
            l.shadowRadius = 4.0f + (seed % 5);
            l.shadowOffset = CGSizeMake(2, 2);
            l.shadowColor = CGColorCreateGenericRGB(0, 0, 0, 1);
        }
        if (i == 2) {
            l.cornerRadius = 10.0f;
            l.masksToBounds = YES;
        }
        /* nested opacity+rasterize group deepens LayerNode/FlattenNode recursion */
        CALayer *g = [CALayer layer];
        g.frame = CGRectMake(6, 6, l.bounds.size.width - 12, l.bounds.size.height - 12);
        g.opacity = 0.85f;
        g.shouldRasterize = YES;
        CALayer *c = [CALayer layer];
        c.frame = g.bounds;
        c.bounds = g.bounds;
        c.shouldRasterize = YES;
        c.backgroundColor = CGColorCreateGenericRGB(0.9f, 0.5f, 0.1f, 1.0f);
        [g addSublayer:c];
        [l addSublayer:g];
        [root addSublayer:l];
    }
    return root;
}

/* ── CGL offscreen context + CARenderer (real CA::OGL path) ───────────────── */

static CGLContextObj g_gateG_make_context(GLint Wd, GLint Hd, void *buf) {
    CGLPixelFormatAttribute at[] = {
        kCGLPFAColorSize, (CGLPixelFormatAttribute)32,
        (CGLPixelFormatAttribute)0
    };
    CGLPixelFormatObj pf = NULL;
    GLint npix = 0;
    CGLError pe = CGLChoosePixelFormat(at, &pf, &npix);
    if (pe != kCGLNoError || !pf) {
        fprintf(stderr, "[gate-g] CGLChoosePixelFormat err=%d\n", (int)pe);
        return NULL;
    }
    CGLContextObj ctx = NULL;
    CGLError e = CGLCreateContext(pf, NULL, &ctx);
    CGLDestroyPixelFormat(pf);
    if (e != kCGLNoError || !ctx) {
        fprintf(stderr, "[gate-g] CGLCreateContext err=%d\n", (int)e);
        return NULL;
    }
    CGLSetCurrentContext(ctx);
    /* Best-effort default drawable. On this Hackintosh the Apple Software
     * Renderer may reject a plain offscreen memory drawable; that is harmless
     * because CARenderer drives its own FBOs and the flatten/surface path under
     * test does not depend on the default framebuffer. */
    CGLError oe = CGLSetOffScreen(ctx, Wd, Hd, Wd * 4, buf);
    if (oe != kCGLNoError)
        fprintf(stderr, "[gate-g] CGLSetOffScreen err=%d (ignored)\n", (int)oe);
    return ctx;
}

static void g_gateG_render(CGLContextObj ctx, CALayer *root, GLint Wd, GLint Hd, int frames) {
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

/* ── Phase B worker: own tree + own context, concurrent ───────────────────── */

typedef struct {
    int idx;
    int frames;
    int rc;
} GateGWorker;

static void *g_gateG_worker(void *p) {
    GateGWorker *w = (GateGWorker *)p;
    @autoreleasepool {
        const GLint Wd = 480, Hd = 270;
        void *buf = calloc((size_t)Wd * Hd, 4);
        CALayer *root = g_gateG_build_tree(Wd, Hd, 100u + (unsigned)w->idx);
        CGLContextObj ctx = g_gateG_make_context(Wd, Hd, buf);
        if (!ctx) { free(buf); w->rc = 11; return NULL; }
        g_gateG_render(ctx, root, Wd, Hd, w->frames);
        CGLDestroyContext(ctx);
        free(buf);
        w->rc = 0;
    }
    return NULL;
}

static void g_gateG_alarm(int sig) {
    (void)sig;
    const char m[] = "\n[gate-g] STRESS TIMEOUT (alarm)\n";
    write(2, m, sizeof(m) - 1);
    _exit(124);
}

/* ── stress child ─────────────────────────────────────────────────────────── */

static int g_gateG_stress_child(const char *resultPath) {
    signal(SIGALRM, g_gateG_alarm);
    alarm(150);
    int rc = 0;

    @autoreleasepool {
        const GLint Wd = 480, Hd = 270;

        /* Phase A: sequential context churn reusing ONE layer tree. The
         * process-global FlattenManager cache can outlive each CA::OGL context;
         * this exercises cache retain/release across context recreation with
         * the same layer nodes (the closest legal analogue to the WS
         * unlock/session-transition context churn). */
        const int churn = 12, churnFrames = 4;
        void *buf = calloc((size_t)Wd * Hd, 4);
        CALayer *shared = g_gateG_build_tree(Wd, Hd, 7);
        for (int i = 0; i < churn; ++i) {
            @autoreleasepool {
                CGLContextObj ctx = g_gateG_make_context(Wd, Hd, buf);
                if (!ctx) { rc = 12; break; }
                g_gateG_render(ctx, shared, Wd, Hd, churnFrames);
                CGLDestroyContext(ctx);
                [CATransaction flush];
            }
        }
        free(buf);

        /* Phase B: several CA::OGL contexts rendering concurrently, each with
         * its own legal layer tree (public CARenderer forbids sharing one tree
         * across contexts). Widens the FlattenManager/context bookkeeping
         * window under CPU shadow/blur load. */
        if (rc == 0) {
            enum { NT = 8 };
            pthread_t th[NT];
            GateGWorker ws[NT];
            for (int i = 0; i < NT; ++i) {
                ws[i] = (GateGWorker){ i, 10, 99 };
                pthread_create(&th[i], NULL, g_gateG_worker, &ws[i]);
            }
            for (int i = 0; i < NT; ++i) pthread_join(th[i], NULL);
            for (int i = 0; i < NT; ++i) if (ws[i].rc) rc = ws[i].rc;
        }

        FILE *rf = fopen(resultPath, "w");
        if (rf) {
            if (rc == 0)
                fprintf(rf, "GATE G STRESS PASS churn=%d x%dframes seqTree + 8x10 concurrent\n",
                        churn, churnFrames);
            else
                fprintf(rf, "GATE G STRESS FAIL rc=%d\n", rc);
            fclose(rf);
        }
    }
    return rc;
}

/* ── parent: exec a clean stress child (no inherited GL/ObjC state) ───────── */

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr, "usage: %s <bundlePath> [--stress-child <resultFile>]\n", argv[0]);
            return 2;
        }
        const char *bundle = argv[1];
        (void)bundle; /* CGL stress is OS-level; bundle kept for verify.sh parity */

        if (argc >= 4 && strcmp(argv[2], "--stress-child") == 0) {
            return g_gateG_stress_child(argv[3]);
        }

        const char *tmp = getenv("TMPDIR");
        char resultPath[1024];
        snprintf(resultPath, sizeof(resultPath), "%sgateg_stress_%d.txt",
                 (tmp && *tmp) ? tmp : "/tmp/", (int)getpid());
        unlink(resultPath);

        pid_t pid = fork();
        if (pid == 0) {
            char *const args[] = { (char *)argv[0], (char *)bundle,
                                   (char *)"--stress-child", resultPath, NULL };
            execv(argv[0], args);
            _exit(127);
        }
        if (pid < 0) { perror("fork"); printf("RESULT: GATE G FAIL (fork)\n"); return 1; }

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
                   sig == SIGABRT ? "  <-- SIGABRT: CA::OGL assert/crash reproduced" : "");
            stressFail = 1;
        } else if (WIFEXITED(status)) {
            printf("STRESS child exit=%d %s", WEXITSTATUS(status), detail);
            if (WEXITSTATUS(status) != 0) stressFail = 1;
        } else {
            printf("STRESS child abnormal status=0x%x %s\n", status, detail);
            stressFail = 1;
        }
        if (detail[0] && !strstr(detail, "GATE G STRESS PASS")) stressFail = 1;

        printf("RESULT: GATE G %s (cgl-ca-ogl flatten stress, stressFail=%d)\n",
               stressFail ? "FAIL" : "PASS", stressFail);
        return stressFail ? 1 : 0;
    }
}
