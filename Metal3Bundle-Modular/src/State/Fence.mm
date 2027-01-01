// ============================================================================
// State/Fence.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================

/* =========================================================================
 *  MyIntelGPUMTLFence — real MTLFence for the Gen12 BCS backend.
 *
 *  The completion authority for this backend is the command-buffer path
 *  (-[MyIntelGPUMTLCommandBuffer waitUntilCompleted] shadow-compares against the
 *  kernel ring via selector 4) plus the kernel-side ring wait (selector 21).
 *  This fence carries its own state instead of pretending to be pre-signaled:
 *  it starts UNSIGNALED, -signal is the only thing that makes it ready, and
 *  -wait blocks until that happens. Encoders signal the fence they were handed
 *  by -updateFence:* at -endEncoding (that is their "submitted" boundary), so
 *  the update/wait pattern clients use across encoders resolves.
 *
 *  -wait is capped (2 s, matching the command-buffer completion budget) so a
 *  fence nobody ever signals cannot deadlock a caller such as WindowServer; the
 *  timeout is reported on stderr and leaves the fence unsignaled.
 * ========================================================================= */
@interface MyIntelGPUMTLFence : NSObject <MTLFence>
- (instancetype)initWithDevice:(id<MTLDevice>)device;
- (void)signal;
- (void)wait;
- (BOOL)isSignaled;
@end

@implementation MyIntelGPUMTLFence {
    id<MTLDevice> _device;
    NSString *_label;
    NSCondition *_cond;
    BOOL _signaled;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device {
    self = [super init];
    if (self) {
        _device = device;
        _label = @"MyIntelGPUMTLFence";
        _cond = [[NSCondition alloc] init];
        _signaled = NO;   // never born-ready
    }
    return self;
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (BOOL)isSignaled { return _signaled; }
- (void)signal {
    [_cond lock];
    _signaled = YES;
    [_cond broadcast];
    [_cond unlock];
}
- (void)wait {
    [_cond lock];
    if (!_signaled) {
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:2.0];
        while (!_signaled && [deadline timeIntervalSinceNow] > 0) [_cond waitUntilDate:deadline];
        if (!_signaled)
            fprintf(stderr, "[MyIntelGPUMTLFence] wait: no signal within 2 s (fence stays unsignaled)\n");
    }
    [_cond unlock];
}
MYINTEL_FORWARDING_METHODS()
@end

/* =========================================================================
 *  MyIntelGPUMTLFunction / MyIntelGPUMTLLibrary /
 *  MyIntelGPURenderPipelineState / MyIntelGPUComputePipelineState
 *
 *  Why these exist: the Gen12 hardware rasterizer is not bring-up complete on
 *  this device, so a faithful Gen12 pipeline cannot be built yet. What
 *  WindowServer actually needs in order to stop stalling is a NON-nil
 *  MTLRenderPipelineState with a nil NSError from
 *  -newRenderPipelineStateWithDescriptor: — the Code=3 "render pipelines are
 *  not implemented" path below used to return exactly that and stalled
 *  CARenderServer (fence timeouts, dropped frames). These classes close the
 *  contract gap: full macOS 15 MTL*PipelineState/MTLLibrary/MTLFunction
 *  protocol surface backed by safe defaults, performing NO GPU work.
 *
 *  Honesty note: these are pipeline objects, not pipelines. No draw call
 *  reaches hardware. Render/compute encoders are non-nil but encode nothing
 *  (see MyIntelGPUMTLEncoderBase); messaging them is safe, so Metal clients do
 *  not crash, but nothing they draw is rasterized. This unblocks the call path;
 *  it is NOT a working GPU renderer.
 * ========================================================================= */
