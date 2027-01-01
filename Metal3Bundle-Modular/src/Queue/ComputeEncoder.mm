// ============================================================================
// Queue/ComputeEncoder.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================

@interface MyIntelGPUMTLComputeCommandEncoder : MyIntelGPUMTLEncoderBase <MTLComputeCommandEncoder>
@end

@implementation MyIntelGPUMTLComputeCommandEncoder {
    id<MTLComputePipelineState> _pipeline;
    id<MTLBuffer> _buffers[31];
    NSUInteger _bufferOffsets[31];
}
+ (Protocol *)myintelEncoderProtocol { return @protocol(MTLComputeCommandEncoder); }
- (MTLDispatchType)dispatchType { return MTLDispatchTypeSerial; }

- (void)setComputePipelineState:(id<MTLComputePipelineState>)state { _pipeline = state; }
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index < 31) { _buffers[index] = buffer; _bufferOffsets[index] = offset; }
}
- (void)setBuffers:(const id<MTLBuffer> __nullable *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) {
        NSUInteger idx = range.location + i;
        if (idx < 31) { _buffers[idx] = buffers ? buffers[i] : nil; _bufferOffsets[idx] = offsets ? offsets[i] : 0; }
    }
}
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    (void)bytes; (void)length; (void)index; /* small-constant path not yet bound to GPU */
}
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index { if (index < 31) _bufferOffsets[index] = offset; }
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index { (void)length; (void)index; }
- (void)setStageInRegion:(MTLRegion)region { (void)region; }
- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    /* Gen12 compute dispatch: build+validate batch; submit gated by MYINTEL_COMPUTE_SUBMIT=1. */
    if (!_pipeline) return;
    if (![_pipeline respondsToSelector:@selector(hasCompiledKernel)]) return;
    if (!((BOOL (*)(id,SEL))objc_msgSend)(_pipeline, @selector(hasCompiledKernel))) return;
    if (![_pipeline respondsToSelector:@selector(kernelCode)]) return;
    NSData *kernel = ((id (*)(id,SEL))objc_msgSend)(_pipeline, @selector(kernelCode));
    if (!kernel || kernel.length == 0) return;
    MyIntelGPUMTLBuffer *outBuf = (MyIntelGPUMTLBuffer *)_buffers[0];
    if (!outBuf || ![outBuf isKindOfClass:[MyIntelGPUMTLBuffer class]]) return;
    uint64_t outGpu = [outBuf gpuAddress] + (uint64_t)_bufferOffsets[0];
    uint64_t outHandle = [outBuf gemHandle];
    if (!outHandle || !outGpu) return;   /* CPU-backed dst has no GEM/ggtt to submit against */

    MyIntelGPUMTLDevice *dev = (MyIntelGPUMTLDevice *)[self device];
    if (!dev) return;
    SEL allocSel = NSSelectorFromString(@"allocateGemLength:handle:ggtt:cpu:subOffset:");
    if (![dev respondsToSelector:allocSel]) return;

    const uint32_t kStateSize = 8192u;
    uint64_t stateHandle=0, stateGgtt=0; void *stateCpu=NULL;
    BOOL okState = ((BOOL (*)(id,SEL,NSUInteger,uint64_t*,uint64_t*,void**,uint64_t*))objc_msgSend)(dev, allocSel, (NSUInteger)kStateSize, &stateHandle, &stateGgtt, &stateCpu, (uint64_t *)NULL);
    if (!okState || !stateCpu) return;
    memset(stateCpu, 0, 4096u);

    uint32_t kernelDW = (uint32_t)(kernel.length / 4u);
    if (kernelDW * 4u + 128u > 0xF00u) return;
    memcpy(stateCpu, kernel.bytes, kernelDW * 4u);
    uint32_t *idd = (uint32_t *)((uint8_t *)stateCpu + 0xF80);
    uint32_t tpg = (uint32_t)(threadsPerThreadgroup.width * threadsPerThreadgroup.height * threadsPerThreadgroup.depth);
    if (tpg == 0) tpg = 1;
    uint32_t simdThreads = (tpg + 7u) / 8u; if (simdThreads == 0) simdThreads = 1;
    idd[0] = (uint32_t)stateGgtt; idd[5] = 1u << 16; idd[6] = simdThreads; idd[7] = 1;
    uint32_t *curbe = (uint32_t *)((uint8_t *)stateCpu + 0x1000);
    curbe[0] = (uint32_t)threadgroupsPerGrid.width; curbe[1] = (uint32_t)threadgroupsPerGrid.height; curbe[2] = (uint32_t)threadgroupsPerGrid.depth; curbe[3] = tpg;
    myintel_clflush_range(stateCpu, kStateSize);

    /* Build minimal Gen12 GPGPU batch (manual dwords, aligned to gen12_pack reference). */
    uint32_t c[128]; uint32_t n=0;
    #define EMIT(x) do { if(n < 128) c[n++] = (uint32_t)(x); } while(0)
    EMIT(0x7A000004u); EMIT(0x00101021u); EMIT(0); EMIT(0); EMIT(0); EMIT(0); /* PIPE_CONTROL */
    EMIT(0x7A000004u); EMIT(0x00100080u); EMIT(0); EMIT(0); EMIT(0); EMIT(0); /* PIPE_CONTROL */
    EMIT(0x69040302u); /* PIPELINE_SELECT GPGPU */
    EMIT(0x7A000004u); EMIT(0x00100080u); EMIT(0); EMIT(0); EMIT(0); EMIT(0);
    EMIT(0x61010014u); EMIT(0x00000041u); EMIT(0); EMIT(0x00040000u); /* STATE_BASE_ADDRESS */
    EMIT((uint32_t)stateGgtt|0x41u); EMIT((uint32_t)(stateGgtt>>32));
    EMIT((uint32_t)stateGgtt|0x41u); EMIT((uint32_t)(stateGgtt>>32));
    EMIT((uint32_t)stateGgtt|0x41u); EMIT((uint32_t)(stateGgtt>>32));
    EMIT((uint32_t)stateGgtt|0x41u); EMIT((uint32_t)(stateGgtt>>32));
    EMIT(0xFFFFF001u); EMIT(0xFFFFF001u); EMIT(0xFFFFF001u); EMIT(0xFFFFF001u);
    EMIT(0x00000040u); EMIT(0); EMIT(0); EMIT(0x00000040u); EMIT(0); EMIT(0);
    EMIT(0x70000007u); EMIT(0); EMIT(0); EMIT((2u<<8)|((tpg? tpg:64u)<<16)); EMIT(0); EMIT(0x00020002u); EMIT(0); EMIT(0); EMIT(0); /* MEDIA_VFE_STATE */
    EMIT(0x7A000004u); EMIT(0x00100080u); EMIT(0); EMIT(0); EMIT(0); EMIT(0);
    EMIT(0x70010002u); EMIT(0); EMIT(64u); EMIT((uint32_t)(stateGgtt + 0x1000)); /* CURBE_LOAD */
    EMIT(0x70020002u); EMIT(0); EMIT(0x20u); EMIT((uint32_t)(stateGgtt + 0xF80)); /* IDD_LOAD */
    EMIT(0x7105000Du); EMIT(0); EMIT(0); EMIT(0); /* GPGPU_WALKER */
    EMIT((simdThreads?simdThreads:1u)-1u); EMIT(0); EMIT(0);
    EMIT((uint32_t)threadgroupsPerGrid.width ? (uint32_t)threadgroupsPerGrid.width : 1u); EMIT(0); EMIT(0);
    EMIT((uint32_t)threadgroupsPerGrid.height ? (uint32_t)threadgroupsPerGrid.height : 1u); EMIT(0);
    EMIT((uint32_t)threadgroupsPerGrid.depth ? (uint32_t)threadgroupsPerGrid.depth : 1u);
    EMIT(0xFFFFFFFFu); EMIT(0xFFFFFFFFu);
    EMIT(0x70040000u); EMIT(0); /* MEDIA_STATE_FLUSH */
    EMIT(0x7A000004u | (1u<<9)); EMIT((1u<<20)|(1u<<27)|(1u<<5)|(1u<<7)); EMIT(0); EMIT(0); EMIT(0); EMIT(0); /* DC flush */
    EMIT(0x69040000u); /* PIPELINE_SELECT 3D */
    EMIT(0x05000000u); /* BB_END */
    while ((n*4u)&63u) EMIT(0u);
    #undef EMIT

    char vErr[128]={0};
    bool valid = myintel_gpgpu_validate(c, n, vErr, sizeof(vErr));
    if (myintel_mtl_verbose())
        fprintf(stderr, "[MyIntelGPUMTLDriver] compute batch built: dw=%u valid=%d err=%s kernel=%uDW\n", n, (int)valid, vErr, kernelDW);
    if (!valid) return;

    /* 6.1.2 perf: the submit gate used to sit AFTER the batch slab allocation,
     * so the default validate-only mode still allocated+copied+flushed a whole
     * batch GEM every dispatch. Gate first; only allocate when submitting. */
    const char *submitEnvEarly = getenv("MYINTEL_COMPUTE_SUBMIT");
    if (!(submitEnvEarly && submitEnvEarly[0] == '1')) {
        if (myintel_mtl_verbose())
            fprintf(stderr, "[MyIntelGPUMTLDriver] compute dispatch: VALIDATED ONLY (set MYINTEL_COMPUTE_SUBMIT=1 to submit). stateGgtt=0x%llx outGpu=0x%llx\n",
                    (unsigned long long)stateGgtt, (unsigned long long)outGpu);
        return;
    }

    uint64_t batchHandle = 0, batchGgtt = 0, batchSubOff = 0; void *batchCpu = NULL;
    NSUInteger batchLen = ((n * 4u) + 4095u) & ~4095u;
    BOOL okAlloc = ((BOOL (*)(id,SEL,NSUInteger,uint64_t*,uint64_t*,void**,uint64_t*))objc_msgSend)(dev, allocSel, batchLen, &batchHandle, &batchGgtt, &batchCpu, &batchSubOff);
    if (!okAlloc || !batchCpu || !batchHandle) return;
    memcpy(batchCpu, c, n * 4u);
    myintel_clflush_range(batchCpu, n * 4u);

    /* Submit on the SAME GEM connection that owns stateHandle/outHandle/batchHandle.
     * Opening a second IOService connection fails sel-29 fBuffers ownership checks
     * (kIOReturnBadArgument), and IOServiceClose on the shared connection would kill
     * every slab mapping in this device. Kernel jumps to slabGgtt + batchSubOff
     * (sel 29 in[6], qword-aligned because slab sub-allocs are 4KB aligned). */
    io_connect_t conn = [dev gemConnectionForCommands];
    if (!conn) return;
    if (myintel_rcs0_faulted(conn)) {
        fprintf(stderr, "[MyIntelGPUMTLDriver] compute dispatch skipped: RCS0 faulted (fast-fail)\n");
        return;
    }
    uint64_t in[7] = { batchHandle, stateHandle, outHandle, 0, 0, 0, batchSubOff };
    uint64_t out[1] = {0}; uint32_t outCount = 1;
    kern_return_t kr = IOConnectCallScalarMethod(conn, 29 /* SubmitRawBatch */, in, 7, out, &outCount);
    if (myintel_mtl_verbose())
        fprintf(stderr, "[MyIntelGPUMTLDriver] compute dispatch submit kr=0x%x queued=%llu kernel=%luB tg=(%lu,%lu,%lu)\n",
                kr, outCount ? (unsigned long long)out[0] : 0ull, (unsigned long)kernel.length,
                (unsigned long)threadgroupsPerGrid.width, (unsigned long)threadgroupsPerGrid.height, (unsigned long)threadgroupsPerGrid.depth);
    (void)batchGgtt;
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    (void)indirectBuffer; (void)indirectBufferOffset; (void)threadsPerThreadgroup;
}
- (void)dispatchThreads:(MTLSize)threadsPerGrid threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    MTLSize tg = threadsPerThreadgroup;
    if (tg.width == 0) tg.width = 1;
    if (tg.height == 0) tg.height = 1;
    if (tg.depth == 0) tg.depth = 1;
    MTLSize groups = MTLSizeMake((threadsPerGrid.width + tg.width - 1) / tg.width,
                                 (threadsPerGrid.height + tg.height - 1) / tg.height,
                                 (threadsPerGrid.depth + tg.depth - 1) / tg.depth);
    [self dispatchThreadgroups:groups threadsPerThreadgroup:tg];
}
- (void)dispatchThreadsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset { (void)indirectBuffer; (void)indirectBufferOffset; }

- (void)updateFence:(id<MTLFence>)fence { [self bindFenceForUpdate:fence]; }
- (void)waitForFence:(id<MTLFence>)fence { [self waitOnFence:fence]; }
@end
#pragma clang diagnostic pop

#include <dlfcn.h>
#import <objc/runtime.h>

#if __has_feature(objc_arc)
#define MYINTEL_BRIDGE_ID(cf) ((__bridge id)(cf))
#else
#define MYINTEL_BRIDGE_ID(cf) ((id)(cf))
#endif

@protocol MyIntelCAMetalDrawableBridge <MTLDrawable>
- (id)texture;
- (id)layer;
@end
