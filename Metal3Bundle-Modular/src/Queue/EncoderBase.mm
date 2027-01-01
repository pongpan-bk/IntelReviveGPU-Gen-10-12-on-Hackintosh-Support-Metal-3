// ============================================================================
// Queue/EncoderBase.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================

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
