// ============================================================================
// Queue/CommandBufferCommit.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
- (void)commit {
    CATRACE("commandBuffer commit\n");
    if (_status != MTLCommandBufferStatusNotEnqueued && _status != MTLCommandBufferStatusEnqueued) return;
    _status = MTLCommandBufferStatusCommitted;
    _bcsSnap = (myintel_bcs_snap){ 0, 0, 0, 0, NO };
    _bcsSubmittedBatches = 0;
    const BOOL traceCommit = getenv("MYINTEL_BCS_TRACE") != NULL;
    if (traceCommit) {
        NSUInteger nFill = 0, nCopy = 0;
        for (MyIntelGPUMTLBlitCopyOp *o in _ops) { if (o.isFill) nFill++; else nCopy++; }
        fprintf(stderr, "[bcs-trace] commit ops=%lu fill=%lu copy=%lu\n",
                (unsigned long)[_ops count], (unsigned long)nFill, (unsigned long)nCopy);
    }
    if ([_ops count] == 0) {
        _status = MTLCommandBufferStatusCompleted;
    } else {
        io_connect_t conn = [_dev gemConnectionForCommands];
        if (!conn) {
            _status = MTLCommandBufferStatusError;
            _error = [NSError errorWithDomain:@"MyIntelGPU" code:-100
                                     userInfo:@{NSLocalizedDescriptionKey: @"GEM connection unavailable"}];
        } else {
            _gpuStart = myintel_sec_now();
            /* Snapshot BEFORE the first submit: the wait in -waitUntilCompleted
             * is relative to this point (see myintel_bcs_quiesced). */
            _bcsSnap = myintel_bcs_snapshot(conn);
            const BOOL timing = myintel_timing_enabled();
            /* Tracks blits queued since the last drain, so a deferred CPU fill
             * waits exactly once instead of after every queued op. */
            BOOL bcsPending = NO;

            /* Backpressure-only counter: drain every 6 submitted batches to free
             * BCS slots, then reset. Distinct from _bcsSubmittedBatches (total,
             * used by waitUntilCompleted fence target). Oracle ember sign-off. */
            NSUInteger sinceDrain = 0;
            MyIntelWSSubmitLock();
            for (MyIntelGPUMTLBlitCopyOp *op in _ops) {
                if (op.isNarrowFill) {
                    /* Rect narrower than a row: the fill ABI is a byte range, so
                     * the blitter draws it as one rect copy from a solid-colour
                     * scratch surface that the BCS fills first (same ring, in
                     * draw order -- the copy reads the filled scratch, and no CPU
                     * write can race the blitter). The CPU writes the target only
                     * when the hardware call itself fails. */
                    BOOL drewHw = NO;
                    MyIntelGPUMTLTexture *dstTex = (MyIntelGPUMTLTexture *)op.dstTexture;
                    NSUInteger bpp = myintel_pixel_format_bytes(dstTex.pixelFormat);
                    const BOOL shadow16nf = ([dstTex iosurface] && dstTex.pixelFormat == MTLPixelFormatRGBA16Float);
                    const NSUInteger storeBpp = shadow16nf ? 4u : bpp;
                    const NSUInteger rectBytes = (NSUInteger)op.rectW * (NSUInteger)op.rectH * storeBpp;
                    const uint32_t dy = op.dstPitch ? (uint32_t)(op.dstOffset / op.dstPitch) : 0;
                    const uint32_t dx = (op.dstPitch && storeBpp) ? (uint32_t)((op.dstOffset % op.dstPitch) / storeBpp) : 0;
                    if (op.dstHandle && op.dstPitch && rectBytes && (op.dstOffset % storeBpp) == 0 &&
                        (dx + op.rectW) * storeBpp <= op.dstPitch &&
                        (uint64_t)(dy + op.rectH) * op.dstPitch <= (uint64_t)op.dstLength) {
                        BOOL fresh = NO;
                        id<MTLBuffer> scratch = myintel_narrow_scratch(_dev, conn, rectBytes, &fresh);
                        if (scratch) {
                            const uint64_t sh = [(MyIntelGPUMTLBuffer *)scratch gemHandle];
                            BOOL scratchReady = YES;
                            if (fresh || !sNarrowScratchHasColor || sNarrowScratchColor != op.fillDword ||
                                sNarrowScratchFilled < rectBytes) {
                                NSUInteger rem = rectBytes & ~(NSUInteger)3u, off = 0;
                                scratchReady = NO;
                                while (rem) {
                                    const NSUInteger chunk = MIN(rem, (NSUInteger)0x100000u);
                                    uint64_t inF[4] = { sh, (uint64_t)off, (uint64_t)chunk,
                                                        (uint64_t)op.fillDword };
                                    uint64_t outF[1] = { 0 };
                                    uint32_t outCntF = 1;
                                    double tIoctl = timing ? myintel_sec_now() : 0.0;
                                    kern_return_t fkr = IOConnectCallScalarMethod(conn, 26, inF, 4, outF, &outCntF);
                                    if (timing) _tIoctlSubmit += myintel_sec_now() - tIoctl;
                                    _timedBatches++;
                                    /* Pool exhausted (8 BCS slots leased): drain once,
                                     * abandon the scratch-fill sequence and fall through to
                                     * the emergency CPU destination fill. Do NOT CPU-fill the
                                     * scratch (a previous ring-ordered copy may still be
                                     * reading it; only the HW fence wait proves retirement)
                                     * and do NOT re-submit (each re-submit leases another
                                     * slot). Matches oracle ember sign-off. */
                                    if (fkr == kIOReturnBusy || fkr == kIOReturnNoMemory) {
                                        myintel_drain_bcs_1to1(conn);
                                        bcsPending = NO;
                                        sinceDrain = 0;
                                        if (myintel_mtl_verbose())
                                            fprintf(stderr, "[MyIntelGPUMTLDriver] narrow-fill scratch fill pool full kr=0x%x -> CPU dst fallback\n",
                                                    fkr);
                                        break; /* scratchReady stays NO -> CPU dst fill below */
                                    }
                                    if (fkr != KERN_SUCCESS || (outCntF >= 1 && outF[0] != 1)) {
                                        if (myintel_mtl_verbose())
                                            fprintf(stderr, "[MyIntelGPUMTLDriver] narrow-fill scratch fill failed kr=0x%x out=%llu -> CPU\n",
                                                fkr, (unsigned long long)(outCntF >= 1 ? outF[0] : ~0ULL));
                                        break;
                                    }
                                    _bcsSubmittedBatches++;
                                    sinceDrain++;
                                    bcsPending = YES;
                                    off += chunk;
                                    rem -= chunk;
                                    if (!rem) scratchReady = YES;
                                }
                                if (scratchReady) {
                                    sNarrowScratchHasColor = YES;
                                    sNarrowScratchColor = op.fillDword;
                                    sNarrowScratchFilled = rectBytes;
                                } else {
                                    /* Partly rewritten: no cached colour claim is safe any more. */
                                    sNarrowScratchHasColor = NO;
                                    sNarrowScratchFilled = 0;
                                }
                            }
                            /* Kernel sel-25 addresses dst at slabGgtt + dstY*dstPitch + dstX*4:
                             * fold dstSubOff into B_dst then decompose into hwDX/hwDY so slab
                             * sub-allocations land on the exact bytes the CPU mapping names. */
                            uint64_t nfB = op.dstSubOff + (uint64_t)op.dstOffset;
                            uint64_t nfDX = op.dstPitch ? (nfB % (uint64_t)op.dstPitch) / 4u : 0;
                            uint64_t nfDY = op.dstPitch ? nfB / (uint64_t)op.dstPitch : 0;
                            uint64_t nfSlab = op.dstSubOff ? [_dev myintelGemSlabSizeForHandle:op.dstHandle] : 0;
                            const BOOL nfHwOk = (op.dstPitch && op.dstPitch <= 0xFFFFu) &&
                                op.rectW && op.rectW <= 0x3FFFu && op.rectH && op.rectH <= 0x7FFFu &&
                                ((nfB & 3u) == 0) && (nfDX + op.rectW) <= (op.dstPitch >> 2) &&
                                (nfDX + op.rectW <= 0x7FFFu) && (nfDY + op.rectH <= 0x7FFFu) &&
                                (!op.dstSubOff || (nfSlab && (nfDY + op.rectH) * (uint64_t)op.dstPitch <= nfSlab));
                            NSUInteger bpp = myintel_pixel_format_bytes(((MyIntelGPUMTLTexture *)op.dstTexture).pixelFormat);
                            /* Allow HW narrow-fill only for truly 4bpp-safe formats (BGRA8, RGBA8, etc.).
                             * Other formats (1bpp, 2bpp, 8bpp) must use safe CPU path. */
                            BOOL nf4bppSafe = (bpp == 4) && (op.dstPitch % 64u == 0);
                            if (scratchReady && nfHwOk && nf4bppSafe && (op.dstOffset == (NSUInteger)op.rectDY*op.dstPitch + (NSUInteger)op.rectDX*bpp) && ((op.dstPitch&63u) == 0)) {
                                /* src pitch = width*4: the scratch is exactly one rect wide. */
                                uint64_t inS[10] = { sh, op.dstHandle, 0, 0,
                                                     nfDX, nfDY,
                                                     (uint64_t)op.rectW, (uint64_t)op.rectH,
                                                     (uint64_t)op.dstPitch, (uint64_t)op.rectW * bpp };
                                uint64_t out[1] = { 0 };
                                uint32_t outCount = 1;
                                double tIoctlC = timing ? myintel_sec_now() : 0.0;
                                kern_return_t kr = IOConnectCallScalarMethod(conn, 25, inS, 10, out, &outCount);
                                if (timing) _tIoctlSubmit += myintel_sec_now() - tIoctlC;
                                _timedBatches++;
                                if (kr == kIOReturnBusy || kr == kIOReturnNoMemory) {
                                    /* Pool full / busy: drain once, then fall through to the
                                     * CPU destination fill. Do NOT copy scratch on the CPU
                                     * (fill op has no srcContents/srcPitch) and do NOT
                                     * re-submit. Scratch colour cache stays valid: the copy
                                     * never submitted, earlier HW fills remain ring-ordered. */
                                    myintel_drain_bcs_1to1(conn);
                                    bcsPending = NO;
                                    sinceDrain = 0;
                                    if (myintel_mtl_verbose())
                                        fprintf(stderr, "[MyIntelGPUMTLDriver] narrow-fill rect copy pool full kr=0x%x -> CPU dst fallback\n",
                                            kr);
                                    /* drewHw stays NO */
                                } else if (kr == KERN_SUCCESS && (outCount < 1 || out[0] == 1)) {
                                    _bcsSubmittedBatches++;
                                    sinceDrain++;
                                    bcsPending = YES;
                                    drewHw = YES;
                                } else {
                                    if (myintel_mtl_verbose())
                                        fprintf(stderr, "[MyIntelGPUMTLDriver] narrow-fill rect copy failed kr=0x%x out=%llu -> CPU\n",
                                            kr, (unsigned long long)(outCount >= 1 ? out[0] : ~0ULL));
                                }
                            }
                        }
                    }
                    if (drewHw) {
                        if (sinceDrain >= 6) { myintel_drain_bcs_spins(conn, 50); bcsPending = NO; sinceDrain = 0; }
                        continue;
                    }
                    /* Emergency CPU path: executed here, not while encoding, so
                     * the writes land in draw order -- drain queued blits first. */
                    if (bcsPending) { myintel_drain_bcs_spins(conn, 50); bcsPending = NO; sinceDrain = 0; }
                    MyIntelGPUMTLTexture *dt = (MyIntelGPUMTLTexture *)op.dstTexture;
                    NSUInteger stride = 0;
                    uint8_t *wbase = dt ? [dt lockedBaseAddress:YES stride:&stride] : NULL;
                    if (wbase) {
                        const NSUInteger bpp = myintel_pixel_format_bytes(dt.pixelFormat);
                        const BOOL shadow16nf = ([dt iosurface] && dt.pixelFormat == MTLPixelFormatRGBA16Float);
                        const NSUInteger storeBpp = shadow16nf ? 4u : bpp;
                        const uint32_t d = op.fillDword;
                        for (uint32_t y = 0; y < op.rectH; y++) {
                            uint8_t *row = wbase + (NSUInteger)(op.rectDY + y) * stride +
                                          (NSUInteger)op.rectDX * storeBpp;
                            if (storeBpp == 1) {
                                /* 1bpp (A8/R8): write exactly 1 byte per pixel (no 4-byte overflow). */
                                uint8_t v = (dt.pixelFormat == MTLPixelFormatA8Unorm)
                                    ? (uint8_t)((d >> 24) & 0xFF)   /* A */
                                    : (uint8_t)((d >> 16) & 0xFF);  /* R from BGRA */
                                memset(row, v, (NSUInteger)op.rectW);
                            } else if (storeBpp == 8) {
                                /* RGBA16Float (non-shadow): 4 half-floats (8 bytes) per pixel. */
                                const uint8_t bb = (uint8_t)(d & 0xFF);
                                const uint8_t gg = (uint8_t)((d >> 8) & 0xFF);
                                const uint8_t rr = (uint8_t)((d >> 16) & 0xFF);
                                const uint8_t aa = (uint8_t)((d >> 24) & 0xFF);
                                uint16_t hpx[4];
                                hpx[0] = myintel_f32_to_f16((float)rr / 255.0f);
                                hpx[1] = myintel_f32_to_f16((float)gg / 255.0f);
                                hpx[2] = myintel_f32_to_f16((float)bb / 255.0f);
                                hpx[3] = myintel_f32_to_f16((float)aa / 255.0f);
                                for (uint32_t x = 0; x < op.rectW; x++)
                                    memcpy(row + (NSUInteger)x * 8u, hpx, 8u);
                            } else {
                                /* 2/4 bpp (and RGhA shadow=BGRA8): replicate little-endian bytes. */
                                for (uint32_t x = 0; x < op.rectW; x++)
                                    memcpy(row + (NSUInteger)x * storeBpp, &d, storeBpp);
                            }
                        }
                        myintel_clflush_range(wbase + (NSUInteger)op.rectDY * stride +
                                                  (NSUInteger)op.rectDX * storeBpp,
                                              (NSUInteger)op.rectH * stride);
                        [dt unlockBaseAddress];
                    }
                    continue;
                }
                /* A rect spans height rows of pitch stride, so the touched extent
                 * is (h-1)*pitch + w*bpp, not w*h*bpp (which would run past the last
                 * row and can leave the allocation on large rects). */
                NSUInteger bpp = myintel_pixel_format_bytes(((MyIntelGPUMTLTexture *)op.dstTexture).pixelFormat);
                const NSUInteger srcFlush = op.rectH > 1
                    ? (NSUInteger)(op.rectH - 1) * op.srcPitch + (NSUInteger)op.rectW * bpp : op.size;
                const NSUInteger dstFlush = op.rectH > 1
                    ? (NSUInteger)(op.rectH - 1) * op.dstPitch + (NSUInteger)op.rectW * bpp : op.size;
                double tPre = timing ? myintel_sec_now() : 0.0;
                if (!op.isFill && op.srcContents && op.srcNeedsFlush)
                    myintel_clflush_range((char *)op.srcContents + op.srcOffset, srcFlush);
                if (op.dstContents && op.dstNeedsFlush)
                    myintel_clflush_range((char *)op.dstContents + op.dstOffset, dstFlush);
                if (timing) {
                    const double tFlush = myintel_sec_now() - tPre;
                    _tMapSyncIn += tFlush;
                    _timedBytes += op.size;
                    if (tFlush > 0.001)
                        fprintf(stderr, "[mtl-flush] fill=%d src=%d dst=%d srcLen=%lu dstLen=%lu took=%.3f ms flopt=%d\n",
                                (int)op.isFill, (int)op.srcNeedsFlush, (int)op.dstNeedsFlush,
                                (unsigned long)srcFlush, (unsigned long)dstFlush, tFlush * 1000.0,
                                myintel_has_clflushopt());
                }

                if (op.isFill) {
                    /* Stage G1: a CPU-backed fallback buffer has no GEM
                     * handle — fill the same DRAM on the CPU instead of
                     * submitting handle 0 to the kernel. */
                    if (!op.dstHandle) {
                        uint8_t *p = op.dstContents ? (uint8_t *)op.dstContents + op.dstOffset : NULL;
                        if (p) {
                            if (op.hasFillDword) {
                                const uint32_t d = op.fillDword;
                                /* Use dword fills only for 4bpp formats; otherwise use byte-aligned fill. */
                                if (bpp == 4) {
                                    for (NSUInteger i = 0; i < op.size; i += 4u) memcpy(p + i, &d, 4);
                                } else {
                                    memset(p, op.fillValue, op.size);
                                }
                            } else {
                                memset(p, op.fillValue, op.size);
                            }
                            myintel_clflush_range(p, op.size);
                        }
                        continue;
                    }
                    uint64_t color = op.hasFillDword ? (uint64_t)op.fillDword
                                                     : (uint64_t)(op.fillValue * 0x01010101u);
                    NSUInteger rem = op.size & ~(NSUInteger)3u;
                    NSUInteger curOff = op.dstOffset;
                    const uint64_t dstSlabSz = op.dstSubOff ? [_dev myintelGemSlabSizeForHandle:op.dstHandle] : 0;
                    BOOL fillOk = YES;
                    while (rem > 0) {
                        /* The kernel's submitBcsColorFill walks a request in
                         * 16 KB BLTs inside ONE batch and fences only the last
                         * one (emitBcsColorFill gets endBatch=false for the
                         * middle chunks), so a request may cover the kernel's
                         * full 1 MiB limit. Splitting at 16 KB here (the old
                         * behaviour, from when the kernel ended the batch on
                         * every unfenced chunk) cost one submit plus one drain
                         * per chunk: 512 round trips for a single 1080p fill. */
                        NSUInteger chunk = (rem > 0x100000u) ? 0x100000u : rem;
                        /* sel 26 writes dst->ggttOffset + offset (offset from start of
                         * the GEM object, i.e. slab base when slab-backed). */
                        uint64_t hwFillOff = op.dstSubOff + (uint64_t)curOff;
                        const BOOL hwFillInBounds = (!op.dstSubOff) ||
                            (dstSlabSz && hwFillOff <= dstSlabSz && (uint64_t)chunk <= dstSlabSz - hwFillOff);
                        if (!hwFillInBounds) {
                            uint8_t *p = op.dstContents ? (uint8_t *)op.dstContents + curOff : NULL;
                            if (!p) { fillOk = NO; break; }
                            if (op.hasFillDword) {
                                const uint32_t d = op.fillDword;
                                /* Use dword fills only for 4bpp formats; otherwise use byte-aligned fill. */
                                if (bpp == 4) {
                                    for (NSUInteger i = 0; i < chunk; i += 4u) memcpy(p + i, &d, 4);
                                } else {
                                    memset(p, op.fillValue, chunk);
                                }
                            } else {
                                memset(p, op.fillValue, chunk);
                            }
                            myintel_clflush_range(p, chunk);
                            curOff += chunk;
                            rem -= chunk;
                            continue;
                        }
                        uint64_t inF[4] = { op.dstHandle, hwFillOff, (uint64_t)chunk, color };
                        uint64_t outF[1] = { 0 };
                        uint32_t outCountF = 1;
                        uint64_t telF[7] = { 0 }; uint32_t telFC = 7;
                        if (traceCommit) IOConnectCallScalarMethod(conn, 28, NULL, 0, telF, &telFC);
                        double tIoctl = timing ? myintel_sec_now() : 0.0;
                        kern_return_t kr = IOConnectCallScalarMethod(conn, 26, inF, 4, outF, &outCountF);
                        if (timing) _tIoctlSubmit += myintel_sec_now() - tIoctl;
                        _timedBatches++;
                        if (traceCommit)
                            fprintf(stderr, "[bcs-trace] fill off=%llu len=%llu -> kr=0x%x out=%llu | pre tel sub=%llu comp=%llu pend=%llu drained=%llu\n",
                                    (unsigned long long)curOff, (unsigned long long)chunk, kr,
                                    (unsigned long long)outF[0],
                                    (unsigned long long)telF[0], (unsigned long long)telF[1],
                                    (unsigned long long)telF[5], (unsigned long long)telF[6]);
                        /* Pool exhausted (Busy/NoMemory = the 8 BCS slots are
                         * all leased). Drain ONCE and never re-submit: every
                         * re-submit leases yet another slot, and that
                         * amplification is what latched the ring forever
                         * ([bcs-stuck] IPEHR=MI_FLUSH_DW, ESR=0). The bytes are
                         * the same DRAM the blitter would have written, so the
                         * chunk completes on the CPU instead. */
                        if (kr == kIOReturnBusy || kr == kIOReturnNoMemory) {
                            myintel_drain_bcs_1to1(conn);
                            bcsPending = NO;
                            sinceDrain = 0;
                            uint8_t *p = op.dstContents ? (uint8_t *)op.dstContents + curOff : NULL;
                            if (p) {
                                if (op.hasFillDword) {
                                    const uint32_t d = op.fillDword;
                                    const NSUInteger dw = chunk & ~(NSUInteger)3u;
                                    /* Use dword fills only for 4bpp formats; otherwise use byte-aligned fill. */
                                    if (bpp == 4) {
                                        for (NSUInteger i = 0; i < dw; i += 4u) memcpy(p + i, &d, 4);
                                        if (chunk > dw) memset(p + dw, (int)(d & 0xffu), chunk - dw);
                                    } else {
                                        memset(p, op.fillValue, chunk);
                                    }
                                } else {
                                    memset(p, op.fillValue, chunk);
                                }
                                myintel_clflush_range(p, chunk);
                                if (myintel_mtl_verbose())
                                    fprintf(stderr, "[MyIntelGPUMTLDriver] BcsColorFill pool full kr=0x%x off=0x%lx len=%lu -> CPU fallback\n",
                                        kr, (unsigned long)curOff, (unsigned long)chunk);
                                curOff += chunk;
                                rem -= chunk;
                                continue;
                            }
                            _status = MTLCommandBufferStatusError;
                            _error = [NSError errorWithDomain:@"MyIntelGPU" code:(NSInteger)kr
                                                     userInfo:@{NSLocalizedDescriptionKey:
                                                                    [NSString stringWithFormat:@"BcsColorFill pool full kr=0x%x off=0x%lx: no CPU store for the CPU fallback",
                                                                     kr, (unsigned long)curOff]}];
                            fillOk = NO;
                            break;
                        }
                        if (kr != KERN_SUCCESS || (outCountF >= 1 && outF[0] != 1)) {
                            if (timing)
                                fprintf(stderr, "[mtl-fill] FAIL off=%llu chunk=%llu dstLen=%llu kr=0x%x out=%llu\n",
                                        (unsigned long long)curOff, (unsigned long long)chunk,
                                        (unsigned long long)op.dstLength, kr,
                                        (unsigned long long)(outCountF >= 1 ? outF[0] : ~0ULL));
                            _status = MTLCommandBufferStatusError;
                            _error = [NSError errorWithDomain:@"MyIntelGPU" code:(NSInteger)kr
                                                     userInfo:@{NSLocalizedDescriptionKey:
                                                                    [NSString stringWithFormat:@"BcsColorFill submit kr=0x%x out=%llu off=0x%lx",
                                                                     kr, (unsigned long long)(outCountF >= 1 ? outF[0] : ~0ULL), (unsigned long)curOff]}];
                            fillOk = NO;
                            break;
                        }
                        _bcsSubmittedBatches++;
                        sinceDrain++;
                        bcsPending = YES;
                        /* Not one drain per op: -waitUntilCompleted already
                         * waits for every batch of this command buffer (it
                         * polls the telemetry target), so draining here only
                         * serialises the queue. Drain when 6 of the 8 pool
                         * slots are leased to keep two spare. */
                        if (sinceDrain >= 6) { myintel_drain_bcs_spins(conn, 50); bcsPending = NO; sinceDrain = 0; }
                        curOff += chunk;
                        rem -= chunk;
                    }
                    if (!fillOk) break;
                    continue;
                }

                /* Stage G1: CPU-backed fallback buffers (handle 0) copy on
                 * the CPU — identical bytes, no kernel submit with handle 0.
                 * BCS XY copy is 4bpp-only; 1bpp/8bpp must use CPU copy. */
                NSUInteger bppCopy = myintel_pixel_format_bytes(((MyIntelGPUMTLTexture *)op.dstTexture).pixelFormat);
                if (bppCopy != 4 || !op.srcHandle || !op.dstHandle || (op.rectW && (op.dstOffset != (NSUInteger)op.rectDY*op.dstPitch + (NSUInteger)op.rectDX*bppCopy || (op.dstPitch&63u) || (op.srcPitch&63u)))) {
                    if (myintel_cpu_copy_op(op)) continue;
                    _status = MTLCommandBufferStatusError;
                    _error = [NSError errorWithDomain:@"MyIntelGPU" code:1
                                            userInfo:@{NSLocalizedDescriptionKey: @"BcsCopyRect: no GEM handle and no CPU store for the fallback copy"}];
                    break;
                }
                /* One BcsCopyRect per rect op: the kernel emits a single
                 * XY_SRC_COPY_BLT that walks height rows with the shared pitch,
                 * so the userspace segment loop is unnecessary (and previously
                 * wrong: it assumed a fixed 1024-byte pitch / 256-pixel row). */
                BOOL copyOk = YES;
                {
                    /* Rectangle to submit. A flat op (buffer <-> buffer) has no
                     * rect fields, so it is expressed as one row of
                     * size/4 pixels at the exact byte offsets: the kernel only
                     * speaks rects, and a 0 width was rejected outright.
                     * Pitches are per surface (DW1 = dst, DW7 = src). */
                    uint32_t rx = op.rectW ? op.rectX : (uint32_t)(op.srcOffset / 4u);
                    uint32_t ry = op.rectW ? op.rectY : 0u;
                    uint32_t dx = op.rectW ? op.rectDX : (uint32_t)(op.dstOffset / 4u);
                    uint32_t dy = op.rectW ? op.rectDY : 0u;
                    uint32_t rw = op.rectW ? op.rectW : (uint32_t)(op.size / 4u);
                    uint32_t rh = op.rectW ? op.rectH : 1u;
                    uint32_t pitch = op.dstPitch ? (uint32_t)op.dstPitch
                                                 : (uint32_t)((MAX(op.srcOffset, op.dstOffset) + op.size + 3u) & ~(NSUInteger)3u);
                    uint32_t sPitch = op.srcPitch ? (uint32_t)op.srcPitch : pitch;
                    BOOL subOffHwOk = YES;
                    if (op.srcSubOff || op.dstSubOff) {
                        /* Slab sub-allocation: kernel blit engine computes addresses from
                         * GEM ggttOffset + rectY*pitch + rectX*4 (it ignores byte offsets).
                         * Decompose slab-relative byte offsets B = subOff + localOffset into
                         * (x, y) on the SAME pitch the CPU memcpy uses (op.srcPitch/dstPitch)
                         * and refuse HW when a row would wrap or exceed 16-bit pitch/15-bit
                         * coords/slab size — CPU memcpy on the biased pointers is exact. */
                        subOffHwOk = NO;
                        if (op.rectW && op.rectH && op.srcPitch && op.dstPitch &&
                            op.srcPitch <= 0xFFFFu && op.dstPitch <= 0xFFFFu &&
                            ((op.srcPitch | op.dstPitch) & 3u) == 0) {
                            const uint64_t Bs = op.srcSubOff + (uint64_t)op.srcOffset;
                            const uint64_t Bd = op.dstSubOff + (uint64_t)op.dstOffset;
                            uint64_t srx = 0, sry = 0, sdx = 0, sdy = 0;
                            BOOL geomOk = ((Bs & 3u) == 0) && ((Bd & 3u) == 0);
                            if (geomOk) {
                                /* Bs/Bd are byte offsets from each handle's GGTT base
                                 * (slab base for slab GEMs; ext->ggttOffset for sel-27
                                 * IOSurface handles whose srcOffset folds in pageOff).
                                 * Always decompose B itself so a subOff==0 slice next to
                                 * a subOff!=0 slice never falls back to stale rectX/Y. */
                                srx = (Bs % (uint64_t)op.srcPitch) / 4u;
                                sry = Bs / (uint64_t)op.srcPitch;
                                sdx = (Bd % (uint64_t)op.dstPitch) / 4u;
                                sdy = Bd / (uint64_t)op.dstPitch;
                            }
                            uint64_t sSlab = op.srcSubOff ? [_dev myintelGemSlabSizeForHandle:op.srcHandle] : 0;
                            uint64_t dSlab = op.dstSubOff ? [_dev myintelGemSlabSizeForHandle:op.dstHandle] : 0;
                            if (geomOk &&
                                (srx + op.rectW) <= (op.srcPitch >> 2) &&
                                (sdx + op.rectW) <= (op.dstPitch >> 2) &&
                                (srx + op.rectW) <= 0x7FFFu && (sry + op.rectH) <= 0x7FFFu &&
                                (sdx + op.rectW) <= 0x7FFFu && (sdy + op.rectH) <= 0x7FFFu &&
                                (!op.srcSubOff || (sSlab && (sry + op.rectH) * (uint64_t)op.srcPitch <= sSlab)) &&
                                (!op.dstSubOff || (dSlab && (sdy + op.rectH) * (uint64_t)op.dstPitch <= dSlab))) {
                                rx = (uint32_t)srx; ry = (uint32_t)sry;
                                dx = (uint32_t)sdx; dy = (uint32_t)sdy;
                                rw = op.rectW; rh = op.rectH;
                                sPitch = (uint32_t)op.srcPitch;
                                pitch = (uint32_t)op.dstPitch;
                                subOffHwOk = YES;
                            }
                        }
                    }
                    if (!subOffHwOk) {
                        if (myintel_cpu_copy_op(op)) continue;
                        _status = MTLCommandBufferStatusError;
                        _error = [NSError errorWithDomain:@"MyIntelGPU" code:1
                                                 userInfo:@{NSLocalizedDescriptionKey: @"BcsCopyRect: slab sub-allocation rect not representable in HW and no CPU store"}];
                        break;
                    }
                    uint64_t inS[10] = { op.srcHandle, op.dstHandle,
                                         (uint64_t)rx, (uint64_t)ry,
                                         (uint64_t)dx, (uint64_t)dy,
                                         (uint64_t)rw, (uint64_t)rh,
                                         (uint64_t)pitch, (uint64_t)sPitch };
                    uint64_t out[1] = { 0 };
                    uint32_t outCount = 1;
                    const BOOL traceBcs = getenv("MYINTEL_BCS_TRACE") != NULL;
                    uint64_t telPre[7] = { 0 }; uint32_t telPreCnt = 7;
                    if (traceBcs) IOConnectCallScalarMethod(conn, 28, NULL, 0, telPre, &telPreCnt);
                    double tIoctlC = timing ? myintel_sec_now() : 0.0;
                    kern_return_t kr = IOConnectCallScalarMethod(conn, 25, inS, 10, out, &outCount);
                    if (timing) _tIoctlSubmit += myintel_sec_now() - tIoctlC;
                    _timedBatches++;
                    if (traceBcs)
                        fprintf(stderr, "[bcs-trace] copy x=%llu y=%llu dy=%llu w=%llu h=%llu pitch=%llu -> kr=0x%x out=%llu | pre tel sub=%llu comp=%llu pend=%llu drained=%llu init=%llu drop=%llu lite=%llu\n",
                                (unsigned long long)inS[2], (unsigned long long)inS[3], (unsigned long long)inS[5],
                                (unsigned long long)inS[6], (unsigned long long)inS[7], (unsigned long long)inS[8],
                                kr, (unsigned long long)out[0],
                                (unsigned long long)telPre[0], (unsigned long long)telPre[1],
                                (unsigned long long)telPre[5], (unsigned long long)telPre[6],
                                (unsigned long long)telPre[4], (unsigned long long)telPre[3],
                                (unsigned long long)telPre[2]);
                    /* Same pool rule as the fill path: drain once and never
                     * re-submit (each attempt leases another of the 8 slots,
                     * which is what latches the ring). Fall back to the CPU
                     * instead of failing the whole command buffer. */
                    if (kr == kIOReturnBusy || kr == kIOReturnNoMemory) {
                        myintel_drain_bcs_1to1(conn);
                        bcsPending = NO;
                        if (myintel_cpu_copy_op(op)) {
                            if (myintel_mtl_verbose())
                                fprintf(stderr, "[MyIntelGPUMTLDriver] BcsCopyRect pool full kr=0x%x -> CPU fallback (%lu bytes w=%u h=%u pitch=%llu)\n",
                                    kr, (unsigned long)op.size, op.rectW, op.rectH,
                                    (unsigned long long)op.srcPitch);
                        } else {
                            _status = MTLCommandBufferStatusError;
                            _error = [NSError errorWithDomain:@"MyIntelGPU" code:(NSInteger)kr
                                                     userInfo:@{NSLocalizedDescriptionKey:
                                                                    [NSString stringWithFormat:@"BcsCopyRect pool full kr=0x%x: no CPU store for the CPU fallback", kr]}];
                            copyOk = NO;
                        }
                    } else if (kr != KERN_SUCCESS || (outCount >= 1 && out[0] != 1)) {
                        _status = MTLCommandBufferStatusError;
                        _error = [NSError errorWithDomain:@"MyIntelGPU" code:(NSInteger)kr
                                                 userInfo:@{NSLocalizedDescriptionKey:
                                                                [NSString stringWithFormat:@"BcsCopyRect submit kr=0x%x out=%llu", kr, (unsigned long long)(outCount >= 1 ? out[0] : ~0ULL)]}];
                        copyOk = NO;
                    } else {
                        _bcsSubmittedBatches++;
                        sinceDrain++;
                        bcsPending = YES;
                        /* Not one drain per op: -waitUntilCompleted already
                         * waits for every batch of this command buffer (it
                         * polls the telemetry target), so draining here only
                         * serialises the queue. Drain when 6 of the 8 pool
                         * slots are leased to keep two spare. */
                        if (sinceDrain >= 6) { myintel_drain_bcs_spins(conn, 50); bcsPending = NO; sinceDrain = 0; }
                    }
                }
                if (!copyOk) break;
            }
            if (bcsPending) myintel_drain_bcs_spins(conn, 50);
            MyIntelWSSubmitUnlock();
            if (_bcsSubmittedBatches)
                __sync_add_and_fetch(&gMyIntelInflightBcs, (int)_bcsSubmittedBatches);
            if (_status != MTLCommandBufferStatusError) {
                _status = MTLCommandBufferStatusScheduled;
                [self waitUntilCompleted];
            }
        }
    }
    NSArray *sched = [_scheduledHandlers copy];
    [_scheduledHandlers removeAllObjects];
    for (void (^h)(id<MTLCommandBuffer>) in sched) h(self);
    if (_status == MTLCommandBufferStatusCompleted || _status == MTLCommandBufferStatusError) {
        NSArray *comp = [_completedHandlers copy];
        [_completedHandlers removeAllObjects];
        for (void (^h)(id<MTLCommandBuffer>) in comp) h(self);
    }
}

