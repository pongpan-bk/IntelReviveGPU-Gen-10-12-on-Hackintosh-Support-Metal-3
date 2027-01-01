// ============================================================================
// Queue/CommandBuffer.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
@implementation MyIntelGPUMTLCommandBuffer {
    myintel_bcs_snap _bcsSnap;   /* BCS telemetry taken just before this buffer's first submit */
    uint64_t _bcsSubmittedBatches;
    MyIntelGPUMTLDevice *_dev;
    id<MTLCommandQueue> _queue;
    NSMutableArray<MyIntelGPUMTLBlitCopyOp *> *_ops;
    MTLCommandBufferStatus _status;
    NSError *_error;
    NSString *_label;
    BOOL _retainedReferences;
    MTLCommandBufferErrorOption _errorOptions;
    MyIntelGPUMTLBlitCommandEncoder *_blitEncoder;
    NSMutableArray<void (^)(id<MTLCommandBuffer>)> *_completedHandlers;
    NSMutableArray<void (^)(id<MTLCommandBuffer>)> *_scheduledHandlers;
    /* frame timing (see myintel_sec_now above) */
    CFTimeInterval _gpuStart, _gpuEnd;
    double _tMapSyncIn, _tIoctlSubmit, _tFenceWait, _tSyncOut;
    NSUInteger _timedBytes;
    uint64_t _timedBatches;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device queue:(id<MTLCommandQueue>)queue {
    self = [super init];
    if (self) {
        _dev = (MyIntelGPUMTLDevice *)device;
        _queue = queue;
        _ops = [NSMutableArray arrayWithCapacity:4];
        _status = MTLCommandBufferStatusNotEnqueued;
        _retainedReferences = YES;
        _errorOptions = MTLCommandBufferErrorOptionNone;
        _completedHandlers = [NSMutableArray array];
        _scheduledHandlers = [NSMutableArray array];
    }
    return self;
}
- (id<MTLDevice>)device { return _dev; }
- (id<MTLCommandQueue>)commandQueue { return _queue; }
- (MTLCommandBufferStatus)status { return _status; }
- (NSError *)error { return _error; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (BOOL)retainedReferences { return _retainedReferences; }
- (void)setRetainedReferences:(BOOL)v { _retainedReferences = v; }
- (MTLCommandBufferErrorOption)errorOptions { return _errorOptions; }
- (void)setErrorOptions:(MTLCommandBufferErrorOption)v { _errorOptions = v; }
- (CFTimeInterval)kernelStartTime { return 0; }
- (CFTimeInterval)kernelEndTime { return 0; }
- (CFTimeInterval)GPUStartTime { return _gpuStart; }
- (CFTimeInterval)GPUEndTime { return _gpuEnd; }
- (id<MTLLogContainer>)logs { return nil; }
- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d { (void)d; return nil; }

/* Present path. A CAMetalDrawable's storage is the IOSurface the compositor
 * already reads; the BCS path (selector 25) copies GEM buffers and cannot
 * retarget a drawable's storage, so a GEM round-trip would be a copy into
 * memory nothing reads. The honest action for our IOSurface/CPU-backed texture
 * is to write back this task's dirty cache lines so the compositor's own
 * mapping observes what -replaceRegion: wrote. Anything else stays a no-op. */
- (void)myintel_presentDrawable:(id)drawable {
    if (!drawable) return;
    [self addScheduledHandler:^(id<MTLCommandBuffer> _Nonnull cb) {
        (void)cb;
        id texture = nil;
        if ([drawable respondsToSelector:@selector(texture)])
            texture = [(id<MyIntelCAMetalDrawableBridge>)drawable texture];
        MyIntelGPUMTLTexture *mt = [texture isKindOfClass:[MyIntelGPUMTLTexture class]]
                                       ? (MyIntelGPUMTLTexture *)texture
                                       : nil;
        /* Readback/sync only when encoder actually targeted this texture or CPU
         * wrote it. Skips full-surface clflush + CGImage readback on idle frames. */
        BOOL targeted = mt && ([mt myintelGPUTargeted] || [mt myintelCPUTouched]);
        /* Dirty-tracked IOSurface sync before present:
         * - separate backing buffer (RGBA16Float shadow) written by CPU/SW or BCS => sync.
         * - direct IOSurface-backed BGRA8/RGBX8 (BCS/CPU wrote IOSurface memory) => no memcpy. */
        if (mt && [mt iosurface] && [mt myintelNeedsIOSurfaceSync])
            myintel_sync_texture_to_iosurface(mt);
        if (targeted) [mt flushCPUCache];
        if (mt) {
            [mt myintelSetGPUTargeted:NO];
            [mt myintelSetCPUTouched:NO];
        }
        if ([drawable respondsToSelector:@selector(present)]) {
            [(id<MTLDrawable>)drawable present];
        }
        const char *prog = getprogname();
        BOOL isWS = (prog && strcmp(prog, "WindowServer") == 0);
        if (targeted && !isWS && mt && !getenv("MYINTEL_NO_CALAYER_BRIDGE") &&
            [drawable respondsToSelector:@selector(layer)]) {
            id hostLayer = [(id<MyIntelCAMetalDrawableBridge>)drawable layer];
            IOSurfaceRef iosurf = [mt iosurface];
            if (hostLayer && iosurf) {
                // Zero-Copy: texture มี IOSurface backing อยู่แล้ว -> ส่งตรง layer.contents
                void (^presentBlock)(void) = ^{
                    Class catCls = NSClassFromString(@"CATransaction");
                    Class calCls = NSClassFromString(@"CALayer");
                    if (catCls && calCls) {
                        [(id<MyIntelCATransactionBridge>)catCls begin];
                        [(id<MyIntelCATransactionBridge>)catCls setDisableActions:YES];
                        id bridge = objc_getAssociatedObject(hostLayer, kMyIntelCALayerBridgeKey);
                        if (!bridge) {
                            bridge = [(id<MyIntelCALayerBridge>)calCls layer];
                            [(id<MyIntelCALayerBridge>)hostLayer addSublayer:bridge];
                            objc_setAssociatedObject(hostLayer, kMyIntelCALayerBridgeKey,
                                                     bridge, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                        }
                        [(id<MyIntelCALayerBridge>)bridge setFrame:[(id<MyIntelCALayerBridge>)hostLayer bounds]];
                        [(id<MyIntelCALayerBridge>)bridge setContents:(__bridge id)iosurf];
                        [(id<MyIntelCATransactionBridge>)catCls commit];
                        [(id<MyIntelCATransactionBridge>)catCls flush];
                    }
                };
                if ([NSThread isMainThread]) presentBlock();
                else dispatch_async(dispatch_get_main_queue(), presentBlock);
            } else if (hostLayer) {
                // Fallback: texture ไม่มี IOSurface -> สร้าง CGImage แบบเดิม
                void *cgImg = myintel_create_cgimage_from_texture(mt);
                if (cgImg) {
                    void (^presentBlock)(void) = ^{
                        Class catCls = NSClassFromString(@"CATransaction");
                        Class calCls = NSClassFromString(@"CALayer");
                        if (catCls && calCls) {
                            [(id<MyIntelCATransactionBridge>)catCls begin];
                            [(id<MyIntelCATransactionBridge>)catCls setDisableActions:YES];
                            id bridge = objc_getAssociatedObject(hostLayer, kMyIntelCALayerBridgeKey);
                            if (!bridge) {
                                bridge = [(id<MyIntelCALayerBridge>)calCls layer];
                                [(id<MyIntelCALayerBridge>)hostLayer addSublayer:bridge];
                                objc_setAssociatedObject(hostLayer, kMyIntelCALayerBridgeKey,
                                                         bridge, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                            }
                            [(id<MyIntelCALayerBridge>)bridge setFrame:[(id<MyIntelCALayerBridge>)hostLayer bounds]];
                            [(id<MyIntelCALayerBridge>)bridge setContents:MYINTEL_BRIDGE_ID(cgImg)];
                            [(id<MyIntelCATransactionBridge>)catCls commit];
                            [(id<MyIntelCATransactionBridge>)catCls flush];
                        }
                        myintel_release_cgimage(cgImg);
                    };
                    if ([NSThread isMainThread]) presentBlock();
                    else dispatch_async(dispatch_get_main_queue(), presentBlock);
                }
            }
        }
    }];
}
- (void)presentDrawable:(id)drawable { CATRACE("presentDrawable\n"); [self myintel_presentDrawable:drawable]; }
- (void)presentDrawable:(id)drawable atTime:(CFTimeInterval)atTime { (void)atTime; [self myintel_presentDrawable:drawable]; }
- (void)presentDrawable:(id)drawable afterMinimumDuration:(CFTimeInterval)duration { (void)duration; [self myintel_presentDrawable:drawable]; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value { (void)event; (void)value; }
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value { (void)event; (void)value; }
- (void)useResidencySet:(id<MTLResidencySet>)residencySet { (void)residencySet; }
- (void)useResidencySets:(const id<MTLResidencySet> _Nonnull[_Nonnull])residencySets { (void)residencySets; }
- (void)useResidencySets:(const id<MTLResidencySet> _Nonnull[_Nonnull])residencySets count:(NSUInteger)count {
    (void)residencySets; (void)count;  // no residency-management path on this device
}
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)renderPassDescriptor {
    CATRACE("renderCommandEncoderWithDescriptor\n");
    MyIntelGPUMTLRenderCommandEncoder *encoder =
        [[MyIntelGPUMTLRenderCommandEncoder alloc] initWithCommandBuffer:self device:_dev];
    [encoder myintelSetRenderPassDescriptor:renderPassDescriptor];
    return encoder;
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)computePassDescriptor {
    (void)computePassDescriptor;
    return [[MyIntelGPUMTLComputeCommandEncoder alloc] initWithCommandBuffer:self device:_dev];
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    return [[MyIntelGPUMTLComputeCommandEncoder alloc] initWithCommandBuffer:self device:_dev];
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)dispatchType {
    (void)dispatchType;  // serial dispatch is the only backend we have
    return [self computeCommandEncoder];
}
- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoder { return nil; }
- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoderWithDescriptor:(MTLAccelerationStructurePassDescriptor *)descriptor { (void)descriptor; return nil; }
- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoder { return nil; }
- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoderWithDescriptor:(MTLResourceStatePassDescriptor *)descriptor { (void)descriptor; return nil; }

- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)blitPassDescriptor { (void)blitPassDescriptor; return [self blitCommandEncoder]; }

- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    CATRACE("blitCommandEncoder\n");
    if (!_blitEncoder) {
        _blitEncoder = [[MyIntelGPUMTLBlitCommandEncoder alloc] initWithCommandBuffer:self device:_dev opsArray:_ops];
    }
    return _blitEncoder;
}

- (void)enqueue {
    if (_status == MTLCommandBufferStatusNotEnqueued) _status = MTLCommandBufferStatusEnqueued;
}

- (void)addOp:(MyIntelGPUMTLBlitCopyOp *)op {
    if (op) [_ops addObject:op];
}

/* Metal SPI: QuartzCore commits through -commitAndWaitUntilSubmitted, not
 * -commit. Forwarding it as a no-op (the old behaviour) silently discarded the
 * encoder's queued BCS ops, so no pixels ever reached the surface even though
 * the draw was fully encoded. */
- (void)commitAndWaitUntilSubmitted {
    CATRACE("commandBuffer commitAndWaitUntilSubmitted\n");
    [self commit];
}

/* Asked by QuartzCore while wrapping the command buffer; this device has no
 * protection-options concept, so the neutral value is the honest answer. */
- (uint64_t)protectionOptions { return 0; }
- (void)setProtectionOptions:(uint64_t)options { (void)options; }

