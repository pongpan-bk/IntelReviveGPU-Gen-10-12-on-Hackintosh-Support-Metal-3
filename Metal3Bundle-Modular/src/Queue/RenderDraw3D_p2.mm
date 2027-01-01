// ============================================================================
// Queue/RenderDraw3D_p2.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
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
                op.srcSubOff = [st myintelBcsSubOffset];
                op.dstSubOff = [mt myintelBcsSubOffset];
                op.srcContents = sBase - sPageOff;
                op.dstContents = base - pageOff;
                op.srcOffset = 0;
                NSUInteger bpp = myintel_pixel_format_bytes(tex.pixelFormat);
                op.dstOffset = (NSUInteger)pageOff + (NSUInteger)iy0 * pitch + (NSUInteger)ix0 * bpp;
                op.srcPitch = sPitch;
                op.dstPitch = pitch;
                op.rectX = 0; op.rectY = 0;
                op.rectDX = (uint32_t)ix0; op.rectDY = (uint32_t)iy0;
                op.rectW = (uint32_t)w; op.rectH = (uint32_t)h;
                op.size = w * h * bpp;
                if (bpp != 4) {
                    /* BCS XY copy is 4bpp-only; fall back to CPU for 1bpp/8bpp. */
                    [mt myintelSetLastCopyUsedBCS:NO];
                    [mt myintel_copyFromTexture:st srcOrigin:MTLOriginMake(0,0,0) srcSize:MTLSizeMake(w,h,1) dstOrigin:MTLOriginMake(ix0,iy0,0)];
                    return;
                }
                op.srcNeedsFlush = [st myintelCPUTouched];
                op.dstNeedsFlush = [mt myintelCPUTouched];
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
     * spans the full row is a single hardware op. BCS dword fill is 4bpp-only. */
    const NSUInteger rows = MIN((NSUInteger)(iy1 - iy0),
                                (surfSize > (NSUInteger)iy0 * pitch)
                                    ? (surfSize - (NSUInteger)iy0 * pitch) / pitch : 0);
    const NSUInteger fmtBpp = myintel_pixel_format_bytes(tex.pixelFormat);
    const BOOL fullWidth = (ix0 == 0 && ix1 == (NSInteger)tex.width);
    const BOOL cpuTouched = [mt myintelCPUTouched];
    [mt myintelSetCPUTouched:NO];
    if (!rows) return;
    /* RGBA16Float IOSurface ('RGhA') uses a 4bpp BGRA8 CPU shadow.
     * Never write 8bpp half-float pixels into that shadow layout. */
    const BOOL shadow16 = ([mt iosurface] && tex.pixelFormat == MTLPixelFormatRGBA16Float && [mt isKindOfClass:[MyIntelGPUMTLTexture class]]);
    const NSUInteger storeBpp = shadow16 ? 4u : fmtBpp;

    if (fullWidth && fmtBpp == 4) {
        MyIntelGPUMTLBlitCopyOp *op = [MyIntelGPUMTLBlitCopyOp new];
        op.isFill = YES;
        op.hasFillDword = YES;
        op.fillDword = dword;
        op.dstHandle = handle;
        op.dstSubOff = [mt myintelBcsSubOffset];
        op.dstContents = base - pageOff;
        op.dstLength = surfSize + pageOff;
        op.dstOffset = (NSUInteger)pageOff + (NSUInteger)iy0 * pitch;
        op.size = rows * pitch;
        op.dstNeedsFlush = cpuTouched;
        [cb addOp:op];
        [mt myintelSetGPUTargeted:YES]; /* GPU BCS fill will write RT */
        _myintelLastDrawUsedBCS = YES;
        _myintelLastDrawBcsRows = rows;
    } else if (fullWidth && storeBpp != 4) {
        /* 1bpp/2bpp/8bpp: CPU full-width fill (format-correct, no 4-byte dword overflow). */
        NSUInteger stride = 0;
        uint8_t *wbase = [mt lockedBaseAddress:YES stride:&stride];
        if (wbase && stride) {
            for (NSUInteger y = 0; y < rows; y++) {
                uint8_t *row = wbase + ((NSUInteger)iy0 + y) * stride;
                if (storeBpp == 1) {
                    uint8_t v = (tex.pixelFormat == MTLPixelFormatA8Unorm)
                        ? (uint8_t)((dword >> 24) & 0xFF)
                        : (uint8_t)((dword >> 16) & 0xFF);
                    memset(row, v, (NSUInteger)tex.width);
                } else if (storeBpp == 8) {
                    const uint8_t bb = (uint8_t)(dword & 0xFF);
                    const uint8_t gg = (uint8_t)((dword >> 8) & 0xFF);
                    const uint8_t rr = (uint8_t)((dword >> 16) & 0xFF);
                    const uint8_t aa = (uint8_t)((dword >> 24) & 0xFF);
                    uint16_t hpx[4] = {
                        myintel_f32_to_f16((float)rr / 255.0f),
                        myintel_f32_to_f16((float)gg / 255.0f),
                        myintel_f32_to_f16((float)bb / 255.0f),
                        myintel_f32_to_f16((float)aa / 255.0f),
                    };
                    for (NSUInteger x = 0; x < (NSUInteger)tex.width; x++)
                        memcpy(row + x * 8u, hpx, 8u);
                } else {
                    for (NSUInteger x = 0; x < (NSUInteger)tex.width; x++)
                        memcpy(row + x * storeBpp, &dword, storeBpp);
                }
            }
            myintel_clflush_range(wbase + (NSUInteger)iy0 * stride, rows * stride);
            [mt unlockBaseAddress];
        } else if (wbase) {
            [mt unlockBaseAddress];
        }
        [mt myintelSetCPUTouched:YES];
        [mt myintelSetGPUTargeted:YES];
        _myintelLastDrawUsedBCS = NO;
        _myintelLastDrawBcsRows = 0;
        _myintelLastDrawCpuRows = rows;
    } else if (fullWidth && shadow16) {
        /* Shadowed RGBA16Float IOSurface: CPU fill shadow as BGRA8 (4bpp). */
        NSUInteger stride = 0;
        uint8_t *wbase = [mt lockedBaseAddress:YES stride:&stride];
        if (wbase && stride) {
            const uint8_t px[4] = { (uint8_t)(dword & 0xFF), (uint8_t)((dword >> 8) & 0xFF),
                                     (uint8_t)((dword >> 16) & 0xFF), (uint8_t)((dword >> 24) & 0xFF) };
            for (NSUInteger y = 0; y < rows; y++) {
                uint8_t *row = wbase + ((NSUInteger)iy0 + y) * stride;
                for (NSUInteger x = 0; x < (NSUInteger)tex.width; x++)
                    memcpy(row + x * 4u, px, 4u);
            }
            myintel_clflush_range(wbase + (NSUInteger)iy0 * stride, rows * stride);
            [mt unlockBaseAddress];
        } else if (wbase) {
            [mt unlockBaseAddress];
        }
        [mt myintelSetCPUTouched:YES];
        [mt myintelSetGPUTargeted:YES];
        _myintelLastDrawUsedBCS = NO;
        _myintelLastDrawBcsRows = 0;
        _myintelLastDrawCpuRows = rows;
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
        op.dstSubOff = [mt myintelBcsSubOffset];
        op.dstContents = base - pageOff;
        op.dstLength = surfSize + pageOff;
        NSUInteger bpp = myintel_pixel_format_bytes(tex.pixelFormat);
        const BOOL shadow16nf = ([mt iosurface] && tex.pixelFormat == MTLPixelFormatRGBA16Float);
        const NSUInteger storeBpp = shadow16nf ? 4u : bpp;
        op.dstOffset = (NSUInteger)pageOff + (NSUInteger)iy0 * pitch + (NSUInteger)ix0 * storeBpp;
        op.dstPitch = pitch;
        op.dstNeedsFlush = cpuTouched;
        op.dstTexture = mt;
        op.rectDX = (uint32_t)ix0;
        op.rectDY = (uint32_t)iy0;
        op.rectW = (uint32_t)(ix1 - ix0);
        op.rectH = (uint32_t)rows;
        op.size = (NSUInteger)op.rectW * rows * storeBpp;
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

