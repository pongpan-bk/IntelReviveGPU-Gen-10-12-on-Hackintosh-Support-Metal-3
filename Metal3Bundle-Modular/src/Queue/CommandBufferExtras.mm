// ============================================================================
// Queue/CommandBufferExtras.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================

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
    if (stride == 0) stride = ((w * 4) + 63u) & ~(size_t)63u;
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

