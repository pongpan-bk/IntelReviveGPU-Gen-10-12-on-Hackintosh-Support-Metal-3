// ============================================================================
// Shader/ComputePipelineState.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
@interface MyIntelGPUComputePipelineState : NSObject <MTLComputePipelineState>
- (instancetype)initWithDevice:(id<MTLDevice>)device
                      function:(id<MTLFunction>)function;
@property (nonatomic, readonly) NSData *kernelCode;
@property (nonatomic, readonly) uint32_t kernelInfo;
@property (nonatomic, readonly) BOOL hasCompiledKernel;
@end

@implementation MyIntelGPUComputePipelineState {
    id<MTLDevice> _device;
    NSString *_label;
    NSData *_kernelCode;
    uint32_t _kernelInfo;
}
@synthesize kernelCode = _kernelCode;
@synthesize kernelInfo = _kernelInfo;
- (BOOL)hasCompiledKernel { return _kernelCode.length > 0; }
- (instancetype)initWithDevice:(id<MTLDevice>)device
                      function:(id<MTLFunction>)function {
    self = [super init];
    if (self) {
        _device = device;
        _label = [function.label copy] ?: [function.name copy] ?: @"MyIntelGPUMockComputePipeline";

        /* Try to compile AIR bitcode from a parsed MTLB function into Gen12 kernel. */
        NSData *bc = nil;
        if ([function respondsToSelector:@selector(bitcodeData)]) {
            bc = [(id)function performSelector:@selector(bitcodeData)];
        }
        if (bc.length > 0) {
#ifdef MYINTEL_HAS_XE_COMPILE
            uint32_t *code = (uint32_t *)calloc(65536 / 4u, 4u);
            uint32_t dw = 0, info = 0;
            uint64_t samplers[4] = {0,0,0,0};
            char log[512]; memset(log, 0, sizeof(log));
            if (code) {
                int r = irisxe_compile_air(bc.bytes, bc.length,
                                           function.name.UTF8String ?: "kernel",
                                           code, 65536 / 4u, &dw, &info, samplers,
                                           log, sizeof(log));
                if (r == 0 && dw > 0) {
                    _kernelCode = [NSData dataWithBytes:code length:(NSUInteger)dw * 4u];
                    _kernelInfo = info;
                    fprintf(stderr, "[MyIntelGPUMTLDriver] compute compiled %s: %u dwords info=0x%x\n",
                            function.name.UTF8String ?: "?", dw, info);
                } else {
                    fprintf(stderr, "[MyIntelGPUMTLDriver] compute compile fallback %s: r=%d log=%s\n",
                            function.name.UTF8String ?: "?", r, log);
                }
                free(code);
            }
#else
            (void)bc;
#endif
        }
        /* Built-in RCS0 compute smoke kernel (known-good Gen12 dwords) for harness tests. */
        if (_kernelCode.length == 0 && function.name && [function.name isEqualToString:@"__myintel_test_rcs0_compute"]) {
            static const uint32_t kShader[] = {
                0x80030061, 0x7f054410, 0x00000000, 0x76543210,
                0x80030161, 0x01050120, 0x00467f05, 0x00000000,
                0x00030140, 0x02058220, 0x02460105, 0xc0de0000,
                0x00030141, 0x7f058220, 0x01460105, 0x00040004,
                0x00030140, 0x7f058220, 0x02467f05, 0x20001000,
                0x00039131, 0x00000000, 0xcdfa7f0c, 0x009a020c,
                0x80039101, 0x00000200, 0x00000000, 0x00000000,
                0x80030061, 0x7f050220, 0x00460005, 0x00000000,
                0x80030131, 0x00000004, 0x70007f0c, 0x00000000,
            };
            _kernelCode = [NSData dataWithBytes:kShader length:sizeof(kShader)];
            _kernelInfo = 0;
        }
    }
    return self;
}
- (NSString *)label { return _label; }
- (id<MTLDevice>)device { return _device; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (NSUInteger)threadExecutionWidth { return 32; }
- (NSUInteger)staticThreadgroupMemoryLength { return 0; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)imageblockDimensions { (void)imageblockDimensions; return 0; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ ._impl = 0x4d494e54454350 }; /* 'MINTELCP' */ }
- (MTLShaderValidation)shaderValidation { return MTLShaderValidationDefault; }
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function { (void)function; return nil; }
- (id<MTLComputePipelineState>)newComputePipelineStateWithAdditionalBinaryFunctions:(NSArray<id<MTLFunction>> *)functions error:(NSError **)error {
    (void)functions;
    if (error) *error = nil;
    return [[MyIntelGPUComputePipelineState alloc] initWithDevice:_device function:nil];
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor { (void)descriptor; return nil; }
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor { (void)descriptor; return nil; }
/* ── ABI completeness (M3 audit) ── */
- (uint64_t)allocatedSize { return 4096; } /* not heap-backed: one page stand-in */
- (MTLComputePipelineReflection *)reflection { return nil; }
- (id)functionHandleWithName:(NSString *)name { (void)name; return nil; }
- (id)functionHandleWithBinaryFunction:(id)function { (void)function; return nil; }
- (id<MTLComputePipelineState>)newComputePipelineStateWithBinaryFunctions:(NSArray *)functions error:(NSError **)error {
    (void)functions;
    if (error) *error = [NSError errorWithDomain:@"MyIntelGPU" code:1
                                      userInfo:@{NSLocalizedDescriptionKey: @"binary functions are not supported"}];
    return nil;
}
- (MTLSize)requiredThreadsPerThreadgroup { return MTLSizeMake(32, 1, 1); }
MYINTEL_FORWARDING_METHODS()
@end

/* ── Stage G1: MyIntelGPUDepthStencilState ─────────────────────────────
 * RenderBox RB::Device::depth_stencil_state precondition-failed (abort)
 * because -newDepthStencilStateWithDescriptor: returned nil. This object is
 * always non-nil, always bound to its device, and always carries a valid
 * label string, for populated, empty, or nil descriptors alike. No GPU
 * depth/stencil hardware state is programmed from it yet — it is recorded
 * pipeline state, exactly like the mock render/compute pipelines above. */
