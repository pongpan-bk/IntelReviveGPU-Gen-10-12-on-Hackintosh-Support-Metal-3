// ============================================================================
// Device/DeviceInternal.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================

/* =========================================================================
 *  MTLCommandQueue / MTLCommandBuffer / MTLBlitCommandEncoder over the kext
 *  BCS path (selector 25 BcsCopyRect). Only `copyFromBuffer:sourceOffset:
 *  toBuffer:destinationOffset:size:` + `fillBuffer:range:value:` perform real
 *  work; every copied byte goes through the blitter engine and is verified at
 *  waitUntilCompleted by re-reading the destination with selector 4 (kernel
 *  clflush), not by trusting the CPU mapping. Buffers must be MyIntelGPU-backed
 *  ([MyIntelGPUMTLBuffer gemHandle]) — anything else is rejected honestly.
 * ========================================================================= */
@interface MyIntelGPUMTLDevice (Internal)
- (io_connect_t)gemConnectionForCommands;
- (BOOL)allocateGemLength:(NSUInteger)length handle:(uint64_t *)handle ggtt:(uint64_t *)ggtt cpu:(void **)cpu;
- (BOOL)allocateGemLength:(NSUInteger)length handle:(uint64_t *)handle ggtt:(uint64_t *)ggtt cpu:(void **)cpu subOffset:(uint64_t *)subOffset;
- (BOOL)allocateDedicatedGemLength:(NSUInteger)length handle:(uint64_t *)handle ggtt:(uint64_t *)ggtt cpu:(void **)cpu;
- (uint64_t)myintelGemSlabSizeForHandle:(uint64_t)handle;
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options;
/* Queue one real render batch and return the tag RCS0 wrote back (0 when the
 * engine did not execute it). See the implementation for the memory proof. */
- (uint64_t)submitRcsProof;
/* Queue a real Gen12 3D pipeline batch (myintel_rcs3d) that renders into the
 * caller's surface: the render target is named by its GGTT address, the
 * vertices are canonical 32-byte records (position float4 + colour float4).
 * Returns the fence value RCS0 wrote back, 0 when it did not retire. */
- (uint64_t)myintelSubmit3DBatchTargetHandle:(uint64_t)rtHandle
                                  targetGgtt:(uint64_t)rtGgtt
                                 targetPitch:(uint32_t)rtPitch
                                 targetWidth:(uint32_t)rtWidth
                                targetHeight:(uint32_t)rtHeight
                                   texHandle:(uint64_t)texHandle
                                     texGgtt:(uint64_t)texGgtt
                                    texPitch:(uint32_t)texPitch
                                    texWidth:(uint32_t)texWidth
                                   texHeight:(uint32_t)texHeight
                                     texFmt:(uint32_t)texFmt
                                 samplerDesc:(const myintel_rcs3d_sampler_desc *)samplerDesc
                                         mvp:(const float *)mvp
                                       color:(const float *)color
                                 vertexBytes:(const uint8_t *)vb
                                   vertexLen:(NSUInteger)vbLen
                                 vertexCount:(uint32_t)vCount;
@end

@interface MyIntelMTLArchShim : NSObject
@property (nonatomic, copy) NSString *name;
@property (nonatomic, copy) NSString *revision;
@end
@implementation MyIntelMTLArchShim
- (instancetype)init {
    if ((self = [super init])) { _name = @"intel_gpu"; _revision = @"0"; }
    return self;
}
@end

@implementation MyIntelGPUMTLDevice (Internal)
- (io_connect_t)gemConnectionForCommands { return [self ensureGEMConnection] ? _connection : 0; }
@end
