// ============================================================================
// Shader/RenderPipelineState.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
@interface MyIntelGPURenderPipelineState : NSObject <MTLRenderPipelineState>
- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLRenderPipelineDescriptor *)descriptor;
/* The vertex layout is pipeline state, not encoder state: the draw path needs
 * it to know where position and colour sit inside each bound vertex buffer. */
- (MTLVertexDescriptor *)myintelVertexDescriptor;
@end

static uint32_t myintel_mtl_to_gen12_blend_factor(MTLBlendFactor f) {
    switch (f) {
        case MTLBlendFactorZero:                     return 0x11u; /* BRW_BLENDFACTOR_ZERO */
        case MTLBlendFactorOne:                      return 0x01u; /* BRW_BLENDFACTOR_ONE */
        case MTLBlendFactorSourceColor:              return 0x02u; /* BRW_BLENDFACTOR_SRC_COLOR */
        case MTLBlendFactorOneMinusSourceColor:      return 0x12u; /* BRW_BLENDFACTOR_INV_SRC_COLOR */
        case MTLBlendFactorSourceAlpha:              return 0x03u; /* BRW_BLENDFACTOR_SRC_ALPHA */
        case MTLBlendFactorOneMinusSourceAlpha:      return 0x13u; /* BRW_BLENDFACTOR_INV_SRC_ALPHA */
        case MTLBlendFactorDestinationColor:         return 0x04u; /* BRW_BLENDFACTOR_DST_COLOR */
        case MTLBlendFactorOneMinusDestinationColor: return 0x14u; /* BRW_BLENDFACTOR_INV_DST_COLOR */
        case MTLBlendFactorDestinationAlpha:         return 0x05u; /* BRW_BLENDFACTOR_DST_ALPHA */
        case MTLBlendFactorOneMinusDestinationAlpha: return 0x15u; /* BRW_BLENDFACTOR_INV_DST_ALPHA */
        case MTLBlendFactorSourceAlphaSaturated:     return 0x06u; /* BRW_BLENDFACTOR_SRC_ALPHA_SATURATE */
        case MTLBlendFactorBlendColor:               return 0x07u; /* BRW_BLENDFACTOR_CONST_COLOR */
        case MTLBlendFactorOneMinusBlendColor:       return 0x17u; /* BRW_BLENDFACTOR_INV_CONST_COLOR */
        case MTLBlendFactorBlendAlpha:               return 0x08u; /* BRW_BLENDFACTOR_CONST_ALPHA */
        case MTLBlendFactorOneMinusBlendAlpha:       return 0x18u; /* BRW_BLENDFACTOR_INV_CONST_ALPHA */
        default:                                     return 0x01u;
    }
}

@implementation MyIntelGPURenderPipelineState {
    id<MTLDevice> _device;
    NSString *_label;
    MTLVertexDescriptor *_myintelVertexDescriptor;
    BOOL _myintelBlendingEnabled;
    uint32_t _myintelPackedBlend;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLRenderPipelineDescriptor *)descriptor {
    self = [super init];
    if (self) {
        _device = device;
        _label = [descriptor.label copy] ?: @"MyIntelGPUMockPipeline";
        _myintelVertexDescriptor = [descriptor.vertexDescriptor copy];
        MTLRenderPipelineColorAttachmentDescriptor *ca0 = descriptor.colorAttachments[0];
        _myintelBlendingEnabled = ca0.blendingEnabled;
        if (_myintelBlendingEnabled) {
            uint32_t srgb = myintel_mtl_to_gen12_blend_factor(ca0.sourceRGBBlendFactor);
            uint32_t drgb = myintel_mtl_to_gen12_blend_factor(ca0.destinationRGBBlendFactor);
            uint32_t sa   = myintel_mtl_to_gen12_blend_factor(ca0.sourceAlphaBlendFactor);
            uint32_t da   = myintel_mtl_to_gen12_blend_factor(ca0.destinationAlphaBlendFactor);
            _myintelPackedBlend = (1u << 31) | (srgb & 0x1Fu) | ((drgb & 0x1Fu) << 5) | ((sa & 0x1Fu) << 10) | ((da & 0x1Fu) << 15);
        } else {
            _myintelPackedBlend = 0;
        }
    }
    return self;
}
- (MTLVertexDescriptor *)myintelVertexDescriptor { return _myintelVertexDescriptor; }
- (BOOL)myintelBlendingEnabled { return _myintelBlendingEnabled; }
- (uint32_t)myintelPackedBlend { return _myintelPackedBlend; }
- (NSString *)label { return _label; }
- (id<MTLDevice>)device { return _device; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (NSUInteger)threadExecutionWidth { return 32; } /* Stage G1: never 0 */
- (BOOL)threadgroupSizeMatchesTileSize { return NO; }
- (NSUInteger)imageblockSampleLength { return 0; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (NSUInteger)maxTotalThreadsPerObjectThreadgroup { return 1024; }
- (NSUInteger)maxTotalThreadsPerMeshThreadgroup { return 1024; }
- (NSUInteger)objectThreadExecutionWidth { return 32; }
- (NSUInteger)meshThreadExecutionWidth { return 32; }
- (NSUInteger)maxTotalThreadgroupsPerMeshGrid { return 1024; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ ._impl = 0x4d494e54454c52 }; /* 'MINTELPR' */ }
- (MTLShaderValidation)shaderValidation { return MTLShaderValidationDefault; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)imageblockDimensions { (void)imageblockDimensions; return 0; }
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function stage:(MTLRenderStages)stage { (void)function; (void)stage; return nil; }
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor stage:(MTLRenderStages)stage { (void)descriptor; (void)stage; return nil; }
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor stage:(MTLRenderStages)stage { (void)descriptor; (void)stage; return nil; }
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithAdditionalBinaryFunctions:(MTLRenderPipelineFunctionsDescriptor *)additionalBinaryFunctions error:(NSError **)error {
    (void)additionalBinaryFunctions;
    if (error) *error = nil;
    return [[MyIntelGPURenderPipelineState alloc] initWithDevice:_device descriptor:nil];
}
/* ── ABI completeness (M3 audit) ── */
- (uint64_t)allocatedSize { return 4096; } /* not heap-backed: one page stand-in */
- (MTLRenderPipelineReflection *)reflection { return nil; }
- (id)functionHandleWithName:(NSString *)name stage:(NSUInteger)stage { (void)name; (void)stage; return nil; }
- (id)functionHandleWithBinaryFunction:(id)function stage:(NSUInteger)stage { (void)function; (void)stage; return nil; }
- (MTLRenderPipelineDescriptor *)newRenderPipelineDescriptorForSpecialization { return nil; }
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithBinaryFunctions:(NSArray *)functions error:(NSError **)error {
    (void)functions;
    if (error) *error = [NSError errorWithDomain:@"MyIntelGPU" code:1
                                      userInfo:@{NSLocalizedDescriptionKey: @"binary functions are not supported"}];
    return nil;
}
- (MTLSize)requiredThreadsPerMeshThreadgroup { return MTLSizeMake(32, 1, 1); }
- (MTLSize)requiredThreadsPerObjectThreadgroup { return MTLSizeMake(32, 1, 1); }
- (MTLSize)requiredThreadsPerTileThreadgroup { return MTLSizeMake(32, 1, 1); }
MYINTEL_FORWARDING_METHODS()
@end

#ifdef MYINTEL_HAS_XE_COMPILE
extern "C" int irisxe_compile_air(const void *bitcode, size_t len, const char *function,
                                  uint32_t *out, uint32_t maxDW, uint32_t *outDW, uint32_t *outInfo,
                                  uint64_t *outSamplers, char *log, size_t logLen);
#endif

