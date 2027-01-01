// ============================================================================
// Queue/CommandStack.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// MODULE: MTLCommandQueue stack owner (command-buffer factory, priority/QoS
//         SPI). CommandBuffer state/commit/completion is in CommandBuffer.mm,
//         CommandBufferCommit.mm and CommandBufferCompletion.mm; encoders are
//         BlitEncoder.mm, RenderEncoder.mm + RenderDraw3D_p1/p2 +
//         RenderEncoderTail.mm, ComputeEncoder.mm and EncoderBase.mm.
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================

@implementation MyIntelGPUMTLCommandQueue {
    id<MTLDevice> _device;
    NSString *_label;
    NSUInteger _maxCommandBufferCount;
    id<MTLLogState> _logState;
    /* MTLCommandQueueSPI knobs. Nothing here changes the submission path: the
     * queue is synchronous, priority is advisory and the HW scheduler is ours. */
    uint32_t _submissionQueue;
    uint32_t _completionQueue;
    uint32_t _gpuPriority;
    uint32_t _backgroundGPUPriority;
    int _backgroundTrackingPID;
    BOOL _executionEnabled;
    BOOL _skipRender;
    BOOL _profilingEnabled;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device {
    self = [super init];
    if (self) {
        _device = device;
        _maxCommandBufferCount = 64;
    }
    return self;
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (NSUInteger)maxCommandBufferCount { return _maxCommandBufferCount; }
- (void)setMaxCommandBufferCount:(NSUInteger)v { _maxCommandBufferCount = v; }
- (id<MTLLogState>)logState { return _logState; }
- (void)setLogState:(id<MTLLogState>)v { _logState = v; }

/* ── MTLCommandQueueSPI ─────────────────────────────────────────────────────
 * Real storage-backed answers instead of a forwarded no-op. Priorities are
 * advisory (the GPU scheduler is ours), the submission/completion queue ids are
 * pure bookkeeping, and execution control is honest about being synchronous. */
- (void)setSubmissionQueue:(uint32_t)queue { _submissionQueue = queue; }
- (uint32_t)submissionQueue { return _submissionQueue; }
- (void)setCompletionQueue:(uint32_t)queue { _completionQueue = queue; }
- (uint32_t)completionQueue { return _completionQueue; }
- (void)setGPUPriority:(uint32_t)priority { _gpuPriority = priority; }
- (void)setGPUPriority:(uint32_t)priority offset:(uint16_t)offset { (void)offset; _gpuPriority = priority; }
- (uint32_t)GPUPriority { return _gpuPriority; }
- (uint32_t)getGPUPriority { return _gpuPriority; }
- (void)setBackgroundGPUPriority:(uint32_t)priority { _backgroundGPUPriority = priority; }
- (void)setBackgroundGPUPriority:(uint32_t)priority offset:(uint16_t)offset {
    (void)offset;
    _backgroundGPUPriority = priority;
}
- (uint32_t)backgroundGPUPriority { return _backgroundGPUPriority; }
- (uint32_t)getBackgroundGPUPriority { return _backgroundGPUPriority; }
- (uint32_t)qosLevel { return 0; } /* unspecified: inherit the caller's QoS */
- (void)setBackgroundTrackingPID:(int)pid { _backgroundTrackingPID = pid; }
- (int)backgroundTrackingPID { return _backgroundTrackingPID; }
- (BOOL)executionEnabled { return _executionEnabled; }
- (void)setExecutionEnabled:(BOOL)enabled { _executionEnabled = enabled; }
- (BOOL)skipRender { return _skipRender; }
- (void)setSkipRender:(BOOL)skip { _skipRender = skip; }
- (BOOL)isProfilingEnabled { return _profilingEnabled; }
- (void)setProfilingEnabled:(BOOL)enabled { _profilingEnabled = enabled; }
- (BOOL)isOpenGLQueue { return NO; }
- (BOOL)commitsWithQoS { return NO; }
- (void)disableCrossQueueHazardTracking {}
- (void)commitQueue {}
- (void)commitSynchronously {}
- (void)finish {}
- (void)commitAndWaitUntilSubmitted { /* every command buffer is synchronous here */ }
- (id<MTLCommandBuffer>)commandBuffer { CATRACE("queue commandBuffer\n"); return [[MyIntelGPUMTLCommandBuffer alloc] initWithDevice:_device queue:self]; }
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor { (void)descriptor; return [self commandBuffer]; }
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences { return [self commandBuffer]; }
- (void)insertDebugCaptureBoundary {}
- (void)addResidencySet:(id<MTLResidencySet>)residencySet { (void)residencySet; }
- (void)addResidencySets:(const id<MTLResidencySet> _Nonnull[_Nonnull])residencySets { (void)residencySets; }
- (void)addResidencySets:(const id<MTLResidencySet> _Nonnull[_Nonnull])residencySets count:(NSUInteger)count {
    (void)residencySets; (void)count;
}
- (void)removeResidencySet:(id<MTLResidencySet>)residencySet { (void)residencySet; }
- (void)removeResidencySets:(const id<MTLResidencySet> _Nonnull[_Nonnull])residencySets { (void)residencySets; }
- (void)removeResidencySets:(const id<MTLResidencySet> _Nonnull[_Nonnull])residencySets count:(NSUInteger)count {
    (void)residencySets; (void)count;
}
MYINTEL_FORWARDING_METHODS()
@end
