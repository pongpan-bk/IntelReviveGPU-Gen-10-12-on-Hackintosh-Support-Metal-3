// ============================================================================
// Queue/RenderEncoderTail.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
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
            /* shadow stores BGRA8 (4bpp). Format bpp may be 8 for RGBA16Float; never use it here. */
            uint8_t t = px[0]; px[0] = px[2]; px[2] = t;
            NSUInteger stride = 0;
            uint8_t *base = [mt lockedBaseAddress:YES stride:&stride];
            if (base && stride) {
                const NSUInteger sbpp = 4u;
                const NSUInteger rowBytes = (NSUInteger)tex.width * sbpp;
                for (NSUInteger y = 0; y < (NSUInteger)tex.height; y++) {
                    uint8_t *row = base + y * stride;
                    for (NSUInteger x = 0; x < (NSUInteger)tex.width; x++)
                        memcpy(row + x * sbpp, px, sbpp);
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
        if (tex.depth > 1 || tex.sampleCount > 1) continue;
        if (clearBpp == 1) {
            /* 1bpp clear (A8Unorm/R8Unorm): write exactly 1 byte per pixel, no 4-byte dword fill. */
            const double ch[4] = { c.red, c.green, c.blue, c.alpha };
            uint8_t px4[4];
            for (int k = 0; k < 4; k++) {
                const double v = ch[k] <= 0.0 ? 0.0 : (ch[k] >= 1.0 ? 255.0 : ch[k] * 255.0 + 0.5);
                px4[k] = (uint8_t)v;
            }
            uint8_t val = (tex.pixelFormat == MTLPixelFormatA8Unorm) ? px4[3] : px4[0];
            NSUInteger stride = 0;
            uint8_t *base = [mt lockedBaseAddress:YES stride:&stride];
            if (base && stride) {
                const NSUInteger rowBytes = (NSUInteger)tex.width * 1u;
                for (NSUInteger y = 0; y < (NSUInteger)tex.height; y++) {
                    uint8_t *row = base + y * stride;
                    memset(row, val, rowBytes);
                    myintel_clflush_range(row, rowBytes);
                }
            }
            [mt unlockBaseAddress];
            [mt myintelSetCPUTouched:YES];
            [mt myintelSetGPUTargeted:YES];
            [mt myintelSetLastClearUsedBCS:NO];
            continue;
        }
        if (clearBpp != 4) continue;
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
                    NSUInteger clearRowBytes = [mt myintelRowPitch];
                    if (clearRowBytes == 0) clearRowBytes = ((NSUInteger)tex.width * bpp + 63u) & ~(NSUInteger)63u;
                    MyIntelGPUMTLBlitCopyOp *op = [MyIntelGPUMTLBlitCopyOp new];
                    op.isFill = YES;
                    op.hasFillDword = YES;
                    op.fillDword = dword;
                    op.dstHandle = surfHandle;
                    op.dstSubOff = [mt myintelBcsSubOffset];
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
                op.dstSubOff = [mt myintelBcsSubOffset];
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
        const NSUInteger w = tex.width, h = tex.height, bpr = w * 4u;
        uint8_t *image = (uint8_t *)malloc(bpr * h);
        if (!image) continue;
        for (NSUInteger y = 0; y < h; y++)
            for (NSUInteger x = 0; x < w; x++) memcpy(image + y * bpr + x * 4u, px, 4u);
        [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 slice:0
                 withBytes:image bytesPerRow:bpr bytesPerImage:bpr * h];
        free(image);
    }
    /* Sync IOSurface-backed render targets for direct IOSurface readers (Dock/IconServices).
     * Dirty-tracked: sync only when a separate backing buffer (shadow) was written
     * (CPU/SW render/upload or BCS/GPU wrote the shadow). Direct IOSurface-backed
     * BGRA8/RGBX8 where BCS/CPU already wrote IOSurface memory stays zero-copy. */
    if (d) {
        for (NSUInteger i = 0; i < 8; i++) {
            MTLRenderPassColorAttachmentDescriptor *att = d.colorAttachments[i];
            if (!att || !att.texture) continue;
            id<MTLTexture> t = att.texture;
            if ([t isKindOfClass:[MyIntelGPUMTLTexture class]]) {
                MyIntelGPUMTLTexture *mt = (MyIntelGPUMTLTexture *)t;
                if ([mt myintelNeedsIOSurfaceSync])
                    myintel_sync_texture_to_iosurface(mt);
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
