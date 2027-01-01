// ============================================================================
// State/SamplerState.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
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

