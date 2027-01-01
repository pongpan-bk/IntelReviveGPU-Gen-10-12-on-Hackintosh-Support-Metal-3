// ============================================================================
// Queue/CommandBufferCompletion.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
- (void)addScheduledHandler:(MTLCommandBufferHandler)block {
    if (block) [_scheduledHandlers addObject:block];
}
- (void)addCompletedHandler:(MTLCommandBufferHandler)block {
    if (!block) return;
    if (_status == MTLCommandBufferStatusCompleted || _status == MTLCommandBufferStatusError) {
        block(self); // already done
        return;
    }
    [_completedHandlers addObject:block];
}

- (void)waitUntilScheduled {
    for (int i = 0; i < 1000 && _status < MTLCommandBufferStatusScheduled; i++) usleep(10);
}

- (uint64_t)readGemQwordHandle:(uint64_t)handle offset:(uint64_t)off {
    io_connect_t conn = [_dev gemConnectionForCommands];
    if (!conn) return ~0ULL;
    uint64_t inS[2] = { handle, off };
    uint64_t out[1] = { 0 };
    uint32_t outCount = 1;
    if (IOConnectCallScalarMethod(conn, 4, inS, 2, out, &outCount) != KERN_SUCCESS) return ~0ULL;
    return out[0];
}

- (void)waitUntilCompleted {
    CATRACE("commandBuffer waitUntilCompleted\n");
    if (_status == MTLCommandBufferStatusCompleted || _status == MTLCommandBufferStatusError) {
        NSArray *comp = [_completedHandlers copy];
        [_completedHandlers removeAllObjects];
        for (void (^h)(id<MTLCommandBuffer>) in comp) h(self);
        return;
    }
    if (_status == MTLCommandBufferStatusNotEnqueued) {
        [self commit];
        return;
    }
    io_connect_t conn = [_dev gemConnectionForCommands];
    BOOL ok = (_bcsSubmittedBatches == 0);
    const BOOL timing = myintel_timing_enabled();
    const double tWait0 = myintel_sec_now();
    /* Bounded by TIME, not attempt count: a blit this driver can submit retires
     * in well under a millisecond, so 100 ms is already pathological. The
     * condition is the relative one from myintel_bcs_quiesced -- every batch we
     * queued after _bcsSnap must have retired its fence. */
    const double waitBudget = 0.100;
    for (int attempt = 0; !ok && conn; attempt++) {
        if (myintel_bcs_quiesced(conn, _bcsSnap, _bcsSubmittedBatches)) {
            ok = YES;
            break;
        }
        if (myintel_sec_now() - tWait0 > waitBudget) break;
        /* Adaptive backoff: tight spin-poll first (small blits retire in tens of
         * microseconds), then yield lightly. Keeps timeout safety. */
        if (attempt < 32) { __asm__ __volatile__("pause" ::: "memory"); }
        else usleep((unsigned)(attempt < 128 ? 2 : (attempt < 512 ? 10 : 25)));
    }
    if (timing) _tFenceWait += myintel_sec_now() - tWait0;
    _gpuEnd = myintel_sec_now();   /* the fence is satisfied (or timed out) here */
    if (getenv("MYINTEL_BCS_TRACE")) {
        uint64_t tel[7] = { 0 };
        uint32_t telCnt = 7;
        IOConnectCallScalarMethod(conn, 28, NULL, 0, tel, &telCnt);
        fprintf(stderr, "[bcs-trace] wait done ok=%d snap sub=%llu comp=%llu drained=%llu batches=%llu | post tel sub=%llu comp=%llu pend=%llu drained=%llu\n",
                (int)ok, (unsigned long long)_bcsSnap.sub, (unsigned long long)_bcsSnap.comp,
                (unsigned long long)_bcsSnap.drained, (unsigned long long)_bcsSubmittedBatches,
                (unsigned long long)tel[0], (unsigned long long)tel[1],
                (unsigned long long)tel[5], (unsigned long long)tel[6]);
    }
    double tOut0 = timing ? myintel_sec_now() : 0.0;
    if (ok) {
        for (MyIntelGPUMTLBlitCopyOp *op in _ops) {
            /* Flush GPU-written destination so CPU readback sees coherent data.
             * Skip only when there is no CPU-visible destination or the op did
             * not mark the destination as GPU-written/CPU-readable. */
            if (!op.dstContents || !op.dstNeedsFlush) continue;
            NSUInteger bpp = myintel_pixel_format_bytes([op.dstTexture pixelFormat]);
            const NSUInteger dstFlush = op.rectH > 1
                ? (NSUInteger)(op.rectH - 1) * op.dstPitch + (NSUInteger)op.rectW * bpp : op.size;
            myintel_clflush_range((char *)op.dstContents + op.dstOffset, dstFlush);
        }
    }
    if (timing) {
        _tSyncOut += myintel_sec_now() - tOut0;
        fprintf(stderr,
                "[mtl-timing] ops=%lu bcs_batches=%llu bytes=%lu map_syncIn=%.3f ms ioctl_submit=%.3f ms "
                "fence_wait=%.3f ms syncOut=%.3f ms gpu=%.3f ms %s\n",
                (unsigned long)[_ops count], (unsigned long long)_timedBatches,
                (unsigned long)_timedBytes, _tMapSyncIn * 1000.0, _tIoctlSubmit * 1000.0,
                _tFenceWait * 1000.0, _tSyncOut * 1000.0, (_gpuEnd - _gpuStart) * 1000.0,
                ok ? "OK" : "TIMEOUT");
    }
    _status = ok ? MTLCommandBufferStatusCompleted : MTLCommandBufferStatusError;
    if (ok && _bcsSubmittedBatches)
        __sync_sub_and_fetch(&gMyIntelInflightBcs, (int)_bcsSubmittedBatches);
    if (!ok) {
        _error = [NSError errorWithDomain:@"MyIntelGPU" code:-101
                                 userInfo:@{NSLocalizedDescriptionKey: @"BCS0 hardware fence completion timeout"}];
    }
    NSArray *comp = [_completedHandlers copy];
    [_completedHandlers removeAllObjects];
    for (void (^h)(id<MTLCommandBuffer>) in comp) h(self);
}
MYINTEL_FORWARDING_METHODS()
@end
