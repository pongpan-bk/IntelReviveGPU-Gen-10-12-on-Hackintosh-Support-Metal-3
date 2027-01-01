// ============================================================================
// Core/ProcessGuard.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// MODULE: CrossProcessGuard (per-UID/proc crash-loop breaker), screenGroup /
//         iconGroup process filter, global+screen kill-switches, circuit
//         breaker, and the crash-proof unknown-selector forwarding net.
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
/*===========================================================================
 *  MyIntelGPUMTLDevice.mm
 *  MyIntelGPU.kext — Metal Plugin Driver (Hard Subclassing Implementation)
 *=========================================================================*/

#import "MyIntelGPUMTLDriver.hpp"
#import <Metal/Metal.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <mach/mach_vm.h>
#include <mach/task.h>
#include <mach/mach_time.h>
#include <os/lock.h>
#include <string.h>
#include <stdlib.h>
#include <dlfcn.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include "myintel_xgdr_cycle.h"
#include "myintel_mtlb_parser.h"
#include "myintel_rcs3d.h"
#include "myintel_gpgpu_batch.h"
@protocol MyIntelSamplerDescFill <NSObject>
- (void)myintelFillRcs3dSamplerDesc:(myintel_rcs3d_sampler_desc *)out;
@end


/* ── frame timing ───────────────────────────────────────────────────────────
 * -GPUStartTime / -GPUEndTime are the real boundaries of the work this command
 * buffer hands to the kernel: GPUStartTime just before the first ring ioctl,
 * GPUEndTime the moment the completion fence is satisfied (or times out).
 * The four sub-intervals are the phases this userspace layer can influence:
 *   t_map_syncIn  cache write-back + surface GGTT resolution before submit
 *   t_ioctl_submit the selector 25/26 ring submissions (kernel time included)
 *   t_fence_wait  polling selector 28 until the BCS retires this batch
 *   t_syncOut     post-completion cache write-back of the destination
 * Printed only when MYINTEL_TIMING is set (the probe sets it) so a live client
 * never pays for the formatting.
 */
static double myintel_sec_now(void) {
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * ((double)tb.numer / (double)tb.denom) / 1e9;
}

static inline BOOL myintel_timing_enabled(void) { return getenv("MYINTEL_TIMING") != NULL; }

/* Opt-in verbose logging (default OFF). Per-frame/per-resource/per-command-buffer
 * logs are gated behind this to keep the render/blit hot path free of
 * unified-logging/stderr syscalls. */
static inline BOOL myintel_mtl_verbose(void) {
    static int v = -1;
    if (v < 0) v = (getenv("MYINTEL_MTL_VERBOSE") != NULL) ? 1 : 0;
    return v;
}

static inline BOOL myintel_rcs_proof_enabled(void) {
    static int v = -1;
    if (v < 0) v = (getenv("MYINTEL_RCS_PROOF") != NULL) ? 1 : 0;
    return v != 0;
}

/* Fast-fail: if RCS0 is already faulted (ESR!=0) or MMIO unreadable, do not
 * submit new work that would block on fence/readback. Read-only selector 5. */
static inline BOOL myintel_rcs0_faulted(io_connect_t conn) {
    if (!conn) return YES;
    static uint64_t s_lastCheckNs = 0;
    static BOOL s_faulted = NO;
    uint64_t nowNs = 0; mach_timebase_info_data_t tb = {0,0};
    /* cheap cached check: re-probe at most every 2s */
    uint64_t nowAbs = mach_absolute_time();
    if (tb.denom == 0) { mach_timebase_info(&tb); }
    nowNs = nowAbs * (uint64_t)tb.numer / (uint64_t)(tb.denom ? tb.denom : 1);
    if (s_lastCheckNs && nowNs - s_lastCheckNs < 2000000000ULL) return s_faulted;
    s_lastCheckNs = nowNs;
    uint64_t in[2] = { 0, 0x20B8 /* RCS0 ESR */ };
    uint64_t out[1] = { 0 };
    uint32_t outCount = 1;
    kern_return_t kr = IOConnectCallScalarMethod(conn, 5 /* ReadReg */, in, 2, out, &outCount);
    if (kr != KERN_SUCCESS || outCount < 1) {
        /* Can't read ESR - be conservative but don't latch forever. */
        s_faulted = NO;
        return NO;
    }
    s_faulted = (out[0] != 0);
    if (s_faulted) {
        fprintf(stderr, "[MyIntelGPUMTLDriver] RCS0 ESR!=0 (0x%llx) -> fast-fail RCS submissions\n",
                (unsigned long long)out[0]);
    }
    return s_faulted;
}

static inline void myintel_hot_usleep(unsigned usec) {
    /* usleep(0) would yield unpredictably; keep a 1us floor. */
    if (usec == 0) usec = 1;
    usleep(usec);
}

/* Userspace value matching MyIntelAccelerator.hpp (kernel header, not
 * available in userspace builds). Must stay in sync with the kext. */
#ifndef kMyIntelAccelMetalClientType
#define kMyIntelAccelMetalClientType 5u
#endif

#ifndef kMyIntelAccelXGDRClientType
#define kMyIntelAccelXGDRClientType 0x58474452u /* 'XGDR' */
#endif

/* M2C handshake: IOAccelDeviceCreateWithAPIProperty (private IOAccelerator
 * framework symbol) calls sel=9 (set API property name, 16B) then sel=2 (get
 * device caps, 600B). Our type-5 client (MyIntelAccelClient, kext line 337-354)
 * already answers both. The dlsym-resolvable name must be written at caps+0x48
 * (offset 72) per disassembly so IOAccelerator's internal dlsym() resolves it.
 * Returns YES only if both selectors succeed on the accelerator port. */
static BOOL myintel_m2c_handshake(io_connect_t accelConn) {
    /* sel=9: set API property name ("Metal\0...") */
    uint8_t apiName[16] = {0};
    memcpy(apiName, "Metal", 5);
    uint64_t out[1] = {0};
    size_t outCount = 1;
    kern_return_t kr = IOConnectCallStructMethod(accelConn, 9, apiName, 16, out, &outCount);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "[MyIntelGPUMTLDevice] m2c sel=9 kr=0x%x\n", kr);
        return NO;
    }

    /* sel=2: get device caps (600B). The type-5 client writes the dlsym name
     * at caps+0x48 (kext MyIntelAccelerator.cpp line 350 must match). */
    uint8_t caps[600] = {0};
    outCount = 600;
    kr = IOConnectCallStructMethod(accelConn, 2, NULL, 0, caps, &outCount);
    if (kr != KERN_SUCCESS || outCount < 600) {
        fprintf(stderr, "[MyIntelGPUMTLDevice] m2c sel=2 kr=0x%x out=%zu\n", kr, outCount);
        return NO;
    }

    /* The kernel writes the dlsym-resolvable name into caps+0x48 on this sel=2
     * reply; Metal.framework reads it in IOAccelDeviceCreateWithAPIProperty.
     * Do not send a second sel=2 here: that selector only returns caps and
     * writing 600B into a small scalar output buffer overflows the stack. */
    return YES;
}

/* =========================================================================
 *  MyIntelGPUMTLBuffer — real MTLBuffer backed by a kext GEM allocation.
 *
 *  `contents` is this task's mapping of the GEM CPU buffer (clientMemoryForType,
 *  type = MyIntelGPU_GEM_MAP_BASE + slot); `gpuAddress` is the GGTT offset
 *  returned by the MapGTT selector. No fake pointers: a nil return from
 *  -newBufferWithLength: means the kext path could not be reached.
 * ======================================================================= */
/* ── Crash-proof forwarding net (M3 hardening) ──────────────────────────────
 * Any selector we do not implement -- an Apple SPI from a future OS, a private
 * RenderBox/CoreDisplay call -- used to reach -[NSObject doesNotRecognizeSelector:]
 * and kill the process (SecurityAgent crash-looped exactly like that inside
 * RenderBox RB::Device::command_queue(bool)). These helpers resolve a signature
 * from the Metal protocols we know, and otherwise answer with a zeroed return
 * value of the right width, logging the selector to /var/tmp/myintel_unknown_sels.log
 * so the next build can implement it for real. */
/* Implemented further down; needed here by the forwarding helpers. */
static struct objc_method_description myintel_find_method(Protocol *p, SEL sel, int depth);

static const char *myintel_forward_protocols[] = {
    "MTLDevice",   "MTLDeviceSPI",   "MTLCommandQueue", "MTLCommandQueueSPI",
    "MTLCommandBuffer", "MTLCommandBufferSPI", "MTLResource", "MTLAllocation",
    "MTLBuffer",   "MTLBufferSPI",   "MTLTexture",      "MTLTextureSPI",
    "MTLLibrary",  "MTLFunction",    "MTLBlitCommandEncoder", "MTLCommandEncoder",
    "MTLRenderPipelineState", "MTLComputePipelineState", NULL
};

static NSMethodSignature *myintel_signature_for_selector(SEL sel) {
    for (int i = 0; myintel_forward_protocols[i]; i++) {
        Protocol *p = objc_getProtocol(myintel_forward_protocols[i]);
        if (!p) continue;
        struct objc_method_description d = myintel_find_method(p, sel, 4);
        if (d.types) return [NSMethodSignature signatureWithObjCTypes:d.types];
    }
    /* Not in any protocol we know: pick the safest shape from the name so a
     * client reading the return value never gets a wild pointer. */
    const char *n = sel_getName(sel);
    if (strncmp(n, "set", 3) == 0 || strncmp(n, "did", 3) == 0 || strncmp(n, "will", 4) == 0 ||
        strncmp(n, "wait", 4) == 0 || strncmp(n, "commit", 6) == 0 || strncmp(n, "end", 3) == 0 ||
        strncmp(n, "present", 7) == 0 || strncmp(n, "encode", 6) == 0 || strncmp(n, "draw", 4) == 0 ||
        strncmp(n, "dispatch", 8) == 0)
        return [NSMethodSignature signatureWithObjCTypes:"v@:"];
    return [NSMethodSignature signatureWithObjCTypes:"@@:"];
}

static void myintel_forward_unknown(NSObject *obj, NSInvocation *inv) {
    const char *cname = class_getName(object_getClass(obj));
    const char *sname = sel_getName([inv selector]);
    /* 6.1.2: dedupe + rate-limit unknown selector logging. The forwarder can be
     * hit thousands of times for the same selector (e.g. setResponsibleProcess:),
     * flooding stderr and /var/tmp/myintel_unknown_sels.log. Keep table check
     * under lock, but do NSLog/file I/O OUTSIDE lock. */
    static os_unfair_lock sLogLock = OS_UNFAIR_LOCK_INIT;
    static char sSeen[32][128];
    static unsigned sSeenCount = 0;
    static unsigned sSuppressed = 0;
    static time_t sWindowStart = 0;
    char key[128];
    snprintf(key, sizeof(key), "%s -%s", cname ? cname : "?", sname ? sname : "?");
    BOOL shouldLog = NO;
    unsigned suppressedNow = 0;
    os_unfair_lock_lock(&sLogLock);
    time_t now = time(NULL);
    if (sWindowStart == 0 || (now - sWindowStart) > 10) {
        sWindowStart = now;
        sSeenCount = 0;
        sSuppressed = 0;
    }
    BOOL seen = NO;
    for (unsigned i = 0; i < sSeenCount && i < 32; i++) {
        if (strncmp(sSeen[i], key, sizeof(sSeen[i]) - 1) == 0) { seen = YES; break; }
    }
    if (!seen) {
        if (sSeenCount < 32) {
            strncpy(sSeen[sSeenCount], key, sizeof(sSeen[sSeenCount]) - 1);
            sSeen[sSeenCount][sizeof(sSeen[sSeenCount]) - 1] = '\0';
            sSeenCount++;
            shouldLog = YES;
        } else {
            /* table full in this window: rate-cap to 1 summary per window */
            if (sSuppressed == 0) { shouldLog = YES; suppressedNow = 1; }
            sSuppressed++;
        }
    }
    os_unfair_lock_unlock(&sLogLock);
    if (shouldLog) {
        if (suppressedNow) {
            NSLog(@"[MyIntelGPU] unknown selector (dedup table full, suppressing repeats this window) %s", key);
        } else {
            NSLog(@"[MyIntelGPU] unknown selector -[%s %s] -> zeroed return (forwarded)", cname, sname);
        }
        FILE *fp = fopen("/var/tmp/myintel_unknown_sels.log", "a");
        if (fp) {
            fprintf(fp, "%s\n", key);
            fclose(fp);
        }
    }

    NSUInteger len = [[inv methodSignature] methodReturnLength];
    if (len) {
        void *zero = calloc(1, len);
        if (zero) {
            [inv setReturnValue:zero];
            free(zero);
        }
    }
}

/* CoreAnimation tracing: MYINTEL_CA_TRACE=1 makes the driver print what
 * CARenderer actually asks for (functions, bytes, textures, draws). */
static BOOL myintel_ca_trace(void) {
    static int on = -1;
    if (on < 0) on = getenv("MYINTEL_CA_TRACE") ? 1 : 0;
    return on != 0;
}
#define CATRACE(...) do { if (myintel_ca_trace()) fprintf(stderr, "[ca-trace] " __VA_ARGS__); } while (0)

/* RCS0 3D draw opt-in: MYINTEL_MTL_3D=1 makes the draw path build and submit a
 * real Gen12 3D batch (tools/myintel_rcs3d.c) into the layer's surface. Off by
 * default: a malformed stream can wedge RCS0, and the blitter already produces
 * the visible pixels until the 3D path is proven on the target. */
@protocol MyIntelPipelineBlendQuery <NSObject>
- (BOOL)myintelBlendingEnabled;
- (uint32_t)myintelPackedBlend;
@end
static __thread uint32_t gMyIntel3DBlend = 0;
static int myintel_mtl_3d_blend_mode(void) {
    static int mode = -2;
    if (mode == -2) {
        const char *e = getenv("MYINTEL_3D_BLEND");
        if (e && strcmp(e, "0") == 0) mode = 0;
        else if (e && strcmp(e, "1") == 0) mode = 1;
        else mode = -1;
    }
    return mode;
}
static __thread struct { uint32_t x0, y0, x1, y1; BOOL active; } gMyIntel3DClip;
static BOOL myintel_mtl_3d_enabled(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("MYINTEL_MTL_3D");
        on = (e && strcmp(e, "0") == 0) ? 0 : 1;
    }
    return on != 0;
}

/* Pixel ownership: when the 3D batch actually RETIRES for a draw, the render
 * engine has written that layer's pixels, so the blitter must not paint over
 * them. Only honoured when MYINTEL_MTL_3D_OWN is set -- with the owner off the
 * blitter stays the visible path (fallback) even though RCS0 also ran. */
static BOOL myintel_mtl_3d_own_enabled(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("MYINTEL_MTL_3D_OWN");
        on = (e && strcmp(e, "0") == 0) ? 0 : 1;
    }
    return on != 0;
}

#define MYINTEL_FORWARDING_METHODS()                                     \
    - (NSMethodSignature *)methodSignatureForSelector:(SEL)sel {         \
        NSMethodSignature *sig = [super methodSignatureForSelector:sel]; \
        return sig ? sig : myintel_signature_for_selector(sel);           \
    }                                                                   \
    - (void)forwardInvocation:(NSInvocation *)inv { myintel_forward_unknown(self, inv); }

/* Stage G1: a buffer must never expose a NULL `contents` (MPSNeuralNetwork
 * memmoves into it, RenderBox indexes through it). Zero-length requests are
 * rounded up to one 4096-byte page; a missing backing pointer is replaced by
 * page-aligned CPU memory owned by the buffer itself. */
static inline NSUInteger myintel_g1_alloc_len(NSUInteger length) {
    NSUInteger n = length ? length : 4096u;
    if (n > (NSUInteger)-1 - 4095u) n = (NSUInteger)-1 - 4095u;
    return (n + 4095u) & ~(NSUInteger)4095u;
}
static NSUInteger myintel_pixel_format_bytes(MTLPixelFormat fmt); /* defined with the texture class below */
static void *myintel_g1_page_alloc(NSUInteger length) {
    NSUInteger bytes = myintel_g1_alloc_len(length);
    void *p = NULL;
    if (posix_memalign(&p, 4096, bytes) != 0 || !p) p = NULL;
    if (!p) p = calloc(1, bytes);
    if (p) memset(p, 0, bytes);
    return p;
}
/* ── In-source circuit breaker ──────────────────────────────────────────────
 * No external flag file or LaunchDaemon is needed to keep the process safe:
 * the plugin opens the breaker itself after repeated device failures and can
 * be forced off from boot-args/env alone.
 *   MYINTEL_DISABLE_MTL=1  (or boot-arg myaccel_mtl=0 upstream) -> always off
 *   3 failed device creations in this process                -> off from then on
 */
static uint32_t gMyIntelDeviceFailures = 0;

static bool MyIntelMtlCircuitOpen(void) {
    if (getenv("MYINTEL_DISABLE_MTL") != NULL)
        return true;
    return gMyIntelDeviceFailures >= 3;
}

/* ── Cross-process crash-loop guard ─────────────────────────────────────────
 * gMyIntelDeviceFailures only lives as long as one process: when launchd
 * respawns SecurityAgent (or WindowServer) with a new PID the counter starts
 * from zero again and the crash loop repeats forever. This keeps a tiny
 * per-process record in /var/tmp instead:
 *   /var/tmp/myintel_guard_<uid>_<procname>   containing "<epoch> <count>"
 * More than 3 rapid respawns (successive process starts <=60 s apart) ->
 * refuse. A gap older than 60 s is stale and restarts the count (a process
 * that has been running fine for a minute proves the stack is healthy again).
 *
 * One file PER PROCESS and PER UID, because:
 *  - a shared file would be hit by every screen-side process at login
 *    (WindowServer + loginwindow + SecurityAgent + Dock + Finder = >3 in a few
 *    seconds) and would cut the circuit although nothing crashed, and
 *  - /var/tmp is sticky (1777): _windowserver (uid 88) cannot rewrite a file
 *    owned by _securityagent (uid 92) or by the user (uid 501), so the count
 *    silently stopped working across processes.
 *
 * If the file cannot be written (sandbox), we fall back to the in-process
 * counter -- never to "allow everything". */
static bool MyIntelCrossProcessGuard(const char *procName) {
    /* One vote per PROCESS, not per allocation: a respawned process is what we
     * are counting, and a single process may allocate several devices. */
    static bool sRecorded = false;
    static bool sTripped = false;
    if (sRecorded)
        return sTripped;
    sRecorded = true;

    char safe[64];
    size_t n = 0;
    for (; procName[n] && n < sizeof(safe) - 1; n++)
        safe[n] = ((procName[n] >= 'a' && procName[n] <= 'z') || (procName[n] >= 'A' && procName[n] <= 'Z') ||
                   (procName[n] >= '0' && procName[n] <= '9') || procName[n] == '-' || procName[n] == '_')
                      ? procName[n]
                      : '_';
    safe[n] = '\0';

    char path[160];
    snprintf(path, sizeof(path), "/var/tmp/myintel_guard_%u_%s", (unsigned)getuid(), safe);

    const time_t now = time(NULL);

    // Get current boot-id from kern.boottime for stale guard detection
    struct timeval current_boot_tv;
    size_t boot_len = sizeof(current_boot_tv);
    time_t current_boot_sec = 0;
    if (sysctlbyname("kern.boottime", &current_boot_tv, &boot_len, NULL, 0) == 0) {
        current_boot_sec = current_boot_tv.tv_sec;
    }

    time_t last = 0;
    unsigned count = 0;
    long file_boot_id = 0;

    FILE *f = fopen(path, "r");
    if (f) {
        // Support new 3-field format (last count boot-id) or old 2-field format
        long l = 0;
        unsigned c = 0;
        long bid = 0;
        int n = fscanf(f, "%ld %u %ld", &l, &c, &bid);

        if (n >= 2) {
            last = (time_t)l;
            count = c;
            if (n == 3) {
                file_boot_id = bid;
                // If boot-id mismatches current boot, this is a stale pre-reboot guard
                if (file_boot_id != current_boot_sec) {
                    last = 0;
                    count = 0; // Existing logic will set count=1 since last==0
                }
            }
        }
        fclose(f);
    }

    /* 6.0.2 sliding-burst fix (2026-12-31 WS crash-loop): the old code only
     * advanced `last` on reset, so a ~13-14s respawn cadence made the 4th
     * launch at ~41s fall into the 30<d<=60 else-branch and reset count to 1;
     * the breaker never tripped. Advance `last` on every hit and treat any
     * gap <=60s as the same crash-loop burst (sim: guard_sim2.c). */
    if (last == 0 || now - last > 60) { /* stale: healthy for a minute, or first hit */
        count = 1;
    } else {
        count++;
    }
    last = now;

    f = fopen(path, "w");
    if (f) {
        // Always write 3 fields for forward compatibility; old readers ignore 3rd
        fprintf(f, "%ld %u %ld\n", (long)last, count, current_boot_sec);
        fclose(f);
    }

    /* Emergency brake only (6.0.4): trip after >3 rapid respawns in 60s so a
     * transient CA::OGL race gets a few chances before we force Software
     * compositor. The 2026-12-31 race is in Apple SkyLight/QuartzCore
     * (CARenderOGLRender/CA::OGL::push_surface) and is serialized by the
     * WS-only interpose below; the guard remains as last-resort anti-loop.
     * Delete /var/tmp/myintel_guard_<uid>_<procname> to re-arm. */
    const bool tripped = count > 3;
    sTripped = tripped;
    if (tripped)
        NSLog(@"[MyIntelGPUMTLDevice] crash-loop guard TRIPPED for %s uid=%u (%u rapid respawns within 60s, threshold>3) -> refusing (emergency brake; forces Software compositor)",
              procName, (unsigned)getuid(), count);
    return tripped;
}

static BOOL MyIntelProcessIsScreenGroup(NSString *proc) {
    return ([proc isEqualToString:@"WindowServer"] ||
            [proc isEqualToString:@"WindowManager"] ||
            [proc isEqualToString:@"WallpaperAgent"] ||
            [proc isEqualToString:@"loginwindow"] ||
            [proc isEqualToString:@"SecurityAgent"] ||
            [proc isEqualToString:@"Finder"] ||
            [proc isEqualToString:@"Dock"] ||
            [proc isEqualToString:@"SystemUIServer"] ||
            [proc isEqualToString:@"ControlCenter"]);
}

/* ── Stage G: default-allow for desktop processes ──────────────────────────
 * The old permanent screen-owner shield (WindowServer/SecurityAgent always
 * refused, /tmp/myintel_ws_enable door for the rest of the screen group) is
 * replaced by default-allow bounded by three independent brakes, checked in
 * MyIntelGPUMTLDeviceShouldRejectProcess() below:
 *   1. /Users/Shared/myintel_nomtl      -- strongest kill switch (watchdog)
 *   2. /var/tmp/myintel_ws_disable      -- Stage G emergency opt-out: touch
 *      it and desktop handoff (screen group only) is cut instantly, no
 *      reboot needed; regular apps are unaffected (nomtl above is global)
 *   3. MyIntelCrossProcessGuard         -- per-UID+process crash-loop breaker
 *      in /var/tmp (a respawning WindowServer/SecurityAgent trips it and
 *      falls back to the software path instead of looping forever)
 * The kernel gate stays the boot-time hatch: myaccel_mtl=0/1 withholds
 * MetalPluginName entirely, so this plugin is never even offered. */

/* 6.0.4: WS-only render submission lock. The 13:02 crash is in Apple
 * CA::OGL::Context::push_surface (QuartzCore/SkyLight) during parallel OGL
 * render; CARenderOGLRender is not an exported symbol so dyld interpose is
 * not possible from this bundle. We serialize our own submission/commit
 * paths under this lock when running inside WindowServer to reduce concurrent
 * GPU+CPU pressure that co-triggers the Apple flatten race. */
static os_unfair_lock g_myintel_ws_submit_lock = OS_UNFAIR_LOCK_INIT;
static inline bool MyIntelIsWindowServerProcess(void) {
    static int cached = -1;
    if (cached == -1) {
        const char *n = [[[NSProcessInfo processInfo] processName] UTF8String];
        cached = (n && strcmp(n, "WindowServer") == 0) ? 1 : 0;
    }
    return cached == 1;
}
static inline void MyIntelWSSubmitLock(void) {
    if (MyIntelIsWindowServerProcess()) os_unfair_lock_lock(&g_myintel_ws_submit_lock);
}
static inline void MyIntelWSSubmitUnlock(void) {
    if (MyIntelIsWindowServerProcess()) os_unfair_lock_unlock(&g_myintel_ws_submit_lock);
}

static BOOL MyIntelNameIsBrowserHelper(const char *name) {
    if (!name) return NO;
    NSString *lower = [[NSString stringWithUTF8String:name] lowercaseString];
    if (!lower) return NO;
    if ([lower rangeOfString:@"helper"].location == NSNotFound) return NO;
    return ([lower rangeOfString:@"chrome"].location != NSNotFound) ||
           ([lower rangeOfString:@"chromium"].location != NSNotFound) ||
           ([lower rangeOfString:@"brave"].location != NSNotFound) ||
           ([lower rangeOfString:@"edge"].location != NSNotFound) ||
           ([lower rangeOfString:@"arc"].location != NSNotFound) ||
           ([lower rangeOfString:@"vivaldi"].location != NSNotFound) ||
           ([lower rangeOfString:@"opera"].location != NSNotFound) ||
           ([lower rangeOfString:@"electron"].location != NSNotFound);
}

static BOOL MyIntelNameIsWebKitGPU(const char *name) {
    return name && strstr(name, "WebKit.GPU") != NULL;
}

static BOOL MyIntelArgIsGpuProcessType(NSString *arg) {
    if (!arg) return NO;
    return [arg isEqualToString:@"--type=gpu-process"] ||
           [arg hasPrefix:@"--type=gpu-process="];
}

static BOOL MyIntelGPUMTLDeviceShouldRejectProcess(void) {
    if (MyIntelMtlCircuitOpen())
        return YES;

    NSString *proc = [[NSProcessInfo processInfo] processName];
    /* 5.0.471: iconservicesagent/iconservicesd are ALLOWED again. The old hard
     * reject made MTLCopyAllDevices()==0 for IconServices; on Tahoe's
     * IconRendering/RenderBox there is no CPU fallback, so dynamic icons (e.g.
     * Calendar) failed with TextureIOError Code 6 and rendered blank. The
     * RGhA/RGBA16Float IOSurface path + RenderBox gate (Gate C) now cover icon
     * surfaces. Safety net: the cross-process crash-loop guard below is extended
     * to these two daemons, so a respawn loop re-trips refusal automatically.
     * Dock/QuickLook helpers stay rejected (they do not own icon rasterisation). */
    if (proc && ([proc isEqualToString:@"com.apple.dock.extra"] ||
                 [proc isEqualToString:@"Dock"] ||
                 [proc isEqualToString:@"QuickLookUIService"] ||
                 [proc isEqualToString:@"com.apple.quicklook.ThumbnailsAgent"])) {
        return YES;
    }
    const char *pn_prog = getprogname();
    if (pn_prog && (!strcmp(pn_prog, "com.apple.dock.extra") || !strcmp(pn_prog, "Dock") ||
                    !strcmp(pn_prog, "QuickLookUIService") ||
                    !strcmp(pn_prog, "com.apple.quicklook.ThumbnailsAgent"))) {
        return YES;
    }
    /* 5.0.469: reject background/indexing/media processes that do not need GPU UI
     * and would compete for the 256MB PPGTT/GEM window (especially with WindowServer). */
    if (proc && ([proc isEqualToString:@"Spotlight"] ||
                 [proc isEqualToString:@"mds"] ||
                 [proc isEqualToString:@"mds_stores"] ||
                 [proc isEqualToString:@"corespotlightd"] ||
                 [proc isEqualToString:@"DockHelper"] ||
                 [proc isEqualToString:@"VTDecoderXPCServ"] ||
                 [proc isEqualToString:@"photoanalysisd"] ||
                 [proc isEqualToString:@"mediaanalysisd"] ||
                 [proc isEqualToString:@"WallpaperVideoExtension"])) {
        return YES;
    }
    if (pn_prog && (!strcmp(pn_prog, "Spotlight") || !strcmp(pn_prog, "mds") ||
                    !strcmp(pn_prog, "mds_stores") || !strcmp(pn_prog, "corespotlightd") ||
                    !strcmp(pn_prog, "DockHelper") || !strcmp(pn_prog, "VTDecoderXPCServ") ||
                    !strcmp(pn_prog, "photoanalysisd") || !strcmp(pn_prog, "mediaanalysisd") ||
                    !strcmp(pn_prog, "WallpaperVideoExtension"))) {
        return YES;
    }
    /* Terminal.app currently exercises Metal paths beyond the proven
     * BCS0/CoreDisplay subset and was observed hanging/garbling with RCS0
     * faulted (ESR!=0). Reject honestly so new Terminal windows fall back to
     * the system software path (crisp, no hang). Opt-in for debug only. */
    const char *allowTerm = getenv("MYINTEL_ALLOW_TERMINAL");
    if (!(allowTerm && strcmp(allowTerm, "1") == 0)) {
        if (proc && [proc isEqualToString:@"Terminal"]) return YES;
        if (pn_prog && !strcmp(pn_prog, "Terminal")) return YES;
    }
    /* 6.1.1: reject sandboxed Chromium GPU processes by default.
     * Evidence (2027-01-01 01:16-01:17 crashpad + unified log): the Chrome GPU
     * helper (executable "Google Chrome Helper (Aperitif)", argv
     * "--type=gpu-process") can open MyIntelAccel (XGDR) and receives a Metal
     * device, but the sandbox/MACF denies MyIntelGPUClient:
     *   "IOUC MyIntelGPUClient failed MACF in process pid 661/833/1122/..."
     * The lazy GEM connection then fails (ensureGEMConnection -> IOServiceOpen
     * fails -> _connection=0), every commit returns MTLCommandBufferStatusError
     * "GEM connection unavailable" (domain MyIntelGPU, code -100), and Chrome's
     * Dawn/Graphite-Metal asserts in QueueMTL.mm:215 -> GPU helper crash-loop
     * exactly while WindowServer is recovering, contending for hardware queues.
     * Only the GPU helper (--type=gpu-process) is rejected so Chrome falls back
     * to its software path; renderers and utilities keep the default-allow
     * policy (MYINTEL_NO_BROWSERS still rejects all helpers when set).
     * Opt back in with MYINTEL_ALLOW_BROWSER_GPU=1 or
     * /var/tmp/myintel_allow_browser_gpu. */
    const char *procNameUTF8 = proc ? proc.UTF8String : NULL;
    const BOOL browserHelper = MyIntelNameIsBrowserHelper(procNameUTF8) ||
                               MyIntelNameIsBrowserHelper(pn_prog);
    {
        const char *allowBrowserGpu = getenv("MYINTEL_ALLOW_BROWSER_GPU");
        const BOOL browserGpuOptIn =
            (allowBrowserGpu && strcmp(allowBrowserGpu, "1") == 0) ||
            [[NSFileManager defaultManager] fileExistsAtPath:@"/var/tmp/myintel_allow_browser_gpu"];
        if (browserHelper) {
            for (NSString *arg in [[NSProcessInfo processInfo] arguments]) {
                if (MyIntelArgIsGpuProcessType(arg)) {
                    static BOOL s_loggedBrowserGpuReject = NO;
                    if (!browserGpuOptIn) {
                        if (!s_loggedBrowserGpuReject) {
                            fprintf(stderr,
                                    "[MyIntelGPUMTLDriver] rejecting browser GPU helper (proc=\"%s\" pn=\"%s\" argv=\"%s\" optIn=%s)\n",
                                    procNameUTF8 ? procNameUTF8 : "(nil)",
                                    pn_prog ? pn_prog : "(nil)",
                                    arg.UTF8String ? arg.UTF8String : "(nil)",
                                    browserGpuOptIn ? "1" : "0");
                            s_loggedBrowserGpuReject = YES;
                        }
                        return YES;
                    }
                    if (!s_loggedBrowserGpuReject) {
                        fprintf(stderr,
                                "[MyIntelGPUMTLDriver] allowing browser GPU helper by opt-in (proc=\"%s\" pn=\"%s\" argv=\"%s\" optIn=%s)\n",
                                procNameUTF8 ? procNameUTF8 : "(nil)",
                                pn_prog ? pn_prog : "(nil)",
                                arg.UTF8String ? arg.UTF8String : "(nil)",
                                browserGpuOptIn ? "1" : "0");
                        s_loggedBrowserGpuReject = YES;
                    }
                    /* Opt-in: do not reject; no guard-file writes. */
                    break;
                }
            }
        }
    }
    const char *noBrowsers = getenv("MYINTEL_NO_BROWSERS");
    BOOL explicitlyNoBrowsers = (noBrowsers && strcmp(noBrowsers, "1") == 0) ||
                                [[NSFileManager defaultManager] fileExistsAtPath:@"/var/tmp/myintel_no_browsers"];
    if (explicitlyNoBrowsers) {
        const BOOL webkitGpu = MyIntelNameIsWebKitGPU(procNameUTF8) ||
                               MyIntelNameIsWebKitGPU(pn_prog);
        if (browserHelper || webkitGpu) {
            return YES;
        }
    }
    const char *env = getenv("MYINTEL_MTL");
    if (env && strcmp(env, "0") == 0) return YES;
    NSFileManager *fm = [NSFileManager defaultManager];
    /* Strongest kill switch: blocks every process. */
    if ([fm fileExistsAtPath:@"/Users/Shared/myintel_nomtl"]) return YES;

    const BOOL screenGroup = proc ? MyIntelProcessIsScreenGroup(proc) : NO;

    /* Stage G emergency opt-out: cuts desktop handoff only (screen group);
     * regular apps keep working. The global off switch is myintel_nomtl
     * above. --apps-only trials rely on exactly this scoping. */
    if (screenGroup && [fm fileExistsAtPath:@"/var/tmp/myintel_ws_disable"]) return YES;

    /* Crash-loop guard beats the default-allow: a screen-side process that
     * keeps dying is refused until it proves healthy (see guard above).
     * 5.0.471: iconservicesagent/iconservicesd are newly allowed, so extend the
     * same respawn counter to them (separate per-uid/proc guard file). */
    const BOOL iconGuardGroup = proc && ([proc isEqualToString:@"iconservicesagent"] ||
                                         [proc isEqualToString:@"iconservicesd"]);
    if ((screenGroup || iconGuardGroup) && proc && MyIntelCrossProcessGuard(proc.UTF8String))
        return YES;

    /* Legacy ws_enable doors are kept harmless (old trials still work);
     * they are no longer required. */
    if ([fm fileExistsAtPath:@"/tmp/myintel_ws_enable"]) return NO;
    if ([fm fileExistsAtPath:@"/Users/Shared/myintel_ws_enable"]) return NO;

    /* Stage G default: allow (desktop handoff out of the box). */
    return NO;
}

/* MTLDeviceSPI assertion toggle: Metal debugging is process-global by nature,
 * so a file-scope flag is the honest storage (no per-device semantic exists). */
static BOOL gMyIntelMetalAssertions = NO;
