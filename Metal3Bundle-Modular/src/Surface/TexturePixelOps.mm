// ============================================================================
// Surface/TexturePixelOps.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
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
- (BOOL)isShareable {
    /* Match pre-zerocopy (2026-12-28, known-good): never advertise shareable
     * texture wrappers. IOSurface sharing is via the IOSurface itself; exposing
     * isShareable=YES on independently-created wrappers breaks CA/WS slist. */
    return NO;
}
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
        NSUInteger sbpp = _bytesPerPixel ? _bytesPerPixel : 4u; /* shadow is BGRA8 4bpp */
        NSUInteger needBpr = (NSUInteger)r.size.width * 8u;
        if (bytesPerRow < needBpr) { [self unlockBaseAddress]; return; }
        NSUInteger imgStride = bytesPerImage ? bytesPerImage : (bytesPerRow * r.size.height);
        for (NSUInteger z = 0; z < r.size.depth; z++) {
            for (NSUInteger y = 0; y < r.size.height; y++) {
                const uint8_t *src = base + ((r.origin.y + y) * stride) + ((NSUInteger)r.origin.x * sbpp) + z * stride * _height;
                uint16_t *dst = (uint16_t *)((uint8_t *)pixelBytes + z * imgStride + y * bytesPerRow);
                for (NSUInteger x = 0; x < r.size.width; x++) {
                    const uint8_t b = src[x*sbpp+0], g = src[x*sbpp+1], rr = src[x*sbpp+2], a = src[x*sbpp+3];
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

/* Removed duplicate myintel_f16_to_f32 */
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
        NSUInteger sbpp = _bytesPerPixel ? _bytesPerPixel : 4u; /* shadow is BGRA8 4bpp */
        NSUInteger imgStride = bytesPerImage ? bytesPerImage : (bytesPerRow * r.size.height);
        for (NSUInteger z = 0; z < r.size.depth; z++) {
            for (NSUInteger y = 0; y < r.size.height; y++) {
                const uint16_t *src = (const uint16_t *)((const uint8_t *)pixelBytes + z * imgStride + y * bytesPerRow);
                uint8_t *dst = base + ((r.origin.y + y) * stride) + ((NSUInteger)r.origin.x * sbpp) + z * stride * _height;
                for (NSUInteger x = 0; x < r.size.width; x++) {
                    dst[x*sbpp+0] = myintel_f16_to_u8(src[x*4+2]); /* B */
                    dst[x*sbpp+1] = myintel_f16_to_u8(src[x*4+1]); /* G */
                    dst[x*sbpp+2] = myintel_f16_to_u8(src[x*4+0]); /* R */
                    dst[x*sbpp+3] = myintel_f16_to_u8(src[x*4+3]); /* A */
                }
                myintel_clflush_range(dst, (NSUInteger)r.size.width * sbpp);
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
