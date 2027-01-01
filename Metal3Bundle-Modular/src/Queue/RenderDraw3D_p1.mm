// ============================================================================
// Queue/RenderDraw3D_p1.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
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
            NSUInteger bpp32 = myintel_pixel_format_bytes(tex.pixelFormat);
            const uint8_t *q = base + (NSUInteger)iy0 * pitch + (NSUInteger)ix0 * bpp32;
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

