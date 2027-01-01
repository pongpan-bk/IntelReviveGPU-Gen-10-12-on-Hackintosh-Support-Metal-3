// ============================================================================
// State/DepthStencilState.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
@interface MyIntelGPUDepthStencilState : NSObject <MTLDepthStencilState>
- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLDepthStencilDescriptor *)descriptor;
@end

@implementation MyIntelGPUDepthStencilState {
    id<MTLDevice> _device;
    NSString *_label;
    MTLCompareFunction _depthCompareFunction;
    BOOL _depthWriteEnabled;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLDepthStencilDescriptor *)descriptor {
    self = [super init];
    if (self) {
        _device = device;
        _label = [descriptor.label copy] ?: @"MyIntelGPUDepthStencilState";
        _depthCompareFunction = descriptor ? descriptor.depthCompareFunction
                                           : MTLCompareFunctionAlways;
        _depthWriteEnabled = descriptor ? descriptor.depthWriteEnabled : NO;
    }
    return self;
}
- (NSString *)label { return _label ?: @"MyIntelGPUDepthStencilState"; }
- (void)setLabel:(NSString *)label {
    _label = [label copy] ?: @"MyIntelGPUDepthStencilState";
}
- (id<MTLDevice>)device { return _device; }
- (MTLCompareFunction)myintelDepthCompareFunction { return _depthCompareFunction; }
- (BOOL)myintelDepthWriteEnabled { return _depthWriteEnabled; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ ._impl = 0x4d494e54454c4445 }; /* 'MINTELDE' */ }
MYINTEL_FORWARDING_METHODS()
@end

/* ── Stage G2: MyIntelGPUSamplerState ──────────────────────────────────
 * Mirrors MyIntelGPUDepthStencilState: -newSamplerStateWithDescriptor:
 * always returns a valid non-nil MTLSamplerState (even when descriptor is
 * nil) bound to its device, with a valid label string and non-zero
 * gpuResourceID. Class name matches tools/m3_mtl_abi_audit.mm. */
