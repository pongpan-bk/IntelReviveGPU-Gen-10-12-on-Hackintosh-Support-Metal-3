// ============================================================================
// Surface/TextureBuffer.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// MODULE: MTLBuffer implementation backed by a kext GEM slab allocation
//         (gemHandle/gemSubOff/gpuAddress, CPU contents mapping, didModifyRange
//         clamping, zero-length page rounding). The MTLTexture half is in
//         Texture.mm + TexturePixelOps.mm; IOSurface zero-copy/shadow locking
//         and the 1/2/4/8/16-bpp format contract (A8/R8/BGRA8/RGBA16Float)
//         live in IOSurfaceBridge.mm.
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================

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
- (uint64_t)gpuAddress;
- (uint64_t)gemSubOff;
- (void)setGemSubOff:(uint64_t)subOff;
@end

@implementation MyIntelGPUMTLBuffer {
    NSUInteger _length;
    void *_contents;
    void *_ownedContents;
    void (^_deallocator)(void *, NSUInteger);
    uint64_t _gpuAddress;
    uint64_t _gemHandle;
    uint64_t _gemSubOff;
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
- (uint64_t)gemSubOff { return _gemSubOff; }
- (void)setGemSubOff:(uint64_t)subOff { _gemSubOff = subOff; }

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
