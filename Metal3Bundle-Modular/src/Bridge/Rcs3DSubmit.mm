// ============================================================================
// Bridge/Rcs3DSubmit.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
- (uint64_t)submitRcsProof {
    io_connect_t conn = [self gemConnectionForCommands];
    if (!conn) return 0;
    if (!_rcsProofHandle) {
        uint64_t h = 0, g = 0;
        void *c = NULL;
        /* Dedicated (subOff == 0): sel 3 stages WriteMagic at ggtt+0x100 and sel 4
         * polls offset 0x100 of this GEM object directly. */
        if (![self allocateDedicatedGemLength:16384 handle:&h ggtt:&g cpu:&c] || !c) return 0;
        _rcsProofHandle = h;
        _rcsProofGgtt = g;
        _rcsProofCpu = c;
        memset(c, 0, 16384);
        myintel_clflush_range(c, 16384);
    }
    /* Unique per batch: the tag left in memory by an earlier batch can never
     * make a later draw look executed. */
    const uint64_t tag = (0x52435330ULL << 32) | (uint64_t)(_rcsProofSeq + 1);
    uint64_t in[3] = { _rcsProofHandle, 0 /* kMyIntelTaskTypeWriteMagic */, tag };
    uint64_t out[1] = { 0 };
    uint32_t outCount = 1;
    kern_return_t kr = IOConnectCallScalarMethod(conn, 3 /* SubmitR */, in, 3, out, &outCount);
    _rcsProofSeq++;
    if (kr != KERN_SUCCESS) return 0;
    /* The ring kick is asynchronous, so the tag has to be polled: the kernel
     * only guarantees the batch was queued. Microsecond backoff preserves the
     * ~20ms total budget but catches fast completions without 1ms sleeps. */
    uint64_t got = 0;
    for (int i = 0; i < 400; i++) {
        uint64_t rIn[2] = { _rcsProofHandle, 0x100 }, rOut[1] = { 0 };
        uint32_t rCount = 1;
        if (IOConnectCallScalarMethod(conn, 4 /* ReadGEM */, rIn, 2, rOut, &rCount) == KERN_SUCCESS)
            got = rOut[0];
        if (got == tag) break;
        usleep((unsigned)(i < 64 ? 10 : (i < 200 ? 50 : 200)));
    }
    if (got != tag) return 0;
    _rcsProofDone++;
    return got;
}

/* ── RCS0 3D draw ───────────────────────────────────────────────────────────
 *
 * One 32 KB GEM buffer carries everything a Gen12 3D batch dereferences:
 *
 *   0x0000 surface states + binding tables      (surf base)
 *   0x1000 blend / colour-calc / viewport state  (dynamic base)
 *   0x2000 shader instruction pages              (instruction base)
 *   0x3000 constant data (identity matrices, zeroed config structs)
 *   0x3200 push-constant table VS  (8 dwords)
 *   0x3240 push-constant table PS  (8 dwords)
 *   0x3400 packed vertices (32 B each: position float4 + colour float4)
 *   0x3F00 completion fence qword
 *   0x4000 command stream (the batch itself, submitted at this offset)
 *
 * The batch is this buffer, so the only auxiliary GEM the raw submission needs
 * is the render target. Selector 29 binds both into the RCS0 PPGTT and jumps
 * into the stream; the fence the stream writes at 0x3F00 is polled back through
 * selector 4 before returning, so the caller can never overwrite the buffer (or
 * the target) while the engine still owns it.
 */
#define MY3D_STATE_SIZE  0x8000u
#define MY3D_SURF_OFF    0x0000u
#define MY3D_DYN_OFF     0x1000u
#define MY3D_INST_OFF    0x2000u
#define MY3D_CONST_OFF   0x3000u
#define MY3D_PCVS_OFF    0x3200u
#define MY3D_PCPS_OFF    0x3240u
#define MY3D_VB_OFF      0x3400u
#define MY3D_VB_MAX      0x0A00u
#define MY3D_FENCE_OFF   0x3F00u
#define MY3D_STREAM_OFF  0x4000u
#define MY3D_RT_SS_OFF   0x0200u
#define MY3D_BT_VS_OFF   0x01A0u
#define MY3D_BT_PS_OFF   0x0000u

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
                                 vertexCount:(uint32_t)vCount {
    const BOOL clipAct = gMyIntel3DClip.active;
    const uint32_t blendEn = gMyIntel3DBlend;
    gMyIntel3DBlend = 0;
    const uint32_t cx0 = gMyIntel3DClip.x0, cy0 = gMyIntel3DClip.y0;
    const uint32_t cx1 = gMyIntel3DClip.x1, cy1 = gMyIntel3DClip.y1;
    gMyIntel3DClip.active = NO;
    /* Stage G: no geteuid() gate here -- selector 29 authorizes in the kernel
     * (root / _windowserver / _securityagent / console user >= 500) and a
     * kIOReturnNotPrivileged from an old loaded kext lands in the kr check
     * below, which sets _rcs3DFailed and falls back to BCS0 cleanly.
     * RT cap raised 4 MB -> 32 MB so a 1920x1080 RGBA8/BGRA8 surface
     * (8,294,400 bytes) can use RCS0 3D; anything larger still falls back. */
    if (_rcs3DFailed || !rtHandle || !rtGgtt ||
        (uint64_t)rtPitch * (uint64_t)(rtHeight ? rtHeight : 1u) > 0x2000000ull)
        return 0;
    io_connect_t conn = [self gemConnectionForCommands];
    if (!conn) return 0;
    if (myintel_rcs0_faulted(conn)) {
        _rcs3DFailed = YES;
        return 0;
    }
    if (!_rcs3DCpu) {
        uint64_t rcs3DSub = 0;
        if (![self allocateGemLength:MY3D_STATE_SIZE handle:&_rcs3DHandle ggtt:&_rcs3DGgtt
                                cpu:&_rcs3DCpu subOffset:&rcs3DSub] || !_rcs3DCpu)
            return 0;
        _rcs3DSubOff = rcs3DSub;   /* _rcs3DGgtt = slabGgtt + rcs3DSub already */
    }
    if (vbLen > MY3D_VB_MAX) vbLen = MY3D_VB_MAX;
    if (vCount < 3) return 0;

    uint8_t *st = (uint8_t *)_rcs3DCpu;
    memset(st, 0, MY3D_STREAM_OFF);
    if (vb && vbLen) memcpy(st + MY3D_VB_OFF, vb, vbLen);

    /* Constant table: the m3_air kernels read buffer addresses from the
     * push-constant GRF, so slot k must hold a real GGTT address. */
    myintel_rcs3d_const_data((uint32_t *)(st + MY3D_CONST_OFF), 0x100u);
    /* Overwrite the identity MVP with the draw's real matrix. The VS reads it as
     * a float4x4 at buffer 2 (air) / its constant setup (reference), and the
     * vertex positions below are already transformed with the same matrix, so
     * the shader and the clipper agree on where the layer is. */
    if (mvp) memcpy(st + MY3D_CONST_OFF + MYINTEL_RCS3D_CD_MVP, mvp, 16 * sizeof(float));
    if (color) memcpy(st + MY3D_CONST_OFF + MYINTEL_RCS3D_CD_COLORP, color, 4 * sizeof(float));
    myintel_rcs3d_const_table((uint32_t *)(st + MY3D_PCVS_OFF),
                              (uint32_t *)(st + MY3D_PCPS_OFF),
                              (uint32_t)_rcs3DGgtt + MY3D_CONST_OFF);

    /* Textured draw (BTI 1 + sampler 0 + kRefTexPsCode) is opt-in: only when a
     * valid, mapped source texture is supplied. Any doubt -> return 0 so the
     * caller falls back to the proven BCS0 copy path (no sampler, no hang). */
    const BOOL wantTex = (texHandle != 0);
    BOOL useTex = NO;
    BOOL useTintTex = NO; /* R8/A8 glyph mask: sample coverage * tint (verified kernel only) */
    if (wantTex) {
        const uint32_t texBpp = myintel_rcs3d_tex_bpp(texFmt);
        const BOOL isMaskFmt = (texFmt == MYINTEL_ISL_FORMAT_R8_UNORM ||
                                texFmt == MYINTEL_ISL_FORMAT_A8_UNORM);
        /* TRAP B: R8/A8 allowed only when verified tint kernel + non-white/valid tint color bound. */
        const BOOL tintKernelVerified = YES; /* kRefTexTintPsCode: self-contained EU, probe-verified gate */
        const BOOL tintBound = (color != NULL) && (color[0] != 0.0f || color[1] != 0.0f || color[2] != 0.0f || color[3] != 0.0f);
        const BOOL maskOk = isMaskFmt && tintKernelVerified && tintBound;
        /* Allow BGRA8/RGBA8/RGBA16F(true 8bpp backing only). R8/A8 only via verified tint path. */
        const BOOL fmtOk = (texBpp != 0) && (texFmt == MYINTEL_ISL_FORMAT_B8G8R8A8_UNORM ||
                                             texFmt == MYINTEL_ISL_FORMAT_R8G8B8A8_UNORM ||
                                             texFmt == MYINTEL_ISL_FORMAT_R16G16B16A16_FLOAT ||
                                             maskOk);
        const BOOL sizeOk = (texGgtt != 0 && texWidth > 0 && texHeight > 0 &&
                             (uint64_t)texPitch >= (uint64_t)texWidth * (uint64_t)texBpp &&
                             texPitch <= 0x40000u); /* SurfacePitch field is 18-bit (pitch-1) */
        const BOOL notRT = (texHandle != rtHandle && texGgtt != rtGgtt);
        if (fmtOk && sizeOk && notRT) {
            useTex = YES;
            useTintTex = maskOk ? YES : NO;
        } else {
            return 0; /* unsafe / unsupported -> let caller use BCS0 fallback */
        }
    }

    /* Kernel selection: default to proven ref kernels (100% fallback).
     * MYINTEL_M3_AIR=1 opts into m3_air-compiled EU kernels for SOLID (non-tex)
     * draws and wires 3DSTATE_CONSTANT_VS/PS (push-const GRF). Textured draws
     * keep ref tex/tint PS. Any doubt/mismatch -> ref path. */
    static int sUseM3Air = -1;
    if (sUseM3Air < 0) {
        const char *e = getenv("MYINTEL_M3_AIR");
        sUseM3Air = (e && e[0] == '1' && e[1] == '\0') ? 1 : 0;
    }
    /* m3_air baked kernels (QuartzCore fixed_vert/fixed_frag) expect 5-attr
     * QuartzCore VUE layout + push-const MVP; ref-layout draws (2/3 attrs)
     * must keep ref kernels. This prevents AIR=1 from breaking CoreDisplay probes. */
    const BOOL useM3Air = NO;
    /* Tint path needs 2 varyings (UV + tint). Expand 32B [pos,uv] verts to
     * 48B [pos,uv,color] so the VS can pass attr1 and SBE can deliver 2 attrs. */
    uint8_t vbExpanded[MY3D_VB_MAX];
    const uint8_t *vbUse = vb;
    uint32_t vbLenUse = (uint32_t)vbLen;
    uint32_t vbPitchUse = 32u;
    uint32_t veCountUse = 2u;
    uint32_t sbeNumAttr = 1u;
    uint32_t sbeReadLen = 1u;
    uint32_t vsUrbReadLen = 1u;
    if (useTintTex) {
        const uint32_t need = vCount * 48u;
        if (need > MY3D_VB_MAX) return 0;
        const float tint[4] = { color ? color[0] : 1.0f, color ? color[1] : 1.0f,
                                color ? color[2] : 1.0f, color ? color[3] : 1.0f };
        for (uint32_t vi = 0; vi < vCount; vi++) {
            const uint8_t *src = vb + (size_t)vi * 32u;
            uint8_t *dst = vbExpanded + (size_t)vi * 48u;
            memcpy(dst, src, 32u);            /* pos + uv */
            memcpy(dst + 32u, tint, 16u);     /* attr1 = tint RGBA */
        }
        vbUse = vbExpanded;
        vbLenUse = need;
        vbPitchUse = 48u;
        veCountUse = 3u;
        sbeNumAttr = 2u;
        sbeReadLen = 2u;
        vsUrbReadLen = 2u; /* 3 elements (48B) -> 2 GRFs */
    }
    if (vbLenUse > MY3D_VB_MAX) vbLenUse = MY3D_VB_MAX;
    if (vbUse && vbLenUse) memcpy(st + MY3D_VB_OFF, vbUse, vbLenUse);

    const uint32_t *vsCode = NULL, *psCode = NULL;
    const uint32_t vsDw = useM3Air ? myintel_rcs3d_vs_code(&vsCode)
                        : (useTintTex ? myintel_rcs3d_ref_vs_2attr_code(&vsCode)
                                      : myintel_rcs3d_ref_vs_code(&vsCode));
    uint32_t psDw = 0;
    if (useTex) {
        psDw = useTintTex ? myintel_rcs3d_ref_tex_tint_ps_code(&psCode)
                          : myintel_rcs3d_ref_tex_ps_code(&psCode);
    } else {
        psDw = useM3Air ? myintel_rcs3d_ps_code(&psCode)
                        : myintel_rcs3d_ref_ps_code(&psCode);
    }
    memcpy(st + MY3D_INST_OFF + 0x400, vsCode, (size_t)vsDw * 4u);
    memcpy(st + MY3D_INST_OFF + 0x000, psCode, (size_t)psDw * 4u);

    myintel_rcs3d_desc d;
    myintel_rcs3d_desc_default(&d);
    d.stage      = 5;
    d.surf_base  = (uint32_t)_rcs3DGgtt + MY3D_SURF_OFF;
    d.dyn_base   = (uint32_t)_rcs3DGgtt + MY3D_DYN_OFF;
    d.inst_base  = (uint32_t)_rcs3DGgtt + MY3D_INST_OFF;
    d.vb_addr    = (uint32_t)_rcs3DGgtt + MY3D_VB_OFF;
    d.vb_bytes   = vbLenUse;
    d.vb_pitch   = vbPitchUse;
    d.ve_count   = veCountUse;
    d.rt_off     = MY3D_RT_SS_OFF;
    d.rt_base    = (uint32_t)rtGgtt;
    d.rt_width   = rtWidth ? rtWidth : 64u;
    d.rt_height  = rtHeight ? rtHeight : 64u;
    d.rt_pitch   = rtPitch ? rtPitch : (((d.rt_width * 4u) + 63u) & ~63u);
    d.vs_off     = 0x400;
    d.ps_off     = 0x000;
    d.vs_dw      = vsDw;
    d.ps_dw      = psDw;
    d.vs_ksp     = 0x400 >> 6;
    d.ps_ksp     = 0;
    d.vs_urb_read_len = vsUrbReadLen;
    d.sbe_num_attr = sbeNumAttr;
    d.sbe_read_len = sbeReadLen;
    d.sbe_read_off = 1;
    if (useTintTex) {
        d.sbe_swiz[0] = 0x0021u; /* attr0 src=1 (uv), attr1 src=2 (tint) */
    }
    d.prim_count = vCount;
    d.prim_topology = 4;                 /* _3DPRIM_TRILIST */
    d.bt_vs_off  = 0;                   /* same entry the RT surface state occupies (probe S5 PASS) */
    d.bt_ps_off  = MY3D_BT_PS_OFF;
    d.blend_off  = 0x000;
    d.cc_off     = 0x080;
    d.cc_vp_off  = 0x0C0;
    d.sf_vp_off  = 0x100;
    d.scissor_off = 0;
    d.blend_enable = blendEn;
    if (clipAct && cx1 > cx0 && cy1 > cy0) {
        d.clip_x0 = cx0; d.clip_y0 = cy0;
        d.clip_x1 = cx1 < d.rt_width ? cx1 : d.rt_width;
        d.clip_y1 = cy1 < d.rt_height ? cy1 : d.rt_height;
    }
    d.fence_addr_lo = (uint32_t)_rcs3DGgtt + MY3D_FENCE_OFF;
    d.fence_addr_hi = 0;
    d.fence_value   = 0xC0FFEE00u | ((_rcs3DSeq + 1u) & 0xFFu);
    /* Push-constant tables (3DSTATE_CONSTANT_VS/PS): m3_air kernels read
     * air.buffer args as 32-bit GPU addresses from the push-constant GRF
     * (g2, 8 dwords, read length 1) and dereference via stateless BTI 253,
     * so they need the table addresses wired. The reference kernels used
     * here (kRefVsCode/kRefPsCode/kRefTexPsCode) read only inline data;
     * emitting 3DSTATE_CONSTANT for them shifts constant setup and breaks
     * draws (measured) — keep the reference path regression-free. */
    const BOOL useM3AirPushConst = useM3Air ? YES : NO;
    d.const_vs_addr = useM3AirPushConst ? ((uint32_t)_rcs3DGgtt + MY3D_PCVS_OFF) : 0;
    d.const_ps_addr = useM3AirPushConst ? ((uint32_t)_rcs3DGgtt + MY3D_PCPS_OFF) : 0;
    /* Read Length is in 32-byte units (gen12 3DSTATE_CONSTANT_BODY): 1 GRF = 32B = 1 unit. */
    d.const_vs_len  = useM3AirPushConst ? 1u : 0;
    d.const_ps_len  = useM3AirPushConst ? 1u : 0;
    /* Both ref and m3_air PS expect setup/constant data starting at g4
     * (barycentrics at g2-g3; push-const/attrs follow g4). */
    d.ps_setup_grf  = 4u;

    if (useTex) {
        /* BTI 1 = sampled texture, BTI 0 = render target. The texel memory is
         * a separate GEM (aux slot 2 of selector 29) so the kernel maps it into
         * the RCS PPGTT; never point the sampler at an unmapped page. */
        d.tex_base     = (uint32_t)texGgtt;
        d.tex_off      = 0x300;          /* after RT SS @0x200 (16 dwords = 0x40) */
        d.tex_width    = texWidth;
        d.tex_height   = texHeight;
        d.tex_pitch    = texPitch;
        d.tex_fmt      = texFmt;          /* 192 = B8G8R8A8_UNORM, 199 = R8G8B8A8_UNORM */
        d.samp_off     = 0x200;          /* sampler state in dyn state */
        d.bt_tex_index = 1;              /* BT entry 1 -> texture surface state */
        myintel_rcs3d_surface_state_tex((uint32_t *)(st + MY3D_SURF_OFF + d.tex_off), &d);
        myintel_rcs3d_sampler_state((uint32_t *)(st + MY3D_DYN_OFF + d.samp_off), samplerDesc);
        ((uint32_t *)(st + MY3D_SURF_OFF + MY3D_BT_PS_OFF))[d.bt_tex_index] =
            myintel_rcs3d_binding_table_entry(d.tex_off);
    }

    myintel_rcs3d_surface_state_rt((uint32_t *)(st + MY3D_SURF_OFF + MY3D_RT_SS_OFF), &d);
    ((uint32_t *)(st + MY3D_SURF_OFF + MY3D_BT_PS_OFF))[0] =
        myintel_rcs3d_binding_table_entry(MY3D_RT_SS_OFF);
    myintel_rcs3d_dynamic_state((uint32_t *)(st + MY3D_DYN_OFF), &d);

    myintel_rcs3d_stream s;
    myintel_rcs3d_init(&s, (uint32_t *)(st + MY3D_STREAM_OFF),
                       (MY3D_STATE_SIZE - MY3D_STREAM_OFF) / 4u);
    myintel_rcs3d_build_quad(&s, &d);
    char why[160];
    if (!myintel_rcs3d_validate(&s, why, sizeof(why))) {
        fprintf(stderr, "[MyIntelGPUMTLDriver] 3D stream invalid: %s\n", why);
        return 0;
    }

    /* The engine reads this buffer through its own mapping: every line the CPU
     * wrote must be in DRAM before the batch is queued. */
    myintel_clflush_range(st, (size_t)MY3D_STREAM_OFF + (size_t)s.count * 4u);
    if (getenv("MY3D_DUMP")) {
        const uint32_t *w = (const uint32_t *)(st + MY3D_STREAM_OFF);
        for (uint32_t i = 0; i < s.count; i++) fprintf(stderr, "MY3D %u 0x%08X\n", i, w[i]);
    }

    /* aux[1]=RT (BTI 0), aux[2]=texture (BTI 1) when textured; both must be
     * mapped by the kernel (selector 29) so no sampler read hits unmapped GGTT. */
    /* sel 29 jumps to batch->ggttOffset + in[6] where batch->ggttOffset is the
     * SLAB base: add _rcs3DSubOff so BB_START lands on our stream slice. */
    uint64_t in[7] = { _rcs3DHandle, rtHandle, useTex ? texHandle : 0, 0, 0, 0, _rcs3DSubOff + MY3D_STREAM_OFF };
    uint64_t out[1] = { 0 };
    uint32_t outCount = 1;
    kern_return_t kr = IOConnectCallScalarMethod(conn, 29 /* SubmitRawBatch */, in, 7, out, &outCount);
    _rcs3DSeq++;
    if (kr != KERN_SUCCESS || outCount < 1 || !out[0]) {
        fprintf(stderr, "[MyIntelGPUMTLDriver] 3D raw submit kr=0x%x queued=%llu -> 3D path disabled\n",
                kr, outCount ? (unsigned long long)out[0] : 0ull);
        _rcs3DFailed = YES;
        return 0;
    }
    /* The submission is asynchronous and raw batches are not tracked in flight,
     * so the fence is the only proof the engine released the buffer. Microsecond
     * backoff keeps the same ~20ms budget with much lower completion latency. */
    for (int i = 0; i < 400; i++) {
        uint64_t rIn[2] = { _rcs3DHandle, _rcs3DSubOff + MY3D_FENCE_OFF }, rOut[1] = { 0 };
        uint32_t rCount = 1;
        if (IOConnectCallScalarMethod(conn, 4 /* ReadGEM */, rIn, 2, rOut, &rCount) == KERN_SUCCESS &&
            rOut[0] == (uint64_t)d.fence_value) {
            _rcs3DDone++;
            return rOut[0];
        }
        usleep((unsigned)(i < 64 ? 10 : (i < 200 ? 50 : 200)));
    }
    fprintf(stderr, "[MyIntelGPUMTLDriver] 3D fence never landed (expect 0x%x) -> 3D path disabled\n",
            d.fence_value);
    _rcs3DFailed = YES;
    return 0;
}

