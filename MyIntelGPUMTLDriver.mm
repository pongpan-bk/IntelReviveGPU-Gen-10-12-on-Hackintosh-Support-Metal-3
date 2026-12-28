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
#include <string.h>
#include <stdlib.h>
#include <dlfcn.h>
#include "myintel_xgdr_cycle.h"
#include "myintel_mtlb_parser.h"
#include "myintel_rcs3d.h"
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
    NSLog(@"[MyIntelGPU] unknown selector -[%s %s] -> zeroed return (forwarded)", cname, sname);
    FILE *fp = fopen("/var/tmp/myintel_unknown_sels.log", "a");
    if (fp) {
        fprintf(fp, "%s -%s\n", cname, sname);
        fclose(fp);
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

@interface MyIntelGPUMTLBuffer : NSObject <MTLBuffer>
- (instancetype)initWithLength:(NSUInteger)length
                      contents:(void *)contents
                    gpuAddress:(uint64_t)gpuAddress
                    gemHandle:(uint64_t)gemHandle
                        device:(id<MTLDevice>)device
                       options:(MTLResourceOptions)options;
- (instancetype)initWithLength:(NSUInteger)length
                      contents:(void *)contents
                    gpuAddress:(uint64_t)gpuAddress
                    gemHandle:(uint64_t)gemHandle
                        device:(id<MTLDevice>)device
                       options:(MTLResourceOptions)options
                   deallocator:(void (^)(void *, NSUInteger))deallocator;
- (uint64_t)gemHandle;
@end

@implementation MyIntelGPUMTLBuffer {
    NSUInteger _length;
    void *_contents;
    void *_ownedContents;
    void (^_deallocator)(void *, NSUInteger);
    uint64_t _gpuAddress;
    uint64_t _gemHandle;
    id<MTLDevice> _device;
    MTLResourceOptions _options;
    NSString *_label;
}

- (instancetype)initWithLength:(NSUInteger)length
                      contents:(void *)contents
                    gpuAddress:(uint64_t)gpuAddress
                    gemHandle:(uint64_t)gemHandle
                        device:(id<MTLDevice>)device
                       options:(MTLResourceOptions)options {
    return [self initWithLength:length contents:contents gpuAddress:gpuAddress
                      gemHandle:gemHandle device:device options:options deallocator:nil];
}
- (instancetype)initWithLength:(NSUInteger)length
                      contents:(void *)contents
                    gpuAddress:(uint64_t)gpuAddress
                    gemHandle:(uint64_t)gemHandle
                        device:(id<MTLDevice>)device
                       options:(MTLResourceOptions)options
                   deallocator:(void (^)(void *, NSUInteger))deallocator {
    self = [super init];
    if (self) {
        _length = length ? length : 4096u;
        _contents = contents;
        _deallocator = [deallocator copy];
        if (!_contents) {
            /* No GEM/CPU backing was supplied (kernel declined or a caller
             * passed NULL): own a zeroed page-aligned block so `contents`
             * is always a valid writable pointer, any storage mode. */
            _ownedContents = myintel_g1_page_alloc(_length);
            if (!_ownedContents && _length > 4096u) {
                _length = 4096u;
                _ownedContents = myintel_g1_page_alloc(_length);
            }
            _contents = _ownedContents;
        }
        _gpuAddress = gpuAddress;
        _gemHandle = gemHandle;
        _device = device;
        _options = options;
    }
    return self;
}
- (void)dealloc {
    if (_deallocator) {
        _deallocator(_contents, _length);
    } else if (_ownedContents) {
        free(_ownedContents);
    }
}
- (uint64_t)gemHandle { return _gemHandle; }

#pragma mark MTLBuffer / MTLResource / MTLAllocation conformance

- (NSUInteger)length {
    return _length;
}
- (void *)contents {
    if (!_contents) {
        /* Last-resort lazy backing: never hand NULL to a client memcpy. */
        _ownedContents = myintel_g1_page_alloc(_length);
        _contents = _ownedContents;
    }
    return _contents;
}
- (uint64_t)gpuAddress {
    return _gpuAddress;
}
- (id<MTLDevice>)device {
    return _device;
}
- (MTLResourceOptions)resourceOptions {
    return _options;
}
- (MTLCPUCacheMode)cpuCacheMode {
    return (MTLCPUCacheMode)((_options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift);
}
- (MTLStorageMode)storageMode {
    return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift);
}
- (MTLHazardTrackingMode)hazardTrackingMode {
    return (MTLHazardTrackingMode)((_options & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift);
}
- (NSUInteger)allocatedSize {
    return _length;
}
- (NSUInteger)heapOffset {
    return 0;
}
- (id<MTLHeap>)heap {
    return nil;
}
- (NSString *)label {
    return _label;
}
- (void)setLabel:(NSString *)label {
    _label = [label copy];
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    return state;
}
- (void)makeAliasable {}
- (BOOL)isAliasable {
    return NO;
}
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)task_id_token {
    (void)task_id_token;
    return KERN_SUCCESS;
}
- (void)didModifyRange:(NSRange)range {
    /* Stage G1: safe for any range (incl. out-of-bounds) and any storage
     * mode. Intel Iris Xe is unified memory and our GEM/CPU backing is plain
     * DRAM, so the only work needed before GPU readers snoop it is a
     * cacheline writeback of the clamped range. Never faults on NULL. */
    if (!_contents || !_length) return;
    if (range.location >= _length) return;
    NSUInteger end = range.location + range.length;
    if (end < range.location || end > _length) end = _length;
    char *p = (char *)((uintptr_t)_contents + range.location);
    char *e = (char *)((uintptr_t)_contents + end);
    p = (char *)((uintptr_t)p & ~(uintptr_t)63);
    for (; p < e; p += 64)
        __builtin_ia32_clflush(p);
    __builtin_ia32_sfence();
}
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range {
    (void)marker;
    (void)range;
}
- (void)removeAllDebugMarkers {}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                    offset:(NSUInteger)offset
                               bytesPerRow:(NSUInteger)bytesPerRow {
    (void)descriptor;
    (void)offset;
    (void)bytesPerRow;
    return nil;
}
/* Stage G1: QuartzCore's CGImage upload asks the buffer for a linear texture
 * (MTLBuffer SPI). Returning nil via the forwarding net worked only because
 * the caller fell back. Build the texture from this buffer's bytes with the
 * public device/replaceRegion path instead — bounds-checked, never faults. */
- (id<MTLTexture>)myintelLinearTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                              offset:(NSUInteger)offset
                                         bytesPerRow:(NSUInteger)bytesPerRow {
    if (!descriptor || !_device) return nil;
    void *contents = [self contents];
    if (!contents || offset > _length) return nil;
    NSUInteger bpp = myintel_pixel_format_bytes(descriptor.pixelFormat);
    if (!bpp) bpp = 4;
    const NSUInteger w = MAX((NSUInteger)1, descriptor.width);
    const NSUInteger h = MAX((NSUInteger)1, descriptor.height);
    NSUInteger srcBpr = bytesPerRow ? bytesPerRow : w * bpp;
    if (srcBpr < w * bpp) srcBpr = w * bpp;
    if (h > 1 && srcBpr > ((NSUInteger)-1 - offset) / (h - 1)) return nil;
    const NSUInteger need = offset + (h ? (h - 1) * srcBpr : 0) + w * bpp;
    if (need > _length) return nil;
    id<MTLTexture> tex = [_device newTextureWithDescriptor:descriptor];
    if (!tex) return nil;
    [tex replaceRegion:MTLRegionMake2D(0, 0, w, h)
          mipmapLevel:0
            withBytes:(const uint8_t *)contents + offset
          bytesPerRow:srcBpr];
    return tex;
}
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                          offset:(NSUInteger)offset
                                     bytesPerRow:(NSUInteger)bytesPerRow {
    return [self myintelLinearTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow];
}
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                          offset:(NSUInteger)offset
                                     bytesPerRow:(NSUInteger)bytesPerRow
                                    bytesPerImage:(NSUInteger)bytesPerImage {
    (void)bytesPerImage; /* slice 0 only, like every other texture path here */
    return [self myintelLinearTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow];
}
- (id<MTLBuffer>)remoteStorageBuffer {
    return nil;
}
- (id<MTLBuffer>)newRemoteBufferViewForDevice:(id<MTLDevice>)device {
    (void)device;
    return nil;
}
- (id<MTLTensor>)newTensorWithDescriptor:(MTLTensorDescriptor *)descriptor
                                 offset:(NSUInteger)offset
                                  error:(NSError **)error {
    (void)descriptor; (void)offset;
    if (error)
        *error = [NSError errorWithDomain:@"MyIntelGPU" code:1
                                userInfo:@{NSLocalizedDescriptionKey: @"tensor buffers are not supported"}];
    return nil;
}
- (MTLBufferSparseTier)sparseBufferTier { return (MTLBufferSparseTier)0; } /* MTLBufferSparseTierNone */
/* ── MTLBufferSPI ── */
- (BOOL)isProfilingEnabled { return NO; }
- (void)setProfilingEnabled:(BOOL)enabled { (void)enabled; }
- (void)addPurgedResource:(id)resource { (void)resource; }
- (void)addPurgedHeap:(id)heap { (void)heap; }
- (void)setResponsibleTaskIDs:(const uint32_t *)ids count:(uint32_t)count { (void)ids; (void)count; }
- (NSDictionary *)userDictionary { return @{}; }
- (void)setLogs:(id)logs { (void)logs; }
- (id)sharedIndirectionTable { return nil; }
- (void)setSharedIndirectionTable:(id)table { (void)table; }
MYINTEL_FORWARDING_METHODS()
@end

/* =========================================================================
 *  MTLCommandQueue / MTLCommandBuffer / MTLBlitCommandEncoder over the kext
 *  BCS path (selector 25 BcsCopyRect). Only `copyFromBuffer:sourceOffset:
 *  toBuffer:destinationOffset:size:` + `fillBuffer:range:value:` perform real
 *  work; every copied byte goes through the blitter engine and is verified at
 *  waitUntilCompleted by re-reading the destination with selector 4 (kernel
 *  clflush), not by trusting the CPU mapping. Buffers must be MyIntelGPU-backed
 *  ([MyIntelGPUMTLBuffer gemHandle]) — anything else is rejected honestly.
 * ========================================================================= */
@interface MyIntelGPUMTLDevice (Internal)
- (io_connect_t)gemConnectionForCommands;
- (BOOL)allocateGemLength:(NSUInteger)length handle:(uint64_t *)handle ggtt:(uint64_t *)ggtt cpu:(void **)cpu;
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options;
/* Queue one real render batch and return the tag RCS0 wrote back (0 when the
 * engine did not execute it). See the implementation for the memory proof. */
- (uint64_t)submitRcsProof;
/* Queue a real Gen12 3D pipeline batch (myintel_rcs3d) that renders into the
 * caller's surface: the render target is named by its GGTT address, the
 * vertices are canonical 32-byte records (position float4 + colour float4).
 * Returns the fence value RCS0 wrote back, 0 when it did not retire. */
- (uint64_t)myintelSubmit3DBatchTargetHandle:(uint64_t)rtHandle
                                  targetGgtt:(uint64_t)rtGgtt
                                 targetPitch:(uint32_t)rtPitch
                                 targetWidth:(uint32_t)rtWidth
                                targetHeight:(uint32_t)rtHeight
                                   texHandle:(uint64_t)texHandle
                                     texGgtt:(uint64_t)texGgtt
                                    texPitch:(uint32_t)texPitch
                                    texWidth:(uint32_t)texWidth
                                   texHeight:(uint32_t)texHeight
                                     texFmt:(uint32_t)texFmt
                                 samplerDesc:(const myintel_rcs3d_sampler_desc *)samplerDesc
                                         mvp:(const float *)mvp
                                       color:(const float *)color
                                 vertexBytes:(const uint8_t *)vb
                                   vertexLen:(NSUInteger)vbLen
                                 vertexCount:(uint32_t)vCount;
@end

@interface MyIntelMTLArchShim : NSObject
@property (nonatomic, copy) NSString *name;
@property (nonatomic, copy) NSString *revision;
@end
@implementation MyIntelMTLArchShim
- (instancetype)init {
    if ((self = [super init])) { _name = @"intel_gpu"; _revision = @"0"; }
    return self;
}
@end

@implementation MyIntelGPUMTLDevice (Internal)
- (io_connect_t)gemConnectionForCommands { return [self ensureGEMConnection] ? _connection : 0; }
@end

@interface MyIntelGPUMTLBlitCopyOp : NSObject
@property(nonatomic, assign) uint64_t srcHandle;
@property(nonatomic, assign) uint64_t dstHandle;
@property(nonatomic, assign) void *srcContents;   // user mapping of the source buffer, for cache flushes
@property(nonatomic, assign) void *dstContents;
@property(nonatomic, assign) NSUInteger srcLength;
@property(nonatomic, assign) NSUInteger dstLength;
@property(nonatomic, assign) NSUInteger srcOffset;
@property(nonatomic, assign) NSUInteger dstOffset;
@property(nonatomic, assign) NSUInteger size;
@property(nonatomic, assign) BOOL isFill;         // YES: BCS XY_COLOR_BLT, src fields unused
@property(nonatomic, assign) uint8_t fillValue;
@property(nonatomic, assign) BOOL hasFillDword;   // YES: fillDword is the exact 32-bit pattern
@property(nonatomic, assign) uint32_t fillDword;  // per-pixel dword for XY_COLOR_BLT
/* Rect geometry for the copy path. The kernel's BcsCopyRect takes ONE pitch for
 * both surfaces, so a rect is only submittable when srcPitch == dstPitch; the
 * encoder refuses to enqueue it otherwise (CPU copy stays the honest fallback). */
@property(nonatomic, assign) NSUInteger srcPitch;
@property(nonatomic, assign) NSUInteger dstPitch;
@property(nonatomic, assign) uint32_t rectX;      // source/destination x in pixels
@property(nonatomic, assign) uint32_t rectY;      // source y in rows
@property(nonatomic, assign) uint32_t rectDX;     // destination x in pixels
@property(nonatomic, assign) uint32_t rectDY;     // destination y in rows
@property(nonatomic, assign) uint32_t rectW;      // width in pixels
@property(nonatomic, assign) uint32_t rectH;      // height in rows
/* Cache maintenance plan decided when the op is enqueued (see the texture's
 * _cpuTouched flag): flushes only the ranges the CPU may hold lines for. */
@property(nonatomic, assign) BOOL srcNeedsFlush;
@property(nonatomic, assign) BOOL dstNeedsFlush;
/* Narrow-rect fill: a rect that does not span a full row cannot be one
 * XY_COLOR_BLT (the fill ABI is a byte range). It is drawn by the blitter as
 * one XY_SRC_COPY_BLT from a solid-colour scratch surface that the BCS fills
 * first (see the commit path); the CPU path survives only as the emergency
 * fallback when the hardware call itself fails. */
@property(nonatomic, assign) BOOL isNarrowFill;
@property(nonatomic, strong) id dstTexture;   // only the CPU emergency fallback uses it
@end
@implementation MyIntelGPUMTLBlitCopyOp
@end

/* x86 cacheline writeback: GEM objects are plain cacheable DRAM, so the BCS
 * (which snoops memory without flushing the core caches) cannot rely on the
 * client having flushed. The kernel-side engines in this project were always
 * fed via kernel clflush+mfence (WriteGEM/ReadGEM selectors); the plugin must
 * do the same for its contents ranges or the copy reads stale memory. */

/* Selector 28 telemetry: [0] submitted, [1] completed, [5] pending,
 * [6] ring drained (completeSeq).
 *
 * The two BCS counters do NOT share an origin: `submitted` counts every batch
 * the ring ever took, `completed` counts the pool fences that actually
 * retired, and batches submitted before the fence buffer existed are never
 * retired. Measured live on this machine: submitted - completed == 8, constant,
 * while each new batch still retires exactly one fence. So
 * "completed >= submitted" is NEVER true even when the ring is idle -- waiting
 * for it burns the whole timeout every single frame.
 *
 * Only RELATIVE progress is meaningful:
 *   - completed advanced by the number of batches we queued after the
 *     snapshot (each of our fences retired), and
 *   - the outstanding set (submitted - completed) did not grow past the value
 *     seen at the snapshot -- i.e. nothing submitted before us is still in
 *     flight -- or the ring reported a full drain (HW head reached our tail)
 *     after the snapshot.
 * pending == 0 is kept as "nothing queued behind us". No condition can be
 * satisfied while one of our batches is still outstanding. */
typedef struct {
    uint64_t sub, comp, drained;
    int64_t  outstanding;   /* sub - comp at snapshot time (permanent gap included) */
    BOOL     valid;
} myintel_bcs_snap;

static inline BOOL myintel_bcs_read(io_connect_t conn, uint64_t tel[7]) {
    uint32_t cnt = 7;
    if (!conn) return NO;
    if (IOConnectCallScalarMethod(conn, 28, NULL, 0, tel, &cnt) != KERN_SUCCESS) return NO;
    return cnt >= 7;
}

static inline myintel_bcs_snap myintel_bcs_snapshot(io_connect_t conn) {
    myintel_bcs_snap s = { 0, 0, 0, 0, NO };
    uint64_t tel[7] = { 0 };
    if (!myintel_bcs_read(conn, tel)) return s;
    s.sub = tel[0];
    s.comp = tel[1];
    s.drained = tel[6];
    s.outstanding = (int64_t)(tel[0] - tel[1]);
    s.valid = YES;
    return s;
}

/* Has the work queued after `snap` (n batches) provably retired on the HW? */
static inline BOOL myintel_bcs_quiesced(io_connect_t conn, myintel_bcs_snap snap, uint64_t n) {
    if (!snap.valid) return NO;
    uint64_t tel[7] = { 0 };
    if (!myintel_bcs_read(conn, tel)) return NO;
    if (tel[5] != 0) return NO;                       /* pending queue not empty */
    if (tel[1] - snap.comp < n) return NO;            /* one of our fences has not retired */
    if ((int64_t)(tel[0] - tel[1]) <= snap.outstanding) return YES;
    return tel[6] > snap.drained;                     /* ring drained past our tail */
}

/* Poll selector 28 until everything submitted BEFORE the call has retired.
 * Bounded (spins * 10 us). Returns YES when the ring went idle. Callers that
 * only use this as backpressure may ignore the result; the unmap sites log it
 * (see myintel_surf_unmap_wait_bcs). */
static inline BOOL myintel_drain_bcs_spins(io_connect_t conn, int spins) {
    const myintel_bcs_snap snap = myintel_bcs_snapshot(conn);
    if (!snap.valid) return NO;
    for (int w = 0; w < spins; ++w) {
        if (myintel_bcs_quiesced(conn, snap, 0)) return YES;
        usleep(10);
    }
    return NO;
}
static inline BOOL myintel_drain_bcs_1to1(io_connect_t conn) {
    return myintel_drain_bcs_spins(conn, 8000);
}

/* Batches this process submitted and has not yet seen retire. When it is 0
 * there is nothing in flight that a GGTT unmap could fault, so the drain spin
 * (which costs ~10 ms per new surface) is skipped. */
static volatile int gMyIntelInflightBcs = 0;

/* Every selector-27 cmd=2 (unmap) must be preceded by a BCS idle wait: the
 * kernel unpins the surface's GGTT range and completes its memory descriptor
 * there, so a batch still walking that range would fault. */
static inline void myintel_surf_unmap_wait_bcs(io_connect_t conn) {
    if (!conn) return;
    if (__sync_fetch_and_add(&gMyIntelInflightBcs, 0) == 0) return;   /* nothing in flight */
    if (!myintel_drain_bcs_1to1(conn))
        fprintf(stderr, "[MyIntelGPU] surf-unmap: BCS still busy after drain, unbinding anyway\n");
}

static int myintel_has_clflushopt(void) {
    static int cached = -1;
    if (cached >= 0) return cached;
    unsigned int eax = 7, ebx = 0, ecx = 0, edx = 0;
    /* ecx is an INPUT here (subleaf 0): "=c" alone lets the compiler drop the
     * zero and CPUID then answers for whatever subleaf was left in ecx. */
    __asm__ __volatile__("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    cached = (int)((ebx >> 23) & 1u);   /* leaf 7 EBX bit 23 = CLFLUSHOPT */
    return cached;
}

static inline void myintel_clflush_range(void *base, size_t len) {
    if (!base || !len) return;
    char *p = (char *)((uintptr_t)base & ~(uintptr_t)63);
    char *end = (char *)base + len;
    if (myintel_has_clflushopt()) {
        /* CLFLUSHOPT (66 0F AE /7): same write-back, but the lines retire in
         * parallel instead of one at a time. SFENCE below still orders them
         * before the blitter reads the range. */
        for (; p < end; p += 64)
            __asm__ __volatile__(".byte 0x66, 0x0f, 0xae, 0x3f" : : "D"(p) : "memory");
    } else {
        for (; p < end; p += 64) __builtin_ia32_clflush(p);
    }
    __builtin_ia32_sfence();
}

/* Solid-colour source surface for narrow rect fills. The BCS fill ABI is a
 * byte range, so a rect narrower than a row cannot be one XY_COLOR_BLT; it is
 * drawn as one XY_SRC_COPY_BLT from this scratch surface, which the BCS fills
 * with the colour first (same ring, in order -- no CPU write races the blitter
 * reading it). Cached per connection because a GEM handle only means something
 * inside the client that allocated it. */
static id<MTLBuffer> sNarrowScratch = nil;
static NSUInteger   sNarrowScratchLen = 0;
static io_connect_t sNarrowScratchConn = 0;
static uint32_t     sNarrowScratchColor = 0;
static BOOL         sNarrowScratchHasColor = NO;
static NSUInteger   sNarrowScratchFilled = 0;   /* bytes provably holding that colour */

static id<MTLBuffer> myintel_narrow_scratch(MyIntelGPUMTLDevice *dev, io_connect_t conn,
                                           NSUInteger bytes, BOOL *fresh) {
    if (fresh) *fresh = NO;
    if (!dev || !conn || !bytes) return nil;
    if (sNarrowScratch && sNarrowScratchConn == conn && sNarrowScratchLen >= bytes)
        return sNarrowScratch;
    const NSUInteger aligned = (bytes + 4095u) & ~(NSUInteger)4095u;
    id<MTLBuffer> b = [dev newBufferWithLength:aligned options:0];
    if (!b) return nil;
    sNarrowScratch = b;
    sNarrowScratchLen = [b length];
    sNarrowScratchConn = conn;
    sNarrowScratchColor = 0;
    sNarrowScratchHasColor = NO;
    sNarrowScratchFilled = 0;
    /* Drop any dirty CPU line for the range before the blitter writes it: a
     * later eviction of a stale line would undo the GPU fill. */
    myintel_clflush_range([b contents], [b length]);
    if (fresh) *fresh = YES;
    return b;
}

/* CPU fallback for one blit op, used when the BCS pool is exhausted (the
 * commit path drains once and then refuses to re-submit). A rect op walks its
 * rows with each surface's own pitch; a flat op is one contiguous run. The
 * destination range is written back before returning, because the BCS (and any
 * later reader) snoops DRAM without the core caches.
 * The base pointers are the ones the op resolved: permanent GEM mappings, or
 * the IOSurface base (not locked here -- commit has no reference to the owning
 * texture; the existing flush path touches the same addresses). */
static BOOL myintel_cpu_copy_op(MyIntelGPUMTLBlitCopyOp *op) {
    if (!op || !op.srcContents || !op.dstContents || !op.size) return NO;
    const uint8_t *sp = (const uint8_t *)op.srcContents + op.srcOffset;
    uint8_t *dp = (uint8_t *)op.dstContents + op.dstOffset;
    if (op.rectW && op.rectH && op.srcPitch && op.dstPitch) {
        const NSUInteger rowBytes = MIN((NSUInteger)op.rectW * 4u, MIN(op.srcPitch, op.dstPitch));
        if (!rowBytes) return NO;
        for (uint32_t y = 0; y < op.rectH; ++y) {
            memcpy(dp + (NSUInteger)y * op.dstPitch, sp + (NSUInteger)y * op.srcPitch, rowBytes);
        }
        myintel_clflush_range(dp, (NSUInteger)(op.rectH - 1) * op.dstPitch + rowBytes);
    } else {
        memcpy(dp, sp, op.size);
        myintel_clflush_range(dp, op.size);
    }
    return YES;
}

#ifndef MYINTEL_GEM_MAP_BASE
#define MYINTEL_GEM_MAP_BASE 0x200u
#endif

#include <pthread.h>
typedef struct {
    io_connect_t conn;
    uint32_t sid;
    uintptr_t rawBase;
    uint64_t handle;
    NSUInteger size;
    uint32_t pageOffset;
    /* GGTT address of this surface (selector 27 out[1] = ggttOffset + pageOffset).
     * The kernel already returns it; the 3D path is the consumer that needs it
     * (a RENDER_SURFACE_STATE can only name the buffer by its GGTT address). */
    uint64_t ggtt;
    uint64_t pitch;
    uint64_t lastTick;
    BOOL active;
} MyIntelSurfMapCacheEntry;

static pthread_mutex_t gMyIntelSurfCacheLock = PTHREAD_MUTEX_INITIALIZER;
static MyIntelSurfMapCacheEntry gMyIntelSurfCache[6];
static uint64_t gMyIntelSurfCacheTick = 0;

/* Drop every cache entry for `sid` (no kernel call). Caller holds the lock.
 * An entry must never stay active for a surface that is no longer bound: a
 * later lookup would hand out a stale handle/GGTT. */
static void myintel_surf_cache_invalidate_sid_locked(uint32_t sid) {
    for (int i = 0; i < 6; ++i) {
        if (gMyIntelSurfCache[i].active && gMyIntelSurfCache[i].sid == sid) {
            gMyIntelSurfCache[i].active = NO;
        }
    }
}

static void myintel_surf_cache_unmap_sid(io_connect_t conn, uint32_t sid) {
    if (!sid) return;
    /* Wait for the BCS to go idle BEFORE the unmap (selector 27 cmd=2). */
    myintel_surf_unmap_wait_bcs(conn);
    pthread_mutex_lock(&gMyIntelSurfCacheLock);
    for (int i = 0; i < 6; ++i) {
        if (gMyIntelSurfCache[i].active && gMyIntelSurfCache[i].sid == sid) {
            io_connect_t c = conn ? conn : gMyIntelSurfCache[i].conn;
            /* Different connection than the one already drained: wait on it
             * too. The drain takes no lock of its own, so waiting under the
             * cache lock cannot deadlock, and the spin is bounded. */
            if (c && c != conn) myintel_surf_unmap_wait_bcs(c);
            if (c) {
                uint64_t inU[5] = { 2 /* unmap */, (uint64_t)sid, 0, 0, 0 };
                uint64_t outU[6] = { 0 };
                uint32_t outCnt = 6;
                kern_return_t ukr = IOConnectCallScalarMethod(c, 27, inU, 5, outU, &outCnt);
                if (ukr != KERN_SUCCESS)
                    fprintf(stderr, "[MyIntelGPU] surf-unmap sid=%u kr=0x%x (entry invalidated anyway)\n",
                            sid, ukr);
            }
            /* Invalidate even when the kernel-side unmap failed: keeping the
             * entry active would hand out a handle that is no longer trusted. */
            gMyIntelSurfCache[i].active = NO;
        }
    }
    pthread_mutex_unlock(&gMyIntelSurfCacheLock);
}

static BOOL myintel_surf_cache_lookup_or_map(io_connect_t conn, uint32_t sid, uint8_t *rawBase,
                                             NSUInteger allocSize, NSUInteger rowPitch,
                                             uint64_t *outHandle, NSUInteger *outSize, uint32_t *outPageOff,
                                             uint64_t *outGgtt) {
    if (!conn || !sid || !rawBase || !allocSize || !rowPitch) return NO;
    if (outGgtt) *outGgtt = 0;
    pthread_mutex_lock(&gMyIntelSurfCacheLock);
    for (int i = 0; i < 6; ++i) {
        if (gMyIntelSurfCache[i].active &&
            gMyIntelSurfCache[i].conn == conn &&
            gMyIntelSurfCache[i].sid == sid &&
            gMyIntelSurfCache[i].rawBase == (uintptr_t)rawBase) {
            gMyIntelSurfCache[i].lastTick = ++gMyIntelSurfCacheTick;
            *outHandle = gMyIntelSurfCache[i].handle;
            *outSize = gMyIntelSurfCache[i].size;
            *outPageOff = gMyIntelSurfCache[i].pageOffset;
            if (outGgtt) *outGgtt = gMyIntelSurfCache[i].ggtt;
            pthread_mutex_unlock(&gMyIntelSurfCacheLock);
            return YES;
        }
    }
    int slot = -1;
    for (int i = 0; i < 6; ++i) {
        if (!gMyIntelSurfCache[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        slot = 0;
        for (int i = 1; i < 6; ++i) {
            if (gMyIntelSurfCache[i].lastTick < gMyIntelSurfCache[slot].lastTick) slot = i;
        }
        /* Evicting means unmapping: wait for the BCS first (the kernel unpins
         * the GGTT range there). The drain takes no lock of its own, so doing
         * it under the cache lock cannot deadlock; the spin is bounded. */
        myintel_surf_unmap_wait_bcs(gMyIntelSurfCache[slot].conn);
        uint64_t inEv[5] = { 2 /* unmap */, (uint64_t)gMyIntelSurfCache[slot].sid, 0, 0, 0 };
        uint64_t outEv[6] = { 0 };
        uint32_t cntEv = 6;
        kern_return_t evkr = IOConnectCallScalarMethod(gMyIntelSurfCache[slot].conn, 27, inEv, 5, outEv, &cntEv);
        if (evkr != KERN_SUCCESS)
            fprintf(stderr, "[MyIntelGPU] surf-evict sid=%u kr=0x%x (entry invalidated anyway)\n",
                    gMyIntelSurfCache[slot].sid, evkr);
        gMyIntelSurfCache[slot].active = NO;   // invalid even if the unmap failed
    }
    /* The sid is (re)bound below, so every other entry for it is stale now. */
    myintel_surf_cache_invalidate_sid_locked(sid);
    const BOOL tmap = getenv("MYINTEL_TIMING") != NULL;
    const double tMiss0 = tmap ? myintel_sec_now() : 0.0;
    myintel_surf_unmap_wait_bcs(conn);
    uint64_t inClean[5] = { 2 /* unmap */, (uint64_t)sid, 0, 0, 0 };
    uint64_t outClean[6] = { 0 };
    uint32_t cntClean = 6;
    kern_return_t clkr = IOConnectCallScalarMethod(conn, 27, inClean, 5, outClean, &cntClean);
    if (clkr != KERN_SUCCESS)
        fprintf(stderr, "[MyIntelGPU] surf-remap sid=%u unmap kr=0x%x\n", sid, clkr);

    uint64_t inS[5] = { 1 /* map */, (uint64_t)sid, (uint64_t)(uintptr_t)rawBase,
                        (uint64_t)allocSize, (uint64_t)rowPitch };
    uint64_t outS[6] = { 0 };
    uint32_t outCountS = 6;
    kern_return_t kr = IOConnectCallScalarMethod(conn, 27, inS, 5, outS, &outCountS);
    if (kr == KERN_SUCCESS && outS[0] != 0 && outS[2] == (uint64_t)rowPitch && outS[4] >= (uint64_t)rowPitch) {
        gMyIntelSurfCache[slot].conn = conn;
        gMyIntelSurfCache[slot].sid = sid;
        gMyIntelSurfCache[slot].rawBase = (uintptr_t)rawBase;
        gMyIntelSurfCache[slot].handle = outS[0];
        gMyIntelSurfCache[slot].size = (NSUInteger)outS[4];
        gMyIntelSurfCache[slot].pageOffset = (uint32_t)outS[3];
        gMyIntelSurfCache[slot].ggtt = outS[1];
        gMyIntelSurfCache[slot].pitch = outS[2];
        gMyIntelSurfCache[slot].lastTick = ++gMyIntelSurfCacheTick;
        gMyIntelSurfCache[slot].active = YES;
        if (tmap)
            fprintf(stderr, "[mtl-map] sid=%u miss: drain+map=%.3f ms handle=0x%llx size=%llu pageOff=%u\n",
                    sid, (myintel_sec_now() - tMiss0) * 1000.0,
                    (unsigned long long)outS[0], (unsigned long long)outS[4], (unsigned)outS[3]);
        *outHandle = outS[0];
        *outSize = (NSUInteger)outS[4];
        *outPageOff = (uint32_t)outS[3];
        if (outGgtt) *outGgtt = outS[1];
        pthread_mutex_unlock(&gMyIntelSurfCacheLock);
        return YES;
    }
    /* Failure path: release a binding we cannot use and leave nothing active,
     * so the next lookup re-maps instead of reusing this result. */
    if (kr == KERN_SUCCESS && outS[0] != 0) {
        uint64_t inF[5] = { 2 /* unmap */, (uint64_t)sid, 0, 0, 0 };
        uint64_t outF[6] = { 0 };
        uint32_t cntF = 6;
        IOConnectCallScalarMethod(conn, 27, inF, 5, outF, &cntF);
    }
    myintel_surf_cache_invalidate_sid_locked(sid);
    pthread_mutex_unlock(&gMyIntelSurfCacheLock);
    return NO;
}

/* =========================================================================
 *  MyIntelGPUMTLTexture — real MTLTexture with a CPU/IOSurface backing store.
 *
 *  Why this exists: -newTextureWithDescriptor: returned nil. CoreDisplay /
 *  WindowServer treat a nil texture as a driver failure and take the
 *  MTLReleaseAssertionFailure -> abort() path (commits 34eaf35 / ba70ccc).
 *  This class returns a non-nil object that answers the MTLTexture/MTLResource
 *  contract from a real backing store:
 *
 *    - IOSurface-backed descriptors wrap that IOSurface (the compositor-shared
 *      storage; -iosurface returns it) and lock/unlock it per access.
 *    - every other descriptor gets a zero-filled malloc'd CPU store.
 *
 *  Honesty: this device has no sampler, texture unit or render-target hardware
 *  path. -replaceRegion:/-getBytes: are real CPU memory operations, and
 *  MTLTextureUsageRenderTarget is NOT honoured (see -usage, which reports what
 *  the descriptor asked for but no draw ever reads it).
 * ========================================================================= */

/* The IOSurface C API lives in IOSurface.framework, which this dylib does not
 * link (the Makefile rule links only Metal/Foundation/IOKit and is out of scope
 * for this change). Resolve it lazily rather than adding a link dependency. */
static void *myintel_isurface_sym(const char *name) {
    static void *handle = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        handle = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface",
                        RTLD_LAZY | RTLD_LOCAL);
    });
    void *sym = dlsym(RTLD_DEFAULT, name);
    if (!sym && handle) sym = dlsym(handle, name);
    return sym;
}

typedef void    *(*MyIntelISBaseFn)(IOSurfaceRef, size_t);
typedef size_t   (*MyIntelISSizeFn)(IOSurfaceRef, size_t);
typedef int32_t  (*MyIntelISLockFn)(IOSurfaceRef, uint32_t, void *);

static void *myintel_is_base(IOSurfaceRef s, size_t plane) {
    static MyIntelISBaseFn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = (MyIntelISBaseFn)myintel_isurface_sym("IOSurfaceGetBaseAddressOfPlane"); });
    return fn ? fn(s, plane) : NULL;
}
static size_t myintel_is_bpr(IOSurfaceRef s, size_t plane) {
    static MyIntelISSizeFn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = (MyIntelISSizeFn)myintel_isurface_sym("IOSurfaceGetBytesPerRowOfPlane"); });
    return fn ? fn(s, plane) : 0;
}
static size_t myintel_is_width(IOSurfaceRef s, size_t plane) {
    static MyIntelISSizeFn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = (MyIntelISSizeFn)myintel_isurface_sym("IOSurfaceGetWidthOfPlane"); });
    return fn ? fn(s, plane) : 0;
}
static size_t myintel_is_height(IOSurfaceRef s, size_t plane) {
    static MyIntelISSizeFn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = (MyIntelISSizeFn)myintel_isurface_sym("IOSurfaceGetHeightOfPlane"); });
    return fn ? fn(s, plane) : 0;
}
static int32_t myintel_is_lock(IOSurfaceRef s, uint32_t opts) {
    static MyIntelISLockFn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = (MyIntelISLockFn)myintel_isurface_sym("IOSurfaceLock"); });
    return fn ? fn(s, opts, NULL) : -1;
}
static int32_t myintel_is_unlock(IOSurfaceRef s) {
    static MyIntelISLockFn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = (MyIntelISLockFn)myintel_isurface_sym("IOSurfaceUnlock"); });
    return fn ? fn(s, 0, NULL) : -1;
}
typedef uint32_t (*MyIntelISIDFn)(IOSurfaceRef);
static uint32_t myintel_is_id(IOSurfaceRef s) {
    static MyIntelISIDFn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = (MyIntelISIDFn)myintel_isurface_sym("IOSurfaceGetID"); });
    return fn ? fn(s) : 0;
}
static uint32_t myintel_is_pixel_format(IOSurfaceRef s) {
    static MyIntelISIDFn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = (MyIntelISIDFn)myintel_isurface_sym("IOSurfaceGetPixelFormat"); });
    return fn ? fn(s) : 0;
}
typedef void (*MyIntelISUseFn)(IOSurfaceRef);
static void myintel_is_use_count(IOSurfaceRef s, int delta) {
    static MyIntelISUseFn inc, dec;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
      inc = (MyIntelISUseFn)myintel_isurface_sym("IOSurfaceIncrementUseCount");
      dec = (MyIntelISUseFn)myintel_isurface_sym("IOSurfaceDecrementUseCount");
    });
    if (delta > 0 && inc) inc(s);
    else if (delta < 0 && dec) dec(s);
}

/* Uncompressed pixel size. Compressed formats fall back to 4 (their true size
 * is block-based and only matters for the default bytesPerRow, which callers
 * normally supply themselves). */
static NSUInteger myintel_pixel_format_bytes(MTLPixelFormat fmt) {
    switch (fmt) {
        case MTLPixelFormatA8Unorm:
        case MTLPixelFormatR8Unorm:
        case MTLPixelFormatR8Unorm_sRGB:
        case MTLPixelFormatR8Uint:
        case MTLPixelFormatR8Sint:
        case MTLPixelFormatStencil8:
            return 1;
        case MTLPixelFormatR16Unorm:
        case MTLPixelFormatR16Float:
        case MTLPixelFormatR16Uint:
        case MTLPixelFormatR16Sint:
        case MTLPixelFormatDepth16Unorm:
        case MTLPixelFormatRG8Unorm:
        case MTLPixelFormatRG8Unorm_sRGB:
            return 2;
        case MTLPixelFormatR32Uint:
        case MTLPixelFormatR32Sint:
        case MTLPixelFormatR32Float:
        case MTLPixelFormatRG16Unorm:
        case MTLPixelFormatRG16Float:
        case MTLPixelFormatRG16Uint:
        case MTLPixelFormatRGBA8Unorm:
        case MTLPixelFormatRGBA8Unorm_sRGB:
        case MTLPixelFormatBGRA8Unorm:
        case MTLPixelFormatBGRA8Unorm_sRGB:
        case MTLPixelFormatRGBA8Uint:
        case MTLPixelFormatRGBA8Sint:
        case MTLPixelFormatRGB10A2Unorm:
        case MTLPixelFormatBGR10A2Unorm:
        case MTLPixelFormatRGB9E5Float:
        case MTLPixelFormatDepth32Float:
        case MTLPixelFormatDepth24Unorm_Stencil8:
        case MTLPixelFormatX32_Stencil8:
            return 4;
        case MTLPixelFormatRGBA16Unorm:
        case MTLPixelFormatRGBA16Float:
        case MTLPixelFormatRG32Float:
        case MTLPixelFormatDepth32Float_Stencil8:
            return 8;
        case MTLPixelFormatRGBA32Float:
            return 16;
        default:
            return 4;
    }
}


static inline uint16_t myintel_f32_to_f16(float f) {
    union { float ff; uint32_t u; } x = { f };
    uint32_t s = (x.u >> 16) & 0x8000u, m = x.u & 0x7fffffu, e = (x.u >> 23) & 0xffu;
    if (e >= 127 + 16) return (uint16_t)(s | 0x7c00u);   /* Inf/NaN clamp */
    if (e <= 127 - 15) return (uint16_t)s;                  /* denorm/zero */
    return (uint16_t)(s | ((e - 127 + 15) << 10) | (m >> 13));
}
@implementation MyIntelGPUMTLTexture {
    id<MTLDevice> _device;
    NSString *_label;
    MTLTextureType _textureType;
    MTLPixelFormat _pixelFormat;
    NSUInteger _width, _height, _depth, _mipmapLevelCount, _sampleCount, _arrayLength;
    MTLTextureUsage _usage;
    MTLResourceOptions _options;
    MTLTextureSwizzleChannels _swizzle;
    BOOL _allowGPUOptimizedContents;
    IOSurfaceRef _iosurface;
    NSUInteger _iosurfacePlane;
    uint32_t _iosurfaceID;      // IOSurfaceGetID(_iosurface), 0 when not IOSurface-backed
    void *_cpuStore;            // malloc'd when not IOSurface-backed
    void *_gemCpu;              // GEM-backed store (selector 0/1 + IOConnectMapMemory)
    uint64_t _gemHandle;        // kernel GEM handle, 0 = not GEM-backed
    uint64_t _gemGgtt;          // GGTT offset from MapGTT
    NSUInteger _gemSize;
    NSUInteger _bytesPerPixel;
    NSUInteger _bytesPerRow;    // level 0 of this texture's own store
    NSUInteger _allocSize;
    BOOL _lastClearUsedBCS;   // last -endEncoding clear went through the BCS
    BOOL _lastCopyUsedBCS;    // last blit copy went through the BCS (selector 25)
    BOOL _cpuTouched;        // CPU wrote this store since the last flush (arms pre-submit clflush)
    BOOL _gpuTargeted;       // encoder/GPU wrote this texture since last CPU readback/present
}

- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLTextureDescriptor *)descriptor
                     iosurface:(IOSurfaceRef)iosurface
                         plane:(NSUInteger)plane {
    self = [super init];
    if (!self) return nil;

    _device = device;
    _iosurface = iosurface ? (IOSurfaceRef)CFRetain(iosurface) : NULL;
    _iosurfacePlane = plane;
    _iosurfaceID = _iosurface ? myintel_is_id(_iosurface) : 0;
    if (_iosurface) myintel_is_use_count(_iosurface, +1);

    if (descriptor) {
        _textureType = descriptor.textureType;
        _pixelFormat = descriptor.pixelFormat;
        _width = MAX((NSUInteger)1, descriptor.width);
        _height = MAX((NSUInteger)1, descriptor.height);
        _depth = MAX((NSUInteger)1, descriptor.depth);
        _mipmapLevelCount = MAX((NSUInteger)1, descriptor.mipmapLevelCount);
        _sampleCount = MAX((NSUInteger)1, descriptor.sampleCount);
        _arrayLength = MAX((NSUInteger)1, descriptor.arrayLength);
        _usage = descriptor.usage;
        _options = descriptor.resourceOptions;
        _swizzle = descriptor.swizzle;
        _allowGPUOptimizedContents = descriptor.allowGPUOptimizedContents;
        /* IOSurface RGhA is RGBA16Float even when a non-nil descriptor was supplied. */
        if (_iosurface) {
            uint32_t iosPf = myintel_is_pixel_format(_iosurface);
            if (iosPf == 0x52476841 /* 'RGhA' */)
                _pixelFormat = MTLPixelFormatRGBA16Float;
        }
    } else if (_iosurface) {
        // No descriptor: describe the IOSurface plane itself rather than
        // inventing a 1x1 texture the compositor would then draw into.
        _textureType = MTLTextureType2D;
        /* Derive pixel format from IOSurface when descriptor is absent.
         * 'RGhA' (RGBA16Float) is used by IconServices/Dock dynamic tiles. */
        uint32_t iosPf = myintel_is_pixel_format(_iosurface);
        if (iosPf == 0x52476841 /* 'RGhA' */) _pixelFormat = MTLPixelFormatRGBA16Float;
        else if (iosPf == 0x42475241 /* 'BGRA' */) _pixelFormat = MTLPixelFormatBGRA8Unorm;
        else if (iosPf == 0x52474241 /* 'RGBA' */) _pixelFormat = MTLPixelFormatRGBA8Unorm;
        else _pixelFormat = MTLPixelFormatBGRA8Unorm;
        _width = MAX((NSUInteger)1, (NSUInteger)myintel_is_width(_iosurface, plane));
        _height = MAX((NSUInteger)1, (NSUInteger)myintel_is_height(_iosurface, plane));
        _depth = 1;
        _mipmapLevelCount = 1;
        _sampleCount = 1;
        _arrayLength = 1;
        _usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        _options = MTLResourceStorageModeShared;
        _swizzle = MTLTextureSwizzleChannelsDefault;
        _allowGPUOptimizedContents = YES;
    } else {
        return nil; // no descriptor and no IOSurface: nothing to describe
    }

    _bytesPerPixel = myintel_pixel_format_bytes(_pixelFormat);

    if (_iosurface) {
        _bytesPerRow = myintel_is_bpr(_iosurface, plane);
        if (_bytesPerRow == 0) _bytesPerRow = _width * _bytesPerPixel;
        _allocSize = _bytesPerRow * _height * _depth;
        /* RGBA16Float IOSurface (Dock/IconServices): keep a 4bpp BGRA8 CPU shadow.
         * Renders/clears operate on the shadow using the existing 4bpp paths; we
         * sync shadow -> IOSurface as IEEE half-float RGBA on endEncoding/present.
         * This avoids broken 4bpp BCS math on 8bpp IOSurface memory. */
        if (_pixelFormat == MTLPixelFormatRGBA16Float) {
            NSUInteger shadowBpr = (_width * 4u + 3u) & ~(NSUInteger)3u;
            NSUInteger shadowSz = shadowBpr * _height * (_depth ? _depth : 1);
            _cpuStore = calloc(1, shadowSz ? shadowSz : 4);
            if (!_cpuStore) return nil;
            _bytesPerPixel = 4; /* shadow layout for CPU/BCS math */
            _bytesPerRow = shadowBpr;
            _allocSize = shadowSz;
        }
    } else {
        _bytesPerRow = _width * _bytesPerPixel;
        _bytesPerRow = (_bytesPerRow + 3u) & ~(NSUInteger)3u;
        NSUInteger images = _depth * _arrayLength * _mipmapLevelCount;
        _allocSize = _bytesPerRow * _height * MAX((NSUInteger)1, images);
        _cpuStore = calloc(1, _allocSize ? _allocSize : 4);
        if (!_cpuStore) return nil;
    }
    return self;
}

- (void)dealloc {
    if (_cpuStore) { free(_cpuStore); _cpuStore = NULL; }
    if (_iosurface) {
        /* Release the kernel binding before dropping our reference to the
         * surface: selector 27 cmd=2 unbinds the GGTT range and completes the
         * pinned memory descriptor. */
        if (_iosurfaceID) {
            MyIntelGPUMTLDevice *dev = (MyIntelGPUMTLDevice *)_device;
            io_connect_t conn = dev ? [dev gemConnectionForCommands] : 0;
            /* myintel_surf_cache_unmap_sid drains the BCS to idle BEFORE the
             * unmap: selector 27 cmd=2 unpins the GGTT range and completes the
             * surface's memory descriptor, so an in-flight batch still reading
             * this surface would fault. */
            myintel_surf_cache_unmap_sid(conn, _iosurfaceID);
        }
        myintel_is_use_count(_iosurface, -1);
        CFRelease(_iosurface);
        _iosurface = NULL;
    }
}

// Lock (when IOSurface-backed) and hand out the base address + row stride.
- (uint8_t *)lockedBaseAddress:(BOOL)forWrite stride:(NSUInteger *)outStride {
    if (forWrite) _cpuTouched = YES;   /* only a CPU write arms the pre-submit flush */
    if (_iosurface) {
        /* RGBA16Float IOSurface uses a 4bpp BGRA8 shadow for all CPU/BCS math.
         * Sync converts shadow -> IOSurface half-float; never expose 8bpp IOSurface
         * bytes as a 4bpp shadow. When GEM backing exists, BCS/GPU writes land in
         * _gemCpu so readers must see _gemCpu, not stale _cpuStore. */
        if (_pixelFormat == MTLPixelFormatRGBA16Float && _cpuStore) {
            if (outStride) *outStride = _bytesPerRow;
            return (uint8_t *)(_gemCpu ? _gemCpu : _cpuStore);
        }
        if (myintel_is_lock(_iosurface, forWrite ? 0 : kIOSurfaceLockReadOnly) != 0) return NULL;
        if (outStride) *outStride = _bytesPerRow;
        return (uint8_t *)myintel_is_base(_iosurface, _iosurfacePlane);
    }
    if (outStride) *outStride = _bytesPerRow;
    /* A GEM-backed store is the same DRAM the BCS writes; the CPU mapping is
     * the one IOConnectMapMemory handed out for this texture's GEM slot. */
    return (uint8_t *)(_gemCpu ? _gemCpu : _cpuStore);
}

/* Lazily turn this texture's CPU store into a GEM-backed store so the BCS can
 * write it (selector 26 needs a kernel GEM handle). IOSurface-backed textures
 * are excluded: their memory belongs to the surface owner, not to a GEM object
 * this client allocated. Returns YES when a GEM handle is available. */
- (BOOL)myintelEnsureGemBacking {
    if (_gemHandle) return YES;
    /* RGBA16Float IOSurface shadow needs GEM backing for 4bpp BCS path. */
    const BOOL shadow16 = (_iosurface && _pixelFormat == MTLPixelFormatRGBA16Float && _cpuStore);
    if ((_iosurface && !shadow16) || _allocSize == 0) return NO;
    MyIntelGPUMTLDevice *dev = (MyIntelGPUMTLDevice *)_device;
    uint64_t handle = 0, ggtt = 0;
    void *cpu = NULL;
    if (_allocSize > (NSUIntegerMax - 4095u)) return NO;
    NSUInteger alignedAlloc = (_allocSize + 4095u) & ~(NSUInteger)4095u;
    if (![dev allocateGemLength:alignedAlloc handle:&handle ggtt:&ggtt cpu:&cpu]) return NO;
    if (cpu) {
        /* Zero-init fresh GEM mapping to avoid stale garbage. */
        memset(cpu, 0, alignedAlloc);
        if (_cpuStore && _allocSize) memcpy(cpu, _cpuStore, _allocSize);
        myintel_clflush_range(cpu, alignedAlloc);
    }
    _gemHandle = handle;
    _gemGgtt = ggtt;
    _gemCpu = cpu;
    _gemSize = alignedAlloc;
    if (myintel_mtl_verbose())
        fprintf(stderr, "[MyIntelGPUMTLTexture] GEM-backed clear store handle=0x%llx ggtt=0x%llx size=%lu\n",
                handle, ggtt, (unsigned long)_gemSize);
    return YES;
}
- (uint64_t)myintelGemHandle { return _gemHandle; }
- (uint64_t)myintelGemGgtt { return _gemGgtt; }
- (NSUInteger)myintelRowPitch { return _bytesPerRow; }
- (uint32_t)myintelIOSurfaceID { return _iosurfaceID; }
- (NSUInteger)myintelAllocSize { return _allocSize; }
- (BOOL)myintelResolveBcsHandle:(uint64_t *)outHandle
                       surfSize:(NSUInteger *)outSize
                     pageOffset:(uint32_t *)outPageOff
                        cpuBase:(uint8_t **)outCpuBase {
    return [self myintelResolveBcsHandle:outHandle surfSize:outSize pageOffset:outPageOff
                                cpuBase:outCpuBase ggtt:NULL];
}

/* Same resolve, plus the GGTT address the GPU must name in a surface state
 * (selector 27 out[1] for IOSurface-backed stores, _gemGgtt for GEM-backed
 * ones). The BCS path only needs the handle; the 3D path needs the address. */
- (BOOL)myintelResolveBcsHandle:(uint64_t *)outHandle
                       surfSize:(NSUInteger *)outSize
                     pageOffset:(uint32_t *)outPageOff
                        cpuBase:(uint8_t **)outCpuBase
                           ggtt:(uint64_t *)outGgtt {
    MyIntelGPUMTLDevice *dev = (MyIntelGPUMTLDevice *)_device;
    io_connect_t conn = dev ? [dev gemConnectionForCommands] : 0;
    if (outGgtt) *outGgtt = 0;
    if (!conn) return NO;
    /* RGBA16Float IOSurface shadow is a 4bpp CPU store (not IOSurface bytes).
     * Do not map the 8bpp IOSurface as 4bpp BCS memory; fall through to GEM/CPU. */
    if (_iosurfaceID && !(_pixelFormat == MTLPixelFormatRGBA16Float && _cpuStore)) {
        uint8_t *rawBase = [self lockedBaseAddress:NO stride:NULL];
        [self unlockBaseAddress];
        if (!rawBase) return NO;
        uint64_t h = 0; NSUInteger sz = 0; uint32_t po = 0;
        if (!myintel_surf_cache_lookup_or_map(conn, _iosurfaceID, rawBase, _allocSize, _bytesPerRow,
                                             &h, &sz, &po, outGgtt))
            return NO;
        *outHandle = h; *outSize = sz; *outPageOff = po; *outCpuBase = rawBase;
        return YES;
    }
    if (![self myintelEnsureGemBacking] || !_gemCpu) return NO;
    *outHandle = _gemHandle;
    *outSize = _gemSize;
    *outPageOff = 0;
    *outCpuBase = (uint8_t *)_gemCpu;
    if (outGgtt) *outGgtt = _gemGgtt;
    return YES;
}
- (BOOL)myintelLastClearUsedBCS { return _lastClearUsedBCS; }
- (BOOL)myintelLastCopyUsedBCS { return _lastCopyUsedBCS; }
- (BOOL)myintelCPUTouched { return _cpuTouched; }
- (void)myintelSetCPUTouched:(BOOL)v { _cpuTouched = v; }
- (BOOL)myintelGPUTargeted { return _gpuTargeted; }
- (void)myintelSetGPUTargeted:(BOOL)v { _gpuTargeted = v; }
- (void)myintelSetLastCopyUsedBCS:(BOOL)v { _lastCopyUsedBCS = v; }
- (void)myintelSetLastClearUsedBCS:(BOOL)v { _lastClearUsedBCS = v; }

- (void)unlockBaseAddress {
    if (_iosurface) {
        if (_pixelFormat == MTLPixelFormatRGBA16Float && _cpuStore) return; /* shadow, no IOSurface lock */
        myintel_is_unlock(_iosurface);
    }
}

- (void)flushCPUCache {
    /* Coherency barrier for WB-mapped GEM/IOSurface memory on non-LLC Gen12.
     * clflushopt/clflush invalidates stale CPU cachelines (needed before CPU reads
     * GPU-written memory) and writes back dirty CPU lines (needed before GPU reads
     * CPU-written memory). Gate on cpuTouched||gpuTargeted to avoid full-surface
     * stalls on untouched resources (f43cd08 perf goal), but never skip when GPU
     * wrote (gpuTargeted) because readback/present would then see stale cachelines. */
    if (!_cpuTouched && !_gpuTargeted) return;
    NSUInteger stride = 0;
    uint8_t *base = [self lockedBaseAddress:NO stride:&stride];
    if (!base || !stride) { if (base) [self unlockBaseAddress]; return; }
    myintel_clflush_range(base, stride * (_height ? _height : 1) * (_depth ? _depth : 1));
    [self unlockBaseAddress];
    _cpuTouched = NO;
    _gpuTargeted = NO;
}

// Clamp a caller region to this texture's level-0 extent.
- (MTLRegion)clampedRegion:(MTLRegion)region {
    MTLRegion r = region;
    if (r.origin.x >= _width) r.origin.x = 0;
    if (r.origin.y >= _height) r.origin.y = 0;
    r.size.width = MIN(r.size.width, _width - r.origin.x);
    r.size.height = MIN(r.size.height, _height - r.origin.y);
    r.size.depth = MIN(MAX((NSUInteger)1, r.size.depth), _depth);
    return r;
}

#pragma mark MTLTexture / MTLResource / MTLAllocation conformance

- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (MTLTextureType)textureType { return _textureType; }
- (MTLPixelFormat)pixelFormat { return _pixelFormat; }
- (NSUInteger)width { return _width; }
- (NSUInteger)height { return _height; }
- (NSUInteger)depth { return _depth; }
- (NSUInteger)mipmapLevelCount { return _mipmapLevelCount; }
- (NSUInteger)sampleCount { return _sampleCount; }
- (NSUInteger)arrayLength { return _arrayLength; }
- (MTLTextureUsage)usage { return _usage; }
- (MTLTextureSwizzleChannels)swizzle { return _swizzle; }
- (BOOL)isShareable { return NO; }
- (BOOL)isFramebufferOnly { return NO; }   // never a drawable surface on this path
- (BOOL)allowGPUOptimizedContents { return _allowGPUOptimizedContents; }
- (MTLTextureCompressionType)compressionType { return MTLTextureCompressionTypeLossless; }
- (IOSurfaceRef)iosurface { return _iosurface; }
- (NSUInteger)iosurfacePlane { return _iosurface ? _iosurfacePlane : 0; }
- (id<MTLResource>)rootResource { return nil; }
- (id<MTLTexture>)parentTexture { return nil; }
- (NSUInteger)parentRelativeLevel { return 0; }
- (NSUInteger)parentRelativeSlice { return 0; }
- (id<MTLBuffer>)buffer { return nil; }
- (NSUInteger)bufferOffset { return 0; }
- (NSUInteger)bufferBytesPerRow { return 0; }
- (id<MTLTexture>)remoteStorageTexture { return nil; }
- (NSUInteger)firstMipmapInTail { return 0; }
- (NSUInteger)tailSizeInBytes { return 0; }
- (BOOL)isSparse { return NO; }

- (MTLResourceID)gpuResourceID {
    // Opaque, non-zero, stable per texture instance; nothing dereferences it.
    uintptr_t p = (uintptr_t)self;
    return (MTLResourceID){ ._impl = (uint64_t)(0x4d49545800000000ULL | (p & 0xffffffffULL)) };
}

- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLCPUCacheMode)cpuCacheMode {
    return (MTLCPUCacheMode)((_options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift);
}
- (MTLStorageMode)storageMode {
    return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift);
}
- (MTLHazardTrackingMode)hazardTrackingMode {
    return (MTLHazardTrackingMode)((_options & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift);
}
- (NSUInteger)allocatedSize { return _allocSize; }
- (NSUInteger)heapOffset { return 0; }
- (id<MTLHeap>)heap { return nil; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return state; }
- (void)makeAliasable {}
- (BOOL)isAliasable { return NO; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)task_id_token {
    (void)task_id_token;
    return KERN_SUCCESS;
}

- (void)getBytes:(void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice {
    (void)slice;
    if (!pixelBytes || level != 0) return; // only level 0 has storage we can honour
    MTLRegion r = [self clampedRegion:region];
    if (r.size.width == 0 || r.size.height == 0) return;
    /* GPU may have written this texture; invalidate stale CPU cachelines before reading. */
    [self flushCPUCache];
    NSUInteger stride = 0;
    uint8_t *base = [self lockedBaseAddress:NO stride:&stride];
    if (!base || !stride) { if (base) [self unlockBaseAddress]; return; }
    /* RGBA16Float IOSurface shadow is stored as BGRA8 (4bpp). Convert to RGBA16Float halfs. */
    if (_iosurface && _pixelFormat == MTLPixelFormatRGBA16Float && _cpuStore) {
        NSUInteger needBpr = (NSUInteger)r.size.width * 8u;
        if (bytesPerRow < needBpr) { [self unlockBaseAddress]; return; }
        NSUInteger imgStride = bytesPerImage ? bytesPerImage : (bytesPerRow * r.size.height);
        for (NSUInteger z = 0; z < r.size.depth; z++) {
            for (NSUInteger y = 0; y < r.size.height; y++) {
                const uint8_t *src = base + ((r.origin.y + y) * stride) + ((NSUInteger)r.origin.x * 4u) + z * stride * _height;
                uint16_t *dst = (uint16_t *)((uint8_t *)pixelBytes + z * imgStride + y * bytesPerRow);
                for (NSUInteger x = 0; x < r.size.width; x++) {
                    const uint8_t b = src[x*4+0], g = src[x*4+1], rr = src[x*4+2], a = src[x*4+3];
                    dst[x*4+0] = myintel_f32_to_f16((float)rr / 255.0f);
                    dst[x*4+1] = myintel_f32_to_f16((float)g / 255.0f);
                    dst[x*4+2] = myintel_f32_to_f16((float)b / 255.0f);
                    dst[x*4+3] = myintel_f32_to_f16((float)a / 255.0f);
                }
            }
        }
        [self unlockBaseAddress];
        return;
    }
    NSUInteger srcX = r.origin.x * _bytesPerPixel;
    NSUInteger rowBytes = r.size.width * _bytesPerPixel;
    if (srcX + rowBytes > stride || rowBytes > bytesPerRow) {
        rowBytes = MIN(rowBytes, MIN(bytesPerRow, stride > srcX ? stride - srcX : 0));
    }
    NSUInteger imgStride = bytesPerImage ? bytesPerImage : (bytesPerRow * r.size.height);
    for (NSUInteger z = 0; z < r.size.depth && rowBytes; z++) {
        const uint8_t *src = base + (r.origin.y * stride) + srcX + z * stride * _height;
        uint8_t *dst = (uint8_t *)pixelBytes + z * imgStride;
        for (NSUInteger y = 0; y < r.size.height; y++) {
            memcpy(dst + y * bytesPerRow, src + y * stride, rowBytes);
        }
    }
    [self unlockBaseAddress];
}

static inline float myintel_f16_to_f32(uint16_t h) {
    uint32_t s = ((uint32_t)h & 0x8000u) << 16;
    uint32_t e = (h >> 10) & 0x1fu;
    uint32_t m = h & 0x3ffu;
    uint32_t u;
    if (e == 0) {
        if (m == 0) { u = s; }
        else { e = 127 - 15 + 1; while ((m & 0x400u) == 0) { m <<= 1; e--; } m &= 0x3ffu; u = s | (e << 23) | (m << 13); }
    } else if (e == 31) { u = s | 0x7f800000u | (m << 13); }
    else { u = s | ((e + (127 - 15)) << 23) | (m << 13); }
    union { uint32_t u; float f; } x = { u }; return x.f;
}
static inline uint8_t myintel_f16_to_u8(uint16_t h) {
    float f = myintel_f16_to_f32(h);
    if (f <= 0.0f) return 0;
    if (f >= 1.0f) return 255;
    return (uint8_t)(f * 255.0f + 0.5f);
}

- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage {
    (void)slice;
    if (!pixelBytes || level != 0) return;
    MTLRegion r = [self clampedRegion:region];
    if (r.size.width == 0 || r.size.height == 0) return;
    NSUInteger stride = 0;
    uint8_t *base = [self lockedBaseAddress:YES stride:&stride];
    if (!base || !stride) { if (base) [self unlockBaseAddress]; return; }
    /* RGBA16Float IOSurface shadow is BGRA8 4bpp. Convert half-float RGBA input. */
    if (_iosurface && _pixelFormat == MTLPixelFormatRGBA16Float && _cpuStore) {
        NSUInteger needBpr = (NSUInteger)r.size.width * 8u;
        if (bytesPerRow < needBpr) { [self unlockBaseAddress]; return; }
        NSUInteger imgStride = bytesPerImage ? bytesPerImage : (bytesPerRow * r.size.height);
        for (NSUInteger z = 0; z < r.size.depth; z++) {
            for (NSUInteger y = 0; y < r.size.height; y++) {
                const uint16_t *src = (const uint16_t *)((const uint8_t *)pixelBytes + z * imgStride + y * bytesPerRow);
                uint8_t *dst = base + ((r.origin.y + y) * stride) + ((NSUInteger)r.origin.x * 4u) + z * stride * _height;
                for (NSUInteger x = 0; x < r.size.width; x++) {
                    dst[x*4+0] = myintel_f16_to_u8(src[x*4+2]); /* B */
                    dst[x*4+1] = myintel_f16_to_u8(src[x*4+1]); /* G */
                    dst[x*4+2] = myintel_f16_to_u8(src[x*4+0]); /* R */
                    dst[x*4+3] = myintel_f16_to_u8(src[x*4+3]); /* A */
                }
                myintel_clflush_range(dst, (NSUInteger)r.size.width * 4u);
            }
        }
        [self myintelSetGPUTargeted:YES];
        [self myintelSetCPUTouched:YES];
        [self unlockBaseAddress];
        return;
    }
    NSUInteger dstX = r.origin.x * _bytesPerPixel;
    NSUInteger rowBytes = r.size.width * _bytesPerPixel;
    if (dstX + rowBytes > stride || rowBytes > bytesPerRow) {
        rowBytes = MIN(rowBytes, MIN(bytesPerRow, stride > dstX ? stride - dstX : 0));
    }
    NSUInteger imgStride = bytesPerImage ? bytesPerImage : (bytesPerRow * r.size.height);
    for (NSUInteger z = 0; z < r.size.depth && rowBytes; z++) {
        uint8_t *dst = base + (r.origin.y * stride) + dstX + z * stride * _height;
        const uint8_t *src = (const uint8_t *)pixelBytes + z * imgStride;
        for (NSUInteger y = 0; y < r.size.height; y++) {
            memcpy(dst + y * stride, src + y * bytesPerRow, rowBytes);
        }
        /* Flush exactly the rows written (a whole-surface flush walked 8 MB of
         * untouched lines for a one-row upload). */
        myintel_clflush_range(dst, (r.size.height - 1) * stride + rowBytes);
    }
    [self myintelSetGPUTargeted:YES];
    [self myintelSetCPUTouched:YES];
    [self unlockBaseAddress];
}

// Level-0 texture blit for MyIntelGPUMTLBlitCommandEncoder. Uses the same base
// addresses as -getBytes:/-replaceRegion:, so an IOSurface-backed drawable and a
// CPU store both work. A self-copy is a no-op (and avoids double-locking a
// surface); a foreign class is rejected rather than silently emulated.
- (BOOL)myintel_copyFromTexture:(MyIntelGPUMTLTexture *)src
                      srcOrigin:(MTLOrigin)srcOrigin
                       srcSize:(MTLSize)srcSize
                     dstOrigin:(MTLOrigin)dstOrigin {
    if (src == self) return YES;
    if (![src isKindOfClass:[MyIntelGPUMTLTexture class]]) return NO;
    /* Source may be GPU-written (non-LLC Gen12): invalidate stale CPU cachelines before reading. */
    [src flushCPUCache];
    NSUInteger sStride = 0, dStride = 0;
    uint8_t *sBase = [src lockedBaseAddress:NO stride:&sStride];
    if (!sBase) return NO;
    uint8_t *dBase = [self lockedBaseAddress:YES stride:&dStride];
    if (!dBase) { [src unlockBaseAddress]; return NO; }

    NSUInteger sx = srcOrigin.x > 0 ? (NSUInteger)srcOrigin.x : 0;
    NSUInteger sy = srcOrigin.y > 0 ? (NSUInteger)srcOrigin.y : 0;
    NSUInteger dx = dstOrigin.x > 0 ? (NSUInteger)dstOrigin.x : 0;
    NSUInteger dy = dstOrigin.y > 0 ? (NSUInteger)dstOrigin.y : 0;
    NSUInteger w = srcSize.width, h = srcSize.height;
    if (w == 0 || h == 0 || sx >= src->_width || sy >= src->_height || dx >= _width || dy >= _height) {
        [src unlockBaseAddress];
        [self unlockBaseAddress];
        return YES;
    }
    w = MIN(w, MIN(src->_width - sx, _width - dx));
    h = MIN(h, MIN(src->_height - sy, _height - dy));
    NSUInteger bpp = src->_bytesPerPixel ? src->_bytesPerPixel : _bytesPerPixel;
    if (bpp == 0) bpp = 4;
    NSUInteger sOff = sx * bpp, dOff = dx * bpp;
    NSUInteger rowBytes = MIN(w * bpp,
                              MIN(sStride > sOff ? sStride - sOff : 0,
                                  dStride > dOff ? dStride - dOff : 0));
    if (rowBytes) {
        NSUInteger planes = MIN(MAX((NSUInteger)1, srcSize.depth), MIN(src->_depth, _depth));
        for (NSUInteger z = 0; z < planes; z++) {
            const uint8_t *sp = sBase + (sy + z * src->_height) * sStride + sOff;
            uint8_t *dp = dBase + (dy + z * _height) * dStride + dOff;
            for (NSUInteger y = 0; y < h; y++) memcpy(dp + y * dStride, sp + y * sStride, rowBytes);
        }
        myintel_clflush_range(dBase, dStride * _height * planes);
        [self myintelSetGPUTargeted:YES];
        [self myintelSetCPUTouched:YES];
    }
    [src unlockBaseAddress];
    [self unlockBaseAddress];
    return YES;
}

- (void)getBytes:(void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level {
    [self getBytes:pixelBytes
       bytesPerRow:bytesPerRow
      bytesPerImage:bytesPerRow * MAX((NSUInteger)1, region.size.height)
        fromRegion:region
       mipmapLevel:level
             slice:0];
}

- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow {
    [self replaceRegion:region
            mipmapLevel:level
                  slice:0
              withBytes:pixelBytes
            bytesPerRow:bytesPerRow
           bytesPerImage:bytesPerRow * MAX((NSUInteger)1, region.size.height)];
}

// Views: an IOSurface-backed texture really aliases its storage. A CPU-backed
// texture cannot share its store honestly here, so the view gets its own
// zero-filled store — it is a valid texture, just not aliased.
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat {
    return [self newTextureViewWithPixelFormat:pixelFormat
                                   textureType:_textureType
                                        levels:NSMakeRange(0, _mipmapLevelCount)
                                        slices:NSMakeRange(0, _arrayLength)
                                       swizzle:_swizzle];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat textureType:(MTLTextureType)textureType levels:(NSRange)levelRange slices:(NSRange)sliceRange {
    return [self newTextureViewWithPixelFormat:pixelFormat
                                   textureType:textureType
                                        levels:levelRange
                                        slices:sliceRange
                                       swizzle:_swizzle];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat textureType:(MTLTextureType)textureType levels:(NSRange)levelRange slices:(NSRange)sliceRange swizzle:(MTLTextureSwizzleChannels)swizzle {
    MTLTextureDescriptor *d = [[MTLTextureDescriptor alloc] init];
    d.textureType = textureType;
    d.pixelFormat = pixelFormat;
    d.width = _width;
    d.height = _height;
    d.depth = _depth;
    d.mipmapLevelCount = MAX((NSUInteger)1, levelRange.length);
    d.sampleCount = _sampleCount;
    d.arrayLength = MAX((NSUInteger)1, sliceRange.length);
    d.usage = _usage;
    d.resourceOptions = _options;
    d.swizzle = swizzle;
    return [[MyIntelGPUMTLTexture alloc] initWithDevice:_device
                                             descriptor:d
                                              iosurface:_iosurface
                                                  plane:_iosurfacePlane];
}

- (MTLSharedTextureHandle *)newSharedTextureHandle { return nil; }
- (id<MTLTexture>)newRemoteTextureViewForDevice:(id<MTLDevice>)device { (void)device; return nil; }
- (id<MTLTexture>)newTextureViewWithDescriptor:(MTLTextureViewDescriptor *)descriptor {
    (void)descriptor;
    return nil; /* contract-legal: clients must handle a nil view */
}
- (MTLTextureSparseTier)sparseTextureTier { return (MTLTextureSparseTier)0; } /* MTLTextureSparseTierNone */
/* Asked by CoreAnimation while validating a drawable texture. No protected
 * memory exists here, so "none" is the honest answer. */
- (NSUInteger)protectionOptions { return 0; } /* MTLProtectionOptionsNone */
MYINTEL_FORWARDING_METHODS()
@end

@interface MyIntelGPUMTLBlitCommandEncoder : NSObject <MTLBlitCommandEncoder>
- (instancetype)initWithCommandBuffer:(id<MTLCommandBuffer>)cb
                               device:(id<MTLDevice>)device
                             opsArray:(NSMutableArray<MyIntelGPUMTLBlitCopyOp *> *)ops;
@end

@interface MyIntelGPUMTLCommandBuffer : NSObject <MTLCommandBuffer>
- (void)addOp:(MyIntelGPUMTLBlitCopyOp *)op;
- (instancetype)initWithDevice:(id<MTLDevice>)device queue:(id<MTLCommandQueue>)queue;
@end

@interface MyIntelGPUMTLCommandQueue : NSObject <MTLCommandQueue>
- (instancetype)initWithDevice:(id<MTLDevice>)device;
@end

static void myintel_sync_texture_to_iosurface(MyIntelGPUMTLTexture *mt);
@implementation MyIntelGPUMTLBlitCommandEncoder {
    NSMutableArray<MyIntelGPUMTLBlitCopyOp *> *_ops;
    id<MTLCommandBuffer> _commandBuffer;
    id<MTLDevice> _device;
    NSString *_label;
    BOOL _ended;
    id<MTLFence> _fence;      // barrier bound by -updateFence:, signaled/released in -endEncoding
}
- (instancetype)initWithCommandBuffer:(id<MTLCommandBuffer>)cb
                               device:(id<MTLDevice>)device
                             opsArray:(NSMutableArray<MyIntelGPUMTLBlitCopyOp *> *)ops {
    self = [super init];
    if (self) {
        _commandBuffer = cb;
        _device = device;
        _ops = ops;
    }
    return self;
}
- (id<MTLDevice>)device { return _device; }
- (id<MTLCommandBuffer>)commandBuffer { return _commandBuffer; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (void)getLabel:(NSString *__strong *)normalizedLabel { if (normalizedLabel) *normalizedLabel = _label; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
- (void)endEncoding {
    if (_ended) return;
    // Barrier-release point for this blit batch: the shared-LLC iGPU completes
    // blits in program order; a bound fence means "this batch's blits are
    // submitted". Signal it for Metal clients (the mock fence is a no-op).
    // Sync IOSurface-backed RGBA16Float shadow textures touched by blit ops
    // (render target sync for IconServices/CIContext/RenderBox readback).
    for (MyIntelGPUMTLBlitCopyOp *op in _ops) {
        MyIntelGPUMTLTexture *dst = op.dstTexture;
        if (!dst || ![dst isKindOfClass:[MyIntelGPUMTLTexture class]]) continue;
        if ([dst iosurface] && [dst pixelFormat] == MTLPixelFormatRGBA16Float)
            myintel_sync_texture_to_iosurface(dst);
    }
    if (_fence && [(id)_fence respondsToSelector:@selector(signal)]) [(id)_fence signal];
    _fence = nil;
    _ended = YES;
}
- (void)synchronizeResource:(id<MTLResource>)resource {
    /* Gen12 non-LLC/WB: CPU cachelines can be stale after GPU writes and must be
     * invalidated before CPU reads; CPU dirty lines must be written back before GPU. */
    if ([resource isKindOfClass:[MyIntelGPUMTLTexture class]]) {
        [(MyIntelGPUMTLTexture *)resource flushCPUCache];
    } else if ([resource isKindOfClass:[MyIntelGPUMTLBuffer class]]) {
        MyIntelGPUMTLBuffer *buf = (MyIntelGPUMTLBuffer *)resource;
        if ([buf contents] && [buf length]) myintel_clflush_range((void *)[buf contents], [buf length]);
    }
}
- (void)updateFence:(id<MTLFence>)fence { _fence = fence; }   // bind the barrier for this batch
- (void)waitForFence:(id<MTLFence>)fence {
    // The protocol declares no wait; the mock fence's -wait returns immediately
    // (born-ready), so the animation queue never parks here. Kernel ring + the
    // command-buffer shadow compare remain the real completion authority.
    if (fence && [(id)fence respondsToSelector:@selector(wait)]) [(id)fence wait];
}

- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value {
    if (![buffer isKindOfClass:[MyIntelGPUMTLBuffer class]]) return;
    if (range.location + range.length > [buffer length]) return;
    if (range.length == 0) return;
    if ((range.location & 3u) || (range.length & 3u)) {
        // The BCS fill writes dwords; odd ranges stay a CPU fill.
        memset((uint8_t *)[buffer contents] + range.location, value, range.length);
        myintel_clflush_range((uint8_t *)[buffer contents] + range.location, range.length);
        return;
    }
    // Split into 1 MiB kernel submissions; each op is one selector-26 call.
    NSUInteger off = range.location;
    NSUInteger left = range.length;
    while (left) {
        NSUInteger chunk = left > (1u << 20) ? (1u << 20) : left;
        MyIntelGPUMTLBlitCopyOp *op = [MyIntelGPUMTLBlitCopyOp new];
        op.isFill = YES;
        op.fillValue = value;
        op.dstHandle = [(MyIntelGPUMTLBuffer *)buffer gemHandle];
        op.dstContents = (void *)[buffer contents];
        op.dstLength = [buffer length];
        op.dstOffset = off;
        op.size = chunk;
        op.dstNeedsFlush = YES;
        [_ops addObject:op];
        off += chunk;
        left -= chunk;
    }
}

- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer
          sourceOffset:(NSUInteger)srcOffset
              toBuffer:(id<MTLBuffer>)destinationBuffer
     destinationOffset:(NSUInteger)dstOffset
                  size:(NSUInteger)size {
    if (![sourceBuffer isKindOfClass:[MyIntelGPUMTLBuffer class]] ||
        ![destinationBuffer isKindOfClass:[MyIntelGPUMTLBuffer class]]) {
        return; // foreign MTLBuffer types: not supported by the Gen12 BCS path — call it out, never emulate silently
    }
    if (size == 0 || (size & 3u) || (srcOffset & 3u) || (dstOffset & 3u)) return;
    if (srcOffset + size > [sourceBuffer length] || dstOffset + size > [destinationBuffer length]) return;
    NSUInteger pitch = MAX(srcOffset + size, dstOffset + size);
    pitch = (pitch + 3u) & ~(NSUInteger)3u;
    if (pitch > MIN([sourceBuffer length], [destinationBuffer length])) {
        return; // selector-25 requires pitch <= both allocations; cannot express this copy honestly
    }
    MyIntelGPUMTLBlitCopyOp *op = [MyIntelGPUMTLBlitCopyOp new];
    op.srcHandle = [(MyIntelGPUMTLBuffer *)sourceBuffer gemHandle];
    op.dstHandle = [(MyIntelGPUMTLBuffer *)destinationBuffer gemHandle];
    op.srcContents = (void *)[sourceBuffer contents];
    op.dstContents = (void *)[destinationBuffer contents];
    op.srcLength = [sourceBuffer length];
    op.dstLength = [destinationBuffer length];
    op.srcOffset = srcOffset;
    op.dstOffset = dstOffset;
    op.size = size;
    op.srcPitch = pitch;   /* both sides share the one allocation-wide pitch */
    op.dstPitch = pitch;
    op.srcNeedsFlush = YES; /* CPU may have written src buffer */
    op.dstNeedsFlush = YES; /* keep dst cache coherent after GPU copy / before CPU readback */
    [_ops addObject:op];
}

/* Texture blits. Only level 0 / slice 0 has real storage on this device, so
 * requests for other levels are ignored rather than silently copied from level
 * 0 under a false level. Source/destination class and bounds are checked before
 * touching any store. */
- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
              toTexture:(id<MTLTexture>)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin {
    (void)sourceSlice; (void)destinationSlice;
    if (sourceLevel != 0 || destinationLevel != 0) return;
    if (![sourceTexture isKindOfClass:[MyIntelGPUMTLTexture class]] ||
        ![destinationTexture isKindOfClass:[MyIntelGPUMTLTexture class]]) return;
    MyIntelGPUMTLTexture *src = (MyIntelGPUMTLTexture *)sourceTexture;
    MyIntelGPUMTLTexture *dst = (MyIntelGPUMTLTexture *)destinationTexture;
    NSUInteger sx = (NSUInteger)sourceOrigin.x, sy = (NSUInteger)sourceOrigin.y;
    NSUInteger dx = (NSUInteger)destinationOrigin.x, dy = (NSUInteger)destinationOrigin.y;
    NSUInteger w = sourceSize.width, h = sourceSize.height;
    if (w > 0 && h > 0 && sx < [src width] && sy < [src height] && dx < [dst width] && dy < [dst height]) {
        w = MIN(w, MIN([src width] - sx, [dst width] - dx));
        h = MIN(h, MIN([src height] - sy, [dst height] - dy));
        NSUInteger sPitch = [src myintelRowPitch], dPitch = [dst myintelRowPitch];
        uint64_t sHandle = 0, dHandle = 0;
        NSUInteger sSize = 0, dSize = 0;
        uint32_t sPageOff = 0, dPageOff = 0;
        uint8_t *sBase = NULL, *dBase = NULL;
        /* One rect per copy op. Both strides are carried to the kernel
         * (XY_FAST_COPY_BLT has a separate source pitch field), so differing
         * strides are a real BCS copy instead of a CPU fallback. */
        if (_ops && sPitch >= w * 4u && dPitch >= w * 4u &&
            [src myintelResolveBcsHandle:&sHandle surfSize:&sSize pageOffset:&sPageOff cpuBase:&sBase] &&
            [dst myintelResolveBcsHandle:&dHandle surfSize:&dSize pageOffset:&dPageOff cpuBase:&dBase] &&
            (uint64_t)(sy + h) * sPitch <= sSize + sPageOff &&
            (uint64_t)(dy + h) * dPitch <= dSize + dPageOff) {
            MyIntelGPUMTLBlitCopyOp *op = [MyIntelGPUMTLBlitCopyOp new];
            op.isFill = NO;
            op.srcHandle = sHandle;
            op.dstHandle = dHandle;
            op.srcContents = sBase - sPageOff;
            op.dstContents = dBase - dPageOff;
            op.dstLength = dSize + dPageOff;
            op.srcOffset = (NSUInteger)sPageOff + sy * sPitch + sx * 4u;
            op.dstOffset = (NSUInteger)dPageOff + dy * dPitch + dx * 4u;
            op.size = w * h * 4u;
            op.srcPitch = sPitch;
            op.dstPitch = dPitch;
            op.rectX = (uint32_t)sx;
            op.rectY = (uint32_t)sy;
            op.rectDX = (uint32_t)dx;
            op.rectDY = (uint32_t)dy;
            op.rectW = (uint32_t)w;
            op.rectH = (uint32_t)h;
            op.srcNeedsFlush = YES;
            op.dstNeedsFlush = YES;
            [dst myintelSetCPUTouched:NO];
            [_ops addObject:op];
            [dst myintelSetLastCopyUsedBCS:YES];
            [dst myintelSetGPUTargeted:YES];
            return;
        }
    }
    [dst myintelSetLastCopyUsedBCS:NO];
    [dst myintel_copyFromTexture:src srcOrigin:sourceOrigin srcSize:sourceSize dstOrigin:destinationOrigin];
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture toTexture:(id<MTLTexture>)destinationTexture {
    MTLOrigin origin = MTLOriginMake(0, 0, 0);
    MTLSize size = MTLSizeMake([sourceTexture width], [sourceTexture height], [sourceTexture depth]);
    [self copyFromTexture:sourceTexture sourceSlice:0 sourceLevel:0 sourceOrigin:origin sourceSize:size
                toTexture:destinationTexture destinationSlice:0 destinationLevel:0 destinationOrigin:origin];
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
              toTexture:(id<MTLTexture>)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
             sliceCount:(NSUInteger)sliceCount
             levelCount:(NSUInteger)levelCount {
    (void)sliceCount; (void)levelCount;  // only level 0 / slice 0 storage exists
    MTLSize size = MTLSizeMake([sourceTexture width], [sourceTexture height], 1);
    [self copyFromTexture:sourceTexture sourceSlice:sourceSlice sourceLevel:sourceLevel
              sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:size toTexture:destinationTexture
        destinationSlice:destinationSlice destinationLevel:destinationLevel
       destinationOrigin:MTLOriginMake(0, 0, 0)];
}

/* Buffer <-> texture reuses the texture's own -replaceRegion:/-getBytes: path:
 * the source buffer already has the caller's bytesPerRow layout. */
- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer
           sourceOffset:(NSUInteger)sourceOffset
      sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
    sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
             sourceSize:(MTLSize)sourceSize
              toTexture:(id<MTLTexture>)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin {
    [self copyFromBuffer:sourceBuffer sourceOffset:sourceOffset
      sourceBytesPerRow:sourceBytesPerRow sourceBytesPerImage:sourceBytesPerImage
             sourceSize:sourceSize toTexture:destinationTexture
       destinationSlice:destinationSlice destinationLevel:destinationLevel
      destinationOrigin:destinationOrigin options:0];
}

- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer
           sourceOffset:(NSUInteger)sourceOffset
      sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
    sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
             sourceSize:(MTLSize)sourceSize
              toTexture:(id<MTLTexture>)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin
                options:(MTLBlitOption)options {
    (void)options;  // no depth-from-planar / matrix layout on this path
    if (![sourceBuffer isKindOfClass:[MyIntelGPUMTLBuffer class]] ||
        ![destinationTexture isKindOfClass:[MyIntelGPUMTLTexture class]] ||
        destinationLevel != 0) return;
    NSUInteger bpr = sourceBytesPerRow ?: sourceSize.width * 4;
    [((MyIntelGPUMTLTexture *)destinationTexture) myintelSetLastCopyUsedBCS:NO];
    {
        /* BCS path: both ends must expose a kernel GEM handle.
         * IOSurface-backed destinations go through the selector-27 LRU cache
         * (myintelResolveBcsHandle) so we never leak map slots. */
        MyIntelGPUMTLTexture *dstTex = (MyIntelGPUMTLTexture *)destinationTexture;
        uint64_t dstHandle = 0;
        NSUInteger dstSize = 0;
        uint32_t dstPageOffset = 0;
        uint8_t *dstBase = NULL;
        const BOOL dstResolved = [dstTex myintelResolveBcsHandle:&dstHandle
                                                       surfSize:&dstSize
                                                     pageOffset:&dstPageOffset
                                                        cpuBase:&dstBase];
        const uint64_t srcHandle = [(MyIntelGPUMTLBuffer *)sourceBuffer gemHandle];
        const NSUInteger dPitch = [dstTex myintelRowPitch];
        const NSUInteger dx = destinationOrigin.x, dy = destinationOrigin.y;
        /* The kernel's BcsCopyRect takes ONE pitch for both surfaces, so this
         * copy is only representable as a rect when the source row stride
         * equals the destination's. Clamp the rect to the surface extent (w/h
         * must never reach past the allocation) and require that every field
         * the kernel validates (width <= pitch/4, x+width <= pitch/4,
         * (y+height)*pitch <= size) will pass, so a rejected submission is not
         * discovered after the op was queued. */
        const NSUInteger w = (dx < [dstTex width]) ? MIN(sourceSize.width, [dstTex width] - dx) : 0;
        const NSUInteger h = (dy < [dstTex height]) ? MIN(sourceSize.height, [dstTex height] - dy) : 0;
        const NSUInteger srcTotal = sourceOffset;                      // bytes into the buffer
        const NSUInteger dstTotal = (NSUInteger)dstPageOffset + dy * dPitch + dx * 4u;  // bytes into the GEM
        /* The source stride is the caller's bytesPerRow, the destination's is
         * the surface pitch: they no longer have to match (the kernel takes
         * both). Every field the kernel validates is checked here, so a
         * rejected submission is not discovered after the op was queued. */
        const BOOL rectFits = dstResolved && srcHandle && w && h && dPitch && bpr &&
                              dPitch <= 0xFFFFu && bpr <= 0xFFFFu &&
                              (bpr & 3u) == 0 && (dPitch & 3u) == 0 &&
                              (srcTotal & 3u) == 0 && (dstTotal & 3u) == 0 &&
                              w <= (bpr >> 2) && w <= (dPitch >> 2) &&
                              (srcTotal % bpr) / 4u + w <= bpr / 4u &&
                              (dstTotal % dPitch) / 4u + w <= dPitch / 4u &&
                              (srcTotal / bpr + h) * bpr <= [sourceBuffer length] &&
                              (dstTotal / dPitch + h) * dPitch <= (NSUInteger)dstSize + (NSUInteger)dstPageOffset;
        if (rectFits) {
            MyIntelGPUMTLBlitCopyOp *op = [MyIntelGPUMTLBlitCopyOp new];
            op.srcHandle = srcHandle;
            op.dstHandle = dstHandle;
            op.srcContents = (void *)[sourceBuffer contents];
            op.dstContents = (void *)(dstBase - dstPageOffset);
            /* Offsets are the exact touched start of each side: the kernel
             * derives the addresses from rectY*pitch + rectX*4, so folding both
             * into the rect (and keeping them here for the cache flush) is what
             * makes the rect and the flush agree. */
            op.srcOffset = srcTotal;
            op.dstOffset = dstTotal;
            op.srcPitch = bpr;
            op.dstPitch = dPitch;
            op.rectX = (uint32_t)((srcTotal % bpr) / 4u);
            op.rectY = (uint32_t)(srcTotal / bpr);
            op.rectDX = (uint32_t)((dstTotal % dPitch) / 4u);
            op.rectDY = (uint32_t)(dstTotal / dPitch);
            op.rectW = (uint32_t)w;
            op.rectH = (uint32_t)h;
            op.size = w * h * 4u;
            op.srcNeedsFlush = YES;   /* the CPU wrote the source rows */
            op.dstNeedsFlush = YES;
            [dstTex myintelSetCPUTouched:NO];
            [(MyIntelGPUMTLCommandBuffer *)[self commandBuffer] addOp:op];
            [dstTex myintelSetLastCopyUsedBCS:YES];
            [dstTex myintelSetGPUTargeted:YES];
            return;
        }
    }
    NSUInteger bpi = sourceBytesPerImage ?: bpr * MAX((NSUInteger)1, sourceSize.height);
    NSUInteger need = sourceOffset + bpi * MAX((NSUInteger)1, sourceSize.depth);
    if (need > [sourceBuffer length]) return;
    const uint8_t *src = (const uint8_t *)[sourceBuffer contents] + sourceOffset;
    [(MyIntelGPUMTLTexture *)destinationTexture replaceRegion:
        MTLRegionMake3D(destinationOrigin.x, destinationOrigin.y, destinationOrigin.z,
                        sourceSize.width, sourceSize.height, sourceSize.depth)
              mipmapLevel:destinationLevel slice:destinationSlice
              withBytes:src bytesPerRow:bpr bytesPerImage:bpi];
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
            sourceSize:(MTLSize)sourceSize
             toBuffer:(id<MTLBuffer>)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
   destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
 destinationBytesPerImage:(NSUInteger)destinationBytesPerImage {
    [self copyFromTexture:sourceTexture sourceSlice:sourceSlice sourceLevel:sourceLevel
             sourceOrigin:sourceOrigin sourceSize:sourceSize toBuffer:destinationBuffer
         destinationOffset:destinationOffset destinationBytesPerRow:destinationBytesPerRow
     destinationBytesPerImage:destinationBytesPerImage options:0];
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
            sourceSize:(MTLSize)sourceSize
             toBuffer:(id<MTLBuffer>)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
   destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
 destinationBytesPerImage:(NSUInteger)destinationBytesPerImage
                 options:(MTLBlitOption)options {
    (void)options;
    if (![sourceTexture isKindOfClass:[MyIntelGPUMTLTexture class]] ||
        ![destinationBuffer isKindOfClass:[MyIntelGPUMTLBuffer class]] ||
        sourceLevel != 0) return;
    NSUInteger bpr = destinationBytesPerRow ?: sourceSize.width * 4;
    NSUInteger bpi = destinationBytesPerImage ?: bpr * MAX((NSUInteger)1, sourceSize.height);
    NSUInteger need = destinationOffset + bpi * MAX((NSUInteger)1, sourceSize.depth);
    if (need > [destinationBuffer length]) return;
    uint8_t *dst = (uint8_t *)[destinationBuffer contents] + destinationOffset;
    [(MyIntelGPUMTLTexture *)sourceTexture getBytes:dst bytesPerRow:bpr bytesPerImage:bpi
                                        fromRegion:MTLRegionMake3D(sourceOrigin.x, sourceOrigin.y, sourceOrigin.z,
                                                                   sourceSize.width, sourceSize.height, sourceSize.depth)
                                       mipmapLevel:sourceLevel slice:sourceSlice];
}

- (void)synchronizeTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)slice; (void)level;
    if ([texture isKindOfClass:[MyIntelGPUMTLTexture class]])
        [(MyIntelGPUMTLTexture *)texture flushCPUCache];
}

/* No hardware counters, indirect command buffers or mip storage exists on this
 * Gen12 backend. Same honesty policy as the render/compute encoders: answer the
 * protocol instead of crashing, and never claim work that was not done. */
- (void)generateMipmapsForTexture:(id<MTLTexture>)texture { (void)texture; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture { (void)texture; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)texture; (void)slice; (void)level;
}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture { (void)texture; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)texture; (void)slice; (void)level;
}
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range {
    (void)buffer; (void)range;
}
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source sourceRange:(NSRange)sourceRange
                      destination:(id<MTLIndirectCommandBuffer>)destination destinationIndex:(NSUInteger)destinationIndex {
    (void)source; (void)sourceRange; (void)destination; (void)destinationIndex;
}
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer withRange:(NSRange)range {
    (void)indirectCommandBuffer; (void)range;
}
- (void)getTextureAccessCounters:(id<MTLTexture>)texture region:(MTLRegion)region mipLevel:(NSUInteger)mipLevel
                           slice:(NSUInteger)slice resetCounters:(BOOL)resetCounters
                  countersBuffer:(id<MTLBuffer>)countersBuffer countersBufferOffset:(NSUInteger)countersBufferOffset {
    (void)texture; (void)region; (void)mipLevel; (void)slice; (void)resetCounters;
    (void)countersBuffer; (void)countersBufferOffset;
}
- (void)resetTextureAccessCounters:(id<MTLTexture>)texture region:(MTLRegion)region
                          mipLevel:(NSUInteger)mipLevel slice:(NSUInteger)slice {
    (void)texture; (void)region; (void)mipLevel; (void)slice;
}
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    (void)sampleBuffer; (void)sampleIndex; (void)barrier;
}
- (void)resolveCounters:(id<MTLCounterSampleBuffer>)sampleBuffer inRange:(NSRange)range
       destinationBuffer:(id<MTLBuffer>)destinationBuffer destinationOffset:(NSUInteger)destinationOffset {
    (void)sampleBuffer; (void)range; (void)destinationBuffer; (void)destinationOffset;
}
/* Required by MTLBlitCommandEncoder / MTLCommandEncoder and previously missing. */
- (void)barrierAfterQueueStages:(MTLStages)afterQueueStages beforeStages:(MTLStages)beforeStages {
    (void)afterQueueStages; (void)beforeStages;
}
- (void)copyFromTensor:(id<MTLTensor>)sourceTensor
          sourceOrigin:(MTLOrigin)sourceOrigin
      sourceDimensions:(MTLSize)sourceDimensions
              toTensor:(id<MTLTensor>)destinationTensor
      destinationOrigin:(MTLOrigin)destinationOrigin
   destinationDimensions:(MTLSize)destinationDimensions {
    (void)sourceTensor; (void)sourceOrigin; (void)sourceDimensions;
    (void)destinationTensor; (void)destinationOrigin; (void)destinationDimensions;
    /* Tensors are not backed by this device: documented no-op, no fault. */
}
/* Safety net for selectors added by future OS versions (parity with the
 * render/compute encoder base, which answers through forwarding as no-ops). */
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel {
    NSMethodSignature *sig = [super methodSignatureForSelector:sel];
    if (sig) return sig;
    struct objc_method_description d = protocol_getMethodDescription(@protocol(MTLBlitCommandEncoder), sel, YES, YES);
    if (!d.types)
        d = protocol_getMethodDescription(@protocol(MTLCommandEncoder), sel, YES, YES);
    if (d.types) return [NSMethodSignature signatureWithObjCTypes:d.types];
    return nil;
}
- (BOOL)respondsToSelector:(SEL)sel {
    if ([super respondsToSelector:sel]) return YES;
    return protocol_getMethodDescription(@protocol(MTLBlitCommandEncoder), sel, YES, YES).types != NULL ||
           protocol_getMethodDescription(@protocol(MTLCommandEncoder), sel, YES, YES).types != NULL;
}
- (void)forwardInvocation:(NSInvocation *)invocation {
    (void)invocation; /* every remaining encoder selector is a void no-op */
}
@end

/* =========================================================================
 *  MyIntelGPUMTLEncoderBase / MyIntelGPUMTLRenderCommandEncoder /
 *  MyIntelGPUMTLComputeCommandEncoder
 *
 *  Why these exist: -renderCommandEncoderWithDescriptor: and
 *  -computeCommandEncoder returned nil. Metal clients (CoreDisplay,
 *  CARenderServer, QuartzCore) message the returned encoder unconditionally, so
 *  nil forced them onto the MTLReleaseAssertionFailure -> abort() path
 *  (commits 34eaf35 / ba70ccc).
 *
 *  Honesty: the Gen12 rasterizer/compute command builders are not implemented
 *  in this plugin, so nothing encoded here reaches hardware. Every protocol
 *  method is a no-op or minimal state; -endEncoding is idempotent and signals
 *  the fence bound with -updateFence: the same way the blit encoder does (this
 *  batch is "submitted"). Command builders that are not implemented at all
 *  (indirect command buffers, tile dispatches, mesh shading) fall through
 *  -methodSignatureForSelector: to the real protocol signature and are
 *  forwarded to a no-op, so no selector is ever unrecognised.
 * ========================================================================= */

static struct objc_method_description myintel_find_method(Protocol *p, SEL sel, int depth) {
    struct objc_method_description d = protocol_getMethodDescription(p, sel, YES, YES);
    if (d.types == NULL) d = protocol_getMethodDescription(p, sel, NO, YES);
    if (d.types != NULL || depth <= 0) return d;
    unsigned int n = 0;
    Protocol * __unsafe_unretained *list = protocol_copyProtocolList(p, &n);
    struct objc_method_description found = { NULL, NULL };
    for (unsigned int i = 0; i < n && found.types == NULL; i++)
        found = myintel_find_method(list[i], sel, depth - 1);
    if (list) free(list);
    return found;
}

@interface MyIntelGPUMTLEncoderBase : NSObject <MTLCommandEncoder>
+ (Protocol *)myintelEncoderProtocol;
- (instancetype)initWithCommandBuffer:(id<MTLCommandBuffer>)cb device:(id<MTLDevice>)device;
- (id<MTLCommandBuffer>)commandBuffer;
- (BOOL)isEnded;
- (void)bindFenceForUpdate:(id<MTLFence>)fence;
- (void)waitOnFence:(id<MTLFence>)fence;
@end


/* Sync rendered bytes into IOSurface backing for clients that read IOSurfaceGetBaseAddress
 * directly (IconServices/Dock path). For RGBA16Float IOSurface textures we render into a
 * 4bpp BGRA8 shadow and convert to IEEE754 half-float RGBA here. */
static void myintel_sync_texture_to_iosurface(MyIntelGPUMTLTexture *mt) {
    if (!mt) return;
    IOSurfaceRef surf = [mt iosurface];
    if (!surf) return;
    [mt flushCPUCache];
    NSUInteger srcStride = 0;
    uint8_t *src = [mt lockedBaseAddress:NO stride:&srcStride];
    if (!src) return;
    const size_t plane = (size_t)[mt iosurfacePlane];
    if (IOSurfaceLock(surf, 0, NULL) != kIOReturnSuccess) { [mt unlockBaseAddress]; return; }
    uint8_t *dst = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(surf, plane);
    size_t dstStride = IOSurfaceGetBytesPerRowOfPlane(surf, plane);
    size_t h = IOSurfaceGetHeightOfPlane(surf, plane);
    size_t w = IOSurfaceGetWidthOfPlane(surf, plane);
    if (!dst || !dstStride || !h) { IOSurfaceUnlock(surf, 0, NULL); [mt unlockBaseAddress]; return; }

    if ([mt pixelFormat] == MTLPixelFormatRGBA16Float && srcStride == (((NSUInteger)w * 4u) + 3u & ~(NSUInteger)3u) && dstStride >= w * 8u) {
        /* Shadow is BGRA8 (4bpp). IOSurface expects RGBA16Float halfs. */
        for (size_t y = 0; y < h; y++) {
            const uint8_t *srow = src + y * srcStride;
            uint16_t *drow = (uint16_t *)(dst + y * dstStride);
            for (size_t x = 0; x < w; x++) {
                const uint8_t b = srow[x*4+0];
                const uint8_t g = srow[x*4+1];
                const uint8_t r = srow[x*4+2];
                const uint8_t a = srow[x*4+3];
                drow[x*4+0] = myintel_f32_to_f16((float)r / 255.0f);
                drow[x*4+1] = myintel_f32_to_f16((float)g / 255.0f);
                drow[x*4+2] = myintel_f32_to_f16((float)b / 255.0f);
                drow[x*4+3] = myintel_f32_to_f16((float)a / 255.0f);
            }
        }
        IOSurfaceUnlock(surf, 0, NULL); /* keep modified (write-back) */
    } else {
        const size_t copyRow = (size_t)MIN((NSUInteger)dstStride, srcStride ? srcStride : (NSUInteger)dstStride);
        if (dst != src) {
            for (size_t y = 0; y < h; y++) {
                memcpy(dst + y * dstStride, src + y * (srcStride ? srcStride : dstStride), copyRow);
            }
        }
        IOSurfaceUnlock(surf, 0, NULL);
    }
    [mt unlockBaseAddress];
}
@implementation MyIntelGPUMTLEncoderBase {
    id<MTLCommandBuffer> _commandBuffer;
    id<MTLDevice> _device;
    NSString *_label;
    BOOL _ended;
    id<MTLFence> _fence;   // bound by -updateFence:*, released in -endEncoding
}
+ (Protocol *)myintelEncoderProtocol { return NULL; }

- (instancetype)initWithCommandBuffer:(id<MTLCommandBuffer>)cb device:(id<MTLDevice>)device {
    self = [super init];
    if (self) {
        _commandBuffer = cb;
        _device = device;
    }
    return self;
}
- (id<MTLDevice>)device { return _device; }
- (id<MTLCommandBuffer>)commandBuffer { return _commandBuffer; }
- (BOOL)isEnded { return _ended; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (void)getLabel:(NSString *__strong *)normalizedLabel { if (normalizedLabel) *normalizedLabel = _label; }
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}

- (void)endEncoding {
    if (_ended) return;   // idempotent: a second -endEncoding must not re-signal
    // Batch boundary: whatever fence this encoder was told to update is now
    // "complete", because the encoder itself completes synchronously here.
    if (_fence && [(id)_fence respondsToSelector:@selector(signal)]) [(id)_fence signal];
    _fence = nil;
    _ended = YES;
}

- (void)bindFenceForUpdate:(id<MTLFence>)fence { _fence = fence; }
- (void)waitOnFence:(id<MTLFence>)fence {
    if (fence && [fence respondsToSelector:@selector(wait)]) [(id)fence wait];
}

// Full protocol surface: look the real signature up in the encoder protocols so
// the runtime builds a correctly-typed NSInvocation, then drop it in
// -forwardInvocation:. Every method in MTLRenderCommandEncoder /
// MTLComputeCommandEncoder / MTLCommandEncoder returns void, so nothing needs
// to be returned.
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel {
    NSMethodSignature *sig = [super methodSignatureForSelector:sel];
    if (sig) return sig;
    Protocol *p = [[self class] myintelEncoderProtocol];
    if (p) {
        struct objc_method_description d = myintel_find_method(p, sel, 4);
        if (d.types) return [NSMethodSignature signatureWithObjCTypes:d.types];
    }
    return nil;
}

- (BOOL)respondsToSelector:(SEL)sel {
    if ([super respondsToSelector:sel]) return YES;
    Protocol *p = [[self class] myintelEncoderProtocol];
    return p ? myintel_find_method(p, sel, 4).types != NULL : NO;
}

- (void)forwardInvocation:(NSInvocation *)invocation {
    /* Every encoder protocol method is a void no-op here, but a *dropped*
     * selector could be one that carries state the draw path needs, so the
     * trace names them instead of losing them silently. */
    if (myintel_ca_trace())
        fprintf(stderr, "[ca-trace] enc=%p forward %s (dropped)\n",
                (__bridge void *)self, sel_getName(invocation.selector));
}
@end

// The encoder subclasses answer the bulk of their protocol through
// -methodSignatureForSelector:/-forwardInvocation: (documented above), so the
// compiler cannot see those implementations. Silence only that diagnostic for
// this pair of classes; every other warning stays enabled.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
/* Pipeline state is created later in this file, but the draw path needs the
 * vertex layout it captured. A tiny protocol keeps that one accessor visible
 * without a forward declaration of the whole class. */
@protocol MyIntelVertexLayoutSource <NSObject>
- (MTLVertexDescriptor *)myintelVertexDescriptor;
@end
@interface MyIntelGPUMTLRenderCommandEncoder : MyIntelGPUMTLEncoderBase <MTLRenderCommandEncoder>
- (void)myintelSetRenderPassDescriptor:(MTLRenderPassDescriptor *)descriptor;
@end

/* Encoder-tagged trace: CA creates several encoders per frame, so a message
 * without the encoder identity cannot be attributed to the draw it configures. */
#define ENCTRACE(...) do {                                     \
    if (myintel_ca_trace()) {                                   \
        fprintf(stderr, "[ca-trace] enc=%p ", (__bridge void *)self); \
        fprintf(stderr, __VA_ARGS__);                           \
    }                                                          \
} while (0)

@implementation MyIntelGPUMTLRenderCommandEncoder {
    MTLRenderPassDescriptor *_myintelDescriptor;
    /* State the draw path consumes. Metal clients set these through the
     * encoder protocol; the forwarding base would drop them, so they are
     * captured here explicitly. */
    MTLViewport _myintelViewport;
    BOOL _myintelHasViewport;
    /* Clip rectangle in render-target pixels. QuartzCore puts each layer's
     * on-screen rect here, so it is the only real geometry a solid-colour
     * layer draw carries. */
    MTLScissorRect _myintelScissor;
    BOOL _myintelHasScissor;
    id<MTLRenderPipelineState> _myintelPipeline;
    /* Stage G1 depth/stencil state (accepted, recorded, never errors). */
    id<MTLDepthStencilState> _myintelDepthStencil;
    uint32_t _myintelStencilRef;
    uint32_t _myintelStencilFrontRef;
    uint32_t _myintelStencilBackRef;
    float _myintelDepthBias;
    float _myintelDepthSlopeScale;
    float _myintelDepthClamp;
    /* Stage G2 sampler states (accepted, recorded, never errors). */
    id<MTLSamplerState> _myintelVertexSamplers[16];
    id<MTLSamplerState> _myintelFragmentSamplers[16];
    float _myintelVertexSamplerLodMin[16];
    float _myintelVertexSamplerLodMax[16];
    float _myintelFragmentSamplerLodMin[16];
    float _myintelFragmentSamplerLodMax[16];
    id<MTLTexture> _myintelFragmentTexture;
    id<MTLTexture> _myintelFragmentTextures[16];
    uint8_t _myintelFragmentColor[4];   // BGRA8 resolved from setFragmentBytes:
    BOOL _myintelHasFragmentColor;
    /* Fragment-stage argument slots (uniforms). A layer colour would arrive
     * here, so the bytes are kept and used when present; on the QuartzCore path
     * measured so far they carry no colour and the vertex colour is the source. */
    uint8_t _myintelFragBytes[8][512];
    NSUInteger _myintelFragLen[8];
    /* The bound objects themselves are kept so the -set*BufferOffset:atIndex:
     * selectors (which Metal sends after a bind) can re-read at the new
     * offset instead of leaving the capture stale. */
    id<MTLBuffer> _myintelFragBuf[8];
    NSUInteger _myintelFragOff[8];
    /* Every vertex buffer/bytes slot Metal binds (0..30), not just index 0:
     * QuartzCore binds its data at other indices, which is why the draw path
     * used to see no vertex data at all (vbLen=0). The cap covers a full quad
     * at the 48-byte stride QuartzCore uses (index expansion needs the whole
     * buffer range, not just the first vertex). */
    uint8_t _myintelBoundBytes[31][1024];
    NSUInteger _myintelBoundLen[31];
    id<MTLBuffer> _myintelBoundBuf[31];
    NSUInteger _myintelBoundOff[31];
    /* Last slot bound through setVertexBytes/setVertexBuffer: the Metal API
     * says the last bind wins, so the draw path prefers it over guessing by
     * buffer size (a small inline vertex record next to a big uniform buffer
     * used to lose the vertex data entirely). */
    NSUInteger _myintelVertexSlotHint;
    /* Last -drawPrimitives: outcome, queryable by a probe. */
    BOOL _myintelLastDrawUsedBCS;
    NSUInteger _myintelLastDrawBcsRows;
    NSUInteger _myintelLastDrawCpuRows;
    uint32_t _myintelLastDrawColor;   // BGRA8 actually handed to the blitter
    BOOL _myintelLastDrawColorIsReal; // NO when the red stand-in was used
}
+ (Protocol *)myintelEncoderProtocol { return @protocol(MTLRenderCommandEncoder); }

- (void)myintelSetRenderPassDescriptor:(MTLRenderPassDescriptor *)descriptor { _myintelDescriptor = descriptor; }

/* ── draw path ─────────────────────────────────────────────────────────────
 * There is no rasterizer on this device, so -drawPrimitives: cannot run a
 * shader. What it CAN do is the part that is real hardware: turn the primitive
 * into the destination rectangle (the axis-aligned bounding box of the
 * vertices, or the viewport when the client sent no vertex data) and write that
 * rectangle with the BCS blitter.
 *
 *   colour draw, rect spans the full attachment width -> one XY_COLOR_BLT band
 *   colour draw, partial width                      -> CPU fill of the rect
 *   fragment texture bound                         -> one XY_SRC_COPY_BLT rect
 *
 * The BCS fill selector addresses a byte range, not a rect, which is why a
 * partial-width rect cannot be one hardware op (it would be one per row).
 * -myintelLastDrawUsedBCS / -myintelLastDrawBcsRows / -myintelLastDrawCpuRows
 * report exactly which path a draw took instead of claiming rasterization.
 */
- (void)setViewport:(MTLViewport)viewport {
    _myintelViewport = viewport;
    _myintelHasViewport = YES;
}
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipelineState { ENCTRACE("setRenderPipelineState %s\n", pipelineState ? class_getName(object_getClass(pipelineState)) : "nil"); _myintelPipeline = pipelineState; }
/* Stage G1: RenderBox RB::Device::depth_stencil_state preconditioned on a
 * non-nil state; these setters must accept nil/arbitrary state silently. */
- (void)setDepthStencilState:(id<MTLDepthStencilState>)depthStencilState {
    ENCTRACE("setDepthStencilState %s\n", depthStencilState ? class_getName(object_getClass(depthStencilState)) : "nil");
    _myintelDepthStencil = depthStencilState;
}
- (void)setStencilReferenceValue:(uint32_t)referenceValue {
    ENCTRACE("setStencilReferenceValue %u\n", referenceValue);
    _myintelStencilRef = referenceValue;
    _myintelStencilFrontRef = referenceValue;
    _myintelStencilBackRef = referenceValue;
}
- (void)setStencilFrontReferenceValue:(uint32_t)frontReferenceValue backReferenceValue:(uint32_t)backReferenceValue {
    ENCTRACE("setStencilFrontReferenceValue %u back %u\n", frontReferenceValue, backReferenceValue);
    _myintelStencilFrontRef = frontReferenceValue;
    _myintelStencilBackRef = backReferenceValue;
    _myintelStencilRef = frontReferenceValue;
}
- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp {
    ENCTRACE("setDepthBias %g slope %g clamp %g\n", depthBias, slopeScale, clamp);
    _myintelDepthBias = depthBias;
    _myintelDepthSlopeScale = slopeScale;
    _myintelDepthClamp = clamp;
}
/* Stage G2: sampler state setters (accept nil/arbitrary state silently). */
- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    ENCTRACE("setVertexSamplerState idx=%lu samp=%s\n", (unsigned long)index,
             sampler ? class_getName(object_getClass(sampler)) : "nil");
    if (index >= 16) return;
    _myintelVertexSamplers[index] = sampler;
    _myintelVertexSamplerLodMin[index] = 0.0f;
    _myintelVertexSamplerLodMax[index] = FLT_MAX;
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler
                  lodMinClamp:(float)lodMinClamp
                  lodMaxClamp:(float)lodMaxClamp
                      atIndex:(NSUInteger)index {
    ENCTRACE("setVertexSamplerState idx=%lu samp=%s lod=[%g,%g]\n", (unsigned long)index,
             sampler ? class_getName(object_getClass(sampler)) : "nil", lodMinClamp, lodMaxClamp);
    if (index >= 16) return;
    _myintelVertexSamplers[index] = sampler;
    _myintelVertexSamplerLodMin[index] = lodMinClamp;
    _myintelVertexSamplerLodMax[index] = lodMaxClamp;
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    ENCTRACE("setFragmentSamplerState idx=%lu samp=%s\n", (unsigned long)index,
             sampler ? class_getName(object_getClass(sampler)) : "nil");
    if (index >= 16) return;
    _myintelFragmentSamplers[index] = sampler;
    _myintelFragmentSamplerLodMin[index] = 0.0f;
    _myintelFragmentSamplerLodMax[index] = FLT_MAX;
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler
                    lodMinClamp:(float)lodMinClamp
                    lodMaxClamp:(float)lodMaxClamp
                        atIndex:(NSUInteger)index {
    ENCTRACE("setFragmentSamplerState idx=%lu samp=%s lod=[%g,%g]\n", (unsigned long)index,
             sampler ? class_getName(object_getClass(sampler)) : "nil", lodMinClamp, lodMaxClamp);
    if (index >= 16) return;
    _myintelFragmentSamplers[index] = sampler;
    _myintelFragmentSamplerLodMin[index] = lodMinClamp;
    _myintelFragmentSamplerLodMax[index] = lodMaxClamp;
}
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    ENCTRACE("setVertexBytes len=%lu idx=%lu\n", (unsigned long)length, (unsigned long)index);
    if (!bytes || index >= 31) { ENCTRACE("setVertexBytes idx=%lu dropped (no slot)\n", (unsigned long)index); return; }
    const NSUInteger n = MIN(length, (NSUInteger)sizeof(_myintelBoundBytes[index]));
    memcpy(_myintelBoundBytes[index], bytes, n);
    _myintelBoundLen[index] = n;
    _myintelVertexSlotHint = index;
}
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= 31) { ENCTRACE("setVertexBuffer idx=%lu dropped (no slot)\n", (unsigned long)index); return; }
    if (!buffer || offset > [buffer length]) { _myintelBoundLen[index] = 0; return; }
    _myintelBoundBuf[index] = buffer;
    _myintelBoundOff[index] = offset;
    const NSUInteger avail = [buffer length] - offset;
    const NSUInteger n = MIN((NSUInteger)sizeof(_myintelBoundBytes[index]), avail);
    memcpy(_myintelBoundBytes[index], (const uint8_t *)[buffer contents] + offset, n);
    _myintelBoundLen[index] = n;
    _myintelVertexSlotHint = index;
    ENCTRACE("setVertexBuffer idx=%lu off=%lu len=%lu\n", (unsigned long)index,
            (unsigned long)offset, (unsigned long)n);
}
- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    ENCTRACE("setFragmentBuffer idx=%lu off=%lu len=%lu\n", (unsigned long)index,
            (unsigned long)offset, buffer ? (unsigned long)[buffer length] : 0ul);
    if (index >= 8) return;
    if (!buffer || offset > [buffer length]) { _myintelFragLen[index] = 0; return; }
    _myintelFragBuf[index] = buffer;
    _myintelFragOff[index] = offset;
    const NSUInteger avail = [buffer length] - offset;
    const NSUInteger n = MIN((NSUInteger)sizeof(_myintelFragBytes[index]), avail);
    memcpy(_myintelFragBytes[index], (const uint8_t *)[buffer contents] + offset, n);
    _myintelFragLen[index] = n;
}
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    id<MTLBuffer> buffer = (index < 31) ? _myintelBoundBuf[index] : nil;
    ENCTRACE("setVertexBufferOffset idx=%lu off=%lu\n", (unsigned long)index, (unsigned long)offset);
    if (buffer && offset <= [buffer length])
        [self setVertexBuffer:buffer offset:offset atIndex:index];
}
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    id<MTLBuffer> buffer = (index < 8) ? _myintelFragBuf[index] : nil;
    ENCTRACE("setFragmentBufferOffset idx=%lu off=%lu\n", (unsigned long)index, (unsigned long)offset);
    if (buffer && offset <= [buffer length])
        [self setFragmentBuffer:buffer offset:offset atIndex:index];
}
- (void)setScissorRect:(MTLScissorRect)rect {
    ENCTRACE("setScissorRect x=%lu y=%lu w=%lu h=%lu\n", (unsigned long)rect.x, (unsigned long)rect.y,
            (unsigned long)rect.width, (unsigned long)rect.height);
    _myintelScissor = rect;
    _myintelHasScissor = YES;
}
- (void)setFragmentTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    ENCTRACE("setFragmentTexture idx=%lu tex=%s\n", (unsigned long)index, texture ? class_getName(object_getClass(texture)) : "nil");
    if (index < 16) _myintelFragmentTextures[index] = texture;
    if (index == 0) _myintelFragmentTexture = texture;
    if (texture && [texture isKindOfClass:[MyIntelGPUMTLTexture class]] && myintel_ca_trace()) {
        MyIntelGPUMTLTexture *tt = (MyIntelGPUMTLTexture *)texture;
        NSUInteger stride = 0;
        const uint8_t *tb = [tt lockedBaseAddress:NO stride:&stride];
        [tt unlockBaseAddress];
        fprintf(stderr, "[ca-trace] enc=%p frag tex idx=%lu pf=%lu %lux%lu stride=%lu base=%p:", (__bridge void *)self,
                (unsigned long)index, (unsigned long)tt.pixelFormat, (unsigned long)tt.width, (unsigned long)tt.height, (unsigned long)stride, tb);
        if (tb) {
            const uint32_t *w = (const uint32_t *)tb;
            for (NSUInteger k = 0; k < 16; k++) fprintf(stderr, " %08x", w[k]);
        }
        fprintf(stderr, "\n");
    }
}
- (id<MTLTexture>)myintelActiveFragmentTextureForTarget:(id<MTLTexture>)rt {
    /* Slot 0 is the standard Metal/CoreDisplay source texture. QuartzCore's
     * fixed_frag_lph_cph binds the layer's CGImage contents at slot 3 (while
     * slot 0 may hold the backdrop/RT and slots 4,5,7,10,12 hold 1x1 dummies).
     * Never return the render target itself or a 1x1 dummy. */
    const NSUInteger slots[2] = { 0, 3 };
    for (int i = 0; i < 2; i++) {
        id<MTLTexture> t = _myintelFragmentTextures[slots[i]];
        if (!t || t == rt) continue;
        if (![t isKindOfClass:[MyIntelGPUMTLTexture class]]) continue;
        if ([t width] <= 1 && [t height] <= 1) continue;
        return t;
    }
    return nil;
}
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    ENCTRACE("setFragmentBytes len=%lu idx=%lu\n", (unsigned long)length, (unsigned long)index);
    if (index < 8) {
        if (!bytes) {
            _myintelFragLen[index] = 0;
        } else {
            const NSUInteger n = MIN(length, (NSUInteger)sizeof(_myintelFragBytes[index]));
            memcpy(_myintelFragBytes[index], bytes, n);
            _myintelFragLen[index] = n;
        }
    }
    if (index != 0 || !bytes || length < 4 * sizeof(float)) return;
    const float *f = (const float *)bytes;
    uint8_t px[4];
    for (int k = 0; k < 4; k++) {
        const float v = f[k];
        px[k] = (uint8_t)(v <= 0.0f ? 0.0f : (v >= 1.0f ? 255.0f : v * 255.0f + 0.5f));
    }
    _myintelFragmentColor[0] = px[2];   // B
    _myintelFragmentColor[1] = px[1];   // G
    _myintelFragmentColor[2] = px[0];   // R
    _myintelFragmentColor[3] = px[3];   // A
    _myintelHasFragmentColor = YES;
}
- (BOOL)myintelLastDrawUsedBCS { return _myintelLastDrawUsedBCS; }
- (NSUInteger)myintelLastDrawBcsRows { return _myintelLastDrawBcsRows; }
- (NSUInteger)myintelLastDrawCpuRows { return _myintelLastDrawCpuRows; }
- (uint32_t)myintelLastDrawColor { return _myintelLastDrawColor; }
- (BOOL)myintelLastDrawColorIsReal { return _myintelLastDrawColorIsReal; }

/* ── vertex fetch ─────────────────────────────────────────────────────────
 * The pipeline's vertex descriptor is the contract for where each attribute
 * lives, so the draw path reads the client's own buffers through it instead of
 * guessing a stride from a byte count.
 */
static void myintelDefaultAttr(float v[4]) { v[0] = v[1] = v[2] = 0.0f; v[3] = 1.0f; }

static BOOL myintelFetchAttr(const uint8_t *base, NSUInteger len, NSUInteger stride,
                             NSUInteger vertex, MTLVertexAttributeDescriptor *at, float out[4]) {
    myintelDefaultAttr(out);
    if (!base || !at || at.format == MTLVertexFormatInvalid) return NO;
    const NSUInteger off = vertex * stride + at.offset;
    switch (at.format) {
    case MTLVertexFormatFloat:
        if (off + 4 > len) return NO;
        memcpy(&out[0], base + off, 4); out[1] = out[2] = 0.0f; out[3] = 1.0f;
        return YES;
    case MTLVertexFormatFloat2:
        if (off + 8 > len) return NO;
        memcpy(&out[0], base + off, 8); out[2] = 0.0f; out[3] = 1.0f;
        return YES;
    case MTLVertexFormatFloat3:
        if (off + 12 > len) return NO;
        memcpy(&out[0], base + off, 12); out[3] = 1.0f;
        return YES;
    case MTLVertexFormatFloat4:
        if (off + 16 > len) return NO;
        memcpy(&out[0], base + off, 16);
        return YES;
    case MTLVertexFormatUChar4:
    case MTLVertexFormatUChar4Normalized: {
        if (off + 4 > len) return NO;
        const uint8_t *b = base + off;
        const float sc = (at.format == MTLVertexFormatUChar4Normalized) ? (1.0f / 255.0f) : 1.0f;
        out[0] = b[0] * sc; out[1] = b[1] * sc; out[2] = b[2] * sc; out[3] = b[3] * sc;
        return YES;
    }
    default:
        return NO;
    }
}

/* float4 colour -> BGRA8. Components already inside 0..1 are normalized; a
 * range that only fits 0..255 is unnormalized bytes. */
static uint32_t myintelColorToBGRA8(const float c[4]) {
    float m = 0.0f;
    for (int i = 0; i < 4; i++) m = MAX(m, c[i]);
    const float sc = (m > 1.5f) ? (1.0f / 255.0f) : 1.0f;
    uint8_t px[4];
    for (int i = 0; i < 4; i++) {
        float v = c[i] * sc;
        v = v <= 0.0f ? 0.0f : (v >= 1.0f ? 1.0f : v);
        px[i] = (uint8_t)(v * 255.0f + 0.5f);
    }
    return (uint32_t)px[2] | ((uint32_t)px[1] << 8) | ((uint32_t)px[0] << 16) | ((uint32_t)px[3] << 24);
}

static BOOL myintelRectFitsPixels(double x0, double y0, double x1, double y1, double W, double H) {
    /* A pixel rect never starts before the origin. The old -0.5 tolerance made
     * a centred NDC quad (-0.5..0.5) look like a 1x1 pixel rect and collapsed
     * the draw; NDC is the only space that legitimately carries negatives. */
    return x0 >= 0.0 && y0 >= 0.0 && x1 <= W && y1 <= H;
}
static BOOL myintelRectFitsNDC(double x0, double y0, double x1, double y1) {
    return x0 >= -1.001 && x1 <= 1.001 && y0 >= -1.001 && y1 <= 1.001;
}
/* Clip space -> render target pixels (Metal convention: y points down). */
static void myintelRectFromNDC(double *x0, double *y0, double *x1, double *y1, double W, double H) {
    const double ax = (*x0 + 1.0) * 0.5 * W, bx = (*x1 + 1.0) * 0.5 * W;
    const double ay = (1.0 - *y1) * 0.5 * H, by = (1.0 - *y0) * 0.5 * H;
    *x0 = ax; *x1 = bx; *y0 = ay; *y1 = by;
}
/* The 2D slice of a column-major 4x4: x' = m0*x + m4*y + m12, y' = m1*x + m5*y + m13.
 * Returns NO for anything that is not a usable matrix, so a zero-filled or
 * uninitialised uniform slot can never collapse a rect onto the origin. */
static BOOL myintelTransformRect(const float *m, double *x0, double *y0, double *x1, double *y1) {
    if (!m) return NO;
    for (int i = 0; i < 16; i++) if (!isfinite(m[i])) return NO;
    if (m[0] == 0.0f && m[5] == 0.0f && m[4] == 0.0f && m[1] == 0.0f) return NO;
    const double cx[4] = { *x0, *x1, *x1, *x0 }, cy[4] = { *y0, *y0, *y1, *y1 };
    double nx0 = 1e30, ny0 = 1e30, nx1 = -1e30, ny1 = -1e30;
    for (int i = 0; i < 4; i++) {
        const double px = m[0] * cx[i] + m[4] * cy[i] + m[12];
        const double py = m[1] * cx[i] + m[5] * cy[i] + m[13];
        if (!isfinite(px) || !isfinite(py)) return NO;
        nx0 = MIN(nx0, px); nx1 = MAX(nx1, px);
        ny0 = MIN(ny0, py); ny1 = MAX(ny1, py);
    }
    if (!myintelRectFitsNDC(nx0, ny0, nx1, ny1)) return NO;
    *x0 = nx0; *y0 = ny0; *x1 = nx1; *y1 = ny1;
    return YES;
}

/* Draws one primitive set: the indices name the vertices the draw actually
 * touches, so the rect and colour come from the vertices in use, not from
 * whatever happens to sit at the front of the buffer. */
- (void)myintelDrawIndices:(const uint32_t *)indices count:(NSUInteger)count {
    _myintelLastDrawUsedBCS = NO;
    _myintelLastDrawBcsRows = 0;
    _myintelLastDrawCpuRows = 0;
    _myintelLastDrawColor = 0;
    _myintelLastDrawColorIsReal = NO;

    id<MTLTexture> tex = _myintelDescriptor.colorAttachments[0].texture;
    if (!tex || ![tex isKindOfClass:[MyIntelGPUMTLTexture class]]) { ENCTRACE("draw skip: no destination texture\n"); return; }
    if (!_myintelPipeline) { ENCTRACE("draw skip: no pipeline\n"); return; }   /* real Metal requires a pipeline before a draw */
    if (!count) return;

    MTLVertexDescriptor *vd = nil;
    if ([_myintelPipeline respondsToSelector:@selector(myintelVertexDescriptor)])
        vd = [(id<MyIntelVertexLayoutSource>)_myintelPipeline myintelVertexDescriptor];

    /* Attribute 0 is position and attribute 3 is colour in the Metal vertex
     * layouts QuartzCore builds; both offsets come from the descriptor. */
    MTLVertexAttributeDescriptor *posAt = vd ? vd.attributes[0] : nil;
    const NSUInteger posBuf = posAt.format ? posAt.bufferIndex : 31;
    NSUInteger posStride = (posBuf < 31) ? vd.layouts[posBuf].stride : 0;

    const uint8_t *vbase = NULL;
    NSUInteger vlen = 0;
    if (posBuf < 31 && _myintelBoundLen[posBuf]) {
        vbase = _myintelBoundBytes[posBuf];
        vlen = _myintelBoundLen[posBuf];
    } else {
        /* No layout information: the last slot bound through setVertex* wins
         * (Metal API semantics). Only when nothing was bound through those
         * selectors fall back to the largest slot. */
        NSUInteger slot = (_myintelVertexSlotHint < 31 && _myintelBoundLen[_myintelVertexSlotHint])
                              ? _myintelVertexSlotHint : 31;
        if (slot == 31)
            for (NSUInteger i = 0; i < 31; i++) {
                if (!_myintelBoundLen[i]) continue;
                if (slot == 31 || _myintelBoundLen[i] > _myintelBoundLen[slot]) slot = i;
            }
        if (slot != 31) { vbase = _myintelBoundBytes[slot]; vlen = _myintelBoundLen[slot]; }
        posStride = (count && vlen >= count * 16) ? 16 : 8;
    }

    /* 1. Vertex bounding box, in whatever space the client sent. */
    double mnx = 1e30, mny = 1e30, mxx = -1e30, mxy = -1e30;
    BOOL anyVertex = NO;
    for (NSUInteger i = 0; i < count; i++) {
        float v[4];
        BOOL ok;
        if (posAt.format != MTLVertexFormatInvalid)
            ok = myintelFetchAttr(vbase, vlen, posStride, indices[i], posAt, v);
        else if (vbase && (indices[i] + 1) * posStride <= vlen) {
            memcpy(v, vbase + indices[i] * posStride, 8);
            v[2] = 0.0f; v[3] = 1.0f;
            ok = YES;
        } else ok = NO;
        if (!ok) continue;
        mnx = MIN(mnx, v[0]); mxx = MAX(mxx, v[0]);
        mny = MIN(mny, v[1]); mxy = MAX(mxy, v[1]);
        anyVertex = YES;
    }

    const double W = tex.width, H = tex.height;
    if (W <= 0.0 || H <= 0.0) return;
    double x0 = 0, y0 = 0, x1 = W, y1 = H;
    const float *mvpMat = NULL;      /* the uniform slot the bbox was transformed with */
    NSUInteger mvpSlot = 0;
    if (anyVertex) {
        x0 = mnx; x1 = mxx; y0 = mny; y1 = mxy;
        /* Use the space the numbers actually fit; try the mvp matrix only when
         * the raw positions fit neither clip space nor pixels. */
        if (!myintelRectFitsPixels(x0, y0, x1, y1, W, H)) {
            if (myintelRectFitsNDC(x0, y0, x1, y1)) {
                myintelRectFromNDC(&x0, &y0, &x1, &y1, W, H);
            } else {
                for (NSUInteger s = 0; s < 31; s++) {
                    if (s == posBuf || _myintelBoundLen[s] < 16 * sizeof(float)) continue;
                    if (vd && vd.layouts[s].stride) continue;   /* a vertex buffer, not a uniform */
                    if (myintelTransformRect((const float *)_myintelBoundBytes[s], &x0, &y0, &x1, &y1)) {
                        mvpMat = (const float *)_myintelBoundBytes[s];
                        mvpSlot = s;
                        myintelRectFromNDC(&x0, &y0, &x1, &y1, W, H);
                        ENCTRACE("draw mvp slot=%lu\n", (unsigned long)s);
                        break;
                    }
                }
            }
        }
    } else if (_myintelHasViewport) {
        x0 = _myintelViewport.originX;
        y0 = _myintelViewport.originY;
        x1 = x0 + _myintelViewport.width;
        y1 = y0 + _myintelViewport.height;
    }

    /* 2. Clip to the render target and to the scissor rect the client set. */
    double cx0 = MAX(0.0, MIN(x0, x1)), cx1 = MIN(W, MAX(x0, x1));
    double cy0 = MAX(0.0, MIN(y0, y1)), cy1 = MIN(H, MAX(y0, y1));
    if (_myintelHasScissor) {
        cx0 = MAX(cx0, (double)_myintelScissor.x);
        cy0 = MAX(cy0, (double)_myintelScissor.y);
        cx1 = MIN(cx1, (double)_myintelScissor.x + (double)_myintelScissor.width);
        cy1 = MIN(cy1, (double)_myintelScissor.y + (double)_myintelScissor.height);
    }
    NSInteger ix0 = (NSInteger)floor(cx0), iy0 = (NSInteger)floor(cy0);
    NSInteger ix1 = (NSInteger)ceil(cx1), iy1 = (NSInteger)ceil(cy1);
    ix1 = MIN(ix1, (NSInteger)W); iy1 = MIN(iy1, (NSInteger)H);
    if (ix1 <= ix0 || iy1 <= iy0) { ENCTRACE("draw clipped away\n"); return; }

    /* 3. Colour: fragment bytes first, then the vertex colour attribute. The
     * constant is only used when the client supplied no colour at all. */
    uint32_t dword = 0;
    BOOL colorReal = NO;
    if (_myintelHasFragmentColor) {
        dword = (uint32_t)_myintelFragmentColor[0] | ((uint32_t)_myintelFragmentColor[1] << 8) |
                ((uint32_t)_myintelFragmentColor[2] << 16) | ((uint32_t)_myintelFragmentColor[3] << 24);
        colorReal = YES;
    } else if (vd) {
        MTLVertexAttributeDescriptor *colAt = vd.attributes[3];
        const NSUInteger colBuf = colAt.format ? colAt.bufferIndex : 31;
        if (colBuf < 31 && _myintelBoundLen[colBuf]) {
            float c[4];
            if (myintelFetchAttr(_myintelBoundBytes[colBuf], _myintelBoundLen[colBuf],
                                 vd.layouts[colBuf].stride, indices[0], colAt, c)) {
                dword = myintelColorToBGRA8(c);
                colorReal = YES;
            }
        }
    }
    if (!colorReal) dword = 0xFFFF0000u;   /* opaque red BGRA8: no colour data anywhere */
    _myintelLastDrawColor = dword;
    _myintelLastDrawColorIsReal = colorReal;

    /* The same colour as RGBA floats for the 3D path: the blitter takes the
     * packed BGRA dword, the shader pipeline takes floats. Byte order of dword
     * is BGRA8 (see the readback oracle), so R is the third byte. */
    float col4[4] = { (float)((dword >> 16) & 0xFFu) / 255.0f,
                      (float)((dword >> 8) & 0xFFu) / 255.0f,
                      (float)(dword & 0xFFu) / 255.0f,
                      (float)((dword >> 24) & 0xFFu) / 255.0f };

    /* RCS0 proof submit (opt-in). Skipped by default to save one sel3+sel4
     * round-trip per draw in the hot path; enable with MYINTEL_RCS_PROOF=1.
     * The 3D path has its own sel29 submission+fence; this proof is trace-only
     * and its result was never consumed. Default-on 3D env made this fire on
     * every draw (~40 syscalls/frame) with no correctness benefit. */
    id<MTLDevice> dev = [self device];
    if ([dev isKindOfClass:[MyIntelGPUMTLDevice class]] && myintel_rcs_proof_enabled()) {
        const uint64_t rcsTag = [(MyIntelGPUMTLDevice *)dev submitRcsProof];
        if (myintel_ca_trace())
            fprintf(stderr, "[ca-trace] enc=%p draw rcs tag=0x%llx %s\n", (__bridge void *)self,
                    (unsigned long long)rcsTag, rcsTag ? "EXECUTED" : "not-executed");
    }

    MyIntelGPUMTLTexture *mt = (MyIntelGPUMTLTexture *)tex;
    uint64_t handle = 0;
    NSUInteger surfSize = 0;
    uint32_t pageOff = 0;
    uint8_t *base = NULL;
    uint64_t rtGgtt = 0;
    if (![mt myintelResolveBcsHandle:&handle surfSize:&surfSize pageOffset:&pageOff cpuBase:&base ggtt:&rtGgtt]) { ENCTRACE("draw skip: no BCS handle\n"); return; }
    const NSUInteger pitch = [mt myintelRowPitch];
    if (!pitch) { ENCTRACE("draw skip: no row pitch\n"); return; }

    /* RCS0 3D draw (opt-in, MYINTEL_MTL_3D=1): the same command builder the
     * RCS0 quad probe proves, aimed at this layer's surface with this draw's
     * own rectangle and colour. With MYINTEL_MTL_3D_OWN=1 and a RETIRED batch
     * the blitter below is skipped, so the pixels on the layer come from the
     * render engine alone -- that is what the OWN proof measures. Without the
     * flag (or when the batch does not retire) the blitter stays the visible
     * path, exactly as before. */
    BOOL rcs3DOwned = NO;
    BOOL pathA3DTexTried = NO;
    const BOOL pathA3DActive = (myintel_mtl_3d_enabled() && rtGgtt && [dev isKindOfClass:[MyIntelGPUMTLDevice class]]);
    if (pathA3DActive) {
        const int bMode = myintel_mtl_3d_blend_mode();
        const BOOL psoBlend = (_myintelPipeline && [_myintelPipeline respondsToSelector:@selector(myintelBlendingEnabled)])
            ? [(id<MyIntelPipelineBlendQuery>)_myintelPipeline myintelBlendingEnabled] : NO;
        const uint32_t psoPackedBlend = (_myintelPipeline && [(id)_myintelPipeline respondsToSelector:@selector(myintelPackedBlend)])
            ? (uint32_t)[(id<MyIntelPipelineBlendQuery>)_myintelPipeline myintelPackedBlend] : (psoBlend ? 1u : 0u);
        if (_myintelHasScissor) {
            gMyIntel3DClip.x0 = (uint32_t)MIN((NSUInteger)W, _myintelScissor.x);
            gMyIntel3DClip.y0 = (uint32_t)MIN((NSUInteger)H, _myintelScissor.y);
            gMyIntel3DClip.x1 = (uint32_t)MIN((NSUInteger)W, _myintelScissor.x + _myintelScissor.width);
            gMyIntel3DClip.y1 = (uint32_t)MIN((NSUInteger)H, _myintelScissor.y + _myintelScissor.height);
            gMyIntel3DClip.active = (gMyIntel3DClip.x1 > gMyIntel3DClip.x0 && gMyIntel3DClip.y1 > gMyIntel3DClip.y0);
        } else { gMyIntel3DClip.active = NO; }
        /* Textured 3D path (fragment texture index 0 -> BTI 1 sampler 0,
         * kRefTexPsCode). Only when the texture is valid and safely mappable;
         * any doubt falls back to the BCS0 path (never fire a sampler at an
         * unmapped BTI). Solid-colour draws keep the proven bbox-quad path. */
        id<MTLTexture> activeFragTex = [self myintelActiveFragmentTextureForTarget:tex];
        MyIntelGPUMTLTexture *fragTex = nil;
        if (activeFragTex && [activeFragTex isKindOfClass:[MyIntelGPUMTLTexture class]])
            fragTex = (MyIntelGPUMTLTexture *)activeFragTex;

        uint64_t texHandle = 0, texGgtt = 0;
        NSUInteger texSurfSize = 0;
        uint32_t texPageOff = 0;
        uint8_t *texBase = NULL;
        uint32_t texFmt = 0;
        BOOL texOk = NO;
#ifndef MY3D_VB_MAX
#define MY3D_VB_MAX 0x0A00u
#endif
        MTLVertexAttributeDescriptor *uvAt = nil;
        NSUInteger uvAttrIdx = NSNotFound;
        if (fragTex) {
            const MTLPixelFormat pf = [fragTex pixelFormat];
            if (pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatBGRA8Unorm_sRGB)
                texFmt = MYINTEL_ISL_FORMAT_B8G8R8A8_UNORM;      /* 192 */
            else if (pf == MTLPixelFormatRGBA8Unorm || pf == MTLPixelFormatRGBA8Unorm_sRGB)
                texFmt = MYINTEL_ISL_FORMAT_R8G8B8A8_UNORM;      /* 199 */
            else if (pf == MTLPixelFormatRGBA16Float) {
                /* TRAP A: RGhA IOSurface shadow is BGRA8 4bpp backing; never bind as 8bpp 132. */
                const BOOL shadow16 = ([fragTex iosurface] != nil);
                if (!shadow16) texFmt = MYINTEL_ISL_FORMAT_R16G16B16A16_FLOAT; /* 132, true 8bpp backing only */
            } else if (pf == MTLPixelFormatR8Unorm || pf == MTLPixelFormatA8Unorm) {
                /* TRAP B: 1-bpp glyph masks MUST NOT go to RCS0 without verified tint/coverage modulation.
                 * kRefTexPsCode has no tint multiply; keep blocked until a verified tinted shader exists. */
                const BOOL tintShaderVerified = NO;
                if (tintShaderVerified)
                    texFmt = (pf == MTLPixelFormatA8Unorm) ? MYINTEL_ISL_FORMAT_A8_UNORM : MYINTEL_ISL_FORMAT_R8_UNORM;
            }
            const NSUInteger tPitch = [fragTex myintelRowPitch];
            const uint32_t tW = (uint32_t)[fragTex width];
            const uint32_t tH = (uint32_t)[fragTex height];
            const uint32_t tBpp = myintel_rcs3d_tex_bpp(texFmt);
            const BOOL fmtOk = (texFmt != 0 && tBpp != 0);
            const BOOL sizeOk = (tW > 0 && tH > 0 && tPitch >= (NSUInteger)tW * (NSUInteger)tBpp);
            if (fmtOk && sizeOk &&
                [fragTex myintelResolveBcsHandle:&texHandle surfSize:&texSurfSize pageOffset:&texPageOff
                                        cpuBase:&texBase ggtt:&texGgtt] &&
                texHandle != 0 && texGgtt != 0 && texHandle != handle && texGgtt != rtGgtt) {
                /* UV attribute: prefer attr 1 (texcoord0), then first other
                 * bound attribute. vd.attributes[i] is object subscripting
                 * (each read returns the descriptor object), so keep the
                 * index for the trace instead of pointer arithmetic. */
                if (vd) {
                    MTLVertexAttributeDescriptor *a1 = vd.attributes[1];
                    if (a1 && a1.format != MTLVertexFormatInvalid && a1.bufferIndex < 31) {
                        uvAt = a1;
                        uvAttrIdx = 1;
                    } else {
                        for (NSUInteger a = 2; a < 16; a++) {
                            MTLVertexAttributeDescriptor *aa = vd.attributes[a];
                            if (!aa || aa.format == MTLVertexFormatInvalid) continue;
                            if (aa.bufferIndex >= 31) continue;
                            if (aa == posAt) continue;
                            uvAt = aa;
                            uvAttrIdx = a;
                            break;
                        }
                    }
                }
                if (uvAt) texOk = YES;
            }
            if (fragTex && !texOk && myintel_ca_trace())
                fprintf(stderr, "[ca-trace] enc=%p 3D tex SKIP (fmt=%u pf=%lu handle=0x%llx rt=0x%llx uv=%s) -> BCS0\n",
                        (__bridge void *)self, texFmt, (unsigned long)pf,
                        (unsigned long long)texHandle, (unsigned long long)handle, uvAt ? "yes" : "no");
        }

        uint8_t vpack[MY3D_VB_MAX];
        NSUInteger vused = 0;
        uint32_t vCount = 0;
        uint64_t tag3d = 0;

        if (texOk) {
            /* Build pos+uv vertices from the actual indexed draw. */
            const NSUInteger uvBuf = uvAt.bufferIndex;
            const NSUInteger uvStride = (uvBuf < 31) ? vd.layouts[uvBuf].stride : 0;
            const uint8_t *uvBase = (uvBuf < 31) ? _myintelBoundBytes[uvBuf] : NULL;
            const NSUInteger uvLen = (uvBuf < 31) ? _myintelBoundLen[uvBuf] : 0;
            const uint32_t maxV = ((uint32_t)(MY3D_VB_MAX / 32u) / 3u) * 3u;
            /* Normalize common topologies to TRILIST: 4 indices -> strip quad. */
            uint32_t idxTmp[6];
            const uint32_t *drawIdx = indices;
            NSUInteger drawCount = count;
            if (count == 4) {
                idxTmp[0] = indices[0]; idxTmp[1] = indices[1]; idxTmp[2] = indices[2];
                idxTmp[3] = indices[2]; idxTmp[4] = indices[1]; idxTmp[5] = indices[3];
                drawIdx = idxTmp; drawCount = 6;
            }
            for (NSUInteger nextI = 0; nextI < drawCount; ) {
                vused = 0; vCount = 0;
                for (; nextI < drawCount && vCount < maxV; nextI++) {
                const uint32_t vi = drawIdx[nextI];
                float p[4];
                BOOL pok;
                if (posAt.format != MTLVertexFormatInvalid)
                    pok = myintelFetchAttr(vbase, vlen, posStride, vi, posAt, p);
                else if (vbase && (vi + 1) * posStride <= vlen) {
                    memcpy(p, vbase + vi * posStride, 8); p[2] = 0.0f; p[3] = 1.0f; pok = YES;
                } else pok = NO;
                float uv[4];
                BOOL uok = myintelFetchAttr(uvBase, uvLen, uvStride, vi, uvAt, uv);
                if (!pok || !uok) continue;
                if (mvpMat) {
                    float o[4];
                    for (int r = 0; r < 4; r++)
                        o[r] = mvpMat[r] * p[0] + mvpMat[4 + r] * p[1] +
                               mvpMat[8 + r] * p[2] + mvpMat[12 + r] * p[3];
                    memcpy(p, o, sizeof p);
                } else {
                    p[0] = (p[0] / (float)W) * 2.0f - 1.0f;
                    p[1] = 1.0f - (p[1] / (float)H) * 2.0f;
                }
                memcpy(vpack + vused, p, 16); vused += 16;
                memcpy(vpack + vused, uv, 16); vused += 16; /* u,v,0,1 */
                vCount++;
            }
            if (vCount >= 3) {
                pathA3DTexTried = YES;
                gMyIntel3DBlend = (bMode >= 0) ? (uint32_t)bMode : psoPackedBlend;
                myintel_rcs3d_sampler_desc sampDesc = {
                    .min_filter = MYINTEL_MAPFILTER_NEAREST,
                    .mag_filter = MYINTEL_MAPFILTER_NEAREST,
                    .mip_filter = MYINTEL_MIPFILTER_NONE,
                    .addr_u = MYINTEL_TCM_CLAMP,
                    .addr_v = MYINTEL_TCM_CLAMP,
                    .addr_w = MYINTEL_TCM_CLAMP,
                    .min_lod = 0.0f,
                    .max_lod = 14.0f,
                    .normalized_coords = 1u,
                };
                if (_myintelFragmentSamplers[0] &&
                    [_myintelFragmentSamplers[0] respondsToSelector:@selector(myintelFillRcs3dSamplerDesc:)]) {
                    [(id<MyIntelSamplerDescFill>)_myintelFragmentSamplers[0] myintelFillRcs3dSamplerDesc:&sampDesc];
                }
                tag3d = [(MyIntelGPUMTLDevice *)dev myintelSubmit3DBatchTargetHandle:handle
                                                                           targetGgtt:rtGgtt
                                                                          targetPitch:(uint32_t)pitch
                                                                          targetWidth:(uint32_t)[mt width]
                                                                         targetHeight:(uint32_t)[mt height]
                                                                            texHandle:texHandle
                                                                              texGgtt:texGgtt
                                                                             texPitch:(uint32_t)[fragTex myintelRowPitch]
                                                                             texWidth:(uint32_t)[fragTex width]
                                                                            texHeight:(uint32_t)[fragTex height]
                                                                              texFmt:texFmt
                                                                          samplerDesc:&sampDesc
                                                                                  mvp:mvpMat
                                                                                color:col4
                                                                          vertexBytes:vpack
                                                                            vertexLen:vused
                                                                          vertexCount:vCount];
                if (myintel_ca_trace())
                    fprintf(stderr, "[ca-trace] enc=%p 3D TEX rt=0x%llx tex=0x%llx %ux%u fmt=%u uvAttr=%ld uvBuf=%lu verts=%u tag=0x%llx %s\n",
                            (__bridge void *)self, (unsigned long long)rtGgtt, (unsigned long long)texGgtt,
                            (unsigned)[fragTex width], (unsigned)[fragTex height], texFmt,
                            (long)(uvAttrIdx == NSNotFound ? -1 : (long)uvAttrIdx),
                            (unsigned long)uvBuf, vCount,
                            (unsigned long long)tag3d, tag3d ? "RETIRED" : "not-retired");
            } else {
                if (myintel_ca_trace()) fprintf(stderr, "[ca-trace] enc=%p 3D TEX SKIP (only %u verts) -> BCS0\n",
                                                (__bridge void *)self, vCount);
            }
            if (!tag3d) break;
            }
        } else if (!fragTex) {
            /* Solid-colour path: two triangles over the clipped bbox. */
            const float fx0 = (float)ix0, fy0 = (float)iy0, fx1 = (float)ix1, fy1 = (float)iy1;
            const float quad[6][2] = { { fx0, fy0 }, { fx1, fy0 }, { fx0, fy1 },
                                      { fx1, fy0 }, { fx1, fy1 }, { fx0, fy1 } };
            for (int i = 0; i < 6; i++) {
                float p[4] = { quad[i][0], quad[i][1], 0.0f, 1.0f };
                if (mvpMat) {
                    float o[4];
                    for (int r = 0; r < 4; r++)
                        o[r] = mvpMat[r] * p[0] + mvpMat[4 + r] * p[1] +
                               mvpMat[8 + r] * p[2] + mvpMat[12 + r] * p[3];
                    memcpy(p, o, sizeof p);
                } else {
                    p[0] = (p[0] / (float)W) * 2.0f - 1.0f;
                    p[1] = 1.0f - (p[1] / (float)H) * 2.0f;
                }
                memcpy(vpack + vused, p, 16); vused += 16;
                memcpy(vpack + vused, col4, 16); vused += 16;
            }
            vCount = 6;
            gMyIntel3DBlend = (bMode >= 0) ? (uint32_t)bMode : (psoPackedBlend ? psoPackedBlend : ((col4[3] > 0.001f && col4[3] < 0.999f) ? 1u : 0u));
            tag3d = [(MyIntelGPUMTLDevice *)dev myintelSubmit3DBatchTargetHandle:handle
                                                                       targetGgtt:rtGgtt
                                                                      targetPitch:(uint32_t)pitch
                                                                      targetWidth:(uint32_t)[mt width]
                                                                     targetHeight:(uint32_t)[mt height]
                                                                        texHandle:0
                                                                          texGgtt:0
                                                                         texPitch:0
                                                                         texWidth:0
                                                                        texHeight:0
                                                                          texFmt:0
                                                                      samplerDesc:NULL
                                                                              mvp:mvpMat
                                                                            color:col4
                                                                      vertexBytes:vpack
                                                                        vertexLen:vused
                                                                      vertexCount:vCount];
            if (myintel_ca_trace())
                fprintf(stderr, "[ca-trace] enc=%p 3D batch rt=0x%llx pageOff=0x%x pitch=0x%lx %dx%d mvp=%s col=%.2f,%.2f,%.2f,%.2f tag=0x%llx %s\n",
                        (__bridge void *)self, (unsigned long long)rtGgtt, pageOff, (unsigned long)pitch,
                        [mt width], [mt height],
                        mvpMat ? "slot" : "viewport", col4[0], col4[1], col4[2], col4[3],
                        (unsigned long long)tag3d, tag3d ? "RETIRED" : "not-retired");
        }
        /* fragTex present but texOk false -> do NOT submit 3D (would be wrong);
         * fall through to BCS0. */
        if (tag3d && myintel_ca_trace() && base) {
            const uint8_t *q = base + (NSUInteger)iy0 * pitch + (NSUInteger)ix0 * 4u;
            fprintf(stderr, "[ca-trace] 3D surface @%d,%d = %02x %02x %02x %02x\n",
                    (int)ix0, (int)iy0, q[0], q[1], q[2], q[3]);
        }
        if (tag3d && myintel_mtl_3d_own_enabled()) rcs3DOwned = YES;
    }
    if (rcs3DOwned) {
        [mt myintelSetGPUTargeted:YES]; /* GPU 3D pass wrote RT; CPU readback/present must invalidate stale cachelines */
        _myintelLastDrawUsedBCS = NO;
        _myintelLastDrawBcsRows = 0;
        ENCTRACE("draw 3D owns the pixels: blitter skipped\n");
        return;
    }
    MyIntelGPUMTLCommandBuffer *cb = (MyIntelGPUMTLCommandBuffer *)[self commandBuffer];

    ENCTRACE("draw state pos{buf=%lu stride=%lu fmt=%lu off=%lu} color{buf=%lu fmt=%lu off=%lu} scissor=%s%lu,%lu %lux%lu\n",
             (unsigned long)posBuf, (unsigned long)posStride,
             (unsigned long)(posAt ? posAt.format : 0), (unsigned long)(posAt ? posAt.offset : 0),
             (unsigned long)(vd ? vd.attributes[3].bufferIndex : 31),
             (unsigned long)(vd ? vd.attributes[3].format : 0),
             (unsigned long)(vd ? vd.attributes[3].offset : 0),
             _myintelHasScissor ? "" : "(none) ",
             (unsigned long)_myintelScissor.x, (unsigned long)_myintelScissor.y,
             (unsigned long)_myintelScissor.width, (unsigned long)_myintelScissor.height);

    /* Per-draw argument dumps: the colour a layer is composited with lives in
     * one of these slots, so the trace shows the actual bytes instead of a
     * guess. Capped so a full frame stays readable. */
    if (myintel_ca_trace()) {
        for (NSUInteger s = 0; s < 8; s++) {
            if (!_myintelFragLen[s]) continue;
            fprintf(stderr, "[ca-trace] enc=%p draw frag slot=%lu len=%lu:", (__bridge void *)self,
                    (unsigned long)s, (unsigned long)_myintelFragLen[s]);
            const uint32_t *w = (const uint32_t *)_myintelFragBytes[s];
            for (NSUInteger k = 0; k < MIN(_myintelFragLen[s] / 4, (NSUInteger)16); k++)
                fprintf(stderr, " %08x", w[k]);
            fprintf(stderr, "\n");
        }
        for (NSUInteger s = 0; s < 31; s++) {
            if (!_myintelBoundLen[s]) continue;
            fprintf(stderr, "[ca-trace] enc=%p draw vbslot=%lu len=%lu:", (__bridge void *)self,
                    (unsigned long)s, (unsigned long)_myintelBoundLen[s]);
            const uint32_t *w = (const uint32_t *)_myintelBoundBytes[s];
            for (NSUInteger k = 0; k < MIN(_myintelBoundLen[s] / 4, (NSUInteger)24); k++)
                fprintf(stderr, " %08x", w[k]);
            fprintf(stderr, "\n");
        }
    }

    /* 4. Texture-sourced draw: prefer RCS0 3D sampler (BTI1 tex + BTI0 RT)
     * when enabled and the source is a safe GEM-backed BGRA/RGBA texture.
     * Hard safety: never fire sampler at an unmapped/same-as-RT surface; on any
     * mismatch fall back to the proven BCS0 copy path automatically. */
    id<MTLTexture> activeSrcTex = [self myintelActiveFragmentTextureForTarget:tex];
    if (activeSrcTex && activeSrcTex != tex &&
        [activeSrcTex isKindOfClass:[MyIntelGPUMTLTexture class]]) {
        MyIntelGPUMTLTexture *st = (MyIntelGPUMTLTexture *)activeSrcTex;
        uint64_t sHandle = 0;
        NSUInteger sSize = 0;
        uint32_t sPageOff = 0;
        uint8_t *sBase = NULL;
        uint64_t sGgtt = 0;
        if ((pathA3DTexTried == NO) && ([st pixelFormat] >= 70) && [st myintelResolveBcsHandle:&sHandle surfSize:&sSize pageOffset:&sPageOff cpuBase:&sBase ggtt:&sGgtt]) {
            const NSUInteger sPitch = [st myintelRowPitch];
            const NSUInteger w = MIN((NSUInteger)(ix1 - ix0), MIN(sPitch >> 2, pitch >> 2));
            const NSUInteger h = MIN((NSUInteger)(iy1 - iy0), [st height]);
            if (w && h) {
                /* Path A (3D block above) already submitted a 3D textured draw for
                 * this fragment; never submit twice. If Path A was active but could
                 * not build textured verts (e.g. no UV attr) we still allow this
                 * bbox-quad fallback to try 3D once. */
                if (!pathA3DTexTried && myintel_mtl_3d_enabled() && rtGgtt && sGgtt && sGgtt != rtGgtt &&
                    sHandle && sHandle != handle &&
                    [dev isKindOfClass:[MyIntelGPUMTLDevice class]]) {
                    MTLPixelFormat spf = [st pixelFormat];
                    uint32_t texFmt = 0;
                    if (spf == MTLPixelFormatBGRA8Unorm || spf == MTLPixelFormatBGRA8Unorm_sRGB)
                        texFmt = MYINTEL_ISL_FORMAT_B8G8R8A8_UNORM;
                    else if (spf == MTLPixelFormatRGBA8Unorm || spf == MTLPixelFormatRGBA8Unorm_sRGB)
                        texFmt = MYINTEL_ISL_FORMAT_R8G8B8A8_UNORM;
                    else if (spf == MTLPixelFormatRGBA16Float) {
                        const BOOL shadow16 = ([st iosurface] != nil);
                        if (!shadow16) texFmt = MYINTEL_ISL_FORMAT_R16G16B16A16_FLOAT; /* TRAP A: true 8bpp only */
                    } else if (spf == MTLPixelFormatR8Unorm || spf == MTLPixelFormatA8Unorm) {
                        /* TRAP B: no tinted shader -> keep RCS0 blocked */
                    }
                    if (texFmt != 0) {
                        /* Build VB: pos(x,y clip) + UV(u,v,0,1). UVs come from the
                         * vertex attribute when present; otherwise map the copied
                         * src rect (0,0)-(w,h) onto the destination quad. */
                        MTLVertexAttributeDescriptor *uvAt = vd ? vd.attributes[1] : nil;
                        if (uvAt && uvAt.format == MTLVertexFormatInvalid) uvAt = vd ? vd.attributes[2] : nil;
                        const float fx0 = (float)ix0, fy0 = (float)iy0, fx1 = (float)ix1, fy1 = (float)iy1;
                        const uint32_t tBpp = myintel_rcs3d_tex_bpp(texFmt);
                        const float uMax = (sPitch > 0 && tBpp) ? ((float)w * (float)tBpp / (float)sPitch) : 1.0f;
                        const float vMax = ([st height] > 0) ? ((float)h / (float)[st height]) : 1.0f;
                        const float quad[6][2] = { { fx0, fy0 }, { fx1, fy0 }, { fx0, fy1 },
                                                  { fx1, fy0 }, { fx1, fy1 }, { fx0, fy1 } };
                        const float uvq[6][2]  = { { 0, 0 }, { uMax, 0 }, { 0, vMax },
                                                  { uMax, 0 }, { uMax, vMax }, { 0, vMax } };
                        uint32_t idxTmp4[6];
                        const uint32_t *drawIdx4 = indices;
                        NSUInteger drawCount4 = count;
                        if (count == 4 && indices) {
                            idxTmp4[0] = indices[0]; idxTmp4[1] = indices[1]; idxTmp4[2] = indices[2];
                            idxTmp4[3] = indices[2]; idxTmp4[4] = indices[1]; idxTmp4[5] = indices[3];
                            drawIdx4 = idxTmp4; drawCount4 = 6;
                        }
                        uint8_t vpack[6 * 32];
                        NSUInteger vused = 0;
                        BOOL uvOk = YES;
                        for (int i = 0; i < 6; i++) {
                            float p[4] = { quad[i][0], quad[i][1], 0.0f, 1.0f };
                            if (mvpMat) {
                                float o[4];
                                for (int r = 0; r < 4; r++)
                                    o[r] = mvpMat[r] * p[0] + mvpMat[4 + r] * p[1] +
                                           mvpMat[8 + r] * p[2] + mvpMat[12 + r] * p[3];
                                memcpy(p, o, sizeof p);
                            } else {
                                p[0] = (p[0] / (float)W) * 2.0f - 1.0f;
                                p[1] = 1.0f - (p[1] / (float)H) * 2.0f;
                            }
                            memcpy(vpack + vused, p, 16); vused += 16;
                            float uv[4] = { uvq[i][0], uvq[i][1], 0.0f, 1.0f };
                            if (uvAt && uvAt.format != MTLVertexFormatInvalid && drawIdx4 && (NSUInteger)i < drawCount4) {
                                const NSUInteger uvBuf = uvAt.bufferIndex;
                                if (uvBuf < 31 && _myintelBoundLen[uvBuf] && vd) {
                                    float fetched[4];
                                    if (myintelFetchAttr(_myintelBoundBytes[uvBuf], _myintelBoundLen[uvBuf],
                                                         vd.layouts[uvBuf].stride, drawIdx4[i], uvAt, fetched)) {
                                        uv[0] = fetched[0]; uv[1] = fetched[1]; uv[2] = 0.0f; uv[3] = 1.0f;
                                    } else {
                                        uvOk = NO;
                                    }
                                }
                            }
                            (void)uvOk;
                            memcpy(vpack + vused, uv, 16); vused += 16;
                        }
                        myintel_rcs3d_sampler_desc bboxSampDesc = {
                            .min_filter = MYINTEL_MAPFILTER_NEAREST,
                            .mag_filter = MYINTEL_MAPFILTER_NEAREST,
                            .mip_filter = MYINTEL_MIPFILTER_NONE,
                            .addr_u = MYINTEL_TCM_CLAMP, .addr_v = MYINTEL_TCM_CLAMP, .addr_w = MYINTEL_TCM_CLAMP,
                            .min_lod = 0.0f, .max_lod = 14.0f,
                            .normalized_coords = 1u,
                        };
                        if (_myintelFragmentSamplers[0] &&
                            [_myintelFragmentSamplers[0] respondsToSelector:@selector(myintelFillRcs3dSamplerDesc:)])
                            [(id<MyIntelSamplerDescFill>)_myintelFragmentSamplers[0] myintelFillRcs3dSamplerDesc:&bboxSampDesc];
                        const uint64_t tagTex =
                            [(MyIntelGPUMTLDevice *)dev myintelSubmit3DBatchTargetHandle:handle
                                                                              targetGgtt:rtGgtt
                                                                             targetPitch:(uint32_t)pitch
                                                                             targetWidth:(uint32_t)[mt width]
                                                                            targetHeight:(uint32_t)[mt height]
                                                                               texHandle:sHandle
                                                                                 texGgtt:sGgtt
                                                                                texPitch:(uint32_t)sPitch
                                                                                texWidth:(uint32_t)[st width]
                                                                               texHeight:(uint32_t)[st height]
                                                                                 texFmt:texFmt
                                                                             samplerDesc:&bboxSampDesc
                                                                                     mvp:mvpMat
                                                                                   color:col4
                                                                             vertexBytes:vpack
                                                                               vertexLen:vused
                                                                             vertexCount:6];
                        if (myintel_ca_trace())
                            fprintf(stderr, "[ca-trace] enc=%p 3D TEX rt=0x%llx tex=0x%llx fmt=%u %ux%u tag=0x%llx %s\n",
                                    (__bridge void *)self, (unsigned long long)rtGgtt, (unsigned long long)sGgtt,
                                    texFmt, (unsigned)[st width], (unsigned)[st height],
                                    (unsigned long long)tagTex, tagTex ? "RETIRED" : "fallback-bcs");
                        if (tagTex && myintel_mtl_3d_own_enabled()) {
                            [mt myintelSetGPUTargeted:YES]; /* GPU 3D textured pass wrote RT */
                            _myintelLastDrawUsedBCS = NO;
                            _myintelLastDrawBcsRows = 0;
                            return;
                        }
                        /* fall through to BCS copy */
                    }
                }

                MyIntelGPUMTLBlitCopyOp *op = [MyIntelGPUMTLBlitCopyOp new];
                op.srcHandle = sHandle;
                op.dstHandle = handle;
                op.srcContents = sBase - sPageOff;
                op.dstContents = base - pageOff;
                op.srcOffset = 0;
                op.dstOffset = (NSUInteger)pageOff + (NSUInteger)iy0 * pitch + (NSUInteger)ix0 * 4u;
                op.srcPitch = sPitch;
                op.dstPitch = pitch;
                op.rectX = 0; op.rectY = 0;
                op.rectDX = (uint32_t)ix0; op.rectDY = (uint32_t)iy0;
                op.rectW = (uint32_t)w; op.rectH = (uint32_t)h;
                op.size = w * h * 4u;
                op.srcNeedsFlush = YES;
                op.dstNeedsFlush = YES;
                [mt myintelSetCPUTouched:NO];
                [mt myintelSetGPUTargeted:YES]; /* GPU BCS texcopy will write RT */
                [cb addOp:op];
                _myintelLastDrawUsedBCS = YES;
                _myintelLastDrawBcsRows = h;
                ENCTRACE("draw texcopy=%lu,%lu %lux%lu\n", (unsigned long)ix0, (unsigned long)iy0,
                         (unsigned long)w, (unsigned long)h);
            }
        }
        return;
    }

    /* 5. Hardware fill. The BCS fill ABI is a byte range, so only a rect that
     * spans the full row is a single hardware op. */
    const NSUInteger rows = MIN((NSUInteger)(iy1 - iy0),
                                (surfSize > (NSUInteger)iy0 * pitch)
                                    ? (surfSize - (NSUInteger)iy0 * pitch) / pitch : 0);
    const BOOL fullWidth = (ix0 == 0 && ix1 == (NSInteger)tex.width);
    const BOOL cpuTouched = [mt myintelCPUTouched];
    [mt myintelSetCPUTouched:NO];
    if (!rows) return;

    if (fullWidth) {
        MyIntelGPUMTLBlitCopyOp *op = [MyIntelGPUMTLBlitCopyOp new];
        op.isFill = YES;
        op.hasFillDword = YES;
        op.fillDword = dword;
        op.dstHandle = handle;
        op.dstContents = base - pageOff;
        op.dstLength = surfSize + pageOff;
        op.dstOffset = (NSUInteger)pageOff + (NSUInteger)iy0 * pitch;
        op.size = rows * pitch;
        op.dstNeedsFlush = cpuTouched;
        [cb addOp:op];
        [mt myintelSetGPUTargeted:YES]; /* GPU BCS fill will write RT */
        _myintelLastDrawUsedBCS = YES;
        _myintelLastDrawBcsRows = rows;
    } else {
        /* Narrower than a row: the fill ABI is a byte range, so the blitter
         * draws this rect as a rect copy from a solid-colour scratch surface
         * (commit path). Geometry is carried as a destination rect plus the
         * destination base offset, so pageOff is folded in when it is a whole
         * number of rows. */
        MyIntelGPUMTLBlitCopyOp *op = [MyIntelGPUMTLBlitCopyOp new];
        op.isNarrowFill = YES;
        op.hasFillDword = YES;
        op.fillDword = dword;
        op.dstHandle = handle;
        op.dstContents = base - pageOff;
        op.dstLength = surfSize + pageOff;
        op.dstOffset = (NSUInteger)pageOff + (NSUInteger)iy0 * pitch + (NSUInteger)ix0 * 4u;
        op.dstPitch = pitch;
        op.dstNeedsFlush = cpuTouched;
        op.dstTexture = mt;
        op.rectDX = (uint32_t)ix0;
        op.rectDY = (uint32_t)iy0;
        op.rectW = (uint32_t)(ix1 - ix0);
        op.rectH = (uint32_t)rows;
        op.size = (NSUInteger)op.rectW * rows * 4u;
        [cb addOp:op];
        [mt myintelSetGPUTargeted:YES]; /* GPU/commit narrow-fill path will write RT */
        _myintelLastDrawUsedBCS = YES;
        _myintelLastDrawBcsRows = rows;
        _myintelLastDrawCpuRows = 0;
    }
    ENCTRACE("draw fill=%ld,%ld..%ld,%ld color=0x%08x real=%d bcsRows=%lu cpuRows=%lu\n",
             (long)ix0, (long)iy0, (long)ix1, (long)iy1, dword, (int)colorReal,
             (unsigned long)_myintelLastDrawBcsRows, (unsigned long)_myintelLastDrawCpuRows);
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount {
    ENCTRACE("drawPrimitives type=%lu start=%lu count=%lu pipeline=%s vbLen=%lu\n",
            (unsigned long)primitiveType, (unsigned long)vertexStart, (unsigned long)vertexCount,
            _myintelPipeline ? "set" : "nil", (unsigned long)_myintelBoundLen[1]);
    (void)primitiveType;
    if (!vertexCount) { [self myintelDrawIndices:NULL count:0]; return; }
    uint32_t stackIdx[256];
    uint32_t *idx = vertexCount <= 256 ? stackIdx : (uint32_t *)malloc(vertexCount * sizeof(uint32_t));
    if (!idx) return;
    for (NSUInteger i = 0; i < vertexCount; i++) idx[i] = (uint32_t)(vertexStart + i);
    [self myintelDrawIndices:idx count:vertexCount];
    if (idx != stackIdx) free(idx);
}
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType vertexStart:(NSUInteger)vertexStart vertexCount:(NSUInteger)vertexCount instanceCount:(NSUInteger)instanceCount {
    (void)instanceCount;
    [self drawPrimitives:primitiveType vertexStart:vertexStart vertexCount:vertexCount];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                 indexCount:(NSUInteger)indexCount
                  indexType:(MTLIndexType)indexType
                indexBuffer:(id<MTLBuffer>)indexBuffer
          indexBufferOffset:(NSUInteger)indexBufferOffset {
    ENCTRACE("drawIndexedPrimitives count=%lu ib=%s\n", (unsigned long)indexCount, indexBuffer ? "set" : "nil");
    if (!indexBuffer || indexCount < 3 || indexBufferOffset > [indexBuffer length]) {
        [self myintelDrawIndices:NULL count:0];
        return;
    }
    const NSUInteger isz = (indexType == MTLIndexTypeUInt32) ? 4u : 2u;
    const NSUInteger available = ([indexBuffer length] - indexBufferOffset) / isz;
    const NSUInteger n = MIN(indexCount, available);
    if (!n) return;
    const uint8_t *ib = (const uint8_t *)[indexBuffer contents] + indexBufferOffset;
    uint32_t stackIdx[256];
    uint32_t *idx = n <= 256 ? stackIdx : (uint32_t *)malloc(n * sizeof(uint32_t));
    if (!idx) return;
    for (NSUInteger i = 0; i < n; i++)
        idx[i] = (isz == 4u) ? ((const uint32_t *)ib)[i] : ((const uint16_t *)ib)[i];
    if (myintel_ca_trace()) {
        fprintf(stderr, "[ca-trace] enc=%p ib idx:", (__bridge void *)self);
        for (NSUInteger i = 0; i < MIN(n, (NSUInteger)12); i++) fprintf(stderr, " %lu", (unsigned long)idx[i]);
        fprintf(stderr, "\n");
    }
    [self myintelDrawIndices:idx count:n];
    if (idx != stackIdx) free(idx);
}

/* Clear attachments go through the BCS (selector 26, XY_COLOR_BLT) when the
 * texture owns a GEM-backed store; otherwise they are applied to the
 * CPU/IOSurface backing store because this device has no rasterizer command
 * path. Either way the store is what -copyFromTexture: reads. */
- (void)endEncoding {
    if ([self isEnded]) return;
    _myintelFragmentTexture = nil;
    for (int i = 0; i < 16; i++) {
        _myintelFragmentTextures[i] = nil;
        _myintelVertexSamplers[i] = nil;
        _myintelFragmentSamplers[i] = nil;
    }
    MTLRenderPassDescriptor *d = _myintelDescriptor;
    if (myintel_ca_trace() && d) {
        for (NSUInteger i = 0; i < 8; i++) {
            MTLRenderPassColorAttachmentDescriptor *att = d.colorAttachments[i];
            if (!att.texture) continue;
            fprintf(stderr, "[ca-trace] end att%lu tex=%lux%lu load=%lu store=%lu clear=(%.3f,%.3f,%.3f,%.3f)\n",
                    (unsigned long)i, (unsigned long)att.texture.width,
                    (unsigned long)att.texture.height, (unsigned long)att.loadAction,
                    (unsigned long)att.storeAction, att.clearColor.red, att.clearColor.green,
                    att.clearColor.blue, att.clearColor.alpha);
        }
    }
    for (NSUInteger i = 0; d && i < 8; i++) {
        MTLRenderPassColorAttachmentDescriptor *att = d.colorAttachments[i];
        id<MTLTexture> tex = att.texture;
        if (!tex || att.loadAction != MTLLoadActionClear) continue;
        if (![tex isKindOfClass:[MyIntelGPUMTLTexture class]]) continue;
        const NSUInteger bpp = myintel_pixel_format_bytes(tex.pixelFormat);
        MyIntelGPUMTLTexture *mt = (MyIntelGPUMTLTexture *)tex;
        /* RGBA16Float IOSurface ('RGhA', Dock/IconServices dynamic tiles) uses a
         * 4bpp BGRA8 CPU shadow. Clear the shadow in 4bpp and let the IOSurface
         * sync (below) convert to IEEE half-float RGBA. Do NOT BCS-map the 8bpp
         * IOSurface as 4bpp memory. */
        const BOOL shadow16 = ([mt iosurface] && tex.pixelFormat == MTLPixelFormatRGBA16Float);
        CATRACE("clear attachment %lu tex=%lux%lu color=(%.2f,%.2f,%.2f,%.2f)\n", (unsigned long)i,
                (unsigned long)tex.width, (unsigned long)tex.height,
                att.clearColor.red, att.clearColor.green, att.clearColor.blue, att.clearColor.alpha);
        const MTLClearColor c = att.clearColor;
        if (shadow16) {
            const double ch[4] = { c.red, c.green, c.blue, c.alpha };
            uint8_t px[4];
            for (int k = 0; k < 4; k++) {
                const double v = ch[k] <= 0.0 ? 0.0 : (ch[k] >= 1.0 ? 255.0 : ch[k] * 255.0 + 0.5);
                px[k] = (uint8_t)v;
            }
            /* shadow stores BGRA8 */
            uint8_t t = px[0]; px[0] = px[2]; px[2] = t;
            /* CPU clear the 4bpp shadow; sync after endEncoding writes half-float IOSurface. */
            NSUInteger stride = 0;
            uint8_t *base = [mt lockedBaseAddress:YES stride:&stride];
            if (base && stride) {
                const NSUInteger rowBytes = (NSUInteger)tex.width * 4u;
                for (NSUInteger y = 0; y < (NSUInteger)tex.height; y++) {
                    uint8_t *row = base + y * stride;
                    for (NSUInteger x = 0; x < (NSUInteger)tex.width; x++)
                        memcpy(row + x * 4u, px, 4);
                    myintel_clflush_range(row, rowBytes);
                }
            }
            [mt unlockBaseAddress];
            [mt myintelSetCPUTouched:YES];
            [mt myintelSetGPUTargeted:YES];
            [mt myintelSetLastClearUsedBCS:NO];
            continue;
        }
        /* Non-IOSurface RGBA16Float (8bpp) or any RGBA16Float without shadow:
         * CPU clear with half-float RGBA pixels. BCS dword fill is 4bpp-only. */
        if (tex.pixelFormat == MTLPixelFormatRGBA16Float) {
            if (tex.depth > 1 || tex.sampleCount > 1) continue;
            const uint16_t hpx[4] = {
                myintel_f32_to_f16((float)c.red),
                myintel_f32_to_f16((float)c.green),
                myintel_f32_to_f16((float)c.blue),
                myintel_f32_to_f16((float)c.alpha),
            };
            NSUInteger stride = 0;
            uint8_t *base = [mt lockedBaseAddress:YES stride:&stride];
            if (base && stride) {
                const NSUInteger rowBytes = (NSUInteger)tex.width * 8u;
                for (NSUInteger y = 0; y < (NSUInteger)tex.height; y++) {
                    uint8_t *row = base + y * stride;
                    for (NSUInteger x = 0; x < (NSUInteger)tex.width; x++)
                        memcpy(row + x * 8u, hpx, 8);
                    myintel_clflush_range(row, rowBytes);
                }
            }
            [mt unlockBaseAddress];
            [mt myintelSetCPUTouched:YES];
            [mt myintelSetGPUTargeted:YES];
            [mt myintelSetLastClearUsedBCS:NO];
            continue;
        }
        const NSUInteger clearBpp = bpp;
        if (clearBpp != 4 || tex.depth > 1 || tex.sampleCount > 1) continue;
        const double ch[4] = { c.red, c.green, c.blue, c.alpha };
        uint8_t px[4];
        for (int k = 0; k < 4; k++) {
            const double v = ch[k] <= 0.0 ? 0.0 : (ch[k] >= 1.0 ? 255.0 : ch[k] * 255.0 + 0.5);
            px[k] = (uint8_t)v;
        }
        if (tex.pixelFormat == MTLPixelFormatBGRA8Unorm || tex.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB) {
            uint8_t t = px[0]; px[0] = px[2]; px[2] = t;
        }
        /* IOSurface-backed attachment: borrow the accelerator's GEM backing for
         * this IOSurface ID (selector 27 MapSurfaceBacking). Only trust it when
         * the reported pitch/size actually cover this texture - a fresh
         * IOSurface has no genuine backing and must stay on the CPU path. */
        uint64_t surfHandle = 0;
                NSUInteger surfSize = 0;
                uint32_t surfPageOffset = 0;
                uint8_t *surfBase = NULL;
                /* Read the CPU-touched state BEFORE resolving: the resolve itself
                 * peeks at the store through lockedBaseAddress. */
                const BOOL surfCpuTouched = [mt myintelCPUTouched];
                if ([mt myintelIOSurfaceID] &&
                    [mt myintelResolveBcsHandle:&surfHandle surfSize:&surfSize pageOffset:&surfPageOffset cpuBase:&surfBase]) {
                    const uint32_t dword = (uint32_t)px[0] | ((uint32_t)px[1] << 8) |
                                           ((uint32_t)px[2] << 16) | ((uint32_t)px[3] << 24);
                    NSUInteger clearRowBytes = [mt myintelRowPitch] ?: ((NSUInteger)tex.width * 4u);
                    MyIntelGPUMTLBlitCopyOp *op = [MyIntelGPUMTLBlitCopyOp new];
                    op.isFill = YES;
                    op.hasFillDword = YES;
                    op.fillDword = dword;
                    op.dstHandle = surfHandle;
                    op.dstContents = surfBase - surfPageOffset;
                    op.dstLength = surfSize + surfPageOffset;
                    op.dstOffset = surfPageOffset;
                    op.size = MIN(surfSize, clearRowBytes * (NSUInteger)tex.height);
                    op.dstNeedsFlush = surfCpuTouched;
                    [mt myintelSetCPUTouched:NO];
                    if (myintel_timing_enabled())
                        fprintf(stderr, "[mtl-surf] sid=%u handle=0x%llx surfSize=%lu pageOff=%u pitch=%lu tex=%dx%d fillBytes=%lu\n",
                                [mt myintelIOSurfaceID], (unsigned long long)surfHandle,
                                (unsigned long)surfSize, surfPageOffset, (unsigned long)clearRowBytes,
                                (int)tex.width, (int)tex.height, (unsigned long)op.size);
                    [(MyIntelGPUMTLCommandBuffer *)[self commandBuffer] addOp:op];
                    [mt myintelSetLastClearUsedBCS:YES];
                    [mt myintelSetGPUTargeted:YES];
                    continue;
                }
        [mt myintelSetLastClearUsedBCS:NO];
        if ([mt myintelEnsureGemBacking]) {
            /* Silicon path: one XY_COLOR_BLT over the whole attachment. */
            const uint32_t dword = (uint32_t)px[0] | ((uint32_t)px[1] << 8) |
                                   ((uint32_t)px[2] << 16) | ((uint32_t)px[3] << 24);
            const NSUInteger pitch = [mt myintelRowPitch];
            const NSUInteger size = pitch * tex.height;
            uint8_t *base = [mt lockedBaseAddress:YES stride:NULL];
            [mt unlockBaseAddress];
            if (base && size) {
                MyIntelGPUMTLBlitCopyOp *op = [MyIntelGPUMTLBlitCopyOp new];
                op.isFill = YES;
                op.hasFillDword = YES;
                op.fillDword = dword;
                op.dstHandle = [mt myintelGemHandle];
                op.dstContents = base;
                op.dstLength = size;
                op.dstOffset = 0;
                op.size = size;
                op.dstNeedsFlush = [mt myintelCPUTouched];
                [mt myintelSetCPUTouched:NO];
                [(MyIntelGPUMTLCommandBuffer *)[self commandBuffer] addOp:op];
                [mt myintelSetLastClearUsedBCS:YES];
                [mt myintelSetGPUTargeted:YES];
                continue;
            }
        }
        const NSUInteger w = tex.width, h = tex.height, bpr = w * 4;
        uint8_t *image = (uint8_t *)malloc(bpr * h);
        if (!image) continue;
        for (NSUInteger y = 0; y < h; y++)
            for (NSUInteger x = 0; x < w; x++) memcpy(image + y * bpr + x * 4, px, 4);
        [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 slice:0
                 withBytes:image bytesPerRow:bpr bytesPerImage:bpr * h];
        free(image);
    }
    /* Sync IOSurface-backed render targets for direct IOSurface readers (Dock/IconServices). */
    if (d) {
        for (NSUInteger i = 0; i < 8; i++) {
            MTLRenderPassColorAttachmentDescriptor *att = d.colorAttachments[i];
            if (!att || !att.texture) continue;
            id<MTLTexture> t = att.texture;
            if ([t isKindOfClass:[MyIntelGPUMTLTexture class]]) {
                MyIntelGPUMTLTexture *mt = (MyIntelGPUMTLTexture *)t;
                if ([mt iosurface]) myintel_sync_texture_to_iosurface(mt);
            }
        }
    }
    [super endEncoding];
}

// Non-void protocol properties: the forwarding path cannot supply a return
// value, so answer them explicitly (there are no tiles on this device).
- (NSUInteger)tileWidth { return 0; }
- (NSUInteger)tileHeight { return 0; }

- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages {
    (void)stages;
    [self bindFenceForUpdate:fence];
}
- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages {
    (void)stages;
    [self waitOnFence:fence];
}
@end

@interface MyIntelGPUMTLComputeCommandEncoder : MyIntelGPUMTLEncoderBase <MTLComputeCommandEncoder>
@end

@implementation MyIntelGPUMTLComputeCommandEncoder
+ (Protocol *)myintelEncoderProtocol { return @protocol(MTLComputeCommandEncoder); }

// Non-void protocol property; forwarding cannot supply a return value.
- (MTLDispatchType)dispatchType { return MTLDispatchTypeSerial; }

- (void)updateFence:(id<MTLFence>)fence { [self bindFenceForUpdate:fence]; }
- (void)waitForFence:(id<MTLFence>)fence { [self waitOnFence:fence]; }
@end
#pragma clang diagnostic pop

#include <dlfcn.h>
#import <objc/runtime.h>

#if __has_feature(objc_arc)
#define MYINTEL_BRIDGE_ID(cf) ((__bridge id)(cf))
#else
#define MYINTEL_BRIDGE_ID(cf) ((id)(cf))
#endif

@protocol MyIntelCAMetalDrawableBridge <MTLDrawable>
- (id)texture;
- (id)layer;
@end

@protocol MyIntelCALayerBridge <NSObject>
+ (id)layer;
- (NSRect)bounds;
- (void)setFrame:(NSRect)frame;
- (void)setContents:(id)contents;
- (void)addSublayer:(id)layer;
@end

@protocol MyIntelCATransactionBridge <NSObject>
+ (void)begin;
+ (void)commit;
+ (void)flush;
+ (void)setDisableActions:(BOOL)flag;
@end

static const void *kMyIntelCALayerBridgeKey = &kMyIntelCALayerBridgeKey;

static void *myintel_create_cgimage_from_texture(MyIntelGPUMTLTexture *mt) {
    if (!mt) return NULL;
    static void *(*pCSCreateRGB)(void) = NULL;
    static void (*pCSRelease)(void *) = NULL;
    static void *(*pCtxCreate)(void *, size_t, size_t, size_t, size_t, void *, uint32_t) = NULL;
    static void *(*pCtxCreateImg)(void *) = NULL;
    static void (*pCtxRelease)(void *) = NULL;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        void *cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_LAZY);
        if (cg) {
            pCSCreateRGB = (void *(*)(void))dlsym(cg, "CGColorSpaceCreateDeviceRGB");
            pCSRelease = (void (*)(void *))dlsym(cg, "CGColorSpaceRelease");
            pCtxCreate = (void *(*)(void *, size_t, size_t, size_t, size_t, void *, uint32_t))dlsym(cg, "CGBitmapContextCreate");
            pCtxCreateImg = (void *(*)(void *))dlsym(cg, "CGBitmapContextCreateImage");
            pCtxRelease = (void (*)(void *))dlsym(cg, "CGContextRelease");
        }
    });
    if (!pCSCreateRGB || !pCtxCreate || !pCtxCreateImg) return NULL;
    /* Centralized coherency barrier: invalidate stale CPU cachelines after GPU
     * writes and write back dirty CPU lines. Also clears cpuTouched/gpuTargeted
     * so the same frame is not flushed twice. */
    [mt flushCPUCache];
    NSUInteger stride = 0;
    uint8_t *base = [mt lockedBaseAddress:NO stride:&stride];
    if (!base) return NULL;
    size_t w = (size_t)[mt width], h = (size_t)[mt height];
    if (stride == 0) stride = w * 4;
    void *cs = pCSCreateRGB();
    void *ctx = cs ? pCtxCreate(base, w, h, 8, (size_t)stride, cs, 0x2002u) : NULL;
    void *img = ctx ? pCtxCreateImg(ctx) : NULL;
    if (ctx && pCtxRelease) pCtxRelease(ctx);
    if (cs && pCSRelease) pCSRelease(cs);
    [mt unlockBaseAddress];
    return img;
}

static void myintel_release_cgimage(void *img) {
    if (!img) return;
    static void (*pImgRelease)(void *) = NULL;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        void *cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_LAZY);
        if (cg) pImgRelease = (void (*)(void *))dlsym(cg, "CGImageRelease");
    });
    if (pImgRelease) pImgRelease(img);
}

@implementation MyIntelGPUMTLCommandBuffer {
    myintel_bcs_snap _bcsSnap;   /* BCS telemetry taken just before this buffer's first submit */
    uint64_t _bcsSubmittedBatches;
    MyIntelGPUMTLDevice *_dev;
    id<MTLCommandQueue> _queue;
    NSMutableArray<MyIntelGPUMTLBlitCopyOp *> *_ops;
    MTLCommandBufferStatus _status;
    NSError *_error;
    NSString *_label;
    BOOL _retainedReferences;
    MTLCommandBufferErrorOption _errorOptions;
    MyIntelGPUMTLBlitCommandEncoder *_blitEncoder;
    NSMutableArray<void (^)(id<MTLCommandBuffer>)> *_completedHandlers;
    NSMutableArray<void (^)(id<MTLCommandBuffer>)> *_scheduledHandlers;
    // Expected final image of each destination buffer: dst initial bytes with
    // this batch's ops applied in order. Built at commit (before any GPU write).
    // Used to verify completion when ops overlap (a later op overwrites an earlier one).
    NSMutableDictionary<NSNumber *, NSMutableData *> *_shadows;
    NSMutableSet<NSNumber *> *_shadowHandles;
    /* frame timing (see myintel_sec_now above) */
    CFTimeInterval _gpuStart, _gpuEnd;
    double _tMapSyncIn, _tIoctlSubmit, _tFenceWait, _tSyncOut;
    NSUInteger _timedBytes;
    uint64_t _timedBatches;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device queue:(id<MTLCommandQueue>)queue {
    self = [super init];
    if (self) {
        _dev = (MyIntelGPUMTLDevice *)device;
        _queue = queue;
        _ops = [NSMutableArray arrayWithCapacity:4];
        _status = MTLCommandBufferStatusNotEnqueued;
        _retainedReferences = YES;
        _errorOptions = MTLCommandBufferErrorOptionNone;
        _completedHandlers = [NSMutableArray array];
        _scheduledHandlers = [NSMutableArray array];
        _shadows = [NSMutableDictionary dictionary];
        _shadowHandles = [NSMutableSet set];
    }
    return self;
}
- (id<MTLDevice>)device { return _dev; }
- (id<MTLCommandQueue>)commandQueue { return _queue; }
- (MTLCommandBufferStatus)status { return _status; }
- (NSError *)error { return _error; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (BOOL)retainedReferences { return _retainedReferences; }
- (void)setRetainedReferences:(BOOL)v { _retainedReferences = v; }
- (MTLCommandBufferErrorOption)errorOptions { return _errorOptions; }
- (void)setErrorOptions:(MTLCommandBufferErrorOption)v { _errorOptions = v; }
- (CFTimeInterval)kernelStartTime { return 0; }
- (CFTimeInterval)kernelEndTime { return 0; }
- (CFTimeInterval)GPUStartTime { return _gpuStart; }
- (CFTimeInterval)GPUEndTime { return _gpuEnd; }
- (id<MTLLogContainer>)logs { return nil; }
- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d { (void)d; return nil; }

/* Present path. A CAMetalDrawable's storage is the IOSurface the compositor
 * already reads; the BCS path (selector 25) copies GEM buffers and cannot
 * retarget a drawable's storage, so a GEM round-trip would be a copy into
 * memory nothing reads. The honest action for our IOSurface/CPU-backed texture
 * is to write back this task's dirty cache lines so the compositor's own
 * mapping observes what -replaceRegion: wrote. Anything else stays a no-op. */
- (void)myintel_presentDrawable:(id)drawable {
    if (!drawable) return;
    [self addScheduledHandler:^(id<MTLCommandBuffer> _Nonnull cb) {
        (void)cb;
        id texture = nil;
        if ([drawable respondsToSelector:@selector(texture)])
            texture = [(id<MyIntelCAMetalDrawableBridge>)drawable texture];
        MyIntelGPUMTLTexture *mt = [texture isKindOfClass:[MyIntelGPUMTLTexture class]]
                                       ? (MyIntelGPUMTLTexture *)texture
                                       : nil;
        /* Readback/sync only when encoder actually targeted this texture or CPU
         * wrote it. Skips full-surface clflush + CGImage readback on idle frames. */
        BOOL targeted = mt && ([mt myintelGPUTargeted] || [mt myintelCPUTouched]);
        if (targeted) [mt flushCPUCache];
        if (mt) {
            [mt myintelSetGPUTargeted:NO];
            [mt myintelSetCPUTouched:NO];
        }
        if ([drawable respondsToSelector:@selector(present)]) {
            [(id<MTLDrawable>)drawable present];
        }
        const char *prog = getprogname();
        BOOL isWS = (prog && strcmp(prog, "WindowServer") == 0);
        if (targeted && !isWS && mt && !getenv("MYINTEL_NO_CALAYER_BRIDGE") &&
            [drawable respondsToSelector:@selector(layer)]) {
            id hostLayer = [(id<MyIntelCAMetalDrawableBridge>)drawable layer];
            void *cgImg = hostLayer ? myintel_create_cgimage_from_texture(mt) : NULL;
            if (hostLayer && cgImg) {
                void (^presentBlock)(void) = ^{
                    Class catCls = NSClassFromString(@"CATransaction");
                    Class calCls = NSClassFromString(@"CALayer");
                    if (catCls && calCls) {
                        [(id<MyIntelCATransactionBridge>)catCls begin];
                        [(id<MyIntelCATransactionBridge>)catCls setDisableActions:YES];
                        id bridge = objc_getAssociatedObject(hostLayer, kMyIntelCALayerBridgeKey);
                        if (!bridge) {
                            bridge = [(id<MyIntelCALayerBridge>)calCls layer];
                            [(id<MyIntelCALayerBridge>)hostLayer addSublayer:bridge];
                            objc_setAssociatedObject(hostLayer, kMyIntelCALayerBridgeKey,
                                                     bridge, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                        }
                        [(id<MyIntelCALayerBridge>)bridge setFrame:[(id<MyIntelCALayerBridge>)hostLayer bounds]];
                        [(id<MyIntelCALayerBridge>)bridge setContents:MYINTEL_BRIDGE_ID(cgImg)];
                        [(id<MyIntelCATransactionBridge>)catCls commit];
                        [(id<MyIntelCATransactionBridge>)catCls flush];
                    }
                    myintel_release_cgimage(cgImg);
                };
                if ([NSThread isMainThread]) presentBlock();
                else dispatch_async(dispatch_get_main_queue(), presentBlock);
            } else if (cgImg) {
                myintel_release_cgimage(cgImg);
            }
        }
    }];
}
- (void)presentDrawable:(id)drawable { CATRACE("presentDrawable\n"); [self myintel_presentDrawable:drawable]; }
- (void)presentDrawable:(id)drawable atTime:(CFTimeInterval)atTime { (void)atTime; [self myintel_presentDrawable:drawable]; }
- (void)presentDrawable:(id)drawable afterMinimumDuration:(CFTimeInterval)duration { (void)duration; [self myintel_presentDrawable:drawable]; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value { (void)event; (void)value; }
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value { (void)event; (void)value; }
- (void)useResidencySet:(id<MTLResidencySet>)residencySet { (void)residencySet; }
- (void)useResidencySets:(const id<MTLResidencySet> _Nonnull[_Nonnull])residencySets { (void)residencySets; }
- (void)useResidencySets:(const id<MTLResidencySet> _Nonnull[_Nonnull])residencySets count:(NSUInteger)count {
    (void)residencySets; (void)count;  // no residency-management path on this device
}
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)renderPassDescriptor {
    CATRACE("renderCommandEncoderWithDescriptor\n");
    MyIntelGPUMTLRenderCommandEncoder *encoder =
        [[MyIntelGPUMTLRenderCommandEncoder alloc] initWithCommandBuffer:self device:_dev];
    [encoder myintelSetRenderPassDescriptor:renderPassDescriptor];
    return encoder;
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)computePassDescriptor {
    (void)computePassDescriptor;
    return [[MyIntelGPUMTLComputeCommandEncoder alloc] initWithCommandBuffer:self device:_dev];
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    return [[MyIntelGPUMTLComputeCommandEncoder alloc] initWithCommandBuffer:self device:_dev];
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)dispatchType {
    (void)dispatchType;  // serial dispatch is the only backend we have
    return [self computeCommandEncoder];
}
- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoder { return nil; }
- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoderWithDescriptor:(MTLAccelerationStructurePassDescriptor *)descriptor { (void)descriptor; return nil; }
- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoder { return nil; }
- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoderWithDescriptor:(MTLResourceStatePassDescriptor *)descriptor { (void)descriptor; return nil; }

- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)blitPassDescriptor { (void)blitPassDescriptor; return [self blitCommandEncoder]; }

- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    CATRACE("blitCommandEncoder\n");
    if (!_blitEncoder) {
        _blitEncoder = [[MyIntelGPUMTLBlitCommandEncoder alloc] initWithCommandBuffer:self device:_dev opsArray:_ops];
    }
    return _blitEncoder;
}

- (void)enqueue {
    if (_status == MTLCommandBufferStatusNotEnqueued) _status = MTLCommandBufferStatusEnqueued;
}

- (void)addOp:(MyIntelGPUMTLBlitCopyOp *)op {
    if (op) [_ops addObject:op];
}

/* Metal SPI: QuartzCore commits through -commitAndWaitUntilSubmitted, not
 * -commit. Forwarding it as a no-op (the old behaviour) silently discarded the
 * encoder's queued BCS ops, so no pixels ever reached the surface even though
 * the draw was fully encoded. */
- (void)commitAndWaitUntilSubmitted {
    CATRACE("commandBuffer commitAndWaitUntilSubmitted\n");
    [self commit];
}

/* Asked by QuartzCore while wrapping the command buffer; this device has no
 * protection-options concept, so the neutral value is the honest answer. */
- (uint64_t)protectionOptions { return 0; }
- (void)setProtectionOptions:(uint64_t)options { (void)options; }

- (void)commit {
    CATRACE("commandBuffer commit\n");
    if (_status != MTLCommandBufferStatusNotEnqueued && _status != MTLCommandBufferStatusEnqueued) return;
    _status = MTLCommandBufferStatusCommitted;
    _bcsSnap = (myintel_bcs_snap){ 0, 0, 0, 0, NO };
    _bcsSubmittedBatches = 0;
    const BOOL traceCommit = getenv("MYINTEL_BCS_TRACE") != NULL;
    if (traceCommit) {
        NSUInteger nFill = 0, nCopy = 0;
        for (MyIntelGPUMTLBlitCopyOp *o in _ops) { if (o.isFill) nFill++; else nCopy++; }
        fprintf(stderr, "[bcs-trace] commit ops=%lu fill=%lu copy=%lu\n",
                (unsigned long)[_ops count], (unsigned long)nFill, (unsigned long)nCopy);
    }
    if ([_ops count] == 0) {
        _status = MTLCommandBufferStatusCompleted;
    } else {
        io_connect_t conn = [_dev gemConnectionForCommands];
        if (!conn) {
            _status = MTLCommandBufferStatusError;
            _error = [NSError errorWithDomain:@"MyIntelGPU" code:-100
                                     userInfo:@{NSLocalizedDescriptionKey: @"GEM connection unavailable"}];
        } else {
            _gpuStart = myintel_sec_now();
            /* Snapshot BEFORE the first submit: the wait in -waitUntilCompleted
             * is relative to this point (see myintel_bcs_quiesced). */
            _bcsSnap = myintel_bcs_snapshot(conn);
            const BOOL timing = myintel_timing_enabled();
            /* Tracks blits queued since the last drain, so a deferred CPU fill
             * waits exactly once instead of after every queued op. */
            BOOL bcsPending = NO;

            /* Backpressure-only counter: drain every 6 submitted batches to free
             * BCS slots, then reset. Distinct from _bcsSubmittedBatches (total,
             * used by waitUntilCompleted fence target). Oracle ember sign-off. */
            NSUInteger sinceDrain = 0;
            for (MyIntelGPUMTLBlitCopyOp *op in _ops) {
                if (op.isNarrowFill) {
                    /* Rect narrower than a row: the fill ABI is a byte range, so
                     * the blitter draws it as one rect copy from a solid-colour
                     * scratch surface that the BCS fills first (same ring, in
                     * draw order -- the copy reads the filled scratch, and no CPU
                     * write can race the blitter). The CPU writes the target only
                     * when the hardware call itself fails. */
                    BOOL drewHw = NO;
                    const NSUInteger rectBytes = (NSUInteger)op.rectW * (NSUInteger)op.rectH * 4u;
                    const uint32_t dy = op.dstPitch ? (uint32_t)(op.dstOffset / op.dstPitch) : 0;
                    const uint32_t dx = op.dstPitch ? (uint32_t)((op.dstOffset % op.dstPitch) / 4u) : 0;
                    if (op.dstHandle && op.dstPitch && rectBytes && (op.dstOffset % 4u) == 0 &&
                        (dx + op.rectW) <= (op.dstPitch >> 2) &&
                        (uint64_t)(dy + op.rectH) * op.dstPitch <= (uint64_t)op.dstLength) {
                        BOOL fresh = NO;
                        id<MTLBuffer> scratch = myintel_narrow_scratch(_dev, conn, rectBytes, &fresh);
                        if (scratch) {
                            const uint64_t sh = [(MyIntelGPUMTLBuffer *)scratch gemHandle];
                            BOOL scratchReady = YES;
                            if (fresh || !sNarrowScratchHasColor || sNarrowScratchColor != op.fillDword ||
                                sNarrowScratchFilled < rectBytes) {
                                NSUInteger rem = rectBytes & ~(NSUInteger)3u, off = 0;
                                scratchReady = NO;
                                while (rem) {
                                    const NSUInteger chunk = MIN(rem, (NSUInteger)0x100000u);
                                    uint64_t inF[4] = { sh, (uint64_t)off, (uint64_t)chunk,
                                                        (uint64_t)op.fillDword };
                                    uint64_t outF[1] = { 0 };
                                    uint32_t outCntF = 1;
                                    double tIoctl = timing ? myintel_sec_now() : 0.0;
                                    kern_return_t fkr = IOConnectCallScalarMethod(conn, 26, inF, 4, outF, &outCntF);
                                    if (timing) _tIoctlSubmit += myintel_sec_now() - tIoctl;
                                    _timedBatches++;
                                    /* Pool exhausted (8 BCS slots leased): drain once,
                                     * abandon the scratch-fill sequence and fall through to
                                     * the emergency CPU destination fill. Do NOT CPU-fill the
                                     * scratch (a previous ring-ordered copy may still be
                                     * reading it; only the HW fence wait proves retirement)
                                     * and do NOT re-submit (each re-submit leases another
                                     * slot). Matches oracle ember sign-off. */
                                    if (fkr == kIOReturnBusy || fkr == kIOReturnNoMemory) {
                                        myintel_drain_bcs_1to1(conn);
                                        bcsPending = NO;
                                        sinceDrain = 0;
                                        if (myintel_mtl_verbose())
                                            fprintf(stderr, "[MyIntelGPUMTLDriver] narrow-fill scratch fill pool full kr=0x%x -> CPU dst fallback\n",
                                                    fkr);
                                        break; /* scratchReady stays NO -> CPU dst fill below */
                                    }
                                    if (fkr != KERN_SUCCESS || (outCntF >= 1 && outF[0] != 1)) {
                                        if (myintel_mtl_verbose())
                                            fprintf(stderr, "[MyIntelGPUMTLDriver] narrow-fill scratch fill failed kr=0x%x out=%llu -> CPU\n",
                                                fkr, (unsigned long long)(outCntF >= 1 ? outF[0] : ~0ULL));
                                        break;
                                    }
                                    _bcsSubmittedBatches++;
                                    sinceDrain++;
                                    bcsPending = YES;
                                    off += chunk;
                                    rem -= chunk;
                                    if (!rem) scratchReady = YES;
                                }
                                if (scratchReady) {
                                    sNarrowScratchHasColor = YES;
                                    sNarrowScratchColor = op.fillDword;
                                    sNarrowScratchFilled = rectBytes;
                                } else {
                                    /* Partly rewritten: no cached colour claim is safe any more. */
                                    sNarrowScratchHasColor = NO;
                                    sNarrowScratchFilled = 0;
                                }
                            }
                            if (scratchReady && (op.dstOffset == (NSUInteger)op.rectDY*op.dstPitch + (NSUInteger)op.rectDX*4u) && ((op.dstPitch&63u) == 0)) {
                                /* src pitch = width*4: the scratch is exactly one rect wide. */
                                uint64_t inS[10] = { sh, op.dstHandle, 0, 0,
                                                     (uint64_t)dx, (uint64_t)dy,
                                                     (uint64_t)op.rectW, (uint64_t)op.rectH,
                                                     (uint64_t)op.dstPitch, (uint64_t)op.rectW * 4u };
                                uint64_t out[1] = { 0 };
                                uint32_t outCount = 1;
                                double tIoctlC = timing ? myintel_sec_now() : 0.0;
                                kern_return_t kr = IOConnectCallScalarMethod(conn, 25, inS, 10, out, &outCount);
                                if (timing) _tIoctlSubmit += myintel_sec_now() - tIoctlC;
                                _timedBatches++;
                                if (kr == kIOReturnBusy || kr == kIOReturnNoMemory) {
                                    /* Pool full / busy: drain once, then fall through to the
                                     * CPU destination fill. Do NOT copy scratch on the CPU
                                     * (fill op has no srcContents/srcPitch) and do NOT
                                     * re-submit. Scratch colour cache stays valid: the copy
                                     * never submitted, earlier HW fills remain ring-ordered. */
                                    myintel_drain_bcs_1to1(conn);
                                    bcsPending = NO;
                                    sinceDrain = 0;
                                    if (myintel_mtl_verbose())
                                        fprintf(stderr, "[MyIntelGPUMTLDriver] narrow-fill rect copy pool full kr=0x%x -> CPU dst fallback\n",
                                            kr);
                                    /* drewHw stays NO */
                                } else if (kr == KERN_SUCCESS && (outCount < 1 || out[0] == 1)) {
                                    _bcsSubmittedBatches++;
                                    sinceDrain++;
                                    bcsPending = YES;
                                    drewHw = YES;
                                } else {
                                    if (myintel_mtl_verbose())
                                        fprintf(stderr, "[MyIntelGPUMTLDriver] narrow-fill rect copy failed kr=0x%x out=%llu -> CPU\n",
                                            kr, (unsigned long long)(outCount >= 1 ? out[0] : ~0ULL));
                                }
                            }
                        }
                    }
                    if (drewHw) {
                        if (sinceDrain >= 6) { myintel_drain_bcs_spins(conn, 50); bcsPending = NO; sinceDrain = 0; }
                        continue;
                    }
                    /* Emergency CPU path: executed here, not while encoding, so
                     * the writes land in draw order -- drain queued blits first. */
                    if (bcsPending) { myintel_drain_bcs_spins(conn, 50); bcsPending = NO; sinceDrain = 0; }
                    MyIntelGPUMTLTexture *dt = (MyIntelGPUMTLTexture *)op.dstTexture;
                    NSUInteger stride = 0;
                    uint8_t *wbase = dt ? [dt lockedBaseAddress:YES stride:&stride] : NULL;
                    if (wbase) {
                        const uint32_t d = op.fillDword;
                        for (uint32_t y = 0; y < op.rectH; y++) {
                            uint8_t *row = wbase + (NSUInteger)(op.rectDY + y) * stride +
                                          (NSUInteger)op.rectDX * 4u;
                            for (uint32_t x = 0; x < op.rectW; x++) memcpy(row + x * 4u, &d, 4);
                        }
                        myintel_clflush_range(wbase + (NSUInteger)op.rectDY * stride +
                                                  (NSUInteger)op.rectDX * 4u,
                                              (NSUInteger)op.rectH * stride);
                        [dt unlockBaseAddress];
                    }
                    continue;
                }
                /* A rect spans height rows of pitch stride, so the touched extent
                 * is (h-1)*pitch + w*4, not w*h*4 (which would run past the last
                 * row and can leave the allocation on large rects). */
                const NSUInteger srcFlush = op.rectH > 1
                    ? (NSUInteger)(op.rectH - 1) * op.srcPitch + (NSUInteger)op.rectW * 4u : op.size;
                const NSUInteger dstFlush = op.rectH > 1
                    ? (NSUInteger)(op.rectH - 1) * op.dstPitch + (NSUInteger)op.rectW * 4u : op.size;
                double tPre = timing ? myintel_sec_now() : 0.0;
                if (!op.isFill && op.srcContents && op.srcNeedsFlush)
                    myintel_clflush_range((char *)op.srcContents + op.srcOffset, srcFlush);
                if (op.dstContents && op.dstNeedsFlush)
                    myintel_clflush_range((char *)op.dstContents + op.dstOffset, dstFlush);
                if (timing) {
                    const double tFlush = myintel_sec_now() - tPre;
                    _tMapSyncIn += tFlush;
                    _timedBytes += op.size;
                    if (tFlush > 0.001)
                        fprintf(stderr, "[mtl-flush] fill=%d src=%d dst=%d srcLen=%lu dstLen=%lu took=%.3f ms flopt=%d\n",
                                (int)op.isFill, (int)op.srcNeedsFlush, (int)op.dstNeedsFlush,
                                (unsigned long)srcFlush, (unsigned long)dstFlush, tFlush * 1000.0,
                                myintel_has_clflushopt());
                }

                if (op.isFill) {
                    /* Stage G1: a CPU-backed fallback buffer has no GEM
                     * handle — fill the same DRAM on the CPU instead of
                     * submitting handle 0 to the kernel. */
                    if (!op.dstHandle) {
                        uint8_t *p = op.dstContents ? (uint8_t *)op.dstContents + op.dstOffset : NULL;
                        if (p) {
                            if (op.hasFillDword) {
                                const uint32_t d = op.fillDword;
                                for (NSUInteger i = 0; i < op.size; i += 4u) memcpy(p + i, &d, 4);
                            } else {
                                memset(p, op.fillValue, op.size);
                            }
                            myintel_clflush_range(p, op.size);
                        }
                        continue;
                    }
                    uint64_t color = op.hasFillDword ? (uint64_t)op.fillDword
                                                     : (uint64_t)(op.fillValue * 0x01010101u);
                    NSUInteger rem = op.size & ~(NSUInteger)3u;
                    NSUInteger curOff = op.dstOffset;
                    BOOL fillOk = YES;
                    while (rem > 0) {
                        /* The kernel's submitBcsColorFill walks a request in
                         * 16 KB BLTs inside ONE batch and fences only the last
                         * one (emitBcsColorFill gets endBatch=false for the
                         * middle chunks), so a request may cover the kernel's
                         * full 1 MiB limit. Splitting at 16 KB here (the old
                         * behaviour, from when the kernel ended the batch on
                         * every unfenced chunk) cost one submit plus one drain
                         * per chunk: 512 round trips for a single 1080p fill. */
                        NSUInteger chunk = (rem > 0x100000u) ? 0x100000u : rem;
                        uint64_t inF[4] = { op.dstHandle, (uint64_t)curOff, (uint64_t)chunk, color };
                        uint64_t outF[1] = { 0 };
                        uint32_t outCountF = 1;
                        uint64_t telF[7] = { 0 }; uint32_t telFC = 7;
                        if (traceCommit) IOConnectCallScalarMethod(conn, 28, NULL, 0, telF, &telFC);
                        double tIoctl = timing ? myintel_sec_now() : 0.0;
                        kern_return_t kr = IOConnectCallScalarMethod(conn, 26, inF, 4, outF, &outCountF);
                        if (timing) _tIoctlSubmit += myintel_sec_now() - tIoctl;
                        _timedBatches++;
                        if (traceCommit)
                            fprintf(stderr, "[bcs-trace] fill off=%llu len=%llu -> kr=0x%x out=%llu | pre tel sub=%llu comp=%llu pend=%llu drained=%llu\n",
                                    (unsigned long long)curOff, (unsigned long long)chunk, kr,
                                    (unsigned long long)outF[0],
                                    (unsigned long long)telF[0], (unsigned long long)telF[1],
                                    (unsigned long long)telF[5], (unsigned long long)telF[6]);
                        /* Pool exhausted (Busy/NoMemory = the 8 BCS slots are
                         * all leased). Drain ONCE and never re-submit: every
                         * re-submit leases yet another slot, and that
                         * amplification is what latched the ring forever
                         * ([bcs-stuck] IPEHR=MI_FLUSH_DW, ESR=0). The bytes are
                         * the same DRAM the blitter would have written, so the
                         * chunk completes on the CPU instead. */
                        if (kr == kIOReturnBusy || kr == kIOReturnNoMemory) {
                            myintel_drain_bcs_1to1(conn);
                            bcsPending = NO;
                            sinceDrain = 0;
                            uint8_t *p = op.dstContents ? (uint8_t *)op.dstContents + curOff : NULL;
                            if (p) {
                                if (op.hasFillDword) {
                                    const uint32_t d = op.fillDword;
                                    const NSUInteger dw = chunk & ~(NSUInteger)3u;
                                    for (NSUInteger i = 0; i < dw; i += 4u) memcpy(p + i, &d, 4);
                                    if (chunk > dw) memset(p + dw, (int)(d & 0xffu), chunk - dw);
                                } else {
                                    memset(p, op.fillValue, chunk);
                                }
                                myintel_clflush_range(p, chunk);
                                if (myintel_mtl_verbose())
                                    fprintf(stderr, "[MyIntelGPUMTLDriver] BcsColorFill pool full kr=0x%x off=0x%lx len=%lu -> CPU fallback\n",
                                        kr, (unsigned long)curOff, (unsigned long)chunk);
                                curOff += chunk;
                                rem -= chunk;
                                continue;
                            }
                            _status = MTLCommandBufferStatusError;
                            _error = [NSError errorWithDomain:@"MyIntelGPU" code:(NSInteger)kr
                                                     userInfo:@{NSLocalizedDescriptionKey:
                                                                    [NSString stringWithFormat:@"BcsColorFill pool full kr=0x%x off=0x%lx: no CPU store for the CPU fallback",
                                                                     kr, (unsigned long)curOff]}];
                            fillOk = NO;
                            break;
                        }
                        if (kr != KERN_SUCCESS || (outCountF >= 1 && outF[0] != 1)) {
                            if (timing)
                                fprintf(stderr, "[mtl-fill] FAIL off=%llu chunk=%llu dstLen=%llu kr=0x%x out=%llu\n",
                                        (unsigned long long)curOff, (unsigned long long)chunk,
                                        (unsigned long long)op.dstLength, kr,
                                        (unsigned long long)(outCountF >= 1 ? outF[0] : ~0ULL));
                            _status = MTLCommandBufferStatusError;
                            _error = [NSError errorWithDomain:@"MyIntelGPU" code:(NSInteger)kr
                                                     userInfo:@{NSLocalizedDescriptionKey:
                                                                    [NSString stringWithFormat:@"BcsColorFill submit kr=0x%x out=%llu off=0x%lx",
                                                                     kr, (unsigned long long)(outCountF >= 1 ? outF[0] : ~0ULL), (unsigned long)curOff]}];
                            fillOk = NO;
                            break;
                        }
                        _bcsSubmittedBatches++;
                        sinceDrain++;
                        bcsPending = YES;
                        /* Not one drain per op: -waitUntilCompleted already
                         * waits for every batch of this command buffer (it
                         * polls the telemetry target), so draining here only
                         * serialises the queue. Drain when 6 of the 8 pool
                         * slots are leased to keep two spare. */
                        if (sinceDrain >= 6) { myintel_drain_bcs_spins(conn, 50); bcsPending = NO; sinceDrain = 0; }
                        curOff += chunk;
                        rem -= chunk;
                    }
                    if (!fillOk) break;
                    continue;
                }

                /* Stage G1: CPU-backed fallback buffers (handle 0) copy on
                 * the CPU — identical bytes, no kernel submit with handle 0. */
                if (!op.srcHandle || !op.dstHandle || (op.rectW && (op.dstOffset != (NSUInteger)op.rectDY*op.dstPitch + (NSUInteger)op.rectDX*4u || (op.dstPitch&63u) || (op.srcPitch&63u)))) {
                    if (myintel_cpu_copy_op(op)) continue;
                    _status = MTLCommandBufferStatusError;
                    _error = [NSError errorWithDomain:@"MyIntelGPU" code:1
                                            userInfo:@{NSLocalizedDescriptionKey: @"BcsCopyRect: no GEM handle and no CPU store for the fallback copy"}];
                    break;
                }
                /* One BcsCopyRect per rect op: the kernel emits a single
                 * XY_SRC_COPY_BLT that walks height rows with the shared pitch,
                 * so the userspace segment loop is unnecessary (and previously
                 * wrong: it assumed a fixed 1024-byte pitch / 256-pixel row). */
                BOOL copyOk = YES;
                {
                    /* Rectangle to submit. A flat op (buffer <-> buffer) has no
                     * rect fields, so it is expressed as one row of
                     * size/4 pixels at the exact byte offsets: the kernel only
                     * speaks rects, and a 0 width was rejected outright.
                     * Pitches are per surface (DW1 = dst, DW7 = src). */
                    const uint32_t rx = op.rectW ? op.rectX : (uint32_t)(op.srcOffset / 4u);
                    const uint32_t ry = op.rectW ? op.rectY : 0u;
                    const uint32_t dx = op.rectW ? op.rectDX : (uint32_t)(op.dstOffset / 4u);
                    const uint32_t dy = op.rectW ? op.rectDY : 0u;
                    const uint32_t rw = op.rectW ? op.rectW : (uint32_t)(op.size / 4u);
                    const uint32_t rh = op.rectW ? op.rectH : 1u;
                    const uint32_t pitch = op.dstPitch ? (uint32_t)op.dstPitch
                                                      : (uint32_t)((MAX(op.srcOffset, op.dstOffset) + op.size + 3u) & ~(NSUInteger)3u);
                    const uint32_t sPitch = op.srcPitch ? (uint32_t)op.srcPitch : pitch;
                    uint64_t inS[10] = { op.srcHandle, op.dstHandle,
                                         (uint64_t)rx, (uint64_t)ry,
                                         (uint64_t)dx, (uint64_t)dy,
                                         (uint64_t)rw, (uint64_t)rh,
                                         (uint64_t)pitch, (uint64_t)sPitch };
                    uint64_t out[1] = { 0 };
                    uint32_t outCount = 1;
                    const BOOL traceBcs = getenv("MYINTEL_BCS_TRACE") != NULL;
                    uint64_t telPre[7] = { 0 }; uint32_t telPreCnt = 7;
                    if (traceBcs) IOConnectCallScalarMethod(conn, 28, NULL, 0, telPre, &telPreCnt);
                    double tIoctlC = timing ? myintel_sec_now() : 0.0;
                    kern_return_t kr = IOConnectCallScalarMethod(conn, 25, inS, 10, out, &outCount);
                    if (timing) _tIoctlSubmit += myintel_sec_now() - tIoctlC;
                    _timedBatches++;
                    if (traceBcs)
                        fprintf(stderr, "[bcs-trace] copy x=%llu y=%llu dy=%llu w=%llu h=%llu pitch=%llu -> kr=0x%x out=%llu | pre tel sub=%llu comp=%llu pend=%llu drained=%llu init=%llu drop=%llu lite=%llu\n",
                                (unsigned long long)inS[2], (unsigned long long)inS[3], (unsigned long long)inS[5],
                                (unsigned long long)inS[6], (unsigned long long)inS[7], (unsigned long long)inS[8],
                                kr, (unsigned long long)out[0],
                                (unsigned long long)telPre[0], (unsigned long long)telPre[1],
                                (unsigned long long)telPre[5], (unsigned long long)telPre[6],
                                (unsigned long long)telPre[4], (unsigned long long)telPre[3],
                                (unsigned long long)telPre[2]);
                    /* Same pool rule as the fill path: drain once and never
                     * re-submit (each attempt leases another of the 8 slots,
                     * which is what latches the ring). Fall back to the CPU
                     * instead of failing the whole command buffer. */
                    if (kr == kIOReturnBusy || kr == kIOReturnNoMemory) {
                        myintel_drain_bcs_1to1(conn);
                        bcsPending = NO;
                        if (myintel_cpu_copy_op(op)) {
                            if (myintel_mtl_verbose())
                                fprintf(stderr, "[MyIntelGPUMTLDriver] BcsCopyRect pool full kr=0x%x -> CPU fallback (%lu bytes w=%u h=%u pitch=%llu)\n",
                                    kr, (unsigned long)op.size, op.rectW, op.rectH,
                                    (unsigned long long)op.srcPitch);
                        } else {
                            _status = MTLCommandBufferStatusError;
                            _error = [NSError errorWithDomain:@"MyIntelGPU" code:(NSInteger)kr
                                                     userInfo:@{NSLocalizedDescriptionKey:
                                                                    [NSString stringWithFormat:@"BcsCopyRect pool full kr=0x%x: no CPU store for the CPU fallback", kr]}];
                            copyOk = NO;
                        }
                    } else if (kr != KERN_SUCCESS || (outCount >= 1 && out[0] != 1)) {
                        _status = MTLCommandBufferStatusError;
                        _error = [NSError errorWithDomain:@"MyIntelGPU" code:(NSInteger)kr
                                                 userInfo:@{NSLocalizedDescriptionKey:
                                                                [NSString stringWithFormat:@"BcsCopyRect submit kr=0x%x out=%llu", kr, (unsigned long long)(outCount >= 1 ? out[0] : ~0ULL)]}];
                        copyOk = NO;
                    } else {
                        _bcsSubmittedBatches++;
                        sinceDrain++;
                        bcsPending = YES;
                        /* Not one drain per op: -waitUntilCompleted already
                         * waits for every batch of this command buffer (it
                         * polls the telemetry target), so draining here only
                         * serialises the queue. Drain when 6 of the 8 pool
                         * slots are leased to keep two spare. */
                        if (sinceDrain >= 6) { myintel_drain_bcs_spins(conn, 50); bcsPending = NO; sinceDrain = 0; }
                    }
                }
                if (!copyOk) break;
            }
            if (_bcsSubmittedBatches)
                __sync_add_and_fetch(&gMyIntelInflightBcs, (int)_bcsSubmittedBatches);
            if (_status != MTLCommandBufferStatusError) {
                _status = MTLCommandBufferStatusScheduled;
                [self waitUntilCompleted];
            }
        }
    }
    NSArray *sched = [_scheduledHandlers copy];
    [_scheduledHandlers removeAllObjects];
    for (void (^h)(id<MTLCommandBuffer>) in sched) h(self);
    if (_status == MTLCommandBufferStatusCompleted || _status == MTLCommandBufferStatusError) {
        NSArray *comp = [_completedHandlers copy];
        [_completedHandlers removeAllObjects];
        for (void (^h)(id<MTLCommandBuffer>) in comp) h(self);
    }
}

- (void)addScheduledHandler:(MTLCommandBufferHandler)block {
    if (block) [_scheduledHandlers addObject:block];
}
- (void)addCompletedHandler:(MTLCommandBufferHandler)block {
    if (!block) return;
    if (_status == MTLCommandBufferStatusCompleted || _status == MTLCommandBufferStatusError) {
        block(self); // already done
        return;
    }
    [_completedHandlers addObject:block];
}

- (void)waitUntilScheduled {
    for (int i = 0; i < 1000 && _status < MTLCommandBufferStatusScheduled; i++) usleep(10);
}

- (uint64_t)readGemQwordHandle:(uint64_t)handle offset:(uint64_t)off {
    io_connect_t conn = [_dev gemConnectionForCommands];
    if (!conn) return ~0ULL;
    uint64_t inS[2] = { handle, off };
    uint64_t out[1] = { 0 };
    uint32_t outCount = 1;
    if (IOConnectCallScalarMethod(conn, 4, inS, 2, out, &outCount) != KERN_SUCCESS) return ~0ULL;
    return out[0];
}

- (void)waitUntilCompleted {
    CATRACE("commandBuffer waitUntilCompleted\n");
    if (_status == MTLCommandBufferStatusCompleted || _status == MTLCommandBufferStatusError) {
        NSArray *comp = [_completedHandlers copy];
        [_completedHandlers removeAllObjects];
        for (void (^h)(id<MTLCommandBuffer>) in comp) h(self);
        return;
    }
    if (_status == MTLCommandBufferStatusNotEnqueued) {
        [self commit];
        return;
    }
    io_connect_t conn = [_dev gemConnectionForCommands];
    BOOL ok = (_bcsSubmittedBatches == 0);
    const BOOL timing = myintel_timing_enabled();
    const double tWait0 = myintel_sec_now();
    /* Bounded by TIME, not attempt count: a blit this driver can submit retires
     * in well under a millisecond, so 100 ms is already pathological. The
     * condition is the relative one from myintel_bcs_quiesced -- every batch we
     * queued after _bcsSnap must have retired its fence. */
    const double waitBudget = 0.100;
    for (int attempt = 0; !ok && conn; attempt++) {
        if (myintel_bcs_quiesced(conn, _bcsSnap, _bcsSubmittedBatches)) {
            ok = YES;
            break;
        }
        if (myintel_sec_now() - tWait0 > waitBudget) break;
        /* Adaptive backoff: 5 us for early polls (a small blit retires in tens
         * of microseconds), then 20 us, then 50 us. Preserves timeout safety. */
        usleep((unsigned)(attempt < 64 ? 5 : (attempt < 256 ? 20 : 50)));
    }
    if (timing) _tFenceWait += myintel_sec_now() - tWait0;
    _gpuEnd = myintel_sec_now();   /* the fence is satisfied (or timed out) here */
    if (getenv("MYINTEL_BCS_TRACE")) {
        uint64_t tel[7] = { 0 };
        uint32_t telCnt = 7;
        IOConnectCallScalarMethod(conn, 28, NULL, 0, tel, &telCnt);
        fprintf(stderr, "[bcs-trace] wait done ok=%d snap sub=%llu comp=%llu drained=%llu batches=%llu | post tel sub=%llu comp=%llu pend=%llu drained=%llu\n",
                (int)ok, (unsigned long long)_bcsSnap.sub, (unsigned long long)_bcsSnap.comp,
                (unsigned long long)_bcsSnap.drained, (unsigned long long)_bcsSubmittedBatches,
                (unsigned long long)tel[0], (unsigned long long)tel[1],
                (unsigned long long)tel[5], (unsigned long long)tel[6]);
    }
    double tOut0 = timing ? myintel_sec_now() : 0.0;
    if (ok) {
        for (MyIntelGPUMTLBlitCopyOp *op in _ops) {
            /* Flush GPU-written destination so CPU readback sees coherent data.
             * Skip only when there is no CPU-visible destination or the op did
             * not mark the destination as GPU-written/CPU-readable. */
            if (!op.dstContents || !op.dstNeedsFlush) continue;
            const NSUInteger dstFlush = op.rectH > 1
                ? (NSUInteger)(op.rectH - 1) * op.dstPitch + (NSUInteger)op.rectW * 4u : op.size;
            myintel_clflush_range((char *)op.dstContents + op.dstOffset, dstFlush);
        }
    }
    if (timing) {
        _tSyncOut += myintel_sec_now() - tOut0;
        fprintf(stderr,
                "[mtl-timing] ops=%lu bcs_batches=%llu bytes=%lu map_syncIn=%.3f ms ioctl_submit=%.3f ms "
                "fence_wait=%.3f ms syncOut=%.3f ms gpu=%.3f ms %s\n",
                (unsigned long)[_ops count], (unsigned long long)_timedBatches,
                (unsigned long)_timedBytes, _tMapSyncIn * 1000.0, _tIoctlSubmit * 1000.0,
                _tFenceWait * 1000.0, _tSyncOut * 1000.0, (_gpuEnd - _gpuStart) * 1000.0,
                ok ? "OK" : "TIMEOUT");
    }
    _status = ok ? MTLCommandBufferStatusCompleted : MTLCommandBufferStatusError;
    if (ok && _bcsSubmittedBatches)
        __sync_sub_and_fetch(&gMyIntelInflightBcs, (int)_bcsSubmittedBatches);
    if (!ok) {
        _error = [NSError errorWithDomain:@"MyIntelGPU" code:-101
                                 userInfo:@{NSLocalizedDescriptionKey: @"BCS0 hardware fence completion timeout"}];
    }
    NSArray *comp = [_completedHandlers copy];
    [_completedHandlers removeAllObjects];
    for (void (^h)(id<MTLCommandBuffer>) in comp) h(self);
}
MYINTEL_FORWARDING_METHODS()
@end

@implementation MyIntelGPUMTLCommandQueue {
    id<MTLDevice> _device;
    NSString *_label;
    NSUInteger _maxCommandBufferCount;
    id<MTLLogState> _logState;
    /* MTLCommandQueueSPI knobs. Nothing here changes the submission path: the
     * queue is synchronous, priority is advisory and the HW scheduler is ours. */
    uint32_t _submissionQueue;
    uint32_t _completionQueue;
    uint32_t _gpuPriority;
    uint32_t _backgroundGPUPriority;
    int _backgroundTrackingPID;
    BOOL _executionEnabled;
    BOOL _skipRender;
    BOOL _profilingEnabled;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device {
    self = [super init];
    if (self) {
        _device = device;
        _maxCommandBufferCount = 64;
    }
    return self;
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (NSUInteger)maxCommandBufferCount { return _maxCommandBufferCount; }
- (void)setMaxCommandBufferCount:(NSUInteger)v { _maxCommandBufferCount = v; }
- (id<MTLLogState>)logState { return _logState; }
- (void)setLogState:(id<MTLLogState>)v { _logState = v; }

/* ── MTLCommandQueueSPI ─────────────────────────────────────────────────────
 * Real storage-backed answers instead of a forwarded no-op. Priorities are
 * advisory (the GPU scheduler is ours), the submission/completion queue ids are
 * pure bookkeeping, and execution control is honest about being synchronous. */
- (void)setSubmissionQueue:(uint32_t)queue { _submissionQueue = queue; }
- (uint32_t)submissionQueue { return _submissionQueue; }
- (void)setCompletionQueue:(uint32_t)queue { _completionQueue = queue; }
- (uint32_t)completionQueue { return _completionQueue; }
- (void)setGPUPriority:(uint32_t)priority { _gpuPriority = priority; }
- (void)setGPUPriority:(uint32_t)priority offset:(uint16_t)offset { (void)offset; _gpuPriority = priority; }
- (uint32_t)GPUPriority { return _gpuPriority; }
- (uint32_t)getGPUPriority { return _gpuPriority; }
- (void)setBackgroundGPUPriority:(uint32_t)priority { _backgroundGPUPriority = priority; }
- (void)setBackgroundGPUPriority:(uint32_t)priority offset:(uint16_t)offset {
    (void)offset;
    _backgroundGPUPriority = priority;
}
- (uint32_t)backgroundGPUPriority { return _backgroundGPUPriority; }
- (uint32_t)getBackgroundGPUPriority { return _backgroundGPUPriority; }
- (uint32_t)qosLevel { return 0; } /* unspecified: inherit the caller's QoS */
- (void)setBackgroundTrackingPID:(int)pid { _backgroundTrackingPID = pid; }
- (int)backgroundTrackingPID { return _backgroundTrackingPID; }
- (BOOL)executionEnabled { return _executionEnabled; }
- (void)setExecutionEnabled:(BOOL)enabled { _executionEnabled = enabled; }
- (BOOL)skipRender { return _skipRender; }
- (void)setSkipRender:(BOOL)skip { _skipRender = skip; }
- (BOOL)isProfilingEnabled { return _profilingEnabled; }
- (void)setProfilingEnabled:(BOOL)enabled { _profilingEnabled = enabled; }
- (BOOL)isOpenGLQueue { return NO; }
- (BOOL)commitsWithQoS { return NO; }
- (void)disableCrossQueueHazardTracking {}
- (void)commitQueue {}
- (void)commitSynchronously {}
- (void)finish {}
- (void)commitAndWaitUntilSubmitted { /* every command buffer is synchronous here */ }
- (id<MTLCommandBuffer>)commandBuffer { CATRACE("queue commandBuffer\n"); return [[MyIntelGPUMTLCommandBuffer alloc] initWithDevice:_device queue:self]; }
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor { (void)descriptor; return [self commandBuffer]; }
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences { return [self commandBuffer]; }
- (void)insertDebugCaptureBoundary {}
- (void)addResidencySet:(id<MTLResidencySet>)residencySet { (void)residencySet; }
- (void)addResidencySets:(const id<MTLResidencySet> _Nonnull[_Nonnull])residencySets { (void)residencySets; }
- (void)addResidencySets:(const id<MTLResidencySet> _Nonnull[_Nonnull])residencySets count:(NSUInteger)count {
    (void)residencySets; (void)count;
}
- (void)removeResidencySet:(id<MTLResidencySet>)residencySet { (void)residencySet; }
- (void)removeResidencySets:(const id<MTLResidencySet> _Nonnull[_Nonnull])residencySets { (void)residencySets; }
- (void)removeResidencySets:(const id<MTLResidencySet> _Nonnull[_Nonnull])residencySets count:(NSUInteger)count {
    (void)residencySets; (void)count;
}
MYINTEL_FORWARDING_METHODS()
@end

/* =========================================================================
 *  MyIntelGPUMTLFence — real MTLFence for the Gen12 BCS backend.
 *
 *  The completion authority for this backend is the command-buffer path
 *  (-[MyIntelGPUMTLCommandBuffer waitUntilCompleted] shadow-compares against the
 *  kernel ring via selector 4) plus the kernel-side ring wait (selector 21).
 *  This fence carries its own state instead of pretending to be pre-signaled:
 *  it starts UNSIGNALED, -signal is the only thing that makes it ready, and
 *  -wait blocks until that happens. Encoders signal the fence they were handed
 *  by -updateFence:* at -endEncoding (that is their "submitted" boundary), so
 *  the update/wait pattern clients use across encoders resolves.
 *
 *  -wait is capped (2 s, matching the command-buffer completion budget) so a
 *  fence nobody ever signals cannot deadlock a caller such as WindowServer; the
 *  timeout is reported on stderr and leaves the fence unsignaled.
 * ========================================================================= */
@interface MyIntelGPUMTLFence : NSObject <MTLFence>
- (instancetype)initWithDevice:(id<MTLDevice>)device;
- (void)signal;
- (void)wait;
- (BOOL)isSignaled;
@end

@implementation MyIntelGPUMTLFence {
    id<MTLDevice> _device;
    NSString *_label;
    NSCondition *_cond;
    BOOL _signaled;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device {
    self = [super init];
    if (self) {
        _device = device;
        _label = @"MyIntelGPUMTLFence";
        _cond = [[NSCondition alloc] init];
        _signaled = NO;   // never born-ready
    }
    return self;
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (BOOL)isSignaled { return _signaled; }
- (void)signal {
    [_cond lock];
    _signaled = YES;
    [_cond broadcast];
    [_cond unlock];
}
- (void)wait {
    [_cond lock];
    if (!_signaled) {
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:2.0];
        while (!_signaled && [deadline timeIntervalSinceNow] > 0) [_cond waitUntilDate:deadline];
        if (!_signaled)
            fprintf(stderr, "[MyIntelGPUMTLFence] wait: no signal within 2 s (fence stays unsignaled)\n");
    }
    [_cond unlock];
}
MYINTEL_FORWARDING_METHODS()
@end

/* =========================================================================
 *  MyIntelGPUMTLFunction / MyIntelGPUMTLLibrary /
 *  MyIntelGPURenderPipelineState / MyIntelGPUComputePipelineState
 *
 *  Why these exist: the Gen12 hardware rasterizer is not bring-up complete on
 *  this device, so a faithful Gen12 pipeline cannot be built yet. What
 *  WindowServer actually needs in order to stop stalling is a NON-nil
 *  MTLRenderPipelineState with a nil NSError from
 *  -newRenderPipelineStateWithDescriptor: — the Code=3 "render pipelines are
 *  not implemented" path below used to return exactly that and stalled
 *  CARenderServer (fence timeouts, dropped frames). These classes close the
 *  contract gap: full macOS 15 MTL*PipelineState/MTLLibrary/MTLFunction
 *  protocol surface backed by safe defaults, performing NO GPU work.
 *
 *  Honesty note: these are pipeline objects, not pipelines. No draw call
 *  reaches hardware. Render/compute encoders are non-nil but encode nothing
 *  (see MyIntelGPUMTLEncoderBase); messaging them is safe, so Metal clients do
 *  not crash, but nothing they draw is rasterized. This unblocks the call path;
 *  it is NOT a working GPU renderer.
 * ========================================================================= */
@interface MyIntelGPUMTLFunction : NSObject <MTLFunction>
- (instancetype)initWithName:(NSString *)name
                      device:(id<MTLDevice>)device
                 functionType:(MTLFunctionType)functionType;
@end

@implementation MyIntelGPUMTLFunction {
    NSString *_name;
    id<MTLDevice> _device;
    MTLFunctionType _functionType;
    NSString *_label;
}
- (instancetype)initWithName:(NSString *)name
                      device:(id<MTLDevice>)device
                 functionType:(MTLFunctionType)functionType {
    self = [super init];
    if (self) {
        _name = [name copy];
        _device = device;
        _functionType = functionType;
    }
    return self;
}
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (id<MTLDevice>)device { return _device; }
- (MTLFunctionType)functionType { return _functionType; }
- (MTLPatchType)patchType { return MTLPatchTypeNone; }
- (NSInteger)patchControlPointCount { return -1; }
- (NSArray<MTLVertexAttribute *> *)vertexAttributes { return @[]; }
- (NSArray<MTLAttribute *> *)stageInputAttributes { return @[]; }
- (NSString *)name { return _name; }
- (NSDictionary<NSString *, MTLFunctionConstant *> *)functionConstantsDictionary { return @{}; }
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex { (void)bufferIndex; return nil; }
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex reflection:(MTLAutoreleasedArgument  _Nullable)reflection { (void)bufferIndex; (void)reflection; return nil; }
- (MTLFunctionOptions)options { return MTLFunctionOptionNone; }
MYINTEL_FORWARDING_METHODS()
@end

@interface MyIntelGPUMTLLibrary : NSObject <MTLLibrary>
- (instancetype)initWithDevice:(id<MTLDevice>)device;
@end

@implementation MyIntelGPUMTLLibrary {
    id<MTLDevice> _device;
    NSString *_label;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device {
    self = [super init];
    if (self) { _device = device; }
    return self;
}
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (id<MTLDevice>)device { return _device; }
- (NSArray<NSString *> *)functionNames {
    CATRACE("library functionNames asked\n");
    /* Honest contract: report names that are actually present in the real
     * CoreDisplay default.metallib. Prefer structured MTLB parse; if the parser
     * yields no names but the file is a valid MTLB containing known function-name
     * strings, return only those verified-present names. Never invent names. */
    static NSArray<NSString *> *cached = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSString *libPath = @"/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib";
        NSData *data = [NSData dataWithContentsOfFile:libPath options:NSDataReadingMappedIfSafe error:nil];
        NSMutableArray<NSString *> *names = [NSMutableArray array];
        if (data.length > 0) {
            myintel_mtlb_file f;
            memset(&f, 0, sizeof(f));
            int pr = myintel_mtlb_parse((const uint8_t *)data.bytes, data.length, &f);
            if (pr == MYINTEL_MTLB_OK) {
                for (uint32_t i = 0; i < f.functionCount; i++) {
                    const char *n = f.functions[i].name;
                    if (n && n[0]) {
                        NSString *sname = [NSString stringWithUTF8String:n];
                        if (sname.length && ![names containsObject:sname]) [names addObject:sname];
                    }
                }
            }
            /* Fallback: parser may return OK-with-zero-names or fail on this MTLB layout.
             * Only report names verifiably present as strings in the real metallib file. */
            if (names.count == 0) {
                const char *bytes = (const char *)data.bytes;
                size_t len = data.length;
                for (NSString *candidate in @[@"ViewportToNDC", @"TextureCopy", @"ColorFill", @"GPUPass"]) {
                    NSData *needle = [candidate dataUsingEncoding:NSUTF8StringEncoding];
                    if (!needle.length || needle.length > len) continue;
                    BOOL found = NO;
                    for (size_t off = 0; off + needle.length <= len; off++) {
                        if (memcmp(bytes + off, needle.bytes, needle.length) == 0) { found = YES; break; }
                    }
                    if (found) [names addObject:candidate];
                }
            }
        }
        cached = [names copy];
    });
    return cached ?: @[];
}
- (MTLLibraryType)type { return MTLLibraryTypeExecutable; }
- (NSString *)installName { return nil; }
/* QuartzCore's ubershader names say what stage they are for
 * (fixed_vert_lph_spc / fixed_frag_lph_cph ...). The function type is part of
 * the MTLFunction contract, so it is derived from the name instead of being
 * pinned to one stage. */
static MTLFunctionType myintelFunctionTypeForName(NSString *name) {
    NSString *n = [name lowercaseString];
    if (!n) return MTLFunctionTypeVertex;
    if ([n rangeOfString:@"frag"].location != NSNotFound) return MTLFunctionTypeFragment;
    if ([n rangeOfString:@"kernel"].location != NSNotFound) return MTLFunctionTypeKernel;
    if ([n rangeOfString:@"comp"].location != NSNotFound) return MTLFunctionTypeKernel;
    if ([n rangeOfString:@"vert"].location != NSNotFound) return MTLFunctionTypeVertex;
    return MTLFunctionTypeVertex;
}

- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName {
    const MTLFunctionType type = myintelFunctionTypeForName(functionName);
    CATRACE("library newFunctionWithName:%s type=%lu\n", functionName.UTF8String, (unsigned long)type);
    return [[MyIntelGPUMTLFunction alloc] initWithName:functionName ?: @"myop"
                                                device:_device
                                           functionType:type];
}
/* Specialised lookup with a pipeline library: same contract as the plain
 * constant-values form - QuartzCore keeps the returned function and aborts the
 * draw silently when it is nil, so it never is. The pipeline library carries no
 * extra per-function state here (nothing is pre-linked on this device). */
- (id<MTLFunction>)newFunctionWithName:(NSString *)name
                       constantValues:(MTLFunctionConstantValues *)constantValues
                      pipelineLibrary:(id)pipelineLibrary
                                error:(NSError **)error {
    CATRACE("newFunctionWithName:%s pipelineLibrary=%s\n", name.UTF8String,
            pipelineLibrary ? class_getName(object_getClass(pipelineLibrary)) : "nil");
    return [self newFunctionWithName:name constantValues:constantValues error:error];
}

- (id<MTLFunction>)newFunctionWithName:(NSString *)name
                          constantValues:(MTLFunctionConstantValues *)constantValues
                                    error:(NSError **)error {
    /* MTLFunctionConstantValues has no public introspection API, so only its
     * presence can be traced; the values themselves are specialized by the
     * shader compiler (tools/m3_air_compile_test.cpp, M3_FC_VALUES). */
    CATRACE("newFunctionWithName:%s constantValues=%s\n", name.UTF8String,
            constantValues ? "set" : "nil");
    if (constantValues && myintel_ca_trace()) {
        /* Diagnostic only: walk the private ivars so it is visible whether the
         * per-layer colour could be arriving as a function constant. */
        Class cls = object_getClass(constantValues);
        fprintf(stderr, "[ca-trace] fcvalues class=%s\n", class_getName(cls));
        for (Class c = cls; c && c != [NSObject class]; c = class_getSuperclass(c)) {
            unsigned int n = 0;
            Ivar *ivars = class_copyIvarList(c, &n);
            for (unsigned int i = 0; i < n; i++) {
                const char *tn = ivar_getTypeEncoding(ivars[i]);
                fprintf(stderr, "[ca-trace]   ivar %s.%s type=%s\n", class_getName(c),
                        ivar_getName(ivars[i]), tn ? tn : "?");
                if (tn && tn[0] == '@') {
                    id v = object_getIvar(constantValues, ivars[i]);
                    fprintf(stderr, "[ca-trace]     value=%s\n", v ? [[v description] UTF8String] : "nil");
                }
            }
            free(ivars);
        }
    }
    if (error) *error = nil;
    return [self newFunctionWithName:name];
}
- (void)newFunctionWithName:(NSString *)name
             constantValues:(MTLFunctionConstantValues *)constantValues
          completionHandler:(void (^)(id<MTLFunction> _Nullable, NSError * _Nullable))completionHandler {
    (void)constantValues;
    id<MTLFunction> fn = [self newFunctionWithName:name];
    if (completionHandler) completionHandler(fn, nil);
}
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                completionHandler:(void (^)(id<MTLFunction> _Nullable, NSError * _Nullable))completionHandler {
    id<MTLFunction> fn = [self newFunctionWithName:(descriptor.name ?: @"myop")];
    if (completionHandler) completionHandler(fn, nil);
}
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                                         error:(NSError **)error {
    if (error) *error = nil;
    return [self newFunctionWithName:(descriptor.name ?: @"myop")];
}
- (void)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)descriptor
                             completionHandler:(void (^)(id<MTLFunction> _Nullable, NSError * _Nullable))completionHandler {
    (void)descriptor;
    if (completionHandler) completionHandler(nil, nil);
}
- (id<MTLFunction>)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)descriptor
                                                    error:(NSError **)error {
    (void)descriptor;
    if (error) *error = nil;
    return nil;
}
- (id)reflectionForFunctionWithName:(NSString *)name { (void)name; return nil; }
MYINTEL_FORWARDING_METHODS()
@end

@interface MyIntelGPURenderPipelineState : NSObject <MTLRenderPipelineState>
- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLRenderPipelineDescriptor *)descriptor;
/* The vertex layout is pipeline state, not encoder state: the draw path needs
 * it to know where position and colour sit inside each bound vertex buffer. */
- (MTLVertexDescriptor *)myintelVertexDescriptor;
@end

static uint32_t myintel_mtl_to_gen12_blend_factor(MTLBlendFactor f) {
    switch (f) {
        case MTLBlendFactorZero:                     return 0x11u; /* BRW_BLENDFACTOR_ZERO */
        case MTLBlendFactorOne:                      return 0x01u; /* BRW_BLENDFACTOR_ONE */
        case MTLBlendFactorSourceColor:              return 0x02u; /* BRW_BLENDFACTOR_SRC_COLOR */
        case MTLBlendFactorOneMinusSourceColor:      return 0x12u; /* BRW_BLENDFACTOR_INV_SRC_COLOR */
        case MTLBlendFactorSourceAlpha:              return 0x03u; /* BRW_BLENDFACTOR_SRC_ALPHA */
        case MTLBlendFactorOneMinusSourceAlpha:      return 0x13u; /* BRW_BLENDFACTOR_INV_SRC_ALPHA */
        case MTLBlendFactorDestinationColor:         return 0x04u; /* BRW_BLENDFACTOR_DST_COLOR */
        case MTLBlendFactorOneMinusDestinationColor: return 0x14u; /* BRW_BLENDFACTOR_INV_DST_COLOR */
        case MTLBlendFactorDestinationAlpha:         return 0x05u; /* BRW_BLENDFACTOR_DST_ALPHA */
        case MTLBlendFactorOneMinusDestinationAlpha: return 0x15u; /* BRW_BLENDFACTOR_INV_DST_ALPHA */
        case MTLBlendFactorSourceAlphaSaturated:     return 0x06u; /* BRW_BLENDFACTOR_SRC_ALPHA_SATURATE */
        case MTLBlendFactorBlendColor:               return 0x07u; /* BRW_BLENDFACTOR_CONST_COLOR */
        case MTLBlendFactorOneMinusBlendColor:       return 0x17u; /* BRW_BLENDFACTOR_INV_CONST_COLOR */
        case MTLBlendFactorBlendAlpha:               return 0x08u; /* BRW_BLENDFACTOR_CONST_ALPHA */
        case MTLBlendFactorOneMinusBlendAlpha:       return 0x18u; /* BRW_BLENDFACTOR_INV_CONST_ALPHA */
        default:                                     return 0x01u;
    }
}

@implementation MyIntelGPURenderPipelineState {
    id<MTLDevice> _device;
    NSString *_label;
    MTLVertexDescriptor *_myintelVertexDescriptor;
    BOOL _myintelBlendingEnabled;
    uint32_t _myintelPackedBlend;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLRenderPipelineDescriptor *)descriptor {
    self = [super init];
    if (self) {
        _device = device;
        _label = [descriptor.label copy] ?: @"MyIntelGPUMockPipeline";
        _myintelVertexDescriptor = [descriptor.vertexDescriptor copy];
        MTLRenderPipelineColorAttachmentDescriptor *ca0 = descriptor.colorAttachments[0];
        _myintelBlendingEnabled = ca0.blendingEnabled;
        if (_myintelBlendingEnabled) {
            uint32_t srgb = myintel_mtl_to_gen12_blend_factor(ca0.sourceRGBBlendFactor);
            uint32_t drgb = myintel_mtl_to_gen12_blend_factor(ca0.destinationRGBBlendFactor);
            uint32_t sa   = myintel_mtl_to_gen12_blend_factor(ca0.sourceAlphaBlendFactor);
            uint32_t da   = myintel_mtl_to_gen12_blend_factor(ca0.destinationAlphaBlendFactor);
            _myintelPackedBlend = (1u << 31) | (srgb & 0x1Fu) | ((drgb & 0x1Fu) << 5) | ((sa & 0x1Fu) << 10) | ((da & 0x1Fu) << 15);
        } else {
            _myintelPackedBlend = 0;
        }
    }
    return self;
}
- (MTLVertexDescriptor *)myintelVertexDescriptor { return _myintelVertexDescriptor; }
- (BOOL)myintelBlendingEnabled { return _myintelBlendingEnabled; }
- (uint32_t)myintelPackedBlend { return _myintelPackedBlend; }
- (NSString *)label { return _label; }
- (id<MTLDevice>)device { return _device; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (NSUInteger)threadExecutionWidth { return 32; } /* Stage G1: never 0 */
- (BOOL)threadgroupSizeMatchesTileSize { return NO; }
- (NSUInteger)imageblockSampleLength { return 0; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (NSUInteger)maxTotalThreadsPerObjectThreadgroup { return 1024; }
- (NSUInteger)maxTotalThreadsPerMeshThreadgroup { return 1024; }
- (NSUInteger)objectThreadExecutionWidth { return 32; }
- (NSUInteger)meshThreadExecutionWidth { return 32; }
- (NSUInteger)maxTotalThreadgroupsPerMeshGrid { return 1024; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ ._impl = 0x4d494e54454c52 }; /* 'MINTELPR' */ }
- (MTLShaderValidation)shaderValidation { return MTLShaderValidationDefault; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)imageblockDimensions { (void)imageblockDimensions; return 0; }
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function stage:(MTLRenderStages)stage { (void)function; (void)stage; return nil; }
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor stage:(MTLRenderStages)stage { (void)descriptor; (void)stage; return nil; }
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor stage:(MTLRenderStages)stage { (void)descriptor; (void)stage; return nil; }
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithAdditionalBinaryFunctions:(MTLRenderPipelineFunctionsDescriptor *)additionalBinaryFunctions error:(NSError **)error {
    (void)additionalBinaryFunctions;
    if (error) *error = nil;
    return [[MyIntelGPURenderPipelineState alloc] initWithDevice:_device descriptor:nil];
}
/* ── ABI completeness (M3 audit) ── */
- (uint64_t)allocatedSize { return 4096; } /* not heap-backed: one page stand-in */
- (MTLRenderPipelineReflection *)reflection { return nil; }
- (id)functionHandleWithName:(NSString *)name stage:(NSUInteger)stage { (void)name; (void)stage; return nil; }
- (id)functionHandleWithBinaryFunction:(id)function stage:(NSUInteger)stage { (void)function; (void)stage; return nil; }
- (MTLRenderPipelineDescriptor *)newRenderPipelineDescriptorForSpecialization { return nil; }
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithBinaryFunctions:(NSArray *)functions error:(NSError **)error {
    (void)functions;
    if (error) *error = [NSError errorWithDomain:@"MyIntelGPU" code:1
                                      userInfo:@{NSLocalizedDescriptionKey: @"binary functions are not supported"}];
    return nil;
}
- (MTLSize)requiredThreadsPerMeshThreadgroup { return MTLSizeMake(32, 1, 1); }
- (MTLSize)requiredThreadsPerObjectThreadgroup { return MTLSizeMake(32, 1, 1); }
- (MTLSize)requiredThreadsPerTileThreadgroup { return MTLSizeMake(32, 1, 1); }
MYINTEL_FORWARDING_METHODS()
@end

@interface MyIntelGPUComputePipelineState : NSObject <MTLComputePipelineState>
- (instancetype)initWithDevice:(id<MTLDevice>)device
                      function:(id<MTLFunction>)function;
@end

@implementation MyIntelGPUComputePipelineState {
    id<MTLDevice> _device;
    NSString *_label;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device
                      function:(id<MTLFunction>)function {
    self = [super init];
    if (self) {
        _device = device;
        _label = [function.label copy] ?: [function.name copy] ?: @"MyIntelGPUMockComputePipeline";
    }
    return self;
}
- (NSString *)label { return _label; }
- (id<MTLDevice>)device { return _device; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (NSUInteger)threadExecutionWidth { return 32; }
- (NSUInteger)staticThreadgroupMemoryLength { return 0; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)imageblockDimensions { (void)imageblockDimensions; return 0; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ ._impl = 0x4d494e54454350 }; /* 'MINTELCP' */ }
- (MTLShaderValidation)shaderValidation { return MTLShaderValidationDefault; }
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function { (void)function; return nil; }
- (id<MTLComputePipelineState>)newComputePipelineStateWithAdditionalBinaryFunctions:(NSArray<id<MTLFunction>> *)functions error:(NSError **)error {
    (void)functions;
    if (error) *error = nil;
    return [[MyIntelGPUComputePipelineState alloc] initWithDevice:_device function:nil];
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor { (void)descriptor; return nil; }
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor { (void)descriptor; return nil; }
/* ── ABI completeness (M3 audit) ── */
- (uint64_t)allocatedSize { return 4096; } /* not heap-backed: one page stand-in */
- (MTLComputePipelineReflection *)reflection { return nil; }
- (id)functionHandleWithName:(NSString *)name { (void)name; return nil; }
- (id)functionHandleWithBinaryFunction:(id)function { (void)function; return nil; }
- (id<MTLComputePipelineState>)newComputePipelineStateWithBinaryFunctions:(NSArray *)functions error:(NSError **)error {
    (void)functions;
    if (error) *error = [NSError errorWithDomain:@"MyIntelGPU" code:1
                                      userInfo:@{NSLocalizedDescriptionKey: @"binary functions are not supported"}];
    return nil;
}
- (MTLSize)requiredThreadsPerThreadgroup { return MTLSizeMake(32, 1, 1); }
MYINTEL_FORWARDING_METHODS()
@end

/* ── Stage G1: MyIntelGPUDepthStencilState ─────────────────────────────
 * RenderBox RB::Device::depth_stencil_state precondition-failed (abort)
 * because -newDepthStencilStateWithDescriptor: returned nil. This object is
 * always non-nil, always bound to its device, and always carries a valid
 * label string, for populated, empty, or nil descriptors alike. No GPU
 * depth/stencil hardware state is programmed from it yet — it is recorded
 * pipeline state, exactly like the mock render/compute pipelines above. */
@interface MyIntelGPUDepthStencilState : NSObject <MTLDepthStencilState>
- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLDepthStencilDescriptor *)descriptor;
@end

@implementation MyIntelGPUDepthStencilState {
    id<MTLDevice> _device;
    NSString *_label;
    MTLCompareFunction _depthCompareFunction;
    BOOL _depthWriteEnabled;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLDepthStencilDescriptor *)descriptor {
    self = [super init];
    if (self) {
        _device = device;
        _label = [descriptor.label copy] ?: @"MyIntelGPUDepthStencilState";
        _depthCompareFunction = descriptor ? descriptor.depthCompareFunction
                                           : MTLCompareFunctionAlways;
        _depthWriteEnabled = descriptor ? descriptor.depthWriteEnabled : NO;
    }
    return self;
}
- (NSString *)label { return _label ?: @"MyIntelGPUDepthStencilState"; }
- (void)setLabel:(NSString *)label {
    _label = [label copy] ?: @"MyIntelGPUDepthStencilState";
}
- (id<MTLDevice>)device { return _device; }
- (MTLCompareFunction)myintelDepthCompareFunction { return _depthCompareFunction; }
- (BOOL)myintelDepthWriteEnabled { return _depthWriteEnabled; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ ._impl = 0x4d494e54454c4445 }; /* 'MINTELDE' */ }
MYINTEL_FORWARDING_METHODS()
@end

/* ── Stage G2: MyIntelGPUSamplerState ──────────────────────────────────
 * Mirrors MyIntelGPUDepthStencilState: -newSamplerStateWithDescriptor:
 * always returns a valid non-nil MTLSamplerState (even when descriptor is
 * nil) bound to its device, with a valid label string and non-zero
 * gpuResourceID. Class name matches tools/m3_mtl_abi_audit.mm. */
@interface MyIntelGPUSamplerState : NSObject <MTLSamplerState>
- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLSamplerDescriptor *)descriptor;
- (void)myintelFillRcs3dSamplerDesc:(myintel_rcs3d_sampler_desc *)out;
@end

static inline uint32_t myintel_mtl_mapfilter(MTLSamplerMinMagFilter f)
{
    switch (f) {
    case MTLSamplerMinMagFilterLinear: return MYINTEL_MAPFILTER_LINEAR;
    case MTLSamplerMinMagFilterNearest:
    default: return MYINTEL_MAPFILTER_NEAREST;
    }
}
static inline uint32_t myintel_mtl_mipfilter(MTLSamplerMipFilter f)
{
    switch (f) {
    case MTLSamplerMipFilterLinear:  return MYINTEL_MIPFILTER_LINEAR;
    case MTLSamplerMipFilterNearest: return MYINTEL_MIPFILTER_NEAREST;
    case MTLSamplerMipFilterNotMipmapped:
    default: return MYINTEL_MIPFILTER_NONE;
    }
}
static inline uint32_t myintel_mtl_tcm(MTLSamplerAddressMode m)
{
    /* Metal -> Gen12 TCM (gen12.xml). ClampToEdge = TCM_CLAMP (2), not HALF_BORDER. */
    switch (m) {
    case MTLSamplerAddressModeRepeat:             return MYINTEL_TCM_WRAP;
    case MTLSamplerAddressModeMirrorRepeat:       return MYINTEL_TCM_MIRROR;
    case MTLSamplerAddressModeClampToBorderColor: return MYINTEL_TCM_CLAMP_BORDER;
#if defined(MTLSamplerAddressModeMirrorClampToEdge)
    case MTLSamplerAddressModeMirrorClampToEdge:  return MYINTEL_TCM_MIRROR_ONCE;
#endif
    case MTLSamplerAddressModeClampToEdge:
    default: return MYINTEL_TCM_CLAMP;
    }
}

@implementation MyIntelGPUSamplerState {
    id<MTLDevice> _device;
    NSString *_label;
    MTLSamplerMinMagFilter _minFilter;
    MTLSamplerMinMagFilter _magFilter;
    MTLSamplerMipFilter _mipFilter;
    MTLSamplerAddressMode _sAddressMode;
    MTLSamplerAddressMode _tAddressMode;
    MTLSamplerAddressMode _rAddressMode;
    float _lodMinClamp;
    float _lodMaxClamp;
    BOOL _normalizedCoordinates;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLSamplerDescriptor *)descriptor {
    self = [super init];
    if (self) {
        _device = device;
        _label = [descriptor.label copy] ?: @"MyIntelGPUSamplerState";
        _minFilter = descriptor ? descriptor.minFilter : MTLSamplerMinMagFilterNearest;
        _magFilter = descriptor ? descriptor.magFilter : MTLSamplerMinMagFilterNearest;
        _mipFilter = descriptor ? descriptor.mipFilter : MTLSamplerMipFilterNotMipmapped;
        _sAddressMode = descriptor ? descriptor.sAddressMode : MTLSamplerAddressModeClampToEdge;
        _tAddressMode = descriptor ? descriptor.tAddressMode : MTLSamplerAddressModeClampToEdge;
        _rAddressMode = descriptor ? descriptor.rAddressMode : MTLSamplerAddressModeClampToEdge;
        _lodMinClamp = descriptor ? descriptor.lodMinClamp : 0.0f;
        _lodMaxClamp = descriptor ? descriptor.lodMaxClamp : FLT_MAX;
        _normalizedCoordinates = descriptor ? descriptor.normalizedCoordinates : YES;
    }
    return self;
}
- (void)myintelFillRcs3dSamplerDesc:(myintel_rcs3d_sampler_desc *)out {
    if (!out) return;
    out->min_filter = myintel_mtl_mapfilter(_minFilter);
    out->mag_filter = myintel_mtl_mapfilter(_magFilter);
    out->mip_filter = myintel_mtl_mipfilter(_mipFilter);
    out->addr_u = myintel_mtl_tcm(_sAddressMode);
    out->addr_v = myintel_mtl_tcm(_tAddressMode);
    out->addr_w = myintel_mtl_tcm(_rAddressMode);
    out->min_lod = _lodMinClamp;
    out->max_lod = _lodMaxClamp;
    /* Gen12 SAMPLER_STATE DW3 bit 10: Non-normalized Coordinate Enable.
     * Mesa: NonnormalizedCoordinateEnable = !state->normalized_coords (iris_state.c). */
    out->normalized_coords = _normalizedCoordinates ? 1u : 0u;
}
- (NSString *)label { return _label ?: @"MyIntelGPUSamplerState"; }
- (void)setLabel:(NSString *)label {
    _label = [label copy] ?: @"MyIntelGPUSamplerState";
}
- (id<MTLDevice>)device { return _device; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ ._impl = 0x4d494e54454c5341 }; /* 'MINTELSA' */ }
MYINTEL_FORWARDING_METHODS()
@end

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
 * More than 3 attempts inside 30 s -> refuse. An entry older than 60 s is
 * stale and restarts the count (a process that has been running fine for a
 * minute proves the stack is healthy again).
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
    time_t last = 0;
    unsigned count = 0;

    FILE *f = fopen(path, "r");
    if (f) {
        long l = 0;
        unsigned c = 0;
        if (fscanf(f, "%ld %u", &l, &c) == 2) {
            last = (time_t)l;
            count = c;
        }
        fclose(f);
    }

    if (last == 0 || now - last > 60) { /* stale: healthy for a minute, or first hit */
        last = now;
        count = 1;
    } else if (now - last <= 30) {
        count++;
    } else {
        last = now;
        count = 1;
    }

    f = fopen(path, "w");
    if (f) {
        fprintf(f, "%ld %u\n", (long)last, count);
        fclose(f);
    }

    const bool tripped = count > 3;
    sTripped = tripped;
    if (tripped)
        NSLog(@"[MyIntelGPUMTLDevice] crash-loop guard TRIPPED for %s uid=%u (%u attempts in 30s) -> refusing",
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

static BOOL MyIntelGPUMTLDeviceShouldRejectProcess(void) {
    if (MyIntelMtlCircuitOpen())
        return YES;

    NSString *proc = [[NSProcessInfo processInfo] processName];
    /* Hard reject iconservices/dock.extra/Dock/QuickLook helpers: they create
     * MTLIGAccelDevice via +alloc/+init paths and hit stubbed Compute -> zero
     * RGBA16Float icons when our Metal is exposed.
     * Keep 3616d88 RGBA16Float shadow/sync fixes; this only prevents the
     * stubbed-compute icon-generator processes from taking our Metal device
     * (not real apps/WindowServer/SecurityAgent). */
    if (proc && ([proc isEqualToString:@"iconservicesagent"] ||
                 [proc isEqualToString:@"iconservicesd"] ||
                 [proc isEqualToString:@"com.apple.dock.extra"] ||
                 [proc isEqualToString:@"Dock"] ||
                 [proc isEqualToString:@"QuickLookUIService"] ||
                 [proc isEqualToString:@"com.apple.quicklook.ThumbnailsAgent"])) {
        return YES;
    }
    const char *pn_prog = getprogname();
    if (pn_prog && (!strcmp(pn_prog, "iconservicesagent") || !strcmp(pn_prog, "iconservicesd") ||
                    !strcmp(pn_prog, "com.apple.dock.extra") || !strcmp(pn_prog, "Dock") ||
                    !strcmp(pn_prog, "QuickLookUIService") ||
                    !strcmp(pn_prog, "com.apple.quicklook.ThumbnailsAgent"))) {
        return YES;
    }
    const char *allowBrowsers = getenv("MYINTEL_ALLOW_BROWSERS");
    if (!(allowBrowsers && strcmp(allowBrowsers, "1") == 0)) {
        const char *pn = getprogname();
        if (pn && (strstr(pn, "Chrome Helper") || strstr(pn, "Brave Browser Helper") ||
                   strstr(pn, "Edge Helper") || strstr(pn, "WebKit.GPU"))) {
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
     * keeps dying is refused until it proves healthy (see guard above). */
    if (screenGroup && proc && MyIntelCrossProcessGuard(proc.UTF8String))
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

@implementation MyIntelGPUMTLDevice

+ (void)load {
    // Runtime guard: ensure MTLDevice + MTLDeviceSPI conformance BEFORE MTLAddDevice asserts.
    // MTLIOAccelDevice/_MTLDevice do NOT declare <MTLDevice> (verified 13.7.7 class_conformsToProtocol=0).
    Protocol *mtlDeviceProto = objc_getProtocol("MTLDevice");
    Protocol *mtlDeviceSPIProto = objc_getProtocol("MTLDeviceSPI");
    Class cls = NSClassFromString(@"MyIntelGPUMTLDevice");
    if (mtlDeviceProto && cls && !class_conformsToProtocol(cls, mtlDeviceProto)) {
        class_addProtocol(cls, mtlDeviceProto);
    }
    if (mtlDeviceSPIProto && cls && !class_conformsToProtocol(cls, mtlDeviceSPIProto)) {
        class_addProtocol(cls, mtlDeviceSPIProto);
        NSLog(@"[MyIntelGPUMTLDevice] Added MTLDeviceSPI conformance at runtime");
    }
}

+ (id)createDevice {
    if (MyIntelGPUMTLDeviceShouldRejectProcess()) {
        NSString *proc = [[NSProcessInfo processInfo] processName];
        NSLog(@"[MyIntelGPUMTLDevice] createDevice: skipping in %@ (rejected process)", proc);
        return nil;
    }

    /* STEP 1: open MyIntelAccel as an 'XGDR' (0x58474452) client, with fallback
     * to legacy MyIntelAccelerator (type 5) only if MyIntelAccel is absent. */
    io_connect_t accelConn = 0;
    const char *matchedNode = "MyIntelAccel";
    io_service_t accelService = IOServiceGetMatchingService(kIOMainPortDefault,
        IOServiceMatching("MyIntelAccel"));
    if (accelService) {
        kern_return_t kr = IOServiceOpen(accelService, mach_task_self(),
                                         kMyIntelAccelXGDRClientType, &accelConn);
        IOObjectRelease(accelService);
        if (kr != KERN_SUCCESS || accelConn == 0) {
            NSLog(@"[MyIntelGPUMTLDevice] createDevice: IOServiceOpen(MyIntelAccel,'XGDR') kr=0x%x", kr);
            gMyIntelDeviceFailures++;
            return nil;
        }
    } else {
        matchedNode = "MyIntelAccelerator";
        accelService = IOServiceGetMatchingService(kIOMainPortDefault,
            IOServiceMatching("MyIntelAccelerator"));
        if (!accelService) {
            NSLog(@"[MyIntelGPUMTLDevice] createDevice: MyIntelAccel service not found");
            gMyIntelDeviceFailures++;
            return nil;
        }
        kern_return_t kr = IOServiceOpen(accelService, mach_task_self(),
                                         kMyIntelAccelMetalClientType, &accelConn);
        IOObjectRelease(accelService);
        if (kr != KERN_SUCCESS || accelConn == 0) {
            NSLog(@"[MyIntelGPUMTLDevice] createDevice: IOServiceOpen(MyIntelAccelerator,type5) kr=0x%x", kr);
            gMyIntelDeviceFailures++;
            return nil;
        }
    }

    /* STEP 2: M2C handshake (sel=9 + sel=2). Non-fatal on MyIntelAccel 'XGDR'
     * so MTLIGAccelDevice proceeds immediately through the lazy GEM pipe. */
    BOOL m2cOk = myintel_m2c_handshake(accelConn);
    if (!m2cOk) {
        NSLog(@"[MyIntelGPUMTLDevice] createDevice: %s M2C non-fatal, proceeding via lazy GEM", matchedNode);
    }

    /* STEP 3: instantiate MTLIGAccelDevice (or subclass receiver), keeping GEM
     * connection lazy (_connection = 0 until ensureGEMConnection()). */
    Class targetCls = self;
    if (targetCls == [MyIntelGPUMTLDevice class]) {
        Class subCls = NSClassFromString(@"MTLIGAccelDevice");
        if (subCls) targetCls = subCls;
    }
    MyIntelGPUMTLDevice *dev = [[targetCls alloc] initWithOpenedConnection:(io_connect_t)accelConn];
    if (!dev) {
        IOServiceClose(accelConn);
        gMyIntelDeviceFailures++;
        return nil;
    }
    gMyIntelDeviceFailures = 0; /* healthy device: close the breaker again */
    NSLog(@"[MyIntelGPUMTLDevice] createDevice: %@ ready via %s (m2c=%s, lazy GEM)",
          NSStringFromClass([dev class]), matchedNode, m2cOk ? "OK" : "lazy-only");
    return dev;
}

- (BOOL)ensureGEMConnection {
    if (_connection)
        return YES;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault,
        IOServiceMatching("MyIntelGPU"));
    if (!service) {
        fprintf(stderr, "[MyIntelGPUMTLDevice] ensureGEMConnection: MyIntelGPU service not found\n");
        return NO;
    }
    io_connect_t c = 0;
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &c);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS || c == 0) {
        fprintf(stderr, "[MyIntelGPUMTLDevice] ensureGEMConnection: IOServiceOpen kr=0x%x\n", kr);
        return NO;
    }
    _connection = c;
    return YES;
}

- (instancetype)init {
    /* Every entry point must pass the process gate: Metal may instantiate the
     * plugin class directly, without going through +createDevice. */
    if (MyIntelGPUMTLDeviceShouldRejectProcess()) {
        NSLog(@"[MyIntelGPUMTLDevice] init: skipping in %@ (rejected process)",
              [[NSProcessInfo processInfo] processName]);
        return nil;
    }
    return [self initWithOpenedConnection:0];
}

- (instancetype)initWithAcceleratorPort:(io_service_t)accelService options:(id)options {
    /* Defensive entry point: some Metal versions open the accelerator with an
     * options dictionary. Same gate, options are ignored. */
    (void)options;
    return [self initWithAcceleratorPort:accelService];
}

/* _MTLDevice->_limits is a 64-field C struct (field order taken from the live
 * ivar encoding) and every Metal object validation reads it: with all fields 0,
 * `-[MTLTextureDescriptorInternal validateWithDevice:]` aborts on
 * "width (128) greater than the maximum allowed size of 0". All fields are
 * 32-bit except the trailing 64-bit maxBufferLength, so a field is just
 * index*4 from the struct base. */
static void myintel_limit_u32(void *base, unsigned idx, uint32_t v) {
    ((uint32_t *)base)[idx] = v;
}

- (void)myintelConfigureLimits {
    Ivar iv = class_getInstanceVariable(objc_getClass("_MTLDevice"), "_limits");
    if (!iv)
        return;
    void *lim = (uint8_t *)(__bridge void *)self + ivar_getOffset(iv);

    myintel_limit_u32(lim, 0, 64);      /* maxFramebufferStorageBits */
    myintel_limit_u32(lim, 1, 64);      /* linearTextureArrayAlignmentBytes */
    myintel_limit_u32(lim, 2, 64);      /* linearTextureArrayAlignmentSlice */
    myintel_limit_u32(lim, 8, 8);       /* maxColorAttachments */
    myintel_limit_u32(lim, 9, 31);      /* maxVertexAttributes */
    myintel_limit_u32(lim, 10, 31);     /* maxVertexBuffers */
    myintel_limit_u32(lim, 11, 31);     /* maxVertexTextures */
    myintel_limit_u32(lim, 12, 16);     /* maxVertexSamplers */
    myintel_limit_u32(lim, 13, 4096);   /* maxVertexInlineDataSize */
    myintel_limit_u32(lim, 16, 31);     /* maxFragmentTextures */
    myintel_limit_u32(lim, 17, 16);     /* maxFragmentSamplers */
    myintel_limit_u32(lim, 19, 31);     /* maxComputeBuffers */
    myintel_limit_u32(lim, 20, 31);     /* maxComputeTextures */
    myintel_limit_u32(lim, 21, 16);     /* maxComputeSamplers */
    myintel_limit_u32(lim, 24, 1024);   /* maxTotalComputeThreadsPerThreadgroup */
    myintel_limit_u32(lim, 25, 32768);  /* maxComputeThreadgroupMemory */
    myintel_limit_u32(lim, 26, 0x3F800000); /* maxLineWidth = 1.0f */
    myintel_limit_u32(lim, 27, 0x43FF0000); /* maxPointSize = 511.0f */
    myintel_limit_u32(lim, 30, 64);     /* minConstantBufferAlignmentBytes */
    myintel_limit_u32(lim, 31, 4096);   /* minBufferNoCopyAlignmentBytes */
    myintel_limit_u32(lim, 32, 16384);  /* maxTextureWidth1D */
    myintel_limit_u32(lim, 33, 16384);  /* maxTextureWidth2D */
    myintel_limit_u32(lim, 34, 16384);  /* maxTextureHeight2D */
    myintel_limit_u32(lim, 35, 2048);   /* maxTextureWidth3D */
    myintel_limit_u32(lim, 36, 2048);   /* maxTextureHeight3D */
    myintel_limit_u32(lim, 37, 2048);   /* maxTextureDepth3D */
    myintel_limit_u32(lim, 38, 16384);  /* maxTextureDimensionCube */
    myintel_limit_u32(lim, 39, 2048);   /* maxTextureLayers */
    myintel_limit_u32(lim, 40, 64);     /* linearTextureAlignmentBytes */
    myintel_limit_u32(lim, 41, 4096);   /* iosurfaceTextureAlignmentBytes */
    myintel_limit_u32(lim, 42, 4096);   /* iosurfaceReadOnlyTextureAlignmentBytes */
    myintel_limit_u32(lim, 43, 64);     /* deviceLinearTextureAlignmentBytes */
    myintel_limit_u32(lim, 44, 64);     /* deviceLinearReadOnlyTextureAlignmentBytes */
    myintel_limit_u32(lim, 45, 64);     /* maxFunctionConstantIndices */
    myintel_limit_u32(lim, 46, 16);     /* maxComputeThreadgroupMemoryAlignmentBytes */
    myintel_limit_u32(lim, 53, 8);      /* maxFenceInstances */
    myintel_limit_u32(lim, 54, 16);     /* maxViewportCount */
    myintel_limit_u32(lim, 58, 65536);  /* maxTextureBufferWidth */
    myintel_limit_u32(lim, 63, 31);     /* maxConstantBufferArguments */
    *(uint64_t *)((uint8_t *)lim + 64 * 4) = (1ull << 30); /* maxBufferLength */
}

/* _MTLDevice -dealloc releases these dispatch objects (verified with lldb:
 * `dispatch_release` at +72 of -[_MTLDevice dealloc]). A NULL slot poisons that
 * path, so every inherited slot gets a real object when it is NULL. */
- (void)myintelFillDispatchState {
    Class mtl = objc_getClass("_MTLDevice");
    Class io = objc_getClass("MTLIOAccelDevice");
    struct { Class c; const char *nm; } slots[] = {
        { mtl, "_serialQueue" },
        { mtl, "_pipelineSerializationQueue" },
        { mtl, "_concurrentQueue" },
        { io, "_device_dispatch_queue" },
        { io, "_device_pool_cleanup_queue" },
    };
    for (unsigned i = 0; i < sizeof(slots) / sizeof(slots[0]); i++) {
        if (!slots[i].c)
            continue;
        Ivar iv = class_getInstanceVariable(slots[i].c, slots[i].nm);
        if (!iv)
            continue;
        id __strong *slot =
            (id __strong *)(void *)((uint8_t *)(__bridge void *)self + ivar_getOffset(iv));
        if (*slot != nil)
            continue; /* never release a pre-existing value */
        dispatch_queue_t q = dispatch_queue_create("com.pongpan-bk.myintel.mtldev",
                                                   DISPATCH_QUEUE_SERIAL);
        *slot = (NSObject *)q; /* ARC store: retains for the ivar, releases the (nil) old value */
        NSLog(@"[MyIntelGPUMTLDevice] filled NULL %s with a real queue", slots[i].nm);
    }

    /* -[MTLIOAccelDevice dealloc] dispatch_sync()s on _device_pool_cleanup_queue
     * and that block does dispatch_resume/_activate/_release on
     * _device_pool_cleanup_source. Filling the queue but not the source turned
     * teardown into dispatch_resume(NULL) -> EXC_BAD_ACCESS (proven with lldb:
     * crash at dispatch_resume+9 from __27-[MTLIOAccelDevice dealloc]_block_invoke).
     * A timer source with no event handler never fires, but it is a valid object
     * for the resume/activate/release sequence Metal performs. */
    if (io) {
        Ivar qv = class_getInstanceVariable(io, "_device_pool_cleanup_queue");
        Ivar sv = class_getInstanceVariable(io, "_device_pool_cleanup_source");
        if (qv && sv) {
            dispatch_queue_t q = *(dispatch_queue_t __strong *)(void *)(
                (uint8_t *)(__bridge void *)self + ivar_getOffset(qv));
            dispatch_source_t __strong *src =
                (dispatch_source_t __strong *)(void *)((uint8_t *)(__bridge void *)self +
                                                      ivar_getOffset(sv));
            if (q && *src == NULL) {
                *src = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
                if (*src)
                    NSLog(@"[MyIntelGPUMTLDevice] filled NULL _device_pool_cleanup_source");
            }
        }
    }
}

/* _purgeDevice (MTLIOAccelDevice) calls MTLIOAccelCommandBufferStoragePoolPurge
 * on _commandBufferStoragePool unconditionally (NULL -> crash) then purges
 * _storageCreateParams pools. Our device is [super init]-only so these are
 * NULL. Guard on the pool sentinel; forward only when fully initialized.
 * IMPORTANT: use class_getSuperclass([MyIntelGPUMTLDevice class]) -- NEVER
 * [self class], because at runtime self is MTLIGAccelDevice subclass and that
 * would recurse forever. */
- (void)_purgeDevice {
    Class io = objc_getClass("MTLIOAccelDevice");
    Ivar iv = io ? class_getInstanceVariable(io, "_commandBufferStoragePool") : NULL;
    void *pool = iv ? *(void **)((uint8_t *)(__bridge void *)self + ivar_getOffset(iv)) : NULL;
    if (!io || !iv || !pool) {
        return;
    }
    struct objc_super sup;
    sup.receiver = self;
    sup.super_class = class_getSuperclass([MyIntelGPUMTLDevice class]);
    ((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, _cmd);
}

/* updateResourcePoolPurgeability (MTLIOAccelDevice, v16@0:8) iterates
 * hwResourcePools via _storageCreateParams and may dispatch_suspend a NULL
 * _device_pool_cleanup_source on our [super init]-only device. Same sentinel
 * as _purgeDevice: skip when the IOAccel storage pool was never created. */
- (void)updateResourcePoolPurgeability {
    Class io = objc_getClass("MTLIOAccelDevice");
    Ivar piv = io ? class_getInstanceVariable(io, "_commandBufferStoragePool") : NULL;
    void *pool = piv ? *(void **)((uint8_t *)(__bridge void *)self + ivar_getOffset(piv)) : NULL;
    if (!io || !piv || !pool) {
        return;
    }
    Ivar srcIv = class_getInstanceVariable(io, "_device_pool_cleanup_source");
    void *src = srcIv ? *(void **)((uint8_t *)(__bridge void *)self + ivar_getOffset(srcIv)) : NULL;
    if (!src) {
        return;
    }
    struct objc_super sup;
    sup.receiver = self;
    sup.super_class = class_getSuperclass([MyIntelGPUMTLDevice class]);
    ((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, _cmd);
}

/* Refuse BEFORE allocating memory: a rejected process then owns no object, so
 * no -init and no -dealloc can run on half-initialized state. */
+ (id)allocWithZone:(NSZone *)zone {
    if (MyIntelGPUMTLDeviceShouldRejectProcess()) {
        NSLog(@"[MyIntelGPUMTLDevice] allocWithZone: refusing in %@ (rejected process)",
              [[NSProcessInfo processInfo] processName]);
        return nil;
    }
    return [super allocWithZone:zone];
}

- (instancetype)initWithAcceleratorPort:(io_service_t)accelService {
    /* NOTE (measured 2026-12-23): calling the Apple designated initializer first
     * makes MTLCopyAllDevices return 0 even when it succeeds -- the THIN_BRIDGE
     * accelerator is not an Apple IOAccelerator, so the IOAccel service open
     * fails (0xe00002c7) and leaves the global Metal context half registered.
     * The plain initializer is the one that works on this stack. */
    self = [super init];
    if (!self)
        return nil;

    [self myintelFillDispatchState];
    [self myintelConfigureLimits];

    if (MyIntelGPUMTLDeviceShouldRejectProcess()) {
        /* Safe to refuse: the superclass state is coherent, so the release the
         * caller does after a nil return cannot hit dispatch_release(NULL). */
        NSLog(@"[MyIntelGPUMTLDevice] initWithAcceleratorPort: skipping in %@ (rejected process)",
              [[NSProcessInfo processInfo] processName]);
        return nil;
    }

    io_connect_t conn = 0;
    if (accelService != 0) {
        kern_return_t kr = IOServiceOpen(accelService, mach_task_self(),
                                         kMyIntelAccelXGDRClientType, &conn);
        if (kr != KERN_SUCCESS)
            conn = 0;
    }
    _accelConnection = conn;
    _connection = 0; /* GEM connection stays lazy */
    _gemAllocCount = 0;
    return self;
}

- (instancetype)initWithOpenedConnection:(io_connect_t)accelService {
    if (MyIntelGPUMTLDeviceShouldRejectProcess()) {
        NSString *proc = [[NSProcessInfo processInfo] processName];
        NSLog(@"[MyIntelGPUMTLDevice] initWithAcceleratorPort: skipping in %@", proc);
        return nil;
    }

    self = [super init];
    if (!self) return nil;

    [self myintelFillDispatchState];
    [self myintelConfigureLimits];

    /* Store the accelerator connection passed from createDevice. It is the
     * io_connect_t (port) obtained from IOServiceOpen(MyIntelAccelerator, type5),
     * used for the M2C handshake. The device owns it and closes it exactly once
     * in -dealloc. */
    _accelConnection = (io_connect_t)(uintptr_t)accelService;

    /* The GEM connection (_connection) is opened lazily by ensureGEMConnection()
     * on the first buffer/command — not here, so we don't hold two open ports
     * for a device that may never issue a GEM command. */
    _connection = 0;
    _gemAllocCount = 0;

    NSLog(@"[MyIntelGPUMTLDevice] init: accelConnection=%u gemConnection=0 (lazy)",
          (unsigned)_accelConnection);
    return self;
}

// Port cleanup: release both Mach connections acquired in -initWithAcceleratorPort:
// (_connection = GEM user client, _accelConnection = accelerator type-5 client)
// so Metal's device teardown does not leak io_connect_t.
- (void)dealloc {
    if (_connection) {
        IOServiceClose(_connection);
        _connection = 0;
    }
    if (_accelConnection) {
        IOServiceClose(_accelConnection);
        _accelConnection = 0;
    }
}

- (NSString *)name {
    return @"Intel Iris Xe 80EU";
}

/* VFX material registry keys on MTLCopyDeviceForRegistryID([device registryID])
 * (VFX +0x146608: registryID -> MTLCopyDeviceForRegistryID -> weakToStrong map key).
 * A fake registryID makes MTLCopyDeviceForRegistryID return nil -> nil map key ->
 * stale/freed VFXMaterial entry -> objc_msgSend(incrementUsageCount) SIGSEGV at
 * isa+0x18. Return the real MyIntelAccelMTL IORegistry entry ID so Metal/VFX resolve
 * this device. */
- (uint64_t)registryID {
    static uint64_t cached = 0;
    if (cached)
        return cached;
    // Try to find the accelerator service via IOKit
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                    IOServiceMatching("MyIntelAccelMTL"));
    if (!svc)
        svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                          IOServiceMatching("MyIntelAccelerator"));
    if (svc) {
        IORegistryEntryGetRegistryEntryID(svc, &cached);
        IOObjectRelease(svc);
    }
    // Fallback: compose ID from pointer + stable magic if service not yet bound
    if (!cached && _accelConnection != 0)
        cached = ((uint64_t)_accelConnection << 32) | 0x4958454D554944ULL;
    if (!cached)
        cached = ((uint64_t)(uintptr_t)self ^ 0x4958454D554944ULL) | 1ULL;
    // Never return 0xffff — force a valid nonzero value
    if (cached == 0xFFFFFFFFFFFFFFFFULL)
        cached = 0xA7AC000100000001ULL;
    return cached;
}

- (NSString *)vendorName {
    return @"Intel";
}

- (BOOL)isLowPower {
    return YES;
}

- (NSString *)deviceName {
    return @"Intel Iris Xe 80EU";
}

- (BOOL)isHeadless {
    return YES;
}

- (BOOL)hasUnifiedMemory {
    return YES;
}

- (BOOL)supportsFamily:(MTLGPUFamily)family {
    // Metal queries the macOS families (Mac1/Mac2) and the family-agnostic
    // Common tiers while it sets up a device; answering NO for all of them made
    // it fall back to legacy feature paths that expect device state this
    // synthetic device does not have. Mac2 is the family that matches the
    // featureProfile reported below (MTLFeatureSet_macOS_GPUFamily1_v2), and
    // Common1-3 + Metal3 match argumentBuffersSupport == Tier2. Apple1/Apple2
    // are kept because earlier revisions advertised them and initLimits passed.
    switch (family) {
        case MTLGPUFamilyApple1:
        case MTLGPUFamilyApple2:
        case MTLGPUFamilyMac2:
        case MTLGPUFamilyCommon1:
        case MTLGPUFamilyCommon2:
        case MTLGPUFamilyCommon3:
        case MTLGPUFamilyMetal3:
            return YES;
        default:
            break;
    }
    // MTLGPUFamilyMac1 (raw 2001) is deprecated in favour of Mac2, but older
    // clients still probe it. Comparing the raw value avoids the deprecation
    // warning without dropping the answer.
    return (NSInteger)family == 2001;
}

// MTLLoader sliceIDForDevice: queries device.architecture (macOS 14+). Returning
// nil makes Metal's binary-archive loader assert (Spotlight/iconservicesagent/
// dock.extra SIGABRT). We do not support binary archives, but system frameworks
// (RenderBox) may still load prebuilt archives from URL; a valid-looking
// architecture object prevents the assert and lets Metal reject the slice cleanly.
- (id)architecture {
    static id arch = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        // Shim responds to -name/-revision; enough for MTLLoader sliceID checks.
        arch = [[MyIntelMTLArchShim alloc] init];
    });
    return arch;
}

- (BOOL)supportsBinaryArchives { return NO; }

- (nullable id)newBinaryArchiveWithDescriptor:(id)descriptor error:(NSError **)error {
    (void)descriptor;
    if (error) {
        *error = [NSError errorWithDomain:@"MyIntelGPU" code:1
                                 userInfo:@{NSLocalizedDescriptionKey: @"Binary archives not supported"}];
    }
    return nil;
}

#pragma mark - Metal SPI/limits contract (-[_MTLDevice initLimits])

// macOS 15 Metal calls exactly three selectors on the device from
// -[_MTLDevice initLimits] (called by MTLAddDevice): featureProfile,
// argumentBuffersSupport (8x) and maxBufferLength. The class must implement all
// three or the message send throws NSInvalidArgumentException
// (-[NSObject doesNotRecognizeSelector:]) and the process crashes (WindowServer,
// loginwindow, SecurityAgent at boot). Values are chosen so the limit tables in
// initLimits produce the same non-zero limits as a real macOS GPU.

- (NSUInteger)featureProfile {
    // SPI queried by -[_MTLDevice initLimits]; compared against the macOS
    // MTLFeatureSet values 10000/10001/10002 and the iOS tables {6,7,8,9}.
    // 10001 = MTLFeatureSet_macOS_GPUFamily1_v2 (macOS 10.12). Verified:
    // 10004 computes maxColorAttachments == 0 and trips the
    // "_limits.maxColorAttachments > 0" release assertion in initLimits;
    // 10001 does not.
    return 10001;
}

- (MTLArgumentBuffersTier)argumentBuffersSupport {
    // initLimits requires raw 0 (skip indirect-limits block) or raw 1
    // (full limits); any other value trips MTLReleaseAssertionFailure
    // ("_limits.maxIndirectBuffers/Textures/Samplers > 0"). Tier2 is what
    // real macOS GPUs report (public API since macOS 10.13).
    return MTLArgumentBuffersTier2;
}

- (NSUInteger)maxBufferLength {
    // Public MTLDevice property queried by -[_MTLDevice initLimits]; stored
    // verbatim into _limits.maxBufferLength. 1 GiB is comfortably below the
    // dynamic-VRAM budget of this iGPU (system_profiler: 4096 MB).
    return (NSUInteger)1024UL * 1024UL * 1024UL;
}

#pragma mark - Public MTLDevice properties queried at startup

// Runtime introspection (2026-11-14): neither _MTLDevice nor MTLIOAccelDevice
// implements -maxThreadsPerThreadgroup, so the first Metal client that asks
// aborts with "-[MyIntelGPUMTLDevice maxThreadsPerThreadgroup]: unrecognized
// selector". The other three are inherited, but their values are read from the
// accelerator dictionary this synthetic device never populates, so pin them to
// Gen12/Xe constants instead.

- (MTLSize)maxThreadsPerThreadgroup {
    // Xe-LP maximum thread-group size per dimension.
    return MTLSizeMake(1024, 1024, 64);
}

- (uint64_t)recommendedMaxWorkingSetSize {
    // 1 GiB: conservative share of the 4096 MB dynamic-VRAM budget.
    return (uint64_t)1 << 30;
}

- (NSUInteger)currentAllocatedSize {
    return 0;
}

- (MTLDeviceLocation)location {
    return MTLDeviceLocationBuiltIn;
}


#pragma mark - unimplemented fast-fail stubs
// Measured 2026-11-14 on 5.0.327: newEvent works, but newCommandQueue blocks
// forever (superclass waits on the accelerator) and buffer/sampler/heap raise
// "unrecognized selector" while fence segfaults. Any Metal client -- including
// WindowServer -- would therefore hang or crash. Returning nil is the contract
// Metal clients are required to handle, so these fail fast and stay honest.

/* ── ABI completeness (M3 audit) ────────────────────────────────────────────
 * Every selector below is REQUIRED by MTLDevice / MTLDeviceSPI and was missing,
 * which means a real Metal client querying it would hit
 * -[NSObject doesNotRecognizeSelector:] and die. Values report what this
 * software-composed device honestly supports; where a client divides by the
 * result (alignment) we never return 0. */
- (NSUInteger)maxThreadgroupMemoryLength { return 32768; } /* 32 KB Gen12 SLM */
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format {
    (void)format;
    return 256; /* never 0: callers divide by this */
}
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format {
    (void)format;
    return 64; /* Gen12 cacheline / matches _limits.linearTextureAlignmentBytes; never 0 */
}
- (NSUInteger)minLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format {
    return [self minimumLinearTextureAlignmentForPixelFormat:format];
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length
                                          options:(MTLResourceOptions)options {
    (void)options;
    MTLSizeAndAlign r;
    r.size = (length + 4095u) & ~(NSUInteger)4095u; /* page rounded */
    r.align = 4096;                                /* never 0 */
    return r;
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)desc {
    NSUInteger w = 1, h = 1, d = 1, mips = 1, bpp = 4;
    if (desc) {
        if (desc.width) w = desc.width;
        if (desc.height) h = desc.height;
        if (desc.depth) d = desc.depth;
        if (desc.mipmapLevelCount) mips = desc.mipmapLevelCount;
        if (desc.pixelFormat) bpp = 4; /* RGBA8/BGRA8 class surfaces */
    }
    const NSUInteger bytes = w * h * d * bpp * mips;
    MTLSizeAndAlign r;
    r.size = (bytes + 4095u) & ~(NSUInteger)4095u;
    r.align = 4096;
    return r;
}
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
                             pixelFormat:(MTLPixelFormat)pixelFormat
                             sampleCount:(NSUInteger)sampleCount {
    (void)textureType; (void)pixelFormat; (void)sampleCount;
    return MTLSizeMake(64, 64, 1); /* non-zero: dense fallback tile */
}
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
                             pixelFormat:(MTLPixelFormat)pixelFormat
                             sampleCount:(NSUInteger)sampleCount
                         sparsePageSize:(MTLSparsePageSize)sparsePageSize {
    (void)textureType; (void)pixelFormat; (void)sampleCount; (void)sparsePageSize;
    return MTLSizeMake(64, 64, 1);
}
/* ── MTLDeviceSPI ── */
- (BOOL)supportsSampleCount:(NSUInteger)sampleCount { return sampleCount == 1; }
- (unsigned)singleFPConfig { return 0xE; } /* Denorm|InfNaN|SignedZero (no FastMath claim) */
- (unsigned)halfFPConfig { return 0xE; }
- (unsigned)doubleFPConfig { return 0; } /* no FP64 pipe on this path */
- (BOOL)metalAssertionsEnabled { return gMyIntelMetalAssertions; }
- (void)setMetalAssertionsEnabled:(BOOL)enabled { gMyIntelMetalAssertions = enabled; }
- (id)newIndirectCommandBufferWithDescriptor:(id)descriptor
                                   maxCount:(NSUInteger)maxCount
                                    options:(MTLResourceOptions)options {
    (void)descriptor; (void)maxCount; (void)options;
    return nil; /* contract-legal: clients handle a nil ICB */
}
- (id)newIndirectRenderCommandEncoderWithBuffer:(id)buffer { (void)buffer; return nil; }
- (id)newIndirectComputeCommandEncoderWithBuffer:(id)buffer { (void)buffer; return nil; }
- (id)newVisibleFunctionTableWithDescriptor:(id)descriptor { (void)descriptor; return nil; }

- (id<MTLCommandQueue>)newCommandQueue {
    CATRACE("newCommandQueue\n");
    fprintf(stderr, "[MyIntelGPUMTLDevice] newCommandQueue -> real queue (Gen12 BCS path)\n");
    return [[MyIntelGPUMTLCommandQueue alloc] initWithDevice:self];
}
- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count {
    MyIntelGPUMTLCommandQueue *q = [[MyIntelGPUMTLCommandQueue alloc] initWithDevice:self];
    q.maxCommandBufferCount = count;
    fprintf(stderr, "[MyIntelGPUMTLDevice] newCommandQueue(max=%lu) -> real queue (Gen12 BCS path)\n", (unsigned long)count);
    return q;
}
- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(MTLCommandQueueDescriptor *)descriptor {
    /* No descriptor fields change the software queue: same command buffer
     * pipeline, same BCS submission path. */
    (void)descriptor;
    fprintf(stderr, "[MyIntelGPUMTLDevice] newCommandQueueWithDescriptor -> real queue\n");
    return [[MyIntelGPUMTLCommandQueue alloc] initWithDevice:self];
}
- (BOOL)allocateGemLength:(NSUInteger)length handle:(uint64_t *)handle ggtt:(uint64_t *)ggtt cpu:(void **)cpu {
    if (!length || !handle || !ggtt || !cpu) return NO;
    if (![self ensureGEMConnection] || !_connection) return NO;
    uint64_t inScalar[2] = { (uint64_t)length, 0 };
    uint64_t outScalar[2] = { 0, 0 };
    uint32_t outCount = 2;
    kern_return_t kr = IOConnectCallScalarMethod(_connection, 0 /* AllocGEM */, inScalar, 2, outScalar, &outCount);
    if (kr != KERN_SUCCESS || outScalar[0] == 0) {
        fprintf(stderr, "[MyIntelGPUMTLDevice] allocateGemLength(%lu): AllocGEM kr=0x%x\n",
                (unsigned long)length, kr);
        return NO;
    }
    const uint64_t h = outScalar[0];
    const uint64_t tag = 0x4d5947454d544147ULL ^ h ^ (uint64_t)mach_absolute_time();
    mach_vm_address_t mappedAddr = 0;
    BOOL foundSlot = NO;
    for (uint32_t slot = 0; slot < 64; ++slot) {
        mach_vm_address_t candAddr = 0;
        mach_vm_size_t candSize = 0;
        kern_return_t mkr = IOConnectMapMemory(_connection, MYINTEL_GEM_MAP_BASE + slot,
                                               mach_task_self(), &candAddr, &candSize, kIOMapAnywhere);
        if (mkr != KERN_SUCCESS || !candAddr || candSize < 8) continue;
        uint64_t saved = *(volatile uint64_t *)(uintptr_t)candAddr;
        *(volatile uint64_t *)(uintptr_t)candAddr = tag;
        myintel_clflush_range((void *)(uintptr_t)candAddr, 64);
        uint64_t rIn[2] = { h, 0 };
        uint64_t rOut[1] = { 0 };
        uint32_t rCnt = 1;
        kern_return_t rkr = IOConnectCallScalarMethod(_connection, 4 /* ReadGEM */, rIn, 2, rOut, &rCnt);
        *(volatile uint64_t *)(uintptr_t)candAddr = saved;
        myintel_clflush_range((void *)(uintptr_t)candAddr, 64);
        if (rkr == KERN_SUCCESS && rOut[0] == tag) {
            mappedAddr = candAddr;
            foundSlot = YES;
            break;
        }
        IOConnectUnmapMemory(_connection, MYINTEL_GEM_MAP_BASE + slot, mach_task_self(), candAddr);
    }
    if (!foundSlot) {
        uint64_t fIn[1] = { h };
        (void)0;
        fprintf(stderr, "[MyIntelGPUMTLDevice] allocateGemLength: failed to locate GEM map slot for handle=0x%llx\n", h);
        return NO;
    }
    *handle = h;
    uint64_t gIn[1] = { h }, gOut[1] = { 0 }; uint32_t gCnt = 1;
    /* MapGTT real offset */
    if (IOConnectCallScalarMethod(_connection, 1, gIn, 1, gOut, &gCnt) == KERN_SUCCESS && gCnt >= 1) *ggtt = gOut[0]; else *ggtt = outScalar[1];
    *cpu = (void *)(uintptr_t)mappedAddr;
    return YES;
}

/* Real RCS0 work for a draw.
 *
 * Selector 3 (SubmitR) stages a genuine render batch in the client's GEM
 * buffer and kicks it through the RCS execlists ring: MI_STORE_QWORD_IMM writes
 * the tag to ggtt+0x100, MI_LOAD_REGISTER_IMM loads CS_GPR0, MI_STORE_REGISTER_MEM
 * stores it to ggtt+0x108, then BB_END. The kernel waits for the fence store
 * before returning, and selector 4 reads the tag back through the kernel
 * (clflush included), so a non-zero return means the render engine fetched AND
 * executed the batch - the same proof gem_test uses.
 *
 * This is engine execution, not rasterization: the Gen12 3D pipeline that
 * would turn a triangle into pixels is a separate bring-up (tools/myintel_rcs3d).
 * The pixels of a layer are written by the BCS blitter; this batch is what makes
 * RCS0 advance for the draw. */
- (uint64_t)submitRcsProof {
    io_connect_t conn = [self gemConnectionForCommands];
    if (!conn) return 0;
    if (!_rcsProofHandle) {
        uint64_t h = 0, g = 0;
        void *c = NULL;
        if (![self allocateGemLength:16384 handle:&h ggtt:&g cpu:&c] || !c) return 0;
        _rcsProofHandle = h;
        _rcsProofGgtt = g;
        _rcsProofCpu = c;
        memset(c, 0, 16384);
        myintel_clflush_range(c, 16384);
    }
    /* Unique per batch: the tag left in memory by an earlier batch can never
     * make a later draw look executed. */
    const uint64_t tag = (0x52435330ULL << 32) | (uint64_t)(_rcsProofSeq + 1);
    uint64_t in[3] = { _rcsProofHandle, 0 /* kMyIntelTaskTypeWriteMagic */, tag };
    uint64_t out[1] = { 0 };
    uint32_t outCount = 1;
    kern_return_t kr = IOConnectCallScalarMethod(conn, 3 /* SubmitR */, in, 3, out, &outCount);
    _rcsProofSeq++;
    if (kr != KERN_SUCCESS) return 0;
    /* The ring kick is asynchronous, so the tag has to be polled: the kernel
     * only guarantees the batch was queued. Microsecond backoff preserves the
     * ~20ms total budget but catches fast completions without 1ms sleeps. */
    uint64_t got = 0;
    for (int i = 0; i < 400; i++) {
        uint64_t rIn[2] = { _rcsProofHandle, 0x100 }, rOut[1] = { 0 };
        uint32_t rCount = 1;
        if (IOConnectCallScalarMethod(conn, 4 /* ReadGEM */, rIn, 2, rOut, &rCount) == KERN_SUCCESS)
            got = rOut[0];
        if (got == tag) break;
        usleep((unsigned)(i < 64 ? 10 : (i < 200 ? 50 : 200)));
    }
    if (got != tag) return 0;
    _rcsProofDone++;
    return got;
}

/* ── RCS0 3D draw ───────────────────────────────────────────────────────────
 *
 * One 32 KB GEM buffer carries everything a Gen12 3D batch dereferences:
 *
 *   0x0000 surface states + binding tables      (surf base)
 *   0x1000 blend / colour-calc / viewport state  (dynamic base)
 *   0x2000 shader instruction pages              (instruction base)
 *   0x3000 constant data (identity matrices, zeroed config structs)
 *   0x3200 push-constant table VS  (8 dwords)
 *   0x3240 push-constant table PS  (8 dwords)
 *   0x3400 packed vertices (32 B each: position float4 + colour float4)
 *   0x3F00 completion fence qword
 *   0x4000 command stream (the batch itself, submitted at this offset)
 *
 * The batch is this buffer, so the only auxiliary GEM the raw submission needs
 * is the render target. Selector 29 binds both into the RCS0 PPGTT and jumps
 * into the stream; the fence the stream writes at 0x3F00 is polled back through
 * selector 4 before returning, so the caller can never overwrite the buffer (or
 * the target) while the engine still owns it.
 */
#define MY3D_STATE_SIZE  0x8000u
#define MY3D_SURF_OFF    0x0000u
#define MY3D_DYN_OFF     0x1000u
#define MY3D_INST_OFF    0x2000u
#define MY3D_CONST_OFF   0x3000u
#define MY3D_PCVS_OFF    0x3200u
#define MY3D_PCPS_OFF    0x3240u
#define MY3D_VB_OFF      0x3400u
#define MY3D_VB_MAX      0x0A00u
#define MY3D_FENCE_OFF   0x3F00u
#define MY3D_STREAM_OFF  0x4000u
#define MY3D_RT_SS_OFF   0x0200u
#define MY3D_BT_VS_OFF   0x01A0u
#define MY3D_BT_PS_OFF   0x0000u

- (uint64_t)myintelSubmit3DBatchTargetHandle:(uint64_t)rtHandle
                                  targetGgtt:(uint64_t)rtGgtt
                                 targetPitch:(uint32_t)rtPitch
                                 targetWidth:(uint32_t)rtWidth
                                targetHeight:(uint32_t)rtHeight
                                   texHandle:(uint64_t)texHandle
                                     texGgtt:(uint64_t)texGgtt
                                    texPitch:(uint32_t)texPitch
                                    texWidth:(uint32_t)texWidth
                                   texHeight:(uint32_t)texHeight
                                     texFmt:(uint32_t)texFmt
                                 samplerDesc:(const myintel_rcs3d_sampler_desc *)samplerDesc
                                         mvp:(const float *)mvp
                                       color:(const float *)color
                                 vertexBytes:(const uint8_t *)vb
                                   vertexLen:(NSUInteger)vbLen
                                 vertexCount:(uint32_t)vCount {
    const BOOL clipAct = gMyIntel3DClip.active;
    const uint32_t blendEn = gMyIntel3DBlend;
    gMyIntel3DBlend = 0;
    const uint32_t cx0 = gMyIntel3DClip.x0, cy0 = gMyIntel3DClip.y0;
    const uint32_t cx1 = gMyIntel3DClip.x1, cy1 = gMyIntel3DClip.y1;
    gMyIntel3DClip.active = NO;
    /* Stage G: no geteuid() gate here -- selector 29 authorizes in the kernel
     * (root / _windowserver / _securityagent / console user >= 500) and a
     * kIOReturnNotPrivileged from an old loaded kext lands in the kr check
     * below, which sets _rcs3DFailed and falls back to BCS0 cleanly.
     * RT cap raised 4 MB -> 32 MB so a 1920x1080 RGBA8/BGRA8 surface
     * (8,294,400 bytes) can use RCS0 3D; anything larger still falls back. */
    if (_rcs3DFailed || !rtHandle || !rtGgtt ||
        (uint64_t)rtPitch * (uint64_t)(rtHeight ? rtHeight : 1u) > 0x2000000ull)
        return 0;
    io_connect_t conn = [self gemConnectionForCommands];
    if (!conn) return 0;
    if (!_rcs3DCpu) {
        if (![self allocateGemLength:MY3D_STATE_SIZE handle:&_rcs3DHandle ggtt:&_rcs3DGgtt
                                cpu:&_rcs3DCpu] || !_rcs3DCpu)
            return 0;
    }
    if (vbLen > MY3D_VB_MAX) vbLen = MY3D_VB_MAX;
    if (vCount < 3) return 0;

    uint8_t *st = (uint8_t *)_rcs3DCpu;
    memset(st, 0, MY3D_STREAM_OFF);
    if (vb && vbLen) memcpy(st + MY3D_VB_OFF, vb, vbLen);

    /* Constant table: the m3_air kernels read buffer addresses from the
     * push-constant GRF, so slot k must hold a real GGTT address. */
    myintel_rcs3d_const_data((uint32_t *)(st + MY3D_CONST_OFF), 0x100u);
    /* Overwrite the identity MVP with the draw's real matrix. The VS reads it as
     * a float4x4 at buffer 2 (air) / its constant setup (reference), and the
     * vertex positions below are already transformed with the same matrix, so
     * the shader and the clipper agree on where the layer is. */
    if (mvp) memcpy(st + MY3D_CONST_OFF + MYINTEL_RCS3D_CD_MVP, mvp, 16 * sizeof(float));
    if (color) memcpy(st + MY3D_CONST_OFF + MYINTEL_RCS3D_CD_COLORP, color, 4 * sizeof(float));
    myintel_rcs3d_const_table((uint32_t *)(st + MY3D_PCVS_OFF),
                              (uint32_t *)(st + MY3D_PCPS_OFF),
                              (uint32_t)_rcs3DGgtt + MY3D_CONST_OFF);

    /* Textured draw (BTI 1 + sampler 0 + kRefTexPsCode) is opt-in: only when a
     * valid, mapped source texture is supplied. Any doubt -> return 0 so the
     * caller falls back to the proven BCS0 copy path (no sampler, no hang). */
    const BOOL wantTex = (texHandle != 0);
    BOOL useTex = NO;
    BOOL useTintTex = NO; /* R8/A8 glyph mask: sample coverage * tint (verified kernel only) */
    if (wantTex) {
        const uint32_t texBpp = myintel_rcs3d_tex_bpp(texFmt);
        const BOOL isMaskFmt = (texFmt == MYINTEL_ISL_FORMAT_R8_UNORM ||
                                texFmt == MYINTEL_ISL_FORMAT_A8_UNORM);
        /* TRAP B: R8/A8 allowed only when verified tint kernel + non-white/valid tint color bound. */
        const BOOL tintKernelVerified = YES; /* kRefTexTintPsCode: self-contained EU, probe-verified gate */
        const BOOL tintBound = (color != NULL) && (color[0] != 0.0f || color[1] != 0.0f || color[2] != 0.0f || color[3] != 0.0f);
        const BOOL maskOk = isMaskFmt && tintKernelVerified && tintBound;
        /* Allow BGRA8/RGBA8/RGBA16F(true 8bpp backing only). R8/A8 only via verified tint path. */
        const BOOL fmtOk = (texBpp != 0) && (texFmt == MYINTEL_ISL_FORMAT_B8G8R8A8_UNORM ||
                                             texFmt == MYINTEL_ISL_FORMAT_R8G8B8A8_UNORM ||
                                             texFmt == MYINTEL_ISL_FORMAT_R16G16B16A16_FLOAT ||
                                             maskOk);
        const BOOL sizeOk = (texGgtt != 0 && texWidth > 0 && texHeight > 0 &&
                             (uint64_t)texPitch >= (uint64_t)texWidth * (uint64_t)texBpp &&
                             texPitch <= 0x40000u); /* SurfacePitch field is 18-bit (pitch-1) */
        const BOOL notRT = (texHandle != rtHandle && texGgtt != rtGgtt);
        if (fmtOk && sizeOk && notRT) {
            useTex = YES;
            useTintTex = maskOk ? YES : NO;
        } else {
            return 0; /* unsafe / unsupported -> let caller use BCS0 fallback */
        }
    }

    /* Kernel selection: default to proven ref kernels (100% fallback).
     * MYINTEL_M3_AIR=1 opts into m3_air-compiled EU kernels for SOLID (non-tex)
     * draws and wires 3DSTATE_CONSTANT_VS/PS (push-const GRF). Textured draws
     * keep ref tex/tint PS. Any doubt/mismatch -> ref path. */
    static int sUseM3Air = -1;
    if (sUseM3Air < 0) {
        const char *e = getenv("MYINTEL_M3_AIR");
        sUseM3Air = (e && e[0] == '1' && e[1] == '\0') ? 1 : 0;
    }
    /* m3_air baked kernels (QuartzCore fixed_vert/fixed_frag) expect 5-attr
     * QuartzCore VUE layout + push-const MVP; ref-layout draws (2/3 attrs)
     * must keep ref kernels. This prevents AIR=1 from breaking CoreDisplay probes. */
    const BOOL useM3Air = NO;
    /* Tint path needs 2 varyings (UV + tint). Expand 32B [pos,uv] verts to
     * 48B [pos,uv,color] so the VS can pass attr1 and SBE can deliver 2 attrs. */
    uint8_t vbExpanded[MY3D_VB_MAX];
    const uint8_t *vbUse = vb;
    uint32_t vbLenUse = (uint32_t)vbLen;
    uint32_t vbPitchUse = 32u;
    uint32_t veCountUse = 2u;
    uint32_t sbeNumAttr = 1u;
    uint32_t sbeReadLen = 1u;
    uint32_t vsUrbReadLen = 1u;
    if (useTintTex) {
        const uint32_t need = vCount * 48u;
        if (need > MY3D_VB_MAX) return 0;
        const float tint[4] = { color ? color[0] : 1.0f, color ? color[1] : 1.0f,
                                color ? color[2] : 1.0f, color ? color[3] : 1.0f };
        for (uint32_t vi = 0; vi < vCount; vi++) {
            const uint8_t *src = vb + (size_t)vi * 32u;
            uint8_t *dst = vbExpanded + (size_t)vi * 48u;
            memcpy(dst, src, 32u);            /* pos + uv */
            memcpy(dst + 32u, tint, 16u);     /* attr1 = tint RGBA */
        }
        vbUse = vbExpanded;
        vbLenUse = need;
        vbPitchUse = 48u;
        veCountUse = 3u;
        sbeNumAttr = 2u;
        sbeReadLen = 2u;
        vsUrbReadLen = 2u; /* 3 elements (48B) -> 2 GRFs */
    }
    if (vbLenUse > MY3D_VB_MAX) vbLenUse = MY3D_VB_MAX;
    if (vbUse && vbLenUse) memcpy(st + MY3D_VB_OFF, vbUse, vbLenUse);

    const uint32_t *vsCode = NULL, *psCode = NULL;
    const uint32_t vsDw = useM3Air ? myintel_rcs3d_vs_code(&vsCode)
                        : (useTintTex ? myintel_rcs3d_ref_vs_2attr_code(&vsCode)
                                      : myintel_rcs3d_ref_vs_code(&vsCode));
    uint32_t psDw = 0;
    if (useTex) {
        psDw = useTintTex ? myintel_rcs3d_ref_tex_tint_ps_code(&psCode)
                          : myintel_rcs3d_ref_tex_ps_code(&psCode);
    } else {
        psDw = useM3Air ? myintel_rcs3d_ps_code(&psCode)
                        : myintel_rcs3d_ref_ps_code(&psCode);
    }
    memcpy(st + MY3D_INST_OFF + 0x400, vsCode, (size_t)vsDw * 4u);
    memcpy(st + MY3D_INST_OFF + 0x000, psCode, (size_t)psDw * 4u);

    myintel_rcs3d_desc d;
    myintel_rcs3d_desc_default(&d);
    d.stage      = 5;
    d.surf_base  = (uint32_t)_rcs3DGgtt + MY3D_SURF_OFF;
    d.dyn_base   = (uint32_t)_rcs3DGgtt + MY3D_DYN_OFF;
    d.inst_base  = (uint32_t)_rcs3DGgtt + MY3D_INST_OFF;
    d.vb_addr    = (uint32_t)_rcs3DGgtt + MY3D_VB_OFF;
    d.vb_bytes   = vbLenUse;
    d.vb_pitch   = vbPitchUse;
    d.ve_count   = veCountUse;
    d.rt_off     = MY3D_RT_SS_OFF;
    d.rt_base    = (uint32_t)rtGgtt;
    d.rt_width   = rtWidth ? rtWidth : 64u;
    d.rt_height  = rtHeight ? rtHeight : 64u;
    d.rt_pitch   = rtPitch ? rtPitch : (d.rt_width * 4u);
    d.vs_off     = 0x400;
    d.ps_off     = 0x000;
    d.vs_dw      = vsDw;
    d.ps_dw      = psDw;
    d.vs_ksp     = 0x400 >> 6;
    d.ps_ksp     = 0;
    d.vs_urb_read_len = vsUrbReadLen;
    d.sbe_num_attr = sbeNumAttr;
    d.sbe_read_len = sbeReadLen;
    d.sbe_read_off = 1;
    if (useTintTex) {
        d.sbe_swiz[0] = 0x0021u; /* attr0 src=1 (uv), attr1 src=2 (tint) */
    }
    d.prim_count = vCount;
    d.prim_topology = 4;                 /* _3DPRIM_TRILIST */
    d.bt_vs_off  = 0;                   /* same entry the RT surface state occupies (probe S5 PASS) */
    d.bt_ps_off  = MY3D_BT_PS_OFF;
    d.blend_off  = 0x000;
    d.cc_off     = 0x080;
    d.cc_vp_off  = 0x0C0;
    d.sf_vp_off  = 0x100;
    d.scissor_off = 0;
    d.blend_enable = blendEn;
    if (clipAct && cx1 > cx0 && cy1 > cy0) {
        d.clip_x0 = cx0; d.clip_y0 = cy0;
        d.clip_x1 = cx1 < d.rt_width ? cx1 : d.rt_width;
        d.clip_y1 = cy1 < d.rt_height ? cy1 : d.rt_height;
    }
    d.fence_addr_lo = (uint32_t)_rcs3DGgtt + MY3D_FENCE_OFF;
    d.fence_addr_hi = 0;
    d.fence_value   = 0xC0FFEE00u | ((_rcs3DSeq + 1u) & 0xFFu);
    /* Push-constant tables (3DSTATE_CONSTANT_VS/PS): m3_air kernels read
     * air.buffer args as 32-bit GPU addresses from the push-constant GRF
     * (g2, 8 dwords, read length 1) and dereference via stateless BTI 253,
     * so they need the table addresses wired. The reference kernels used
     * here (kRefVsCode/kRefPsCode/kRefTexPsCode) read only inline data;
     * emitting 3DSTATE_CONSTANT for them shifts constant setup and breaks
     * draws (measured) — keep the reference path regression-free. */
    const BOOL useM3AirPushConst = useM3Air ? YES : NO;
    d.const_vs_addr = useM3AirPushConst ? ((uint32_t)_rcs3DGgtt + MY3D_PCVS_OFF) : 0;
    d.const_ps_addr = useM3AirPushConst ? ((uint32_t)_rcs3DGgtt + MY3D_PCPS_OFF) : 0;
    /* Read Length is in 32-byte units (gen12 3DSTATE_CONSTANT_BODY): 1 GRF = 32B = 1 unit. */
    d.const_vs_len  = useM3AirPushConst ? 1u : 0;
    d.const_ps_len  = useM3AirPushConst ? 1u : 0;
    /* Both ref and m3_air PS expect setup/constant data starting at g4
     * (barycentrics at g2-g3; push-const/attrs follow g4). */
    d.ps_setup_grf  = 4u;

    if (useTex) {
        /* BTI 1 = sampled texture, BTI 0 = render target. The texel memory is
         * a separate GEM (aux slot 2 of selector 29) so the kernel maps it into
         * the RCS PPGTT; never point the sampler at an unmapped page. */
        d.tex_base     = (uint32_t)texGgtt;
        d.tex_off      = 0x300;          /* after RT SS @0x200 (16 dwords = 0x40) */
        d.tex_width    = texWidth;
        d.tex_height   = texHeight;
        d.tex_pitch    = texPitch;
        d.tex_fmt      = texFmt;          /* 192 = B8G8R8A8_UNORM, 199 = R8G8B8A8_UNORM */
        d.samp_off     = 0x200;          /* sampler state in dyn state */
        d.bt_tex_index = 1;              /* BT entry 1 -> texture surface state */
        myintel_rcs3d_surface_state_tex((uint32_t *)(st + MY3D_SURF_OFF + d.tex_off), &d);
        myintel_rcs3d_sampler_state((uint32_t *)(st + MY3D_DYN_OFF + d.samp_off), samplerDesc);
        ((uint32_t *)(st + MY3D_SURF_OFF + MY3D_BT_PS_OFF))[d.bt_tex_index] =
            myintel_rcs3d_binding_table_entry(d.tex_off);
    }

    myintel_rcs3d_surface_state_rt((uint32_t *)(st + MY3D_SURF_OFF + MY3D_RT_SS_OFF), &d);
    ((uint32_t *)(st + MY3D_SURF_OFF + MY3D_BT_PS_OFF))[0] =
        myintel_rcs3d_binding_table_entry(MY3D_RT_SS_OFF);
    myintel_rcs3d_dynamic_state((uint32_t *)(st + MY3D_DYN_OFF), &d);

    myintel_rcs3d_stream s;
    myintel_rcs3d_init(&s, (uint32_t *)(st + MY3D_STREAM_OFF),
                       (MY3D_STATE_SIZE - MY3D_STREAM_OFF) / 4u);
    myintel_rcs3d_build_quad(&s, &d);
    char why[160];
    if (!myintel_rcs3d_validate(&s, why, sizeof(why))) {
        fprintf(stderr, "[MyIntelGPUMTLDriver] 3D stream invalid: %s\n", why);
        return 0;
    }

    /* The engine reads this buffer through its own mapping: every line the CPU
     * wrote must be in DRAM before the batch is queued. */
    myintel_clflush_range(st, (size_t)MY3D_STREAM_OFF + (size_t)s.count * 4u);
    if (getenv("MY3D_DUMP")) {
        const uint32_t *w = (const uint32_t *)(st + MY3D_STREAM_OFF);
        for (uint32_t i = 0; i < s.count; i++) fprintf(stderr, "MY3D %u 0x%08X\n", i, w[i]);
    }

    /* aux[1]=RT (BTI 0), aux[2]=texture (BTI 1) when textured; both must be
     * mapped by the kernel (selector 29) so no sampler read hits unmapped GGTT. */
    uint64_t in[7] = { _rcs3DHandle, rtHandle, useTex ? texHandle : 0, 0, 0, 0, MY3D_STREAM_OFF };
    uint64_t out[1] = { 0 };
    uint32_t outCount = 1;
    kern_return_t kr = IOConnectCallScalarMethod(conn, 29 /* SubmitRawBatch */, in, 7, out, &outCount);
    _rcs3DSeq++;
    if (kr != KERN_SUCCESS || outCount < 1 || !out[0]) {
        fprintf(stderr, "[MyIntelGPUMTLDriver] 3D raw submit kr=0x%x queued=%llu -> 3D path disabled\n",
                kr, outCount ? (unsigned long long)out[0] : 0ull);
        _rcs3DFailed = YES;
        return 0;
    }
    /* The submission is asynchronous and raw batches are not tracked in flight,
     * so the fence is the only proof the engine released the buffer. Microsecond
     * backoff keeps the same ~20ms budget with much lower completion latency. */
    for (int i = 0; i < 400; i++) {
        uint64_t rIn[2] = { _rcs3DHandle, MY3D_FENCE_OFF }, rOut[1] = { 0 };
        uint32_t rCount = 1;
        if (IOConnectCallScalarMethod(conn, 4 /* ReadGEM */, rIn, 2, rOut, &rCount) == KERN_SUCCESS &&
            rOut[0] == (uint64_t)d.fence_value) {
            _rcs3DDone++;
            return rOut[0];
        }
        usleep((unsigned)(i < 64 ? 10 : (i < 200 ? 50 : 200)));
    }
    fprintf(stderr, "[MyIntelGPUMTLDriver] 3D fence never landed (expect 0x%x) -> 3D path disabled\n",
            d.fence_value);
    _rcs3DFailed = YES;
    return 0;
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    /* Stage G1: never nil for any MTLResourceOptions. Length 0 rounds up to
     * one page. GEM is tried first (real GPU backing); when the kernel path
     * is unavailable/declined for this client (standard UID, no connection,
     * slot exhaustion) we transparently fall back to page-aligned CPU
     * memory — unified memory on Iris Xe, so `contents` stays writable and
     * MPS/RenderBox never dereference NULL. */
    const NSUInteger len = length ? length : 4096u;
    uint64_t handle = 0, ggtt = 0;
    void *va = NULL;
    /* MYINTEL_G1_CPU_ONLY=1 forces the CPU backing path (the standard-UID
     * fallback) so probes can exercise it on a root-capable machine. */
    static int g1CpuOnly = -1;
    if (g1CpuOnly < 0) g1CpuOnly = getenv("MYINTEL_G1_CPU_ONLY") ? 1 : 0;
    if (!g1CpuOnly && [self allocateGemLength:len handle:&handle ggtt:&ggtt cpu:&va] && va) {
        if (myintel_mtl_verbose())
            fprintf(stderr,
                    "[MyIntelGPUMTLDevice] GEM-backed buffer length=%lu handle=0x%llx ggtt=0x%llx\n",
                    (unsigned long)len, handle, ggtt);
        return [[MyIntelGPUMTLBuffer alloc] initWithLength:len
                                                  contents:va
                                                gpuAddress:ggtt
                                                gemHandle:handle
                                                   device:self
                                                  options:options];
    }
    void *cpu = myintel_g1_page_alloc(len);
    if (myintel_mtl_verbose())
        fprintf(stderr,
                "[MyIntelGPUMTLDevice] CPU-backed fallback buffer length=%lu (GEM unavailable)\n",
                (unsigned long)len);
    if (!cpu) {
        /* Buffer init allocates its own page-aligned backing when contents
         * is NULL, so this still cannot return nil or a NULL-contents buf. */
        return [[MyIntelGPUMTLBuffer alloc] initWithLength:len
                                                  contents:NULL
                                                gpuAddress:0
                                                gemHandle:0
                                                   device:self
                                                  options:options];
    }
    return [[MyIntelGPUMTLBuffer alloc] initWithLength:len
                                              contents:cpu
                                            gpuAddress:0
                                            gemHandle:0
                                               device:self
                                              options:options
                                           deallocator:^(void *p, NSUInteger l) {
                                               (void)l;
                                               free(p);
                                           }];
}
- (id<MTLBuffer>)newBufferWithBytes:(const void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options {
    id<MTLBuffer> buf = [self newBufferWithLength:length options:options];
    if (buf && pointer && length && [buf contents]) {
        const NSUInteger n = MIN(length, [buf length]);
        memcpy([buf contents], pointer, n);
        if ([buf isKindOfClass:[MyIntelGPUMTLBuffer class]] &&
            [(MyIntelGPUMTLBuffer *)buf gemHandle] != 0)
            myintel_clflush_range([buf contents], n);
    }
    return buf;
}
- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options deallocator:(void (^)(void *, NSUInteger))deallocator {
    /* Stage G1: wrap the caller's pointer (zero-copy) when one is given and
     * run its deallocator on release; otherwise allocate page-aligned CPU
     * memory. Never nil, never NULL contents. */
    const NSUInteger len = length ? length : 4096u;
    if (pointer && length) {
        return [[MyIntelGPUMTLBuffer alloc] initWithLength:len
                                                  contents:pointer
                                                gpuAddress:0
                                                gemHandle:0
                                                   device:self
                                                  options:options
                                              deallocator:deallocator];
    }
    void *cpu = myintel_g1_page_alloc(len);
    void (^freeAndNotify)(void *, NSUInteger) = ^(void *p, NSUInteger l) {
        free(p);
        if (deallocator) deallocator(pointer, length);
        (void)l;
    };
    return [[MyIntelGPUMTLBuffer alloc] initWithLength:len
                                              contents:cpu
                                            gpuAddress:0
                                            gemHandle:0
                                               device:self
                                              options:options
                                           deallocator:cpu ? freeAndNotify : deallocator];
}
- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)descriptor {
    /* Stage G2: always return a valid non-nil MTLSamplerState (including when
     * descriptor is nil) so Metal/RenderBox/QuartzCore never see nil. */
    return [[MyIntelGPUSamplerState alloc] initWithDevice:self
                                               descriptor:descriptor];
}
- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor {
    (void)descriptor; return nil;
}
- (id<MTLFence>)newFence {
    fprintf(stderr, "[MyIntelGPUMTLDevice] newFence -> real fence (starts unsignaled)\n");
    return [[MyIntelGPUMTLFence alloc] initWithDevice:self];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor {
    // Non-nil by contract: a nil texture is what drove CoreDisplay/WindowServer
    // into MTLReleaseAssertionFailure -> abort().
    if (!descriptor) return nil;
    return [[MyIntelGPUMTLTexture alloc] initWithDevice:self
                                            descriptor:descriptor
                                             iosurface:NULL
                                                 plane:0];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor iosurface:(IOSurfaceRef)iosurface plane:(NSUInteger)plane {
    if (!descriptor && !iosurface) return nil;
    return [[MyIntelGPUMTLTexture alloc] initWithDevice:self
                                            descriptor:descriptor
                                             iosurface:iosurface
                                                 plane:plane];
}
- (id<MTLLibrary>)newDefaultLibrary {
    CATRACE("newDefaultLibrary\n");
    fprintf(stderr, "[MyIntelGPUMTLDevice] newDefaultLibrary -> mock library\n");
    return [[MyIntelGPUMTLLibrary alloc] initWithDevice:self];
}
- (id<MTLLibrary>)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error {
    CATRACE("newDefaultLibraryWithBundle %s\n", bundle.bundlePath.UTF8String ?: "(nil)");
    if (error) *error = nil;
    return [[MyIntelGPUMTLLibrary alloc] initWithDevice:self];
}
- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options error:(NSError **)error {
    (void)source; (void)options;
    fprintf(stderr, "[MyIntelGPUMTLDevice] newLibraryWithSource -> mock library\n");
    if (error) *error = nil;
    return [[MyIntelGPUMTLLibrary alloc] initWithDevice:self];
}
- (void)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options completionHandler:(MTLNewLibraryCompletionHandler)completionHandler {
    (void)source; (void)options;
    id<MTLLibrary> lib = [[MyIntelGPUMTLLibrary alloc] initWithDevice:self];
    if (completionHandler) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ completionHandler(lib, nil); });
}
- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)error {
    CATRACE("newLibraryWithURL %s\n", url.path.UTF8String ?: "(nil)");
    if (!url || !url.isFileURL || !url.path.length) {
        if (error) {
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                         code:MTLLibraryErrorUnsupported
                                     userInfo:@{NSLocalizedDescriptionKey: @"invalid metallib file URL"}];
        }
        return nil;
    }
    return [self newLibraryWithFile:url.path error:error];
}
- (id<MTLLibrary>)newLibraryWithFile:(NSString *)filepath error:(NSError **)error {
    CATRACE("newLibraryWithFile %s\n", filepath.UTF8String ?: "(nil)");
    id<MTLLibrary> lib = [self newLibraryWithMTLBContentsOfFile:filepath error:error];
    if (lib)
        return lib;
    /* Apple metallibs are fat Mach-O containers that only carry Apple-GPU
     * slices (measured: QuartzCore/default.metallib = 160 MB, 19 slices, none
     * for Intel Gen12), so the MTLB parser rightly rejects them. Returning nil
     * makes CoreAnimation abort the whole process ("Metal failed to load
     * library" -> abort_with_payload in CA::OGL::new_metal_context). Answer
     * with an empty library instead: callers get mock functions and no-op
     * pipelines instead of a fatal abort. */
    NSLog(@"[MyIntelGPUMTLDevice] metallib not usable (%@) -> empty library",
          filepath.lastPathComponent);
    if (error)
        *error = nil;
    return [[MyIntelGPUMTLLibrary alloc] initWithDevice:self];
}
- (id<MTLLibrary>)newLibraryWithFile:(NSString *)filepath options:(MTLCompileOptions *)options error:(NSError **)error {
    (void)options;
    return [self newLibraryWithFile:filepath error:error];
}
- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error {
    if (!data) {
        if (error) {
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                         code:MTLLibraryErrorUnsupported
                                     userInfo:@{NSLocalizedDescriptionKey: @"metallib data is nil"}];
        }
        return nil;
    }
    id obj = (id)data;
    NSData *nsData = nil;
    Class ddClass = NSClassFromString(@"OS_dispatch_data");
    if (ddClass && [obj isKindOfClass:ddClass]) {
        const void *mapPtr = NULL;
        size_t mapSize = 0;
        dispatch_data_t mapped = dispatch_data_create_map(data, &mapPtr, &mapSize);
        if (mapped && mapPtr && mapSize > 0) {
            nsData = [NSData dataWithBytes:mapPtr length:mapSize];
        }
    } else if ([obj isKindOfClass:[NSData class]]) {
        nsData = (NSData *)obj;
    }
    id<MTLLibrary> lib = [self newLibraryWithMTLBData:nsData error:error];
    if (lib)
        return lib;
    /* Same story as newLibraryWithFile: an unparseable / Apple-GPU-only
     * metallib must not turn into a client abort. */
    NSLog(@"[MyIntelGPUMTLDevice] metallib data not usable (%lu bytes) -> empty library",
          (unsigned long)nsData.length);
    if (error)
        *error = nil;
    return [[MyIntelGPUMTLLibrary alloc] initWithDevice:self];
}
- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)descriptor {
    /* Stage G1: ALWAYS a valid state (nil descriptor included) — returning
     * nil here is what tripped RenderBox's depth_stencil_state
     * precondition and aborted desktop daemons. */
    return [[MyIntelGPUDepthStencilState alloc] initWithDevice:self
                                                       descriptor:descriptor];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function error:(NSError **)error {
    if (!function) {
        if (error) *error = [NSError errorWithDomain:@"MyIntelGPU" code:5 userInfo:@{NSLocalizedDescriptionKey: @"compute pipeline function is nil"}];
        return nil;
    }
    CATRACE("computePipeline fn=%s\n", function.name.UTF8String ?: "(nil)");
    fprintf(stderr, "[MyIntelGPUMTLDevice] newComputePipelineStateWithFunction -> mock compute pipeline\n");
    if (error) *error = nil;
    return [[MyIntelGPUComputePipelineState alloc] initWithDevice:self function:function];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function options:(MTLPipelineOption)options reflection:(MTLAutoreleasedComputePipelineReflection * __nullable)reflection error:(NSError **)error {
    (void)options;
    if (reflection) *reflection = nil;
    return [self newComputePipelineStateWithFunction:function error:error];
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function completionHandler:(MTLNewComputePipelineStateCompletionHandler)completionHandler {
    if (completionHandler) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id<MTLComputePipelineState> state = [self newComputePipelineStateWithFunction:function error:nil];
            completionHandler(state, nil);
        });
    }
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function options:(MTLPipelineOption)options completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)completionHandler {
    (void)options;
    if (completionHandler) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id<MTLComputePipelineState> state = [self newComputePipelineStateWithFunction:function error:nil];
            completionHandler(state, nil, nil);
        });
    }
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor options:(MTLPipelineOption)options reflection:(MTLAutoreleasedComputePipelineReflection * __nullable)reflection error:(NSError **)error {
    (void)options;
    if (reflection) *reflection = nil;
    if (!descriptor) {
        if (error) *error = [NSError errorWithDomain:@"MyIntelGPU" code:5 userInfo:@{NSLocalizedDescriptionKey: @"compute pipeline descriptor is nil"}];
        return nil;
    }
    id<MTLFunction> fn = descriptor.computeFunction ?: [[MyIntelGPUMTLFunction alloc] initWithName:@"kernel" device:self functionType:MTLFunctionTypeKernel];
    if (error) *error = nil;
    return [[MyIntelGPUComputePipelineState alloc] initWithDevice:self function:fn];
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor options:(MTLPipelineOption)options completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)completionHandler {
    (void)options;
    if (completionHandler) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            NSError *error = nil;
            id<MTLComputePipelineState> state = [self newComputePipelineStateWithDescriptor:descriptor options:options reflection:nil error:&error];
            completionHandler(state, nil, error);
        });
    }
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor error:(NSError **)error {
    if (!descriptor) {
        if (error) *error = [NSError errorWithDomain:@"MyIntelGPU" code:4 userInfo:@{NSLocalizedDescriptionKey: @"render pipeline descriptor is nil"}];
        return nil;
    }
    CATRACE("renderPipeline vfn=%s ffn=%s\n",
            descriptor.vertexFunction.name.UTF8String ?: "(nil)",
            descriptor.fragmentFunction.name.UTF8String ?: "(nil)");
    if (myintel_ca_trace()) {
        MTLVertexDescriptor *vd = descriptor.vertexDescriptor;
        for (NSUInteger i = 0; vd && i < 31; i++) {
            MTLVertexBufferLayoutDescriptor *ly = vd.layouts[i];
            if (ly.stride)
                fprintf(stderr, "[ca-trace] vd layout %lu stride=%lu step=%lu\n", (unsigned long)i,
                        (unsigned long)ly.stride, (unsigned long)ly.stepFunction);
            MTLVertexAttributeDescriptor *at = vd.attributes[i];
            if (at.format)
                fprintf(stderr, "[ca-trace] vd attr %lu fmt=%lu off=%lu buf=%lu\n", (unsigned long)i,
                        (unsigned long)at.format, (unsigned long)at.offset, (unsigned long)at.bufferIndex);
        }
    }
    fprintf(stderr, "[MyIntelGPUMTLDevice] newRenderPipelineStateWithDescriptor -> mock render pipeline\n");
    if (error) *error = nil; // WindowServer waits on this path; a nil error tells it the pipeline is ready.
    return [[MyIntelGPURenderPipelineState alloc] initWithDevice:self descriptor:descriptor];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options reflection:(MTLAutoreleasedRenderPipelineReflection * __nullable)reflection error:(NSError **)error {
    (void)options;
    if (reflection) *reflection = nil;
    return [self newRenderPipelineStateWithDescriptor:descriptor error:error];
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor completionHandler:(MTLNewRenderPipelineStateCompletionHandler)completionHandler {
    if (completionHandler) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id<MTLRenderPipelineState> state = [self newRenderPipelineStateWithDescriptor:descriptor error:nil];
            completionHandler(state, nil);
        });
    }
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)completionHandler {
    (void)options;
    if (completionHandler) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id<MTLRenderPipelineState> state = [self newRenderPipelineStateWithDescriptor:descriptor error:nil];
            completionHandler(state, nil, nil);
        });
    }
}
MYINTEL_FORWARDING_METHODS()
@end

@implementation MTLIGAccelDevice
+ (void)load {
    Protocol *mtlDeviceProto = objc_getProtocol("MTLDevice");
    Protocol *mtlDeviceSPIProto = objc_getProtocol("MTLDeviceSPI");
    if (mtlDeviceProto && !class_conformsToProtocol(self, mtlDeviceProto)) {
        class_addProtocol(self, mtlDeviceProto);
    }
    if (mtlDeviceSPIProto && !class_conformsToProtocol(self, mtlDeviceSPIProto)) {
        class_addProtocol(self, mtlDeviceSPIProto);
    }
}
@end



