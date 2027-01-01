// ============================================================================
// Queue/BlitEncoder.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================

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
    // Sync IOSurface-backed textures touched by blit ops only when a separate
    // backing buffer (shadow) was written (dirty-tracked). Direct IOSurface-backed
    // BGRA8/RGBX8 BCS writes are already in IOSurface memory (zero-copy, no memcpy).
    for (MyIntelGPUMTLBlitCopyOp *op in _ops) {
        MyIntelGPUMTLTexture *dst = op.dstTexture;
        if (!dst || ![dst isKindOfClass:[MyIntelGPUMTLTexture class]]) continue;
        if ([dst myintelNeedsIOSurfaceSync])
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
        op.dstSubOff = [(MyIntelGPUMTLBuffer *)buffer gemSubOff];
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
    op.srcSubOff = [(MyIntelGPUMTLBuffer *)sourceBuffer gemSubOff];
    op.dstSubOff = [(MyIntelGPUMTLBuffer *)destinationBuffer gemSubOff];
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
         * strides are a real BCS copy instead of a CPU fallback.
         * BCS XY copy is 4bpp-only; 1bpp/8bpp use CPU path for format correctness. */
        NSUInteger bpp = myintel_pixel_format_bytes([src pixelFormat]);
        NSUInteger dbpp = myintel_pixel_format_bytes([dst pixelFormat]);
        if (_ops && bpp == 4 && dbpp == bpp && sPitch >= w * bpp && dPitch >= w * bpp &&
            (uint64_t)sx * bpp + w * bpp <= sPitch && (uint64_t)dx * bpp + w * bpp <= dPitch &&
            [src myintelResolveBcsHandle:&sHandle surfSize:&sSize pageOffset:&sPageOff cpuBase:&sBase] &&
            [dst myintelResolveBcsHandle:&dHandle surfSize:&dSize pageOffset:&dPageOff cpuBase:&dBase] &&
            (uint64_t)(sy + h) * sPitch <= sSize + sPageOff &&
            (uint64_t)(dy + h) * dPitch <= dSize + dPageOff) {
            MyIntelGPUMTLBlitCopyOp *op = [MyIntelGPUMTLBlitCopyOp new];
            op.isFill = NO;
            op.srcHandle = sHandle;
            op.dstHandle = dHandle;
            op.srcSubOff = [src myintelBcsSubOffset];
            op.dstSubOff = [dst myintelBcsSubOffset];
            op.srcContents = sBase - sPageOff;
            op.dstContents = dBase - dPageOff;
            op.dstLength = dSize + dPageOff;
            NSUInteger bpp = myintel_pixel_format_bytes([src pixelFormat]);
            op.srcOffset = (NSUInteger)sPageOff + sy * sPitch + sx * bpp;
            op.dstOffset = (NSUInteger)dPageOff + dy * dPitch + dx * bpp;
            op.size = w * h * bpp;
            op.srcPitch = sPitch;
            op.dstPitch = dPitch;
            op.rectX = (uint32_t)sx;
            op.rectY = (uint32_t)sy;
            op.rectDX = (uint32_t)dx;
            op.rectDY = (uint32_t)dy;
            op.rectW = (uint32_t)w;
            op.rectH = (uint32_t)h;
            op.srcNeedsFlush = [src myintelCPUTouched];
            op.dstNeedsFlush = [dst myintelCPUTouched];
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
    NSUInteger bpr = sourceBytesPerRow ?: (sourceSize.width * myintel_pixel_format_bytes([destinationTexture pixelFormat]));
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
        NSUInteger bpp = myintel_pixel_format_bytes([dstTex pixelFormat]);
        const NSUInteger dstTotal = (NSUInteger)dstPageOffset + dy * dPitch + dx * bpp;  // bytes into the GEM
        /* The source stride is the caller's bytesPerRow, the destination's is
         * the surface pitch: they no longer have to match (the kernel takes
         * both). Every field the kernel validates is checked here, so a
         * rejected submission is not discovered after the op was queued.
         * BCS XY copy is 4bpp-only; 1bpp/8bpp use CPU path for format correctness. */
        const BOOL rectFits = (bpp == 4) && dstResolved && srcHandle && w && h && dPitch && bpr &&
                              dPitch <= 0xFFFFu && bpr <= 0xFFFFu &&
                              (bpr % bpp) == 0 && (dPitch % bpp) == 0 &&
                              (srcTotal % bpp) == 0 && (dstTotal % bpp) == 0 &&
                              w * bpp <= bpr && w * bpp <= dPitch &&
                              (srcTotal % bpr) / bpp + w <= bpr / bpp &&
                              (dstTotal % dPitch) / bpp + w <= dPitch / bpp &&
                              (srcTotal / bpr + h) * bpr <= [sourceBuffer length] &&
                              (dstTotal / dPitch + h) * dPitch <= (NSUInteger)dstSize + (NSUInteger)dstPageOffset;
        if (rectFits) {
            MyIntelGPUMTLBlitCopyOp *op = [MyIntelGPUMTLBlitCopyOp new];
            op.srcHandle = srcHandle;
            op.dstHandle = dstHandle;
            op.srcSubOff = [(MyIntelGPUMTLBuffer *)sourceBuffer gemSubOff];
            op.dstSubOff = [dstTex myintelBcsSubOffset];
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
            op.rectX = (uint32_t)((srcTotal % bpr) / bpp);
            op.rectY = (uint32_t)(srcTotal / bpr);
            op.rectDX = (uint32_t)((dstTotal % dPitch) / bpp);
            op.rectDY = (uint32_t)(dstTotal / dPitch);
            op.rectW = (uint32_t)w;
            op.rectH = (uint32_t)h;
            op.size = w * h * bpp;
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
