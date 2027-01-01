/*===========================================================================
 *  MyIntelGPUMTLDevice.hpp
 *  MyIntelGPU.kext — Metal Plugin Driver (Hard Subclassing)
 *=========================================================================*/

#import <Metal/Metal.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>

@class _MTLDevice;

@interface _MTLDevice : NSObject
@end

@interface MTLIOAccelDevice : _MTLDevice
@property (nonatomic, readonly) unsigned int acceleratorPort;
- (instancetype)initWithAcceleratorPort:(unsigned int)port;
- (void)_setAcceleratorService:(id)service;
@end

@protocol MTLDeviceSPI <MTLDevice>
@end

@interface MyIntelGPUMTLDevice : MTLIOAccelDevice <MTLDevice, MTLDeviceSPI> {
    // IOConnect to the MyIntelGPU provider's MyIntelGPUClient user client
    // (GEM/ring selectors 0-11). Opened lazily via ensureGEMConnection();
    // 0 = not yet open.
    io_connect_t _connection;
    // IOConnect to the MyIntelAccelerator provider (type-5 Metal client)
    // used for the IOAccelDeviceCreateWithAPIProperty M2C handshake
    // (sel=9 set API name, sel=2 get caps). 0 = not yet open.
    io_connect_t _accelConnection;
    // Allocation counter: mirrors the client's fBufferCount, which is the slot
    // index used as the clientMemoryForType key (MyIntelGPU_GEM_MAP_BASE + N).
    uint32_t _gemAllocCount;
    // RCS0 execution proof for the draw path. One small GEM buffer is kept for
    // the lifetime of the device; each draw queues a real render batch that
    // writes a per-draw tag into it (selector 3, task type WriteMagic) and the
    // tag is read back through the kernel (selector 4), so a drawn layer is
    // evidence that the RCS engine executed, not just that the blitter did.
    uint64_t _rcsProofHandle;
    uint64_t _rcsProofGgtt;
    void *_rcsProofCpu;
    uint32_t _rcsProofSeq;    // batches queued
    uint32_t _rcsProofDone;   // batches whose tag was read back
    // RCS0 3D state for the draw path (one GEM buffer, lazily allocated):
    // surface / dynamic / instruction / constant regions, the packed vertex
    // data, the completion fence slot and the command stream built by
    // tools/myintel_rcs3d.c. See -myintelSubmit3DBatchTargetHandle:...
    uint64_t _rcs3DHandle;
    uint64_t _rcs3DGgtt;
    void *_rcs3DCpu;
    uint64_t _rcs3DSubOff;   // byte offset of _rcs3DCpu within its slab GEM object (0 when dedicated)
    uint32_t _rcs3DSeq;       // 3D batches queued
    uint32_t _rcs3DDone;      // 3D batches whose fence landed
    BOOL _rcs3DFailed;       // latch: one failed batch disables the path
    // Sub-allocation slab pool over _connection so many Metal buffers/textures
    // share a handful of kernel GEM handles instead of exhausting the 16-slot
    // fBuffers[] table on this connection. Opaque C struct owned by .mm.
    void *_gemSlabPool;
}
+ (instancetype)createDevice;
- (instancetype)init;
- (instancetype)initWithOpenedConnection:(io_connect_t)accelConn;
- (BOOL)ensureGEMConnection;
- (NSUInteger)featureProfile;
- (MTLArgumentBuffersTier)argumentBuffersSupport;
- (NSUInteger)maxBufferLength;
- (MTLSize)maxThreadsPerThreadgroup;
- (uint64_t)recommendedMaxWorkingSetSize;
- (NSUInteger)currentAllocatedSize;
- (MTLDeviceLocation)location;
@end

@interface MTLIGAccelDevice : MyIntelGPUMTLDevice
@end

/* =========================================================================
 *  MyIntelGPUMTLTexture — MTLTexture with a real backing store.
 *
 *  IOSurface-backed descriptors wrap that IOSurface (compositor-shared
 *  storage); every other descriptor gets a zero-filled CPU store. The full
 *  MTLTexture/MTLResource contract is answered from that store, so Metal
 *  clients never receive nil from -newTextureWithDescriptor:.
 *
 *  No sampler, texture unit or render-target hardware exists on this device:
 *  -replaceRegion:/ -getBytes: are CPU memory operations and
 *  MTLTextureUsageRenderTarget is NOT honoured.
 * ========================================================================= */
@interface MyIntelGPUMTLTexture : NSObject <MTLTexture>
- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLTextureDescriptor *)descriptor
                     iosurface:(IOSurfaceRef)iosurface
                         plane:(NSUInteger)plane;
// Write this task's dirty cache lines for the texture's bytes back to DRAM so a
// reader with a different mapping (the compositor, a GEM blit) sees them.
- (void)flushCPUCache;
// Level-0 texture blit used by MyIntelGPUMTLBlitCommandEncoder. Both stores are
// locked/unlocked here so IOSurface-backed drawables and CPU stores share one
// path. Returns NO for a foreign texture class instead of faking a copy.
- (BOOL)myintel_copyFromTexture:(MyIntelGPUMTLTexture *)src
                      srcOrigin:(MTLOrigin)srcOrigin
                       srcSize:(MTLSize)srcSize
                     dstOrigin:(MTLOrigin)dstOrigin;
@end

