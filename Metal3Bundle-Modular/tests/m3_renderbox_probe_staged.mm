/*
 * m3_renderbox_probe.mm -- drive RenderBox's RBDevice with our MTLDevice on the
 * command line, draw real frames into an IOSurface-backed texture, and record
 * every selector that is not implemented.
 *
 * Background: a `myaccel_mtl=2` boot crash-looped SecurityAgent inside
 *   RB::Device::command_queue(bool)  <-  RB::Device::preload_resources()
 * The RenderBox binary only exists inside the dyld shared cache, so instead of
 * disassembling it we run it against our device and let the plugin's forwarding
 * net log the exact selector name to /var/tmp/myintel_unknown_sels.log.
 *
 * The risky calls run in a forked child: if RenderBox or Metal crashes, the
 * parent survives and still prints the collected selector list.
 *
 * usage: m3_renderbox_probe [child-budget-ms] [frames]
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <dlfcn.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *kBundlePath = getenv("MYINTEL_STAGED_BUNDLE") ? getenv("MYINTEL_STAGED_BUNDLE") : "./build/MyIntelGPUMTLDriver.bundle";
static const char *kRenderBoxPath = "/System/Library/PrivateFrameworks/RenderBox.framework/RenderBox";
static const char *kUnknownLog = "/var/tmp/myintel_unknown_sels.log";

/* ── hardware counters ────────────────────────────────────────────────────── */
static uint64_t ioreg_counter(CFStringRef key) {
    io_registry_entry_t svc =
        IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("MyIntelGPU"));
    if (!svc)
        return 0;
    CFTypeRef v = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    uint64_t n = 0;
    if (v) {
        if (CFGetTypeID(v) == CFNumberGetTypeID())
            CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &n);
        else if (CFGetTypeID(v) == CFBooleanGetTypeID())
            n = CFBooleanGetValue((CFBooleanRef)v) ? 1 : 0;
        CFRelease(v);
    }
    return n;
}

static io_connect_t mmio_open(void) {
    io_service_t svc =
        IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("MyIntelGPU"));
    if (!svc)
        return 0;
    io_connect_t c = 0;
    IOServiceOpen(svc, mach_task_self(), 0, &c);
    IOObjectRelease(svc);
    return c;
}

static uint32_t mmio_read(io_connect_t c, uint32_t reg) {
    if (!c)
        return 0;
    uint64_t in[1] = { reg }, out[1] = { 0 };
    uint32_t n = 1;
    if (IOConnectCallScalarMethod(c, 6 /* ReadMMIO */, in, 1, out, &n) != KERN_SUCCESS)
        return 0xFFFFFFFF;
    return (uint32_t)out[0];
}

struct snapshot {
    uint64_t bcsSubmitted, bcsCompleted, bcsPending;
    uint32_t rcsHead, rcsTail, rcsEsr;
};

static void snap_take(struct snapshot *s, io_connect_t conn) {
    s->bcsSubmitted = ioreg_counter(CFSTR("BCS0Submitted"));
    s->bcsCompleted = ioreg_counter(CFSTR("BCS0Completed"));
    s->bcsPending = ioreg_counter(CFSTR("BCS0Pending"));
    s->rcsTail = mmio_read(conn, 0x2030);
    s->rcsHead = mmio_read(conn, 0x2034);
    s->rcsEsr = mmio_read(conn, 0x20B8);
}

static void snap_print(const char *tag, const struct snapshot *s) {
    printf("[probe] %-10s BCS0 sub=%llu comp=%llu pend=%llu | RCS0 HEAD=0x%08X TAIL=0x%08X ESR=0x%08X\n",
           tag, (unsigned long long)s->bcsSubmitted, (unsigned long long)s->bcsCompleted,
           (unsigned long long)s->bcsPending, s->rcsHead, s->rcsTail, s->rcsEsr);
}

/* ── Stage G1 precondition checks ───────────────────────────────────────────
 * The three diagnostic crash classes from desktop daemons:
 *  1. RB::Device::depth_stencil_state — nil MTLDepthStencilState
 *  2. RB::Device::make_index_buffer  — nil MTLBuffer / NULL contents
 *  3. MPSNeuralNetwork memmove       — NULL/private contents + 0 metrics
 * Every check must PASS; any FAIL makes the child exit non-zero. */
static int g1_pass = 0, g1_fail = 0;
static void g1_check(BOOL ok, const char *what) {
    if (ok) { g1_pass++; printf("[G1] PASS %s\n", what); }
    else    { g1_fail++; printf("[G1] FAIL %s\n", what); }
    fflush(stdout);
}

static int g1_precondition_checks(id devRaw) {
    id<MTLDevice> dev = (id<MTLDevice>)devRaw;
    @try {
        /* 1a. populated depth/stencil descriptor */
        MTLDepthStencilDescriptor *dsc = [[MTLDepthStencilDescriptor alloc] init];
        dsc.label = @"G1DepthStencil";
        dsc.depthCompareFunction = MTLCompareFunctionLess;
        dsc.depthWriteEnabled = YES;
        MTLStencilDescriptor *st = [[MTLStencilDescriptor alloc] init];
        st.stencilCompareFunction = MTLCompareFunctionAlways;
        st.writeMask = 0xFF;
        dsc.frontFaceStencil = st;
        dsc.backFaceStencil = st;
        id<MTLDepthStencilState> ds = [dev newDepthStencilStateWithDescriptor:dsc];
        g1_check(ds != nil, "depthStencil(populated) non-nil");
        g1_check(ds.device == devRaw, "depthStencil(populated).device == self");
        g1_check(ds.label && [ds.label isKindOfClass:[NSString class]] && ds.label.length > 0,
                 "depthStencil(populated).label valid string");
        printf("[G1] depthStencil label=%s device=%s\n",
               ds.label.UTF8String ?: "(nil)",
               ds.device == devRaw ? "self" : "OTHER");
        /* 1b. nil descriptor must still yield a valid state */
        id<MTLDepthStencilState> dsNil = [dev newDepthStencilStateWithDescriptor:nil];
        g1_check(dsNil != nil, "depthStencil(nil) non-nil");
        g1_check(dsNil.device == devRaw, "depthStencil(nil).device == self");
        g1_check(dsNil.label && dsNil.label.length > 0, "depthStencil(nil).label valid string");
        /* 1c. label is settable */
        [(id)ds setLabel:@"G1CustomDepth"];
        g1_check([ds.label isEqualToString:@"G1CustomDepth"], "depthStencil.label settable");

        /* 1d. Stage G2 sampler state (populated + nil descriptor, device/label/gpuResourceID) */
        MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
        sd.label = @"G2Sampler";
        sd.minFilter = MTLSamplerMinMagFilterLinear;
        sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.lodMinClamp = 0.0f;
        sd.lodMaxClamp = 8.0f;
        sd.normalizedCoordinates = YES;
        id<MTLSamplerState> ss = [dev newSamplerStateWithDescriptor:sd];
        g1_check(ss != nil, "sampler(populated) non-nil");
        g1_check(ss && ss.device == devRaw, "sampler(populated).device == self");
        g1_check(ss && ss.label && [ss.label isKindOfClass:[NSString class]] && ss.label.length > 0,
                 "sampler(populated).label valid string");
        g1_check(ss && ss.gpuResourceID._impl != 0, "sampler(populated).gpuResourceID non-zero");
        printf("[G2] sampler label=%s device=%s gpuResourceID=0x%llx\n",
               ss.label.UTF8String ?: "(nil)",
               ss && ss.device == devRaw ? "self" : "OTHER",
               ss ? (unsigned long long)ss.gpuResourceID._impl : 0ULL);
        id<MTLSamplerState> ssNil = [dev newSamplerStateWithDescriptor:nil];
        g1_check(ssNil != nil, "sampler(nil) non-nil");
        g1_check(ssNil && ssNil.device == devRaw, "sampler(nil).device == self");
        g1_check(ssNil && ssNil.label && ssNil.label.length > 0, "sampler(nil).label valid string");
        g1_check(ssNil && ssNil.gpuResourceID._impl != 0, "sampler(nil).gpuResourceID non-zero");
        [(id)ss setLabel:@"G2CustomSampler"];
        g1_check(ss && [ss.label isEqualToString:@"G2CustomSampler"], "sampler.label settable");

        /* 2. buffers: every storage/cache/hazard combo, never nil/NULL */
        struct { MTLResourceOptions opt; const char *name; MTLStorageMode mode; } cases[] = {
            { MTLResourceStorageModePrivate, "Private", MTLStorageModePrivate },
            { MTLResourceStorageModeManaged, "Managed", MTLStorageModeManaged },
            { MTLResourceStorageModeShared, "Shared", MTLStorageModeShared },
            { (MTLResourceOptions)(MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined |
                                   MTLResourceHazardTrackingModeUntracked),
              "Shared|WriteCombined|Untracked", MTLStorageModeShared },
            { (MTLResourceOptions)(MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked),
              "Private|Untracked", MTLStorageModePrivate },
        };
        for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            char what[128];
            id<MTLBuffer> b = [dev newBufferWithLength:64 options:cases[i].opt];
            snprintf(what, sizeof(what), "buffer[%s] non-nil", cases[i].name);
            g1_check(b != nil, what);
            snprintf(what, sizeof(what), "buffer[%s] contents non-NULL", cases[i].name);
            g1_check(b && [b contents] != NULL, what);
            snprintf(what, sizeof(what), "buffer[%s] length>=64 + storageMode", cases[i].name);
            g1_check(b && [b length] >= 64 && [b storageMode] == cases[i].mode, what);
            if (b && [b contents]) {
                uint8_t *p = (uint8_t *)[b contents];
                p[0] = 0xAB; p[63] = 0xCD;
                snprintf(what, sizeof(what), "buffer[%s] writable readback", cases[i].name);
                g1_check(p[0] == 0xAB && p[63] == 0xCD, what);
                [b didModifyRange:NSMakeRange(0, 64)];
                [b didModifyRange:NSMakeRange(999999, 9999)]; /* clamped, must not fault */
                snprintf(what, sizeof(what), "buffer[%s] didModifyRange safe", cases[i].name);
                g1_check(YES, what);
            }
        }
        /* 2b. zero length rounds up to a full page */
        id<MTLBuffer> b0 = [dev newBufferWithLength:0 options:MTLResourceStorageModePrivate];
        g1_check(b0 != nil && [b0 contents] != NULL, "buffer[len=0] non-nil + contents");
        g1_check(b0 && [b0 length] >= 4096, "buffer[len=0] length >= 4096");
        if (b0 && [b0 contents]) {
            ((uint8_t *)[b0 contents])[[b0 length] - 1] = 0x7E;
            g1_check(((uint8_t *)[b0 contents])[[b0 length] - 1] == 0x7E,
                     "buffer[len=0] last byte writable");
        }
        /* 2c. newBufferWithBytes copies initial bytes (Private + Managed) */
        uint8_t payload[32];
        for (unsigned i = 0; i < sizeof(payload); i++) payload[i] = (uint8_t)(i * 7 + 1);
        id<MTLBuffer> bb = [dev newBufferWithBytes:payload length:sizeof(payload)
                                           options:MTLResourceStorageModePrivate];
        g1_check(bb != nil && [bb contents] != NULL &&
                 memcmp([bb contents], payload, sizeof(payload)) == 0,
                 "bufferWithBytes(Private) bytes copied");
        id<MTLBuffer> bm = [dev newBufferWithBytes:payload length:sizeof(payload)
                                           options:MTLResourceStorageModeManaged];
        g1_check(bm != nil && [bm contents] != NULL &&
                 memcmp([bm contents], payload, sizeof(payload)) == 0,
                 "bufferWithBytes(Managed) bytes copied");
        /* 2d. NoCopy wraps the caller pointer and runs its deallocator */
        void *heap = malloc(128);
        memset(heap, 0x5A, 128);
        __block BOOL freed = NO;
        @autoreleasepool {
            id<MTLBuffer> nc = [dev newBufferWithBytesNoCopy:heap length:128
                                                      options:MTLResourceStorageModeShared
                                                 deallocator:^(void *p, NSUInteger l) {
                                                     if (p == heap && l == 128) freed = YES;
                                                     free(p);
                                                 }];
            g1_check(nc != nil && [nc contents] == heap, "bufferNoCopy wraps pointer");
        } /* inner scope: ARC releases nc deterministically here */
        g1_check(freed, "bufferNoCopy deallocator ran on release");
        /* 2e. NoCopy with nil pointer still yields a valid buffer */
        id<MTLBuffer> nn = [dev newBufferWithBytesNoCopy:NULL length:0
                                                  options:MTLResourceStorageModePrivate
                                             deallocator:nil];
        g1_check(nn != nil && [nn contents] != NULL && [nn length] >= 4096,
                 "bufferNoCopy(nil,0) valid page buffer");

        /* 3. pipeline threadgroup metrics (MPS divide-by-zero guard) */
        id<MTLLibrary> lib = [dev newDefaultLibrary];
        /* Driver contract: fallback library only vends function names verifiably
         * present in CoreDisplay default.metallib (never invents names). Pick a
         * real kernel-like name from [lib functionNames] for the compute-pipeline
         * metric smoke instead of demanding a synthetic name. */
        NSString *kname = @"g1_kernel";
        NSArray<NSString *> *avail = [lib functionNames];
        if (avail.count > 0 && ![avail containsObject:kname]) {
            kname = avail.firstObject;
            for (NSString *cand in avail) {
                if ([cand rangeOfString:@"kernel" options:NSCaseInsensitiveSearch].location != NSNotFound ||
                    [cand rangeOfString:@"comp" options:NSCaseInsensitiveSearch].location != NSNotFound) {
                    kname = cand;
                    break;
                }
            }
        }
        printf("[G1] compute smoke using real library function: %s\n", kname.UTF8String ?: "(null)");
        id<MTLFunction> fn = [lib newFunctionWithName:kname];
        NSError *err = nil;
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
        g1_check(cps != nil, "computePipeline non-nil");
        g1_check(cps && cps.device == devRaw, "computePipeline.device == self");
        g1_check(cps && [cps maxTotalThreadsPerThreadgroup] >= 256,
                 "computePipeline.maxTotalThreadsPerThreadgroup >= 256");
        g1_check(cps && [cps threadExecutionWidth] == 32, "computePipeline.threadExecutionWidth == 32");
        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = [lib newFunctionWithName:@"fixed_vert_lph_spc"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fixed_frag_lph_cph"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> rps = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        g1_check(rps != nil, "renderPipeline non-nil");
        g1_check(rps && [rps maxTotalThreadsPerThreadgroup] >= 256,
                 "renderPipeline.maxTotalThreadsPerThreadgroup >= 256");

        /* 4. purge safety (iconservicesagent crash): must not SIGSEGV on our [super init] device */
        @try {
            if ([devRaw respondsToSelector:@selector(_purgeDevice)]) {
                ((void (*)(id, SEL))objc_msgSend)(devRaw, @selector(_purgeDevice));
                g1_check(YES, "_purgeDevice no-crash");
            } else {
                printf("[G1] SKIP _purgeDevice (selector missing)\n");
            }
        } @catch (NSException *e) {
            printf("[G1] FAIL _purgeDevice exception %s: %s\n",
                   e.name.UTF8String ?: "?", e.reason.UTF8String ?: "?");
            g1_check(NO, "_purgeDevice no-crash");
        }
        Class rbDev = NSClassFromString(@"RBDevice");
        if (rbDev && [rbDev respondsToSelector:@selector(purgeResources)]) {
            @try {
                ((void (*)(id, SEL))objc_msgSend)((id)rbDev, @selector(purgeResources));
                g1_check(YES, "RBDevice.purgeResources no-crash");
            } @catch (NSException *e) {
                printf("[G1] FAIL RBDevice.purgeResources exception %s: %s\n",
                       e.name.UTF8String ?: "?", e.reason.UTF8String ?: "?");
                g1_check(NO, "RBDevice.purgeResources no-crash");
            }
        } else {
            printf("[G1] SKIP RBDevice.purgeResources (RBDevice not loaded)\n");
        }
    } @catch (NSException *e) {
        printf("[G1] FAIL exception %s: %s\n", e.name.UTF8String, e.reason.UTF8String);
        fflush(stdout);
        return 21;
    }
    printf("[G1] summary pass=%d fail=%d\n", g1_pass, g1_fail);
    fflush(stdout);
    return g1_fail ? 20 : 0;
}

/* ── draw real frames into an IOSurface-backed texture ────────────────────── */
static int drive_frames(id dev, unsigned frames) {
    NSDictionary *props = @{
        (id)kIOSurfaceWidth : @(64),
        (id)kIOSurfaceHeight : @(64),
        (id)kIOSurfaceBytesPerElement : @(4),
        (id)kIOSurfacePixelFormat : @(0x42475241), /* 'BGRA' */
    };
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    printf("[child] IOSurface: %s (%ux%u)\n", surf ? "OK" : "FAILED",
           surf ? IOSurfaceGetWidth(surf) : 0, surf ? IOSurfaceGetHeight(surf) : 0);
    if (!surf)
        return 10;

    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:64
                                                          height:64
                                                       mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
    printf("[child] texture from IOSurface: %s\n", tex ? "OK" : "nil");
    if (!tex) {
        CFRelease(surf);
        return 11;
    }

    id<MTLBuffer> scratch = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [dev newCommandQueue];
    printf("[child] queue: %s  scratch buffer: %s\n", queue ? "OK" : "nil", scratch ? "OK" : "nil");
    if (!queue) {
        CFRelease(surf);
        return 12;
    }

    for (unsigned f = 0; f < frames; f++) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        if (!cb) {
            printf("[child] frame %u: commandBuffer = nil\n", f);
            CFRelease(surf);
            return 13;
        }

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = tex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor =
            MTLClearColorMake(0.1 * (f + 1), 0.5, 0.9, 1.0);

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        printf("[child] frame %u: render encoder %s\n", f, enc ? "OK" : "nil");
        if (enc) {
            /* Stage G1 encoder depth/stencil setters (must never error). */
            MTLDepthStencilDescriptor *dsc = [[MTLDepthStencilDescriptor alloc] init];
            dsc.label = @"G1FrameDepth";
            dsc.depthCompareFunction = MTLCompareFunctionLessEqual;
            dsc.depthWriteEnabled = YES;
            id<MTLDepthStencilState> ds = [dev newDepthStencilStateWithDescriptor:dsc];
            if (!ds) {
                printf("[G1] FAIL frame %u depthStencil state nil\n", f);
                [enc endEncoding];
                CFRelease(surf);
                return 14;
            }
            [enc setDepthStencilState:ds];
            [enc setDepthStencilState:nil];
            [enc setDepthStencilState:ds];
            [enc setStencilReferenceValue:7];
            [enc setStencilFrontReferenceValue:3 backReferenceValue:5];
            [enc setDepthBias:0.001 slopeScale:1.0 clamp:0.01];
            printf("[G1] frame %u encoder depth/stencil setters OK\n", f);
            /* Stage G2 encoder sampler setters (must never error). */
            MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
            sd.label = @"G2FrameSampler";
            id<MTLSamplerState> ss = [dev newSamplerStateWithDescriptor:sd];
            if (!ss || ss.device != dev || ss.gpuResourceID._impl == 0) {
                printf("[G2] FAIL frame %u sampler state invalid\n", f);
                [enc endEncoding];
                CFRelease(surf);
                return 15;
            }
            [enc setVertexSamplerState:ss atIndex:0];
            [enc setVertexSamplerState:nil atIndex:0];
            [enc setVertexSamplerState:ss atIndex:0];
            [enc setVertexSamplerState:ss lodMinClamp:0.0f lodMaxClamp:4.0f atIndex:1];
            [enc setFragmentSamplerState:ss atIndex:0];
            [enc setFragmentSamplerState:nil atIndex:0];
            [enc setFragmentSamplerState:ss atIndex:0];
            [enc setFragmentSamplerState:ss lodMinClamp:0.0f lodMaxClamp:4.0f atIndex:1];
            printf("[G2] frame %u encoder sampler setters OK\n", f);
            [enc endEncoding];
        }

        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        if (blit && scratch) {
            [blit fillBuffer:scratch range:NSMakeRange(0, 4096) value:0x40 + f];
            [blit endEncoding];
            printf("[child] frame %u: blit fill enqueued (BCS work)\n", f);
        }

        [cb commit];
        [cb waitUntilCompleted];
        printf("[child] frame %u: status=%ld\n", f, (long)[cb status]);
    }

    uint32_t px = 0;
    [tex getBytes:&px bytesPerRow:4 * 64 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    printf("[child] pixel[0,0] = 0x%08X\n", px);

    CFRelease(surf);
    return 0;
}

/* ── selector discovery ──────────────────────────────────────────────────── */
static BOOL selector_takesOneObject(id target, SEL sel) {
    NSMethodSignature *sig = [target methodSignatureForSelector:sel];
    if (!sig || sig.numberOfArguments != 3)
        return NO;
    const char *argType = [sig getArgumentTypeAtIndex:2];
    if (argType[0] != '@' && argType[0] != '#')
        return NO;
    return sig.methodReturnType[0] == '@' || sig.methodReturnType[0] == 'v';
}

static void list_candidates(Class cls) {
    printf("[probe] %s\n", class_getName(cls));
    unsigned n = 0;
    Method *ms = class_copyMethodList(object_getClass(cls), &n);
    printf("        class methods: %u\n", n);
    for (unsigned i = 0; i < n; i++) {
        const char *nm = sel_getName(method_getName(ms[i]));
        if (strstr(nm, "evice") || strstr(nm, "GPU") || strstr(nm, "shared"))
            printf("          +%s %s\n", nm, method_getTypeEncoding(ms[i]));
    }
    free(ms);
}

static unsigned try_candidates(id target, id dev, const char *want) {
    unsigned called = 0, n = 0;
    Method *ms = class_copyMethodList(object_getClass(target), &n);
    for (unsigned i = 0; i < n; i++) {
        SEL sel = method_getName(ms[i]);
        const char *nm = sel_getName(sel);
        if (!strstr(nm, want) || !selector_takesOneObject(target, sel))
            continue;
        NSMethodSignature *sig = [target methodSignatureForSelector:sel];
        NSInvocation *inv = [NSInvocation invocationWithMethodSignature:sig];
        [inv setTarget:target];
        [inv setSelector:sel];
        id arg = dev;
        [inv setArgument:&arg atIndex:2];
        @try {
            [inv invoke];
            if (sig.methodReturnType[0] == '@') {
                __unsafe_unretained id ret = nil;
                [inv getReturnValue:&ret];
                printf("[probe] +%s -> %s\n", nm,
                       ret ? class_getName(object_getClass(ret)) : "nil");
            } else {
                printf("[probe] +%s -> invoked (void)\n", nm);
            }
            called++;
        } @catch (NSException *e) {
            printf("[probe] +%s -> EXCEPTION %s: %s\n", nm, e.name.UTF8String,
                   e.reason.UTF8String);
        }
    }
    free(ms);
    return called;
}

static unsigned try_instance_zero_arg(id obj, const char *want) {
    unsigned called = 0, n = 0;
    Method *ms = class_copyMethodList(object_getClass(obj), &n);
    NSMutableArray<NSString *> *names = [NSMutableArray array];
    for (unsigned i = 0; i < n; i++) {
        SEL sel = method_getName(ms[i]);
        const char *nm = sel_getName(sel);
        if (!strstr(nm, want))
            continue;
        NSMethodSignature *sig = [obj methodSignatureForSelector:sel];
        if (!sig || sig.numberOfArguments != 2)
            continue;
        char ret = sig.methodReturnType[0];
        if (ret != '@' && ret != 'v' && ret != 'Q' && ret != 'B' && ret != 'I')
            continue;
        [names addObject:@(nm)];
    }
    free(ms);
    for (NSString *name in [names sortedArrayUsingSelector:@selector(compare:)]) {
        SEL sel = NSSelectorFromString(name);
        printf("[probe] --> -%s\n", name.UTF8String);
        fflush(stdout);
        @try {
            [obj performSelector:sel];
            printf("[probe] <-- -%s OK\n", name.UTF8String);
        } @catch (NSException *e) {
            printf("[probe] <-- -%s EXCEPTION %s: %s\n", name.UTF8String, e.name.UTF8String,
                   e.reason.UTF8String);
        }
        fflush(stdout);
        called++;
    }
    return called;
}

/* ── child ──────────────────────────────────────────────────────────────── */
static int child_run(unsigned frames) {
    void *rb = dlopen(kRenderBoxPath, RTLD_NOW);
    printf("[child] RenderBox: %s\n", rb ? "loaded" : dlerror());

    NSBundle *b = [NSBundle bundleWithPath:@(kBundlePath)];
    NSError *err = nil;
    if (!b || ![b loadAndReturnError:&err]) {
        printf("[child] plugin bundle load FAILED: %s\n", err.description.UTF8String);
        return 2;
    }
    printf("[child] plugin bundle loaded\n");

    Class devCls = nil;
    {
        NSString *wantImg = [[b executablePath] stringByResolvingSymlinksInPath];
        unsigned int ncls = 0;
        Class *clist = objc_copyClassList(&ncls);
        for (unsigned int ci = 0; ci < ncls; ci++) {
            if (!clist[ci] || strcmp(class_getName(clist[ci]), "MyIntelGPUMTLDevice") != 0) continue;
            const char *img = class_getImageName(clist[ci]);
            if (!img) continue;
            NSString *ip = [[NSString stringWithUTF8String:img] stringByResolvingSymlinksInPath];
            if ([ip isEqualToString:wantImg]) { devCls = clist[ci]; break; }
        }
        if (clist) free(clist);
        if (devCls)
            printf("[child] devCls bound to staged image: %s\n", class_getImageName(devCls));
    }
    if (!devCls)
        return 2;
    id dev = [devCls performSelector:sel_registerName("createDevice")];
    printf("[child] createDevice -> %s\n",
           dev ? class_getName(object_getClass(dev)) : "nil");
    if (!dev)
        return 3;

    io_connect_t conn = mmio_open();
    struct snapshot before, after;
    snap_take(&before, conn);
    snap_print("before", &before);

    int g1rc = g1_precondition_checks(dev);
    int rc = drive_frames(dev, frames);
    if (rc == 0)
        rc = g1rc;

    /* RenderBox side: preload_resources()/command_queue(bool) */
    Class rbDev = NSClassFromString(@"RBDevice");
    if (rbDev) {
        list_candidates(rbDev);
        unsigned called = try_candidates((id)rbDev, dev, "evice");
        id inst = [rbDev performSelector:sel_registerName("sharedDevice:") withObject:dev];
        printf("[child] RBDevice instance: %s\n",
               inst ? class_getName(object_getClass(inst)) : "nil");
        if (inst) {
            const char *keys[] = { "queue", "command", "preload", "render", "context",
                                   "display", "layer", "frame", "prepare", "resource" };
            for (unsigned k = 0; k < sizeof(keys) / sizeof(keys[0]); k++)
                called += try_instance_zero_arg(inst, keys[k]);
        }
        printf("[child] RenderBox entry points invoked: %u\n", called);
    }

    snap_take(&after, conn);
    snap_print("after", &after);
    printf("[probe] DELTA BCS0 sub=%lld comp=%lld | RCS0 HEAD %d TAIL %d\n",
           (long long)(after.bcsSubmitted - before.bcsSubmitted),
           (long long)(after.bcsCompleted - before.bcsCompleted),
           (int)(after.rcsHead - before.rcsHead), (int)(after.rcsTail - before.rcsTail));
    printf("[probe] RCS0 ESR after = 0x%08X %s\n", after.rcsEsr,
           after.rcsEsr == 0 ? "(clean)" : "(ERROR!)");

    if (conn)
        IOServiceClose(conn);
    return rc;
}

/* ── parent ─────────────────────────────────────────────────────────────── */
static void dump_unknown_log(void) {
    printf("\n[parent] %s:\n", kUnknownLog);
    NSString *text = [NSString stringWithContentsOfFile:@(kUnknownLog)
                                               encoding:NSUTF8StringEncoding
                                                  error:NULL];
    if (text.length == 0) {
        printf("         (empty -- no unknown selector was sent)\n");
        return;
    }
    NSMutableSet<NSString *> *uniq = [NSMutableSet set];
    for (NSString *line in [text componentsSeparatedByString:@"\n"])
        if (line.length)
            [uniq addObject:line];
    for (NSString *line in [[uniq allObjects] sortedArrayUsingSelector:@selector(compare:)])
        printf("         %s\n", line.UTF8String);
    printf("         unique unknown selectors: %lu\n", (unsigned long)uniq.count);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        int budgetMs = (argc > 1) ? atoi(argv[1]) : 30000;
        unsigned frames = (argc > 2) ? (unsigned)atoi(argv[2]) : 3;
        if (budgetMs <= 0)
            budgetMs = 30000;
        if (frames == 0)
            frames = 3;

        FILE *f = fopen(kUnknownLog, "w");
        if (f)
            fclose(f);

        fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) {
            int rc = child_run(frames);
            fflush(stdout);
            _exit(rc);
        }
        if (pid < 0)
            return 1;

        int status = 0, waited = 0;
        bool reaped = false;
        while (waited < budgetMs) {
            if (waitpid(pid, &status, WNOHANG) == pid) {
                reaped = true;
                break;
            }
            usleep(100 * 1000);
            waited += 100;
        }
        if (!reaped) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            printf("\n[parent] child TIMEOUT after %d ms -> killed\n", budgetMs);
        } else if (WIFSIGNALED(status)) {
            printf("\n[parent] child CRASHED: signal %d (%s)\n", WTERMSIG(status),
                   strsignal(WTERMSIG(status)));
        } else {
            printf("\n[parent] child exited %d\n", WEXITSTATUS(status));
        }

        dump_unknown_log();
        if (reaped && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            printf("\n[parent] STAGED RENDERBOX GATE: PASS\n");
            return 0;
        }
        printf("\n[parent] STAGED RENDERBOX GATE: FAIL\n");
        return 1;
    }
}
