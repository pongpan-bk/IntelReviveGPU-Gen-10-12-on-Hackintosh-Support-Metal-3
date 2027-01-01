// ============================================================================
// Shader/Function.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
@interface MyIntelGPUMTLFunction : NSObject <MTLFunction>
- (instancetype)initWithName:(NSString *)name
                      device:(id<MTLDevice>)device
                 functionType:(MTLFunctionType)functionType;
@end

#import <CommonCrypto/CommonDigest.h>

@implementation MyIntelGPUMTLFunction {
    NSString *_name;
    id<MTLDevice> _device;
    MTLFunctionType _functionType;
    NSString *_label;
    uint8_t _bitCodeHash[32];
    BOOL _bitCodeHashReady;
}
- (instancetype)initWithName:(NSString *)name
                      device:(id<MTLDevice>)device
                 functionType:(MTLFunctionType)functionType {
    self = [super init];
    if (self) {
        _name = [name copy];
        _device = device;
        _functionType = functionType;
        memset(_bitCodeHash, 0, sizeof(_bitCodeHash));
        _bitCodeHashReady = NO;
    }
    return self;
}
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (id<MTLDevice>)device { return _device; }
- (MTLFunctionType)functionType { return _functionType; }
- (MTLPatchType)patchType { return MTLPatchTypeNone; }
- (NSInteger)patchControlPointCount { return -1; }
- (NSArray<MTLVertexAttribute *> *)vertexAttributes { return @[]; }
- (NSArray<MTLAttribute *> *)stageInputAttributes { return @[]; }
- (NSString *)name { return _name ?: @""; }
- (NSDictionary<NSString *, MTLFunctionConstant *> *)functionConstantsDictionary { return @{}; }
- (NSArray<NSString *> *)externFunctionNames { return @[]; }
- (NSArray *)arguments { return @[]; }
- (id)returnType { return nil; }
/* MTLFunctionSPI: returns raw pointer to 32-byte SHA-256 hash. Must NEVER be NULL. */
- (const void *)bitCodeHash {
    if (!_bitCodeHashReady) {
        const char *n = _name.UTF8String ?: "";
        CC_SHA256(n, (CC_LONG)strlen(n), _bitCodeHash);
        _bitCodeHashReady = YES;
    }
    return (const void *)_bitCodeHash;
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex { (void)bufferIndex; return nil; }
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex reflection:(MTLAutoreleasedArgument  _Nullable)reflection { (void)bufferIndex; (void)reflection; return nil; }
- (MTLFunctionOptions)options { return MTLFunctionOptionNone; }
MYINTEL_FORWARDING_METHODS()
@end

