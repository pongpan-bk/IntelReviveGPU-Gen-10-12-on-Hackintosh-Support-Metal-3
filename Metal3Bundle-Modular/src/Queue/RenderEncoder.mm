// ============================================================================
// Queue/RenderEncoder.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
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
