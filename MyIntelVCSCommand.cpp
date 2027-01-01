#include "MyIntelVCSCommand.h"
#ifdef KERNEL
#include <IOKit/IOLib.h>
#else
/* user-space build (test app / libmyintelvcs.dylib) — kernel IOLib unavailable */
#include <stdio.h>
#include <stdlib.h>
#endif
#include <string.h>

/*
 * MFX Pipe Mode Select — H.264/AVC decode
 *
 * Reference: mhw_vdbox_mfx_hwcmd_g12_X.h — MFX_PIPE_MODE_SELECT
 *   DWORD 0: 0x68000004 (opcode)
 *   DWORD 1: Stream-out mode, slice/chroma mode flags
 *   DWORD 2: Codec type, decode/encode mode
 *   DWORD 3: Frame/field mode, MBMV format
 *   DWORD 4: Reserved
 */
#define MFX_PIPE_MODE_SELECT_CMD 0x68000004

bool vcsCmdMfxPipeModeSelect(MyIntelVCSCmdBuf *buf, uint32_t codec, bool decode) {
    uint32_t dwords[5] = {0};
    dwords[0] = MFX_PIPE_MODE_SELECT_CMD;

    /* DWORD 1: Stream-out disabled for decode, standard mode */
    dwords[1] = 0;

    /* DWORD 2: Codec type + decode mode */
    uint32_t codecVal = 0;
    switch (codec) {
    case 0x01:
        codecVal = 0;
        break; /* H.264 = 0 */
    case 0x02:
        codecVal = 1;
        break; /* HEVC = 1 */
    default:
        codecVal = 0;
        break;
    }
    dwords[2] = (decode ? (1U << 16) : 0) | (codecVal & 0x7);

    /* DWORD 3: Frame mode, default MBMV */
    dwords[3] = 0;

    /* DWORD 4: Reserved */
    dwords[4] = 0;

    return vcsCmdEmitBatch(buf, dwords, 5);
}

/*
 * MFX Surface State — video surface configuration
 *
 * Reference: mhw_vdbox_mfx_hwcmd_g12_X.h — MFX_SURFACE_STATE
 *   DWORD 0: 0x68000005 (opcode)
 *   DWORD 1: Surface index + width/height
 *   DWORD 2: Surface format + tiling mode
 *   DWORD 3: Pitch (bytes per row)
 */
#define MFX_SURFACE_STATE_CMD 0x68000005

bool vcsCmdMfxSurfaceState(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t format, uint32_t ggttOffset,
                           bool linear) {
    uint32_t dwords[4] = {0};
    dwords[0] = MFX_SURFACE_STATE_CMD;

    /* DWORD 1: Width (pixels - 1) in lower bits, surface index in upper */
    dwords[1] = ((width - 1) & 0xFFFF);

    /* DWORD 2: Surface format (NV12=1, P010=3) + tiling (linear=0, tileY=4) */
    uint32_t hwFormat = 1; /* NV12 default */
    if (format == 0x01)
        hwFormat = 3;                                          /* P010 */
    dwords[2] = (hwFormat & 0xF) | ((linear ? 0u : 4u) << 16); /* linear=0, tileY=4 */

    /* DWORD 3: Pitch = width * bpp (for NV12: width) */
    dwords[3] = width;

    return vcsCmdEmitBatch(buf, dwords, 4);
}

/*
 * MFX Pipe Buffer Address State — buffer surface list
 *
 * Reference: mhw_vdbox_mfx_hwcmd_g12_X.h — MFX_PIPE_BUF_ADDR_STATE
 *   DWORD 0: 0x68000002 (opcode)
 *   DWORD 1: Flags
 *   DWORD 2-9: Surface addresses (GGTT offsets, 8 surfaces)
 */
#define MFX_PIPE_BUF_ADDR_STATE_CMD 0x68000002

bool vcsCmdMfxPipeBufAddrState(MyIntelVCSCmdBuf *buf, uint32_t surfaces[8], uint32_t count) {
    uint32_t dwords[10] = {0};
    dwords[0] = MFX_PIPE_BUF_ADDR_STATE_CMD;
    dwords[1] = 0;

    uint32_t n = count < 8 ? count : 8;
    for (uint32_t i = 0; i < n; i++) {
        dwords[2 + i] = surfaces[i];
    }

    return vcsCmdEmitBatch(buf, dwords, 10);
}

/*
 * MFX Indirect Object Base Address State — bitstream buffer
 *
 * Reference: mhw_vdbox_mfx_hwcmd_g12_X.h — MFX_IND_OBJ_BASE_ADDR_STATE
 *   DWORD 0: 0x68000003 (opcode)
 *   DWORD 1-4: MFW/MBW/IA/MBC object base addresses
 *   DWORD 5-8: MFW/MBW/IA/MBC object upper addresses
 *   DWORD 9: Size
 */
#define MFX_IND_OBJ_BASE_ADDR_STATE_CMD 0x68000003

bool vcsCmdMfxIndObjBaseAddrState(MyIntelVCSCmdBuf *buf, uint32_t ggttOffset, uint32_t size) {
    uint32_t dwords[10] = {0};
    dwords[0] = MFX_IND_OBJ_BASE_ADDR_STATE_CMD;
    dwords[1] = 0;
    dwords[2] = ggttOffset; /* IA object base (bitstream) */
    dwords[3] = 0;          /* MBW object base (MB data) */
    dwords[4] = 0;
    dwords[5] = 0; /* Upper address bits */
    dwords[6] = 0;
    dwords[7] = 0;
    dwords[8] = 0;
    dwords[9] = size; /* Object size */

    return vcsCmdEmitBatch(buf, dwords, 10);
}

/*
 * MFX Picture State — H.264/HEVC picture parameters
 *
 * Reference: mhw_vdbox_mfx_hwcmd_g12_X.h — MFX_PIC_STATE
 *   DWORD 0: 0x68000008 (opcode)
 *   DWORD 1: Width/Height
 *   DWORD 2: Frame number / POC
 *   DWORD 3-4: Additional picture params
 */
#define MFX_PIC_STATE_CMD 0x68000008

bool vcsCmdMfxPicState(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t picParamGgtt) {
    uint32_t dwords[5] = {0};
    dwords[0] = MFX_PIC_STATE_CMD;
    dwords[1] = ((height & 0xFFFF) << 16) | (width & 0xFFFF);
    dwords[2] = 0;            /* Frame number = 0 for first frame */
    dwords[3] = picParamGgtt; /* GGTT offset to picture parameter buffer */
    dwords[4] = 0;

    return vcsCmdEmitBatch(buf, dwords, 5);
}

/*
 * MFX Slice State — slice-level parameters
 *
 * Reference: mhw_vdbox_mfx_hwcmd_g12_X.h — MFX_SLICE_STATE
 *   DWORD 0: 0x68000009 (opcode)
 *   DWORD 1: Slice count + MB offset
 *   DWORD 2: Slice MBA flags
 */
#define MFX_SLICE_STATE_CMD 0x68000009

bool vcsCmdMfxSliceState(MyIntelVCSCmdBuf *buf, uint32_t sliceCount) {
    uint32_t dwords[3] = {0};
    dwords[0] = MFX_SLICE_STATE_CMD;
    dwords[1] = sliceCount; /* Number of slices */
    dwords[2] = 0;

    return vcsCmdEmitBatch(buf, dwords, 3);
}

/*
 * MFX Reference Index State — reference frame mapping
 *
 * Reference: mhw_vdbox_mfx_hwcmd_g12_X.h — MFX_REF_IDX_STATE
 *   DWORD 0: 0x6800000A (opcode)
 *   DWORD 1: Reference index + frame number
 */
#define MFX_REF_IDX_STATE_CMD 0x6800000A

bool vcsCmdMfxRefIdxState(MyIntelVCSCmdBuf *buf, uint32_t frameNum, uint32_t picId) {
    uint32_t dwords[2] = {0};
    dwords[0] = MFX_REF_IDX_STATE_CMD;
    dwords[1] = ((picId & 0xFFFF) << 16) | (frameNum & 0xFFFF);

    return vcsCmdEmitBatch(buf, dwords, 2);
}

/*
 * ──────────────────────────────────────────────────────────────────────────
 *  Gen12 HCP HEVC decode command sequence
 *  Reference: mhw_vdbox_hcp_hwcmd_g12_X.h (Intel media-driver)
 *  DW0 convention: (Opcode << 8) | (TotalDW - 2)
 * ──────────────────────────────────────────────────────────────────────────
 */

/*
 * VD_CONTROL_STATE — 3 dwords (dwSize=3 → DwordLength=1)
 * Ground truth: mhw_mi_hwcmd_g12_X.h struct VD_CONTROL_STATE_CMD (gen12)
 *   DW0: DwordLength[11:0], MediaInstructionCommand[22:16]=10 (HCP),
 *        MediaInstructionOpcode[26:23]=7 (HCP), PipelineType[28:27]=2,
 *        CommandType[31:29]=3  → 0x738A0001
 *   DW1: PipelineInitialization[0]
 *   DW2: ScalableModePipeLock[0], ScalableModePipeUnlock[1], MemoryImplicitFlush[2]
 * Driver emits: pipeline-init before HCP_PIPE_MODE_SELECT, and a
 * memory-implicit-flush after the slice batch (codechal_decode_hevc_g12.cpp).
 */
bool vcsCmdG12HcpPicStateEx(MyIntelVCSCmdBuf *buf, const VcsHevcPicParams *pp, uint32_t picParamGgtt) {
    if (!pp)
        return false;
    uint32_t d[41];
    memset(d, 0, sizeof(d));
    d[0] = 0x73900027; /* HCP_PIC_STATE, len=39 -> 41 dwords */
    uint32_t minCbSize = 1u << pp->minCbLog2SizeY;
    uint32_t wMinCb = (pp->width + minCbSize - 1u) / minCbSize;
    uint32_t hMinCb = (pp->height + minCbSize - 1u) / minCbSize;
    d[1] = ((wMinCb ? wMinCb - 1u : 0u) & 0x7FFu) |
           (((hMinCb ? hMinCb - 1u : 0u) & 0x7FFu) << 16); /* DW1: w/h in MinCbMinus1 */

    /* DW2: MinCuSize[1:0], CtbSize-LcuSize[3:2], MinTuSize[5:4], MaxTuSize[7:6],
       MinPcm[9:8], MaxPcm[11:10], Log2Sao scales, ChromaSubsampling[31:29].
       Sizes are raw SPS codes (log2_min_cb_minus3, log2_max_cb_minus3,
       log2_min_tb_minus2, log2_max_tb_minus2), per mhw_vdbox_hcp_g12_X.cpp. */
    d[2] = ((pp->minCbLog2SizeY - 3u) & 0x3u) | (((pp->ctbLog2SizeY - 3u) & 0x3u) << 2) |
           ((pp->log2MinTransformBlockSizeMinus2 & 0x3u) << 4) | ((pp->log2MaxTransformBlockSizeMinus2 & 0x3u) << 6) |
           ((pp->chromaFormatIdc & 0x7u) << 29) | 0x500u; /* Min/Max PcmSize = 01 per iHD default */

    d[3] = 0; /* DW3: Log2MaxTransformSkipSize[20:22]=0 + range-ext flags */
    d[3] |= ((pp->log2MaxTransformSkipSize & 0x7u) << 20);

    /* DW4: PicOrderCnt / frame number / flags (IDR: all zero) */

    /* DW5: PicCbQpOffset[4:0], PicCrQpOffset[9:5],
       MaxTransformHierarchyDepthIntra[12:10], MaxTransformHierarchyDepthInter[15:13],
       PcmSampleBitDepthChromaMinus1[19:16], PcmSampleBitDepthLumaMinus1[23:20],
       BitDepthChromaMinus8[26:24], BitDepthLumaMinus8[29:27] */
    d[5] = ((uint32_t)(pp->cbQpOffset & 0x1F)) | (((uint32_t)(pp->crQpOffset & 0x1F)) << 5) |
           ((pp->maxTransformHierarchyDepthIntra & 0x7u) << 10) | ((pp->maxTransformHierarchyDepthInter & 0x7u) << 13) |
           ((pp->bitDepthChromaMinus8 & 0x7u) << 24) | ((pp->bitDepthLumaMinus8 & 0x7u) << 27) | 0x00FF0000u;

    /* DW4: flags word */
    d[4] = ((pp->sampleAdaptiveOffsetEnabled & 1u) << 3) | ((pp->pcmEnabled & 1u) << 4) |
           ((pp->cuQpDeltaEnabled & 1u) << 5) | ((pp->diffCuQpDeltaDepth & 0x3u) << 6) |
           ((pp->constrainedIntraPred & 1u) << 9) | ((pp->log2ParallelMergeLevelMinus2 & 0x7u) << 10) |
           ((pp->signDataHidingEnabled & 1u) << 13) | ((pp->temporalMvpEnabled & 1u) << 14) | ((pp->loopFilterAcrossTilesEnabled & 1u) << 15) | (1u << 15) |
           ((1u << 21)) | /* ref sets BottomField=1 for iHD-encoded streams */
           ((pp->entropyCodingSyncEnabled & 1u) << 16) | ((pp->tilesEnabled & 1u) << 17) |
           ((pp->weightedBipred & 1u) << 18) | ((pp->weightedPred & 1u) << 19) |
           ((pp->transformSkipEnabled & 1u) << 22) | ((pp->ampEnabled & 1u) << 23) |
           ((pp->transquantBypassEnabled & 1u) << 25) | ((pp->strongIntraSmoothingEnabled & 1u) << 26);

    d[7] = picParamGgtt; /* DW7: optional pic-param buffer GGTT */

    /* DW19[31] TemporalMvPredDisable = !sps_temporal_mvp_enable_flag
       (mhw_vdbox_hcp_g12_X.cpp:2853). memset left it 0 = always enabled. */
    if (!pp->temporalMvpEnabled)
        d[19] |= (1u << 31);

    return vcsCmdEmitBatch(buf, d, 41);
}

bool vcsCmdG12HcpSliceStateEx(MyIntelVCSCmdBuf *buf, const VcsHevcSliceParams *sp) {
    if (!sp)
        return false;
    uint32_t d[13];
    memset(d, 0, sizeof(d));
    d[0] = 0x7394000b; /* HCP_SLICE_STATE, len=11 -> 13 dwords */

    /* DW1: SliceStartCtbX[9:0], SliceStartCtbY[25:16] */
    d[1] = (sp->sliceStartCtbX & 0x3FFu) | ((sp->sliceStartCtbY & 0x3FFu) << 16);

    /* DW2: NextSliceStartCtbX/Y — WPP rows are 1 CTB tall, so next = start+1 row.
     * The reference (media-driver) sets NextTileCtbX/Y = 0 when this is the
     * last slice of the picture; emit 0 then, not (y+1). */
    if (sp->lastSliceOfPic)
        d[2] = 0u;
    else
        d[2] = (sp->sliceStartCtbX & 0x3FFu) | (((sp->sliceStartCtbY + 1) & 0x3FFu) << 16);

    /* DW3: SliceType[2:0], LastSliceOfPic[2], SliceQpSign[3], DependentSlice[4],
       SliceTemporalMvp[5], SliceQp[11:6], CbQpOffset[16:12], CrQpOffset[21:17],
       LastSliceOfTile[24], LastSliceOfTileColumn[25] */
    uint32_t sliceQp = (sp->sliceQp > 51u) ? 51u : sp->sliceQp;
    int32_t sliceQpSigned = (int32_t)sp->sliceQp;
    uint32_t sliceQpAbs = (sliceQpSigned < 0) ? (uint32_t)(-sliceQpSigned) : (uint32_t)sliceQpSigned;
    d[3] = (sp->sliceType & 0x3u) | ((sp->lastSliceOfPic & 1u) << 2) | (((sliceQpSigned < 0) ? 1u : 0u) << 3) |
           ((sp->dependentSliceFlag & 1u) << 4) | ((sp->temporalMvpEnabled & 1u) << 5) | ((sliceQpAbs & 0x3Fu) << 6) |
           ((uint32_t)(sp->sliceCbQpOffset & 0x1F) << 12) | ((uint32_t)(sp->sliceCrQpOffset & 0x1F) << 17);
    /* bits 24/25 (LastSliceOfTile/LastSliceOfTileColumn) intentionally 0; matches live iHD capture */

    /* DW4: deblocking / SAO / collocated / cabac-init / maxmerge word
       Codegen layout: DisableDeblocking[0], TcOffsetDiv2[1:4], BetaOffsetDiv2[5:8],
       Reserved137[9], LoopFilterAcrossSlices[10], SaoChroma[11], SaoLuma[12],
       MvdL1Zero[13], Islowdelay[14], CollocatedFromL0[15],
       ChromaLog2WeightDenom[16:18], LumaLog2WeightDenom[19:21],
       CabacInit[22], MaxMergeIdx[23:25], CollocatedRefIdx[26:28] */
    d[4] = (sp->disableDeblockingFilterFlag & 1u) | ((sp->tcOffsetDiv2 & 0xFu) << 1) |
           ((sp->betaOffsetDiv2 & 0xFu) << 5) | ((sp->sliceLoopFilterAcrossSlicesEnabled & 1u) << 10) |
           ((sp->saoChromaFlag & 1u) << 11) | ((sp->saoLumaFlag & 1u) << 12) |
           ((sp->mvdL1ZeroFlag & 1u) << 13) | ((sp->isLowDelay & 1u) << 14) |
           ((sp->collocatedFromL0Flag & 1u) << 15) |
           ((sp->chromalog2Weightdenom & 0x7u) << 16) | ((sp->lumaLog2WeightDenom & 0x7u) << 19) |
           ((sp->cabacInitFlag & 1u) << 22) |
           ((sp->maxmergeidx & 0x7u) << 23) |
           ((sp->collocatedRefIdx & 0x7u) << 26); /* DW4[26:28] CollocatedRefIdx */

    d[5] = sp->sliceHeaderLength & 0xFFFFu; /* DW5: SliceHeaderLength[15:0] */

    /* DW6: RoundIntra=5 [30:28], RoundInter=2 [27:26] — media-driver gen12
       HCP_SLICE_STATE_CMD ctor sets 0x10400000 and AddHcpSliceStateCmd never
       overwrites it, so every slice state Intel emits carries this value. */
    d[6] = 0x10400000u;

#ifndef KERNEL
    {
        const char *e = getenv("MVCS_HEVC_SLICE_DW6"); if (e) d[6] = (uint32_t)atoi(e);
        e = getenv("MVCS_HEVC_SLICE_DW7"); if (e) d[7] = (uint32_t)atoi(e);
    }
#endif

    return vcsCmdEmitBatch(buf, d, 13);
}

bool vcsCmdG12HcpVdControlState(MyIntelVCSCmdBuf *buf, bool initialization, bool memoryImplicitFlush) {
    uint32_t d[3] = {0};
    d[0] = 0x738A0001;
    d[1] = initialization ? 1u : 0u;
    d[2] = memoryImplicitFlush ? (1u << 2) : 0u;
    return vcsCmdEmitBatch(buf, d, 3);
}

bool vcsCmdG12HcpPipeModeSelect(MyIntelVCSCmdBuf *buf, bool decode) {
    uint32_t d[7] = {0};
    d[0] = 0x73800005; /* HCP_PIPE_MODE_SELECT, len=5 -> 7 dwords */
    /* DW1: CodecSelect[0], DeblockerStreamoutEnable[1], PakPipelineStreamoutEnable[2],
       PicStatusErrorReportEnable[3], CodecStandardSelect[7:5]
       (gen12 hwcmd: mhw_vdbox_hcp_hwcmd_g12_X.h HCP_PIPE_MODE_SELECT_CMD.DW1).
       ค่า CodecStandardSelect ของ HEVC ยังไม่ยืนยัน (override: MVCS_HCP_STD) */
    uint32_t stdSel = 0u;
#ifndef KERNEL
    {
        const char *e = getenv("MVCS_HCP_STD");
        if (e)
            stdSel = (uint32_t)atoi(e) & 7u;
    }
#endif
    d[1] = (decode ? 0u : (1u << 0)) | (stdSel << 5);
    /* DW2: MediaSoftResetCounterPer1000Clocks */
    d[2] = 0;
    /* DW3: PicStatusErrorReportId = 0 */
    d[3] = 0;
    /* DW4: Reserved */
    d[4] = 0;
    /* DW5: Reserved */
    d[5] = 0;
    /* DW6: PhaseIndicator=0, HevcSeparateTileProgramming=0, FrameReconstructionDisable=0 */
    d[6] = 0;
    return vcsCmdEmitBatch(buf, d, 7);
}

/* HCP_SURFACE_STATE: official codegen dwSize=5 (byteSize=20) =>
 * DW0 DwordLength=3 (hardcoded 0x73810003), exactly 5 DW emitted.
 * NOTE: emitting extra reserved DW desyncs the whole HCP program because the
 * engine advances by DwordLength+1; the trailing zeros are then re-read as the
 * next opcode. SurfaceId selects decoded (0) vs HEVC reference (5). */
bool vcsCmdG12HcpSurfaceStateEx(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t format,
                                uint32_t surfaceId) {
    uint32_t hwFormat = 4u; /* NV12 default (SURFACE_FORMAT_PLANAR4208) */
    uint32_t bytesPerSample = 1u;
    if (format == 9u) {
        hwFormat = 13u;
        bytesPerSample = 2u;
    } /* SURFACE_FORMAT_P010 */
    else if (format == 4u) {
        hwFormat = 4u;
        bytesPerSample = 1u;
    }
#ifndef KERNEL
    {
        const char *e = getenv("MVCS_HEVC_SURFFMT");
        if (e)
            hwFormat = (uint32_t)atoi(e) & 0x1Fu;
    }
#endif

    uint32_t pitch = width * bytesPerSample;
    /* U-plane offset: HEVC decoded surface is TileY; luma occupies whole
     * 32-row tile bands, so align height up to the next 32-row band, then to
     * 16 (matches iHD HCP_SURFACE_STATE: 240 -> 256). Ref: SURF DW2/DW3. */
    uint32_t yOffsetForUCb = (format == 9u || format == 4u)
        ? ((((height + 31u) / 32u * 32u) + 15u) / 16u * 16u)
        : 0u;

    uint32_t d[5] = {0};
    d[0] = 0x73810003;                                               /* DW0: DwordLength=3 -> 5 DW total */
    d[1] = ((pitch - 1u) & 0x1FFFFu) | ((surfaceId & 0xFu) << 28);   /* DW1: pitch[16:0], SurfaceId[31:28] */
    d[2] = ((yOffsetForUCb & 0x7FFFu)) | ((hwFormat & 0x1Fu) << 27); /* DW2: U offset[14:0], SurfaceFormat[31:27] */
    /* DW3: DefaultAlphaValue[15:0]=0xFFFF; YOffsetForVCr[31:16]=0 for 4:2:0
     * semi-planar (matches iHD HCP_SURFACE_STATE reference: 0x0000FFFF). */
    d[3] = 0xFFFFu; /* DW3: DefaultAlphaValue[15:0], YOffsetForVCr[31:16]=0 */
    d[4] = 0;                                           /* DW4: MMC disabled */
    return vcsCmdEmitBatch(buf, d, 5);
}

bool vcsCmdG12HcpSurfaceState(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t format,
                              uint32_t ggttOffset, bool linear) {
    (void)ggttOffset;
    (void)linear;
    return vcsCmdG12HcpSurfaceStateEx(buf, width, height, format, 0u);
}

static bool vcsCmdG12HcpPipeBufAddrEmit(MyIntelVCSCmdBuf *buf, uint32_t dstGgtt, uint32_t scratchGgtt,
                                     const uint32_t refs[8], uint32_t collocatedMvGgtt) {
    /* Attr values per iHD capture (va_exec_packets.bin, frame0):
       dst/meta-tile/sao/currentMV = 0x06, tile deblock = 0x0a,
       row-store line buffers = 0x1000 only (no MOCS bits), refs shared = 0x0a.
       Upper dwords (address-high) stay 0: this kext uses a small GGTT, unlike
       i915's (0x000000ff) — do not copy that marker. */
    const uint32_t kMocsWb = 6u;
    const uint32_t kMocsRef = 10u;
    const uint32_t kRowStore = 0x1000u;
    uint32_t d[121];
    memset(d, 0, sizeof(d));
    d[0] = 0x73820077; /* HCP_PIPE_BUF_ADDR_STATE, len=119 -> 121 dwords */

    /* DW1..2: DecodedPicture (4K-aligned address) */
    d[1] = dstGgtt & ~0xFFFu;
    d[3] = kMocsWb; /* attrs: 0x06 (iHD) */

    /* DW4..5: DeblockingFilterLineBuffer (64B) */
    d[4] = 0x00004000u;
    d[6] = 0x00001000u; /* attrs: bit12 = row-store scratch buffer (iHD capture) */

    /* DW7..8: DeblockingFilterTileLineBuffer — 256 KB slots (was 64 KB;
       1080p tile row-stores overran and collided with the next buffer). */
    d[7] = (scratchGgtt + 0x000000u) & ~0x3Fu;
    d[9] = kMocsWb;

    /* DW10..11: DeblockingFilterTileColumnBuffer */
    d[10] = (scratchGgtt + 0x040000u) & ~0x3Fu;
    d[12] = kMocsWb;

    /* DW13..14: MetadataLineBuffer */
    d[13] = 0x00000000u;
    d[15] = kMocsWb | 0x1000u; /* attrs: bit12 = row-store scratch buffer (iHD capture) */

    /* DW16..17: MetadataTileLineBuffer */
    d[16] = (scratchGgtt + 0x080000u) & ~0x3Fu;
    d[18] = kMocsWb;

    /* DW19..20: MetadataTileColumnBuffer */
    d[19] = (scratchGgtt + 0x0C0000u) & ~0x3Fu;
    d[21] = kMocsWb;

    /* DW22..23: SaoLineBuffer */
    d[22] = 0x00014000u;
    d[24] = kMocsWb | 0x1000u; /* attrs: bit12 = row-store scratch buffer (iHD capture) */

    /* DW25..26: SaoTileLineBuffer */
    d[25] = (scratchGgtt + 0x100000u) & ~0x3Fu;
    d[27] = kMocsWb;

    /* DW28..29: SaoTileColumnBuffer */
    d[28] = (scratchGgtt + 0x140000u) & ~0x3Fu;
    d[30] = kMocsWb;

    /* DW31..32: CurrentMotionVectorTemporalBuffer (bridge may retarget DW31
       to the per-picture slot inside the 4 MB MV pool). */
    d[31] = (scratchGgtt + 0x180000u) & ~0x3Fu;
    d[33] = kMocsWb;

    /* DW34..36: Reserved (0) */

    /* DW37..52: 8 ReferencePicture addresses (2 DW each) */
    for (int i = 0; i < 8; i++) {
        uint32_t addr = refs[i] ? (refs[i] & ~0x3Fu) : 0u;
        d[37 + i * 2] = addr;
        d[38 + i * 2] = 0; /* placeholder for second DW of pair (attrs at DW53) */
    }
    /* DW53: shared MOCS/attrs for all 8 refs */
    d[53] = kMocsRef;

    /* DW54..55: OriginalUncompressedPictureSource (encode-only) = 0 (decode) */
    /* DW57..58: StreamoutDataDestination */
    d[57] = 0;
    d[59] = 0;

    /* DW60..61: DecodedPictureStatusErrorBuffer */
    d[60] = (scratchGgtt + 0x1C0000u) & ~0x3Fu;
    d[62] = kMocsWb;

    /* DW63..64: LcuIldbStreamoutBuffer */
    d[63] = 0;
    d[65] = 0;

    /* DW66..81: CollocatedMotionVectorTemporalBuffer (8 x 2 DW) — 256 KB per
       collocated picture, list-order i matching ReferencePicture DW37..52.
       The bridge overwrites these with the real per-DPB-slot MV bases after
       emit; the default here only provides the stride/attrs shape. */
    for (int i = 0; i < 8; i++) {
        d[66 + i * 2] = collocatedMvGgtt ? ((collocatedMvGgtt + (uint32_t)i * 0x40000u) & ~0x3Fu) : 0u;
        d[67 + i * 2] = 0u;
    }
    d[82] = 0x06u;

    /* DW83..94: VP9-only buffers = 0 (HEVC) */
    /* DW95..96: Reserved (HSAO) = 0 */
    /* DW97: SaoRowstore attrs = 0 */
    /* DW98..99: FrameStatisticsStreamout (optional) = 0 */
    /* DW101..120: scalable/VP9/encode buffers = 0 */

    return vcsCmdEmitBatch(buf, d, 121);
}

bool vcsCmdG12HcpPipeBufAddr(MyIntelVCSCmdBuf *buf, uint32_t dstGgtt, uint32_t scratchGgtt, uint32_t refGgtt) {
    uint32_t refs[8];
    for (int i = 0; i < 8; i++)
        refs[i] = refGgtt;
    return vcsCmdG12HcpPipeBufAddrEmit(buf, dstGgtt, scratchGgtt, refs, 0u);
}


bool vcsCmdG12HcpIndObj(MyIntelVCSCmdBuf *buf, uint32_t ggtt, uint32_t size) {
    uint32_t d[29];
    memset(d, 0, sizeof(d));
    d[0] = 0x7383001b; /* HCP_IND_OBJ_BASE_ADDR, len=27 -> 29 dwords */
    /* DW1..2: HcpIndirectBitstreamObjectBaseAddress (SPLITBASEADDRESS4KBYTEALIGNED) */
    uint32_t base = ggtt & ~0xFFFu;
    d[1] = base;
    d[2] = 0; /* upper 32 bits of 64-bit base */
    /* DW3: HcpIndirectBitstreamObjectMemoryAddressAttributes — bits 1-6 index the
     * MOCS table (bit 0 is reserved). The iHD capture programs 0x06 (MOCS index
     * 3); the 0x000000ff that also appears in that packet is the *address high*
     * dword (DW2), not an attribute value. */
    d[3] = 0x06u;
    /* DW4..5: HcpIndirectBitstreamObjectAccessUpperBound (4K-aligned) */
    d[4] = (base + ((size + 0xFFFu) & ~0xFFFu)) & ~0xFFFu;
    d[5] = 0;
    /* DW6..7: HcpIndirectCuObjectBaseAddress = 0, DW8: its attributes = 0 */
    return vcsCmdEmitBatch(buf, d, 29);
}

bool vcsCmdG12HcpQmState(MyIntelVCSCmdBuf *buf) {
    /* Default QM (scaling_list=0): per media-driver AddHcpQmStateCmd — emits a
       QM_STATE command per (sizeid in 4x4/8x8/16x16/32x32 x 2 pred types x 3
       colors), with DC coeff 0 (4x4/8x8/default) and Q matrix all 0x10. Color
       dimension is skipped for sizeid=32x32 (luma only). */
    uint32_t d[18];
    for (uint32_t sizeId = 0; sizeId < 4; sizeId++) {
        for (uint32_t predType = 0; predType < 2; predType++) {
            for (uint32_t color = 0; color < 3; color++) {
                if (sizeId == 3 && color != 0)
                    break;
                memset(d, 0, sizeof(d));
                d[0] = 0x73840010; /* HCP_QM_STATE, len=16 -> 18 dwords (dwSize=18) */
                /* DcCoefficient is 0 for 4x4/8x8 and 16 (default IQ matrix) for 16x16/32x32. */
                uint32_t dcCoeff = (sizeId >= 2u) ? 16u : 0u;
                d[1] = (predType & 0x1u) | ((sizeId & 0x3u) << 1) | ((color & 0x3u) << 3) |
                       ((dcCoeff & 0xFFu) << 5);
                /* HCP_QM_STATE table layout (Intel mhw_vdbox_hcp_hwcmd_xe_lpm_plus.h):
                   "Dwords 2-17 form a table for the DCT coefficients, 4 8-bit
                   coefficients/DWord. Size 4x4 for SizeID0, Dwords 2-5.
                   Size 8x8 for SizeID1/2/3, Dwords 2-17."
                   With scaling_list_enable_flag = 0 every entry is programmed to
                   the same value = 16, and the dwords the selected SizeID does
                   not use stay 0 (the command ctor zeroes the matrix).
                   iHD capture (va_exec_packets.bin frame0) confirms: QM #0-5
                   (SizeID0) = DW2-5 0x10101010 + DW6-17 zero, QM #6-19 all
                   0x10101010. */
                uint32_t matrixEnd = (sizeId == 0u) ? 6u : 18u;
                for (uint32_t i = 2; i < matrixEnd; i++)
                    d[i] = 0x10101010u;
                if (!vcsCmdEmitBatch(buf, d, 18))
                    return false;
            }
        }
    }
    return true;
}

/* legacy entrypoint retained as a trampoline to the new implementation */
__attribute__((unused)) static int _qm_legacy_placeholder = 0;

/* appended no-op so the original single-pass body is fully replaced below */

bool vcsCmdG12HcpPicState(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t picParamGgtt) {
    uint32_t d[41];
    memset(d, 0, sizeof(d));
    d[0] = 0x73900027; /* HCP_PIC_STATE, len=39 -> 41 dwords */
    /* DW1: FrameWidthInMinCbMinus1 bits[10:0], FrameHeightInMinCbMinus1 bits[26:16].
       MinCb = 8 (log2MinCbSize=3), so minCb count = (dim+7)/8. */
    uint32_t wMinCb = (width + 7u) / 8u;
    uint32_t hMinCb = (height + 7u) / 8u;
    if (wMinCb > 0)
        wMinCb -= 1u;
    if (hMinCb > 0)
        hMinCb -= 1u;
    d[1] = ((wMinCb & 0x7FFu)) | ((hMinCb & 0x7FFu) << 16);
    /* DW2: MinCuSize[1:0]=3 (8px), CtbSize/LcuSize[3:3]=1 (64px),
       MinTuSize[5:4], MaxTuSize[7:6], MinPcmSize[9:8], MaxPcmSize[11:10],
       ChromaSubsampling[31:29]=1 (4:2:0) */
    d[2] = 3u | (1u << 2) | (0u << 4) | (3u << 6) | (0u << 8) | (0u << 10) | (1u << 29);
    /* DW5: BitDepthChromaMinus8[26:24], BitDepthLumaMinus8[29:27] (10-bit -> 2) */
    d[5] = (2u << 24) | (2u << 27);
    d[3] = picParamGgtt;
    return vcsCmdEmitBatch(buf, d, 41);
}


bool vcsCmdG12HcpPipeBufAddrRefs8(MyIntelVCSCmdBuf *buf, uint32_t dstGgtt, uint32_t scratchGgtt, const uint32_t refs[8],
                                 uint32_t collocatedMvGgtt) {
    return vcsCmdG12HcpPipeBufAddrEmit(buf, dstGgtt, scratchGgtt, refs, collocatedMvGgtt);
}

bool vcsCmdG12HcpTileState(MyIntelVCSCmdBuf *buf, uint32_t numTilesX, uint32_t numTilesY) {
    uint32_t d[17] = {0};
    d[0] = 0x7391000f;
    d[1] = ((numTilesY > 0 ? numTilesY - 1u : 0u) & 0x1Fu) | (((numTilesX > 0 ? numTilesX - 1u : 0u) & 0x1Fu) << 5);
    for (uint32_t j = 0; j < numTilesY; j++)
        d[7 + j / 4] |= (j & 0xFFu) << ((j % 4) * 8);
    return vcsCmdEmitBatch(buf, d, 17);
}

bool vcsCmdG12HcpTileCoding(MyIntelVCSCmdBuf *buf, uint32_t numTileColumns, uint32_t numTileRows,
                            uint32_t tileRow, uint32_t tileColumn, bool isLastTileOfColumn,
                            bool isLastTileOfRow) {
    return vcsCmdG12HcpTileCodingEx(buf, 1u, numTileColumns, tileRow, tileColumn,
                                    isLastTileOfColumn, isLastTileOfRow, 0u, 0u);
}

bool vcsCmdG12HcpTileCodingEx(MyIntelVCSCmdBuf *buf, uint32_t numActivePipes, uint32_t numTileColumns,
                              uint32_t tileRow, uint32_t tileColumn, bool isLastTileOfColumn, bool isLastTileOfRow,
                              uint32_t tileHeightMinCbMinus1, uint32_t tileWidthMinCbMinus1) {
    uint32_t d[20] = {0};
    /* Wa_14010222001 is active on ADL-P (InitAdlpMediaWa inherits InitTglMediaWa):
       iHD emits two dummy MI_VD_CONTROL_STATE packets with data=0 before every
       HCP_TILE_CODING. */
    if (!vcsCmdG12HcpVdControlState(buf, false, false) ||
        !vcsCmdG12HcpVdControlState(buf, false, false))
        return false;
    d[0] = 0x73950012;
    /* DW1[31:16] is NumOfTileColumnsInAFrame, which iHD fills from
       ucNumDecodePipes rather than the PPS tile-column count. */
    (void)numTileColumns;
    d[1] = (numActivePipes & 0xFFu) | ((numActivePipes & 0xFFFFu) << 16);
    d[2] = (tileColumn & 0x3FFu) | ((tileRow & 0x3FFu) << 16) |
           ((isLastTileOfRow ? 1u : 0u) << 30) | ((isLastTileOfColumn ? 1u : 0u) << 31);
    d[3] = (tileHeightMinCbMinus1 & 0x7FFu) | ((tileWidthMinCbMinus1 & 0x7FFu) << 16);
    return vcsCmdEmitBatch(buf, d, 20);
}

bool vcsCmdG12HcpRefIdx(MyIntelVCSCmdBuf *buf, uint32_t frameNum, uint32_t picId) {
    (void)frameNum; (void)picId;
    /* Kept for ABI/back-compat; emit a single zero-diff entry. */
    int8_t tb[1] = {0};
    uint8_t sl[1] = {(uint8_t)(picId & 0x7u)};
    return vcsCmdG12HcpRefIdxEx(buf, 0u, 1u, tb, sl);
}

bool vcsCmdG12HcpRefIdxDummyEx(MyIntelVCSCmdBuf *buf) {
    uint32_t d[18];
    memset(d, 0, sizeof(d));
    d[0] = 0x73920010; /* HCP_REF_IDX_STATE, len=16 -> 18 dwords */
    return vcsCmdEmitBatch(buf, d, 18);
}

bool vcsCmdG12HcpRefIdxEx(MyIntelVCSCmdBuf *buf, uint32_t listNum, uint32_t activeCount,
                          const int8_t tbValues[], const uint8_t refSlots[]) {
    uint32_t d[18];
    memset(d, 0, sizeof(d));
    d[0] = 0x73920010; /* HCP_REF_IDX_STATE, len=16 -> 18 dwords */
    if (activeCount == 0) activeCount = 1;
    if (activeCount > 16) activeCount = 16;
    /* DW1: Refpiclistnum bit0, NumRefIdxActiveMinus1 bits1-4 */
    d[1] = (listNum & 0x1u) | (((activeCount >= 1 ? activeCount - 1 : 0) & 0xFu) << 1);
    for (unsigned i = 0; i < 16; i++) {
        uint32_t entry = 0;
        if (i < activeCount && tbValues && refSlots) {
            int8_t tb = tbValues[i];
            uint8_t slot = refSlots[i] & 0x7u;
            /* BottomFieldFlag (bit15) means "not a bottom field" - the Intel
             * driver sets it from RefBottomFieldFlag inverted
             * (mhw_vdbox_hcp_generic.h: BottomFieldFlag = flag ? 0 : 1), so a
             * progressive reference carries 1. */
            entry = (uint32_t)(uint8_t)tb | ((uint32_t)slot << 8) | (1u << 15);
        }
        d[2 + i] = entry;
    }
    return vcsCmdEmitBatch(buf, d, 18);
}

bool vcsCmdG12HcpWeightOffset(MyIntelVCSCmdBuf *buf, uint32_t listNum,
                              const int8_t *lumaWeight, const int16_t *lumaOffset,
                              const int8_t *chromaWeight, const int16_t *chromaOffset,
                              uint32_t chromaDenom, uint32_t activeCount) {
    /* Gen12 HCP_WEIGHTOFFSET_STATE: DW2..17 luma entries
     * (delta[7:0] | offset[15:8] | offset MSByte[31:24]), DW18..33 chroma
     * entries (C0/C1 delta+offset bytes), DW34..41 chroma offset MSBytes. */
    uint32_t d[42];
    int32_t co[16][2] = {{0}};
    memset(d, 0, sizeof(d));
    d[0] = 0x73930028; /* HCP_WEIGHTOFFSET_STATE, len=40 -> 42 dwords */
    d[1] = listNum & 1u;
    if (activeCount > 16u)
        activeCount = 16u;
    uint32_t denom = chromaDenom & 7u;
    uint32_t base = 1u << denom;
    for (uint32_t i = 0; i < 16u; i++) {
        int32_t lw = (i < activeCount && lumaWeight) ? lumaWeight[i] : 0;
        int32_t lo = (i < activeCount && lumaOffset) ? lumaOffset[i] : 0;
        d[2 + i] = ((uint32_t)lw & 0xFFu) |
                   (((uint32_t)lo & 0xFFu) << 8) |
                   (((uint32_t)(lo >> 8) & 0xFFu) << 24);
        int32_t cw[2] = {0, 0};
        if (i < activeCount && chromaWeight) {
            cw[0] = chromaWeight[2 * i];
            cw[1] = chromaWeight[2 * i + 1];
        }
        /* H.265 Eq. 7-56: HW takes ChromaOffset, not delta_chroma_offset. */
        for (uint32_t j = 0; j < 2u; j++) {
            int32_t raw = (i < activeCount && chromaOffset) ? chromaOffset[2 * i + j] : 0;
            int32_t w = (int32_t)base + cw[j];
            int32_t v = 128 + raw - ((128 * w) >> denom);
            co[i][j] = (v < -128) ? -128 : ((v > 127) ? 127 : v);
        }
        d[18 + i] = ((uint32_t)cw[0] & 0xFFu) |
                    (((uint32_t)co[i][0] & 0xFFu) << 8) |
                    (((uint32_t)cw[1] & 0xFFu) << 16) |
                    (((uint32_t)co[i][1] & 0xFFu) << 24);
    }
    for (uint32_t k = 0; k < 8u; k++) {
        uint32_t r0 = 2u * k, r1 = r0 + 1u;
        d[34 + k] = (((uint32_t)co[r0][0] >> 8) & 0xFFu) |
                    ((((uint32_t)co[r1][0] >> 8) & 0xFFu) << 8) |
                    ((((uint32_t)co[r0][1] >> 8) & 0xFFu) << 16) |
                    ((((uint32_t)co[r1][1] >> 8) & 0xFFu) << 24);
    }
    return vcsCmdEmitBatch(buf, d, 42);
}

bool vcsCmdG12HcpSliceState(MyIntelVCSCmdBuf *buf, uint32_t sliceCount) {
    uint32_t d[13];
    memset(d, 0, sizeof(d));
    d[0] = 0x7394000b; /* HCP_SLICE_STATE, len=11 -> 13 dwords */
    /* DW1: SliceStartCtbX bits[9:0], SliceStartCtbY bits[25:16] */
    d[1] = 0;
    /* DW3: SliceType[1:0]=2 (I), LastSliceOfPic[2], SliceQp[11:6], offsets above */
    uint32_t sliceQp = 26u;
    d[3] = 2u | (1u << 2) | ((sliceQp & 0x3Fu) << 6);
    d[5] = 0;
    d[6] = 0;
    (void)sliceCount;
    return vcsCmdEmitBatch(buf, d, 13);
}


/*
 * VP9 on Gen12 uses the HCP VP9 picture state command (opcode 0x73b0),
 * NOT the HCP (HEVC) picture state command (opcode 0x7390). The two have
 * different DWORD count (43 vs 41) and completely different field map.
 * Emit the Intel media-driver gen12 layout, dwSize=42 -> 43 dwords, with
 * only the frame dimensions populated (DW1 = FrameWidth-1 | (FrameHeight-1)<<16),
 * the rest left at the gen12 default (0) pending a VP9 clip/vectors.
 * No probability/segment data here; segment probabilities are programmed via
 * vcsCmdVp9SliceState (HCP_VP9_SEGMENT_STATE) below.
 *
 * Reference: mhw_vdbox_hcp_g12_X.cpp AddHcpVp9PicStateCmd() (Intel media-driver gen12).
 * dwSize=42 -> 43 dwords total.
 *
 * Field layout (best knowledge; needs hardware validation against a VP9 clip):
 *   DW1:  FrameWidthMinus1[15:0] | FrameHeightMinus1[31:16]
 *   DW2:  FrameWidthMinus1[15:0] | FrameHeightMinus1[31:16] (duplicate for SW)
 *   DW3:  ShowFrame[0] | ErrorResilient[1] | ... (frame control flags)
 *   DW4:  LoopFilterLevel[7:0] | LoopFilterSharpness[8:10] | ...
 *   DW5:  Log2TileCols[12:14] | Log2TileRows[15:17] | ...
 *   DW6:  FrameContextIndex[0:1] | ... (reference frame info)
 *   DW7:  RefFrameSignBias[0:3] | ... (4 reference frames)
 *   DW8:  RefFrameMap[0:7] (8 bytes, packed)
 *   DW9:  RefFrameMap[8:15] (8 bytes, packed)
 *   DW10: RefFrameMap[16:23] (8 bytes, packed)
 *   DW11: SegmentationEnabled[0] | ... (segmentation flags)
 *   DW12-DW42: Reserved (0)
 *
 * picParamGgtt is reserved for future VP9 picture-param buffer support.
 */
bool vcsCmdVp9PicState(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t picParamGgtt) {
    (void)picParamGgtt;
    uint32_t d[43];
    memset(d, 0, sizeof(d));
    d[0] = 0x73b0002a; /* HCP_VP9_PIC_STATE, len=42 -> 43 dwords */
    uint32_t w = (width > 0u) ? (width - 1u) : 0u;
    uint32_t h = (height > 0u) ? (height - 1u) : 0u;
    d[1] = (w & 0x3FFFu) | ((h & 0x3FFFu) << 16);
    /* DW11 default in gen12 init: signals single-pass / no segments */
    d[2] = (w & 0x3FFFu) | ((h & 0x3FFFu) << 16);
    /* DW3: frame control flags — show_frame=1 (keyframe-like), error_resilient=0 */
    d[3] = (1u << 0);
    /* DW4: loop filter level/sharpness — default 0 (no filtering) */
    d[4] = 0;
    /* DW5: tile columns/rows — single tile by default */
    d[5] = 0;
    /* DW6: frame context index — 0 (default) */
    d[6] = 0;
    /* DW7: ref frame sign bias — all 0 (forward prediction) */
    d[7] = 0;
    /* DW8-DW10: ref frame map — all 0 (invalid slots) */
    d[8] = 0;
    d[9] = 0;
    d[10] = 0;
    /* DW11: segmentation — disabled (0) = keyframe-like baseline */
    d[11] = 0;
    return vcsCmdEmitBatch(buf, d, 43);
}

/*
 * Emit the gen12 HCP_VP9_SEGMENT_STATE command (opcode 0x73b2), dwSize=8 -> 9 dwords.
 * VP9 has no HEVC-style HCP slice state; this command carries the 8 segments'
 * QIndex/Delta/Filter bits (all zero defaults = keyframe-like baseline) and
 * must be batched before the pipeline flush.
 *
 * Reference: mhw_vdbox_hcp_g12_X.cpp AddHcpVp9SegmentStateCmd() (Intel media-driver gen12).
 * dwSize=8 -> 9 dwords total.
 *
 * Field layout (best knowledge; needs hardware validation against a VP9 clip):
 *   DW1-DW7: Segment 0-7 QIndex/Delta/Filter bits (packed, all 0 = baseline)
 *   DW8: Reserved (0)
 *
 * sliceCount is reserved for future multi-segment VP9 support.
 */
bool vcsCmdVp9SliceState(MyIntelVCSCmdBuf *buf, uint32_t sliceCount) {
    (void)sliceCount;
    uint32_t d[9];
    memset(d, 0, sizeof(d));
    d[0] = 0x73b20008; /* HCP_VP9_SEGMENT_STATE, len=8 -> 9 dwords */
    /* DW7 = 0x2 per gen12 init (indicating "valid segment data present") */
    /* DW1-DW7: 8 segments, all zero = keyframe-like baseline (QIndex=0, no delta) */
    d[1] = 0;
    d[2] = 0;
    d[3] = 0;
    d[4] = 0;
    d[5] = 0;
    d[6] = 0;
    d[7] = 0;
    d[8] = 0;
    return vcsCmdEmitBatch(buf, d, 9);
}

bool vcsCmdG12HcpBsdObject(MyIntelVCSCmdBuf *buf, uint32_t sliceOffset, uint32_t sliceSize, uint32_t headerBytes,
                           uint32_t dataBitOffset, bool lastSlice) {
    uint32_t d[3];
    memset(d, 0, sizeof(d));
    d[0] = 0x73a00001; /* HCP_BSD_OBJECT, len=1 -> 3 dwords */
    /* DW1: IndirectBsdDataLength */
    d[1] = sliceSize;
    /* DW2: IndirectDataStartAddress bits[28:0] */
    d[2] = sliceOffset & 0x1FFFFFFFu;
    (void)headerBytes;
    (void)dataBitOffset;
    (void)lastSlice;
    return vcsCmdEmitBatch(buf, d, 3);
}


/*
 * ─── Gen12 HuC S2L front-end commands ───
 *  Opcodes/dwSize from mhw_vdbox_huc_hwcmd_g12_X.cpp codegen Init() and the
 *  struct dwSize in mhw_vdbox_huc_hwcmd_g12_X.h. Address fields use
 *  HUC_GENERAL_STATE_SHIFT=6 (64B) and HUC_UPPER_BOUND_STATE_SHIFT=12 (4KB).
 *  Field semantics from mhw_vdbox_huc_generic.h AddHuc*Cmd().
 */

bool vcsCmdG12HucPipeModeSelect(MyIntelVCSCmdBuf *buf, bool streamOutEnable) {
    uint32_t d[2];
    memset(d, 0, sizeof(d));
    d[0] = 0x75800001; /* HUC_PIPE_MODE_SELECT, dwSize=3 -> DwordLength=1 */
    d[1] = streamOutEnable ? (1u << 4) : 0u;
    return vcsCmdEmitBatch(buf, d, 2);
}

bool vcsCmdG12HucImemState(MyIntelVCSCmdBuf *buf, uint32_t kernelDescriptor) {
    uint32_t d[5];
    memset(d, 0, sizeof(d));
    d[0] = 0x75810003; /* HUC_IMEM_STATE, dwSize=5 -> DwordLength=3 */
    d[4] = kernelDescriptor & 0xFFu;
    return vcsCmdEmitBatch(buf, d, 5);
}

bool vcsCmdG12HucDmemState(MyIntelVCSCmdBuf *buf, uint32_t dmemSrcGgtt, uint32_t dmemOffset, uint32_t dataLength) {
    uint32_t d[6];
    memset(d, 0, sizeof(d));
    d[0] = 0x75820004; /* HUC_DMEM_STATE, dwSize=6 -> DwordLength=4 */
    /* DW1..2: data source base address, 64B aligned (bits 6..47) */
    d[1] = dmemSrcGgtt & ~0x3Fu;
    d[2] = 0;
    /* DW3: MOCS = uncached */
    d[3] = 2u;
    /* DW4: HucDataDestinationBaseAddress = offset >> 6 (bits 6..16) */
    d[4] = ((dmemOffset >> 6) & 0x7FFu) << 6;
    /* DW5: HucDataLength = length >> 6 (bits 6..16) */
    d[5] = ((dataLength >> 6) & 0x7FFu) << 6;
    return vcsCmdEmitBatch(buf, d, 6);
}

bool vcsCmdG12HucVirtualAddrState(MyIntelVCSCmdBuf *buf, uint32_t region0Ggtt) {
    uint32_t d[49];
    memset(d, 0, sizeof(d));
    d[0] = 0x7584002f; /* HUC_VIRTUAL_ADDR_STATE, dwSize=49 -> DwordLength=47 */
    /* Region 0 occupies DW1..3: base address (4KB aligned, bits 12..47) + attrs */
    d[1] = region0Ggtt & ~0xFFFu;
    d[2] = 0;
    /* DW3 (region 0 attrs): MOCS = 0 */
    return vcsCmdEmitBatch(buf, d, 49);
}

bool vcsCmdG12HucIndObjBaseAddr(MyIntelVCSCmdBuf *buf, uint32_t bitstreamGgtt, uint32_t dataSize) {
    uint32_t d[11];
    memset(d, 0, sizeof(d));
    d[0] = 0x75850009; /* HUC_IND_OBJ_BASE_ADDR_STATE, dwSize=11 -> DwordLength=9 */
    /* DW1..2: stream-in object base address, 4KB aligned */
    d[1] = bitstreamGgtt & ~0xFFFu;
    d[2] = 0;
    /* DW3: stream-in attributes (MOCS = uncached) */
    d[3] = 2u;
    /* DW4..5: stream-in access upper bound, 4KB aligned end address */
    d[4] = (bitstreamGgtt + ((dataSize + 0xFFFu) & ~0xFFFu)) & ~0xFFFu;
    return vcsCmdEmitBatch(buf, d, 11);
}

/*
 * ─────────────────────────────────────
 *  Phase 10 — Gen12-accurate MFX AVC decode sequence
 * ─────────────────────────────────────
 *  DW0 opcodes/dwSize อ้างอิง mhw_vdbox_mfx_hwcmd_g12_X.h
 *  (คำนวณจาก codegen enums — ไม่ copy โค้ด Intel)
 *  p4b: แก้ field encoding ตาม layout จริง (สาเหตุ readback=0)
 */

static bool vcsCmdG12MfxWait(MyIntelVCSCmdBuf *buf) {
    /* DW0: len=0, SubOpcode=0<<16, subtype MFXSINGLEDW=1<<27, type=3<<29 */
    return vcsCmdEmit(buf, 0x68000000u);
}

/* MFX_WAIT — single-dword command; Gen12 ต้องมีทั้งก่อนและหลัง PIPE_MODE_SELECT */

bool vcsCmdG12PipeModeSelect(MyIntelVCSCmdBuf *buf, bool hevc) {
    if (!vcsCmdG12MfxWait(buf))
        return false;
    uint32_t d[5] = {0};
    d[0] = 0x70000003; /* len=3 → 5 dwords total */
    /* DW1: StandardSelect=AVC(2) bits0-3, CodecSelect=decode(0) bit4,
     *      Pre/PostDeblockOutEnable bits8-9, PicErrorStatusReportEnable bit11,
     *      DecoderModeSelect=VLD(0) bits15-16,
     *      DecoderShortFormatMode=1 (long format) bit17
     *
     *  FIX: StandardSelect must be CodecHal_GetStandardFromMode(mode)
     *       (media_defs.h CODECHAL_STANDARD): AVC=2, HEVC=CODECHAL_HCP_BASE=64,
     *       VP9=65. MFX_PIPE_MODE_SELECT dispatches the whole VDBOX to the
     *       right codec class — MPEG-2(0) here wedged the engine on every
     *       HEVC submission (deterministic AU0 rc=-2, verified on 4.4.267). */
    d[1] = (hevc ? 64u : 2u) | (1u << 9) | (1u << 11) | (1u << 17);
    /* DECODER_SHORT_FORMAT_MODE (bit17): ชื่อฟิลด์ INVERTED กับความหมายจริง!
     * media-driver G12 AddMfxPipeModeSelectCmd เขียน DecoderShortFormatMode =
     * !bShortFormatInUse; codechal_decode_avc ตั้ง bShortFormatInUse=false
     * สำหรับ AVC VLD long format → driver เขียน 1 (comment ฝั่ง encode ยืนยัน:
     * "This bit is set to be long format"). เรา emit long-format commands
     * (MFX_AVC_SLICE_STATE + MFD_AVC_BSD_OBJECT, ไม่มี DPB_STATE) → bit17=1.
     * (ทดสอบค่า 1 ครั้งก่อนพังเพราะ bug headerBytes ยังค้าง — confounded) */
    d[3] = 0; /* DW3: media-driver leaves 0 for decode */
    return vcsCmdEmitBatch(buf, d, 5) && vcsCmdG12MfxWait(buf);
}

bool vcsCmdG12SurfaceState(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t pitch) {
    return vcsCmdG12SurfaceStateFmt(buf, width, height, pitch, 4u); /* NV12 */
}

bool vcsCmdG12SurfaceStateFmt(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t pitch,
                              uint32_t surfFmt) {
    /* 6 dwords — decoded picture surface (NV12 / P010, linear or TileY) */
    uint32_t d[6] = {0};
    d[0] = 0x70010004; /* len=4 → 6 dwords total */
    d[1] = 0;          /* SurfaceId=0 decoded+ref */
    d[2] = (((width - 1) & 0x3FFF) << 4) | (((height - 1) & 0x3FFF) << 18);
    d[3] = (1u << 0) |                      /* TileWalk=Y (MUST 1 per spec) */
           (1u << 1) |                      /* TiledSurface=1 (MFX ignores but spec says always 1) [P15] */
           (0u << 2) |                      /* HalfPitchForChroma=0 */
           (((pitch - 1) & 0x1FFFF) << 3) | /* SurfacePitch = pitch-1 */
           (1u << 27) |                     /* InterleaveChroma (NV12/P010) */
           ((surfFmt & 0xF) << 28);         /* SurfaceFormat: NV12=4, P010=9 */
    /* YOffsetForUCb/VCr: chroma plane origin in units of Y rows
     * (media-driver: (UPlaneOffset - dwOffset)/pitch + RenderOffset, aligned to 16).
     * For TileY NV12 the luma plane occupies whole 32-row tile bands, so this
     * is ALIGN(CEIL(h/32)*32, 16), NOT h. Programming h makes the engine
     * write the chroma plane starting at row h (over the luma padding rows)
     * and shifts UV down 16 rows (720p verified: Y intact, last 16 chroma
     * rows never written). 128x96 (96 == aligned) is unaffected. */
    uint32_t yPlaneRows = (((height + 31u) / 32u * 32u) + 15u) / 16u * 16u;
    d[4] = yPlaneRows & 0x7FFF;             /* YOffsetForUCb */
    d[5] = yPlaneRows & 0xFFFF;             /* YOffsetForVCr */
    return vcsCmdEmitBatch(buf, d, 6);
}

bool vcsCmdG12PipeBufAddr(MyIntelVCSCmdBuf *buf, uint32_t dstGgtt, uint32_t scratchGgtt, uint32_t refGgtt) {
    /* 68 dwords
     * Attribute DWs ของ buffer ที่ใช้จริงต้องมี MOCS index — Gen11+ PTE
     * ไม่มี cache bits (MOCS คุมเดี่ยว); i915 gen12_mocs_table index 2 =
     * WB L3+LLC. ช่องที่ไม่มี buffer/feature ปิด (orig pic, streamout,
     * ILDB×2, scaled ref, slice-size streamout) driver ปล่อย 0 เช่นกัน */
    const uint32_t kMocsWb = 2;
    uint32_t d[68];
    memset(d, 0, sizeof(d));
    d[0] = 0x70020042; /* len=66 → 68 dwords total */
    /* address fields = bits6-31 → addr>>6 (MHW_VDBOX_MFX_GENERAL_STATE_SHIFT=6,
     * ใช้กับ refs ด้วย — resourceParams.dwLsbNum ตั้งรวมทั้ง command) */
    /* [P5] MFX_NODEBPRE=1: deblock ON → pre-deb output unused, driver leaves
     * it NULL; pointing it at dst risks cross-stage write contention */
#ifdef KERNEL
    const int nodebpre = 0; /* env gates are user-space test-only */
#else
    const int nodebpre = getenv("MFX_NODEBPRE") != NULL;
#endif
    d[1] = nodebpre ? 0 : (dstGgtt & ~0x3Fu); /* DW1  Pre-deblock output [P14: in-place bits6-31] */
    d[3] = nodebpre ? 0 : kMocsWb;            /* DW3  Pre-deblock attributes */
    d[4] = dstGgtt & ~0x3Fu;                  /* DW4  Post-deblock output [P14] */
    d[6] = kMocsWb;                           /* DW6  Post-deblock attributes */
    /* DW7 original picture = n/a สำหรับ decode */
    /* DW10 streamout = ไม่มี */
    d[13] = (scratchGgtt + 0u) & ~0x3Fu;   /* DW13 Intra row store scratch [P14] */
    d[15] = kMocsWb;                          /* DW15 Intra RS attributes */
    d[16] = (scratchGgtt + 0x40000u) & ~0x3Fu; /* DW16 Deblock row store scratch [P14] */
    d[18] = kMocsWb;                          /* DW18 Deblock RS attributes */
    /* DW19..DW50 = ReferencePicture0..15 (2 dwords ต่อรูป) — IDR ไม่มี ref จริง
     * แต่ใส่ address ที่ valid ไว้ให้ครบ */
    for (int i = 0; i < 16; i++) {
        d[19 + i * 2] = refGgtt ? (refGgtt & ~0x3Fu) : 0; /* [P14 in-place] */
    }
    d[51] = kMocsWb;                          /* DW51 Ref picture MOCS (ตัวเดียวรวม 16 ref) */
    d[52] = (scratchGgtt + 0x80000u) & ~0x3Fu; /* DW52 MB error/status buffer [P14] */
    d[54] = kMocsWb;                          /* DW54 MB status attributes */
    return vcsCmdEmitBatch(buf, d, 68);
}

/*
 * DPB sanity: every reference GVA must be 64-byte aligned (bits 5..0 == 0).
 * Returns number of offending slots; 0 = all clear.
 */
int vcsDpbSanityCheck(const uint32_t refs[16]) {
    int bad = 0;
    for (int i = 0; i < 16; i++) {
        if (refs[i] & 0x3F)
            bad++;
    }
    return bad;
}

/* DPB variant: caller supplies 16 pre-masked, pre-aligned reference GGTT addresses.
 * Same DW layout as vcsCmdG12PipeBufAddr — only the ReferencePicture array differs. */
bool vcsCmdG12PipeBufAddrRefs(MyIntelVCSCmdBuf *buf, uint32_t dstGgtt, uint32_t scratchGgtt, const uint32_t refs[16]) {
    const uint32_t kMocsWb = 2;
    uint32_t d[68];
    memset(d, 0, sizeof(d));
    d[0] = 0x70020042;
#ifdef KERNEL
    const int nodebpre = 0;
#else
    const int nodebpre = getenv("MFX_NODEBPRE") != NULL;
#endif
    d[1] = nodebpre ? 0 : (dstGgtt & ~0x3Fu);
    d[3] = nodebpre ? 0 : kMocsWb;
    d[4] = dstGgtt & ~0x3Fu;
    d[6] = kMocsWb;
    d[13] = scratchGgtt & ~0x3Fu;             /* DW13 Intra row store scratch [P14] */
    d[15] = kMocsWb;
    d[16] = (scratchGgtt + 0x40000) & ~0x3Fu; /* DW16 Deblock row store scratch [P14] */
    d[18] = kMocsWb;
    for (int i = 0; i < 16; i++) {
        d[19 + i * 2] = refs[i] & ~0x3Fu; /* enforce 64B align at emit time too */
    }
    d[51] = kMocsWb;
    d[52] = (scratchGgtt + 0x80000) & ~0x3Fu; /* DW52 MB error/status buffer [P14] */
    d[54] = kMocsWb;
    return vcsCmdEmitBatch(buf, d, 68);
}

bool vcsCmdG12IndObj(MyIntelVCSCmdBuf *buf, uint32_t ggtt, uint32_t size, uint32_t mvGgtt, uint32_t mvSize) {
    /* 26 dwords — bitstream (IA) + indirect MV objects
     * field เป็น bits12-31 → shift >>12 (4KB granular)
     * DW layout: IA base/high/MOCS/upperBound/upperHigh = DW1-5;
     *            MV base/high/MOCS/upperBound/upperHigh = DW6-10
     * (IT-Coeff DW11-15 / IT-Dblk DW16-20 ใช้เฉพาะ IT mode,
     *  PAK-BSE DW21-25 เฉพาะ encode → 0 ทั้งหมดตาม driver VLD path) */
    const uint32_t kMocsWb = 2;
    uint32_t d[26];
    memset(d, 0, sizeof(d));
    d[0] = 0x70030018;     /* len=24 → 26 dwords total */
    d[1] = ggtt & ~0xFFFu; /* IA object base bits12-31 [P14 in-place] */
    /* upper bound = base+size ปัดขึ้น 4KB, เก็บที่ DW4 (bits12-31) */
    d[4] = (ggtt + ((size + 0xFFFu) & ~0xFFFu)) & ~0xFFFu;
    d[3] = kMocsWb;                                            /* IA attributes: MOCS bits0-6 */
    d[6] = mvGgtt & ~0xFFFu;                                   /* MV object base [P14] */
    d[8] = kMocsWb;                                            /* MV attributes */
    d[9] = (mvGgtt + ((mvSize + 0xFFFu) & ~0xFFFu)) & ~0xFFFu; /* MV upper bound [P14] */
    return vcsCmdEmitBatch(buf, d, 26);
}

/*
 * MFX_BSP_BUF_BASE_ADDR_STATE — 10 dwords (dwSize=10, SubOpcodeB=4)
 * driver ส่งหลัง IND_OBJ ทุกเฟรม decode: BSD/MPC row store + MPR row store
 * scratch (ขนาด picWidthInMB * 2 * 64 ต่ออัน — เทียบ AllocateVariableResources)
 * ถ้าขาดคำสั่งนี้ VDBOX ไม่รู้จะพัก intermediate data ที่ไหน → decode ไม่ออก
 *
 * Layout per iHD mhw_vdbox_mfx_hwcmd_g12_X.h (MFX_BSP_BUF_BASE_ADDR_STATE_CMD):
 * DW1 bits[31:6] = BSD/MPC base [31:6], DW2 bits[15:0] = [47:32]
 * DW3 bits[6:0]=MOCS, bit12=CacheSelect (0=LLC,1=internal), bits[14:13]=Tile
 * DW4/DW5/DW6 = MPR row store (same layout)
 * DW7-DW9 = Bitplane read buffer (unused for AVC decode)
 */
bool vcsCmdG12BspBufBaseAddr(MyIntelVCSCmdBuf *buf, uint32_t bsdMpcGgtt, uint32_t mprGgtt) {
    const uint32_t kMocsWb = 2; /* Gen12 MOCS index 2: WB LLC/eLLC (matches other MFX state) */
    uint32_t d[10];
    memset(d, 0, sizeof(d));
    d[0] = 0x70040008;          /* len=8 → 10 dwords, SubOpB=4, SubOpA=0, MFX common, pipeline=2, type=3 */
    d[1] = bsdMpcGgtt & ~0x3Fu; /* DW1: BSD/MPC row store base [31:6] */
    d[2] = 0;                   /* DW2: base [47:32] (GGTT is 32-bit) */
    d[3] = kMocsWb;             /* DW3: MOCS=2 WB, CacheSelect=0 (LLC), tile=linear */
    d[4] = mprGgtt & ~0x3Fu;    /* DW4: MPR row store base [31:6] */
    d[5] = 0;                   /* DW5: base [47:32] */
    d[6] = kMocsWb;             /* DW6: MOCS=2 WB, CacheSelect=0 (LLC), tile=linear */
    /* DW7-DW9: Bitplane read buffer — not used for AVC decode, left zero */
    return vcsCmdEmitBatch(buf, d, 10);
}

/*
 * MFX_QM_STATE — 18 dwords ต่อคำสั่ง (dwSize=18, SubOpcodeB=7); AVC decode
 * ต้องส่ง 4 ตัวตาม driver (AddMfxQmCmd): intra4x4 / inter4x4 / intra8x8 / inter8x8
 * ใช้ default matrix ของ H.264 spec (stream ไม่มี custom scaling list)
 */
static const uint8_t sG12QmIntra8x8[64] = {
    6,  10, 13, 16, 18, 23, 25, 27, 10, 11, 16, 18, 23, 25, 27, 29, 13, 16, 18, 23, 25, 27,
    29, 31, 16, 18, 23, 25, 27, 29, 31, 33, 18, 23, 25, 27, 29, 31, 33, 36, 23, 25, 27, 29,
    31, 33, 36, 38, 25, 27, 29, 31, 33, 36, 38, 40, 27, 29, 31, 33, 36, 38, 40, 42,
};
static const uint8_t sG12QmInter8x8[64] = {
    9,  13, 15, 17, 19, 21, 22, 24, 13, 13, 17, 19, 21, 22, 24, 25, 15, 17, 19, 21, 22, 24,
    25, 27, 17, 19, 21, 22, 24, 25, 27, 28, 19, 21, 22, 24, 25, 27, 28, 30, 21, 22, 24, 25,
    27, 28, 30, 32, 22, 24, 25, 27, 28, 30, 32, 33, 24, 25, 27, 28, 30, 32, 33, 35,
};

bool vcsCmdG12QmState(MyIntelVCSCmdBuf *buf) {
    uint32_t d[18];

    /* 4x4: 3 lists × 16 bytes (Y/Cb/Cr) — default H.264 = flat 16 */
    for (uint32_t type = 0; type <= 1; type++) {
        memset(d, 0, sizeof(d));
        d[0] = 0x70070010; /* len=16 → 18 dwords, SubOpB=7, pipeline=2, type=3 */
        d[1] = type;       /* 0=intra4x4, 1=inter4x4 */
        uint8_t *m = (uint8_t *)&d[2];
        for (int i = 0; i < 48; i++)
            m[i] = 16; /* 3 lists × 16 */
        if (!vcsCmdEmitBatch(buf, d, 18))
            return false;
    }

    /* 8x8: 64 bytes ต่อคำสั่ง
     * [FIX 2026-11-01] stream ที่ไม่มี custom scaling list ต้องส่ง FLAT 16 เท่านั้น
     * ถ้าใส่ default H.264 matrix (6..42 / 9..35) HW จะ dequant เกิน -> contrast
     * หาย ~17% (PSNR 21dB); flat = bit-exact กับ ffmpeg (MD5 d88b9dc9...)
     * MFX_QM_DEFAULT=1 (userspace) เก็บไว้เทสย้อนหลังเท่านั้น */
#ifdef KERNEL
    bool qmFlat = true;
#else
    bool qmFlat = getenv("MFX_QM_DEFAULT") == NULL;
#endif
    for (uint32_t type = 2; type <= 3; type++) {
        memset(d, 0, sizeof(d));
        d[0] = 0x70070010; /* len=16 → 18 dwords */
        d[1] = type;       /* 2=intra8x8, 3=inter8x8 */
        if (qmFlat) {
            memset(&d[2], 16, 64);
        } else {
            const uint8_t *src = (type == 2) ? sG12QmIntra8x8 : sG12QmInter8x8;
            memcpy(&d[2], src, 64);
        }
        if (!vcsCmdEmitBatch(buf, d, 18))
            return false;
    }
    return true;
}

/*
 * MFD_AVC_PICID_STATE — 2 dwords (เทียบ AddMfdAvcPicidCmd)
 * driver ส่งก่อน AVC_IMG_STATE ทุกเฟรม — remapping ปิดสำหรับ decode ปกติ
 */
bool vcsCmdG12MfxAvcRefIdxState(MyIntelVCSCmdBuf *buf, uint32_t listSelect, const uint8_t *entries,
                                uint32_t activeCount) {
    /* Intel spec mhw_vdbox_mfx_hwcmd_g12_X.h: MFX_AVC_REF_IDX_STATE_CMD, dwSize = 10.
       DW1 refpiclist_select, DW2..DW9 = ReferenceListEntry[8] = 8 dwords = 32
       one-byte entries (iHD decode_avc_slice_packet.h: AvcRefListWrite::UC[32]).
       Entry byte layout: bit0 bottomField, bits1-4 frameStoreID, bit5
       fieldPicFlag, bit6 longTermFlag, bit7 nonExisting. Entries past the
       list are 0x80 — writing only 8 entries leaves the rest as 0x00, which
       the engine reads as "frame store 0" and faults on. */
    uint32_t d[10];
    memset(d, 0, sizeof(d));
    d[0] = 0x71040008u; /* len=8 -> 10 dwords */
    d[1] = listSelect & 1u;
    uint8_t *e = (uint8_t *)&d[2];
    for (int i = 0; i < 32; i++)
        e[i] = (i < (int)activeCount && entries) ? entries[i] : 0x80u;
    return vcsCmdEmitBatch(buf, d, 10);
}

bool vcsCmdG12MfdAvcDpbState(MyIntelVCSCmdBuf *buf, const uint16_t frameNums[16], uint32_t usedForRefFlags,
                             uint32_t nonExistingFlags, uint32_t longTermFlags,
                             const uint16_t viewIdList[16], const uint8_t viewOrderL0[16], const uint8_t viewOrderL1[16]) {
    /* Intel spec mhw_vdbox_mfx_hwcmd_g12_X.h: MFD_AVC_DPB_STATE_CMD, dwSize = 27.
       DW1 non-existing flags (16 bit) | long-term flags (16 bit)
       DW2 used-for-reference flags (16 x 2 bit)
       DW3..DW10 frame_num per frame store (16 x 16 bit) */
    uint32_t d[27];
    memset(d, 0, sizeof(d));
    d[0] = 0x71260019u; /* len=25 -> 27 dwords */
    d[1] = (nonExistingFlags & 0xFFFFu) | ((longTermFlags & 0xFFFFu) << 16);
    d[2] = usedForRefFlags;
    for (uint32_t i = 0; i < 16u; i++)
        d[3 + i / 2u] |= ((uint32_t)frameNums[i] & 0xFFFFu) << ((i % 2u) * 16u);
    /* DW11..DW18 ViewIDList[16][16 bits] — picture id -> view id
     * DW19..DW22 ViewOrderListL0[16][8 bits] — the view order of list 0
     * DW23..DW26 ViewOrderListL1[16][8 bits] — the view order of list 1 */
    if (viewIdList)
        for (uint32_t i = 0; i < 16u; i++)
            d[11 + i / 2u] |= ((uint32_t)viewIdList[i] & 0xFFFFu) << ((i % 2u) * 16u);
    if (viewOrderL0)
        for (uint32_t i = 0; i < 16u; i++)
            d[19 + i / 4u] |= ((uint32_t)viewOrderL0[i] & 0xFFu) << ((i % 4u) * 8u);
    if (viewOrderL1)
        for (uint32_t i = 0; i < 16u; i++)
            d[23 + i / 4u] |= ((uint32_t)viewOrderL1[i] & 0xFFu) << ((i % 4u) * 8u);
    return vcsCmdEmitBatch(buf, d, 27);
}

bool vcsCmdG12AvcPicIdState(MyIntelVCSCmdBuf *buf, const uint16_t picIdList[16], bool remappingDisable) {
    /* 10 dwords (dwSize=10): DW1 remapping flag + DW2-9 PictureIDList[16][16 bits].
     * iHD (Xe_LPM_plus mhw_vdbox_mfx_hwcmd_xe_lpm_plus.cpp:216) writes DW1 = 0,
     * i.e. the remapping is ENABLED: "AVC decoder will use 16 bits picture id to
     * handle DMV and identify the reference picture". The list maps a picture id
     * (frame_num) to its position in the reference list; 0xFFFF = not in the list. */
    uint32_t d[10];
    memset(d, 0, sizeof(d));
    d[0] = 0x71250008; /* len=8 → 10 dwords total */
    d[1] = remappingDisable ? (1u << 0) : 0u;
    if (picIdList)
        for (int i = 0; i < 16; i++)
            d[2 + i / 2] |= ((uint32_t)picIdList[i] & 0xFFFFu) << ((i % 2) * 16);
    return vcsCmdEmitBatch(buf, d, 10);
}

bool vcsCmdG12AvcImgState(MyIntelVCSCmdBuf *buf, uint32_t widthMb, uint32_t heightMb, uint32_t entropy,
                          uint32_t transform8x8, uint32_t direct8x8, uint32_t chromaIdc, uint32_t log2MaxFrameNumM4,
                          uint32_t pocType, uint32_t log2MaxPocLsbM4, uint32_t picOrderPresent,
                          uint32_t deltaPocAlwaysZero, int32_t picInitQp, uint32_t frameNum, uint32_t numRefFrames,
                          uint32_t numRefL0Active, uint32_t numRefL1Active, uint32_t deblockCtrlPresent,
                          int32_t chromaQpIndexOffset, int32_t secondChromaQpIndexOffset,
                          uint32_t weightedPredFlag, uint32_t weightedBipredIdc) {
    /* 21 dwords */
    uint32_t d[21];
    memset(d, 0, sizeof(d));
    d[0] = 0x71000013;                    /* len=19 → 21 dwords total */
    d[1] = (widthMb * heightMb) & 0xFFFF; /* FrameSize (MB) */
    d[2] = ((widthMb - 1) & 0xFF) | (((heightMb - 1) & 0xFF) << 16);
    /* DW3 — FirstChromaQpOffset bits 16-20, SecondChromaQpOffset bits 24-28
     * (media-driver AddMfxDecodeAvcImgCmd; DW5 bits 8-21 are reserved) */
    d[3] = (((uint32_t)chromaQpIndexOffset & 0x1Fu) << 16) | (((uint32_t)secondChromaQpIndexOffset & 0x1Fu) << 24) |
           ((weightedBipredIdc & 0x3u) << 10) | ((weightedPredFlag & 0x1u) << 12);
    d[4] = (0u << 0) |                                                      /* fieldpicflag=0 */
           (0u << 1) |                                                      /* mbaff */
           (1u << 2) |                                                      /* framembonlyflag */
           ((transform8x8 & 1) << 3) | ((direct8x8 & 1) << 4) | (0u << 5) | /* constrained ipred */
           (0u << 6) |            /* img disposable: IDR = reference -> 0 (driver !ref_pic_flag) */
           ((entropy & 1) << 7) | /* entropy coding */
                      (1u << 8) |            /* MBMVFORMATFLAG=1 (Long MV format, iHD gen12) */
           ((chromaIdc & 3) << 10);
    /* HW wants the raw PPS field pic_init_qp_minus26, not the absolute QP
     * (iHD: cmd.DW13.InitialQpValue = avcPicParams->pic_init_qp_minus26) */
    d[13] = ((uint32_t)(picInitQp - 26) & 0xFF) |                         /* InitialQp bits0-7 */
            (((numRefL0Active == 0 ? 1 : numRefL0Active) & 0x3F) << 8) |  /* NumActiveRefL0 bits8-13 */
            (((numRefL1Active == 0 ? 1 : numRefL1Active) & 0x3F) << 16) | /* NumActiveRefL1 bits16-21 */
            ((numRefFrames & 0x1F) << 24);                                /* NumRefFrames bits24-28 */
    d[14] = (picOrderPresent & 1) | ((deltaPocAlwaysZero & 1) << 1) | ((pocType & 3) << 2) |
            (((deblockCtrlPresent & 1)) << 15) | /* DeblockingFilterControlPresentFlag ตาม PPS จริง */
            ((log2MaxFrameNumM4 & 0xFF) << 16) | ((log2MaxPocLsbM4 & 0xFF) << 24);
    d[15] = (frameNum & 0xFFFF) << 16; /* CurrPicFrameNum */
    /* DW5 — driver sets only TrellisQuantizationChromaDisable (bit 27);
     * DW5 bits 8-21 are reserved (chroma QP offsets live in DW3) */
    d[5] = (1u << 27); /* iHD exact: TrellisQuantizationChromaDisable only (TQ rounding 0, TQENB 0) */
    d[6] = 0;
    /* DW7 — driver never writes DW7 for decode (VslTopMbTrans8X8Flag DISABLED) */
    d[7] = 0;
    return vcsCmdEmitBatch(buf, d, 21);
}

/*
 * MFX_AVC_REF_IDX_STATE — dummy reference สำหรับ I-Frame (10 dwords)
 * driver (AddMfxAvcRefIdx): "Need to add an empty MFX_AVC_REF_IDX_STATE_CMD
 * for dummy reference on I-Frame" → header อย่างเดียว ฟิลด์ภายในศูนย์ทั้งหมด,
 * RefpiclistSelect=0 (list0)
 */
bool vcsCmdG12AvcRefIdxDummy(MyIntelVCSCmdBuf *buf) {
    uint32_t d[10];
    memset(d, 0, sizeof(d));
    d[0] = 0x71040008; /* len=8 → 10 dwords, SubOpB=4, SubOpA=0, Op=1(AVC) */
    return vcsCmdEmitBatch(buf, d, 10);
}

/* MFX_AVC_REF_IDX_STATE — 32 entries x 1 byte:
 * bit0 bottomField, bits1-4 frameStoreID, bit5 fieldPic, bit6 longTerm,
 * bit7 nonExisting. Entries [0, activeCount) map list position i ->
 * refs[] index baseIndex + i (MFX_PIPE_BUF_ADDR ReferencePicture order);
 * frameStoreID == index of the picture in that array. Everything past
 * activeCount is 0x80 (nonExisting) so the engine never touches unused
 * slots. Missing entries for an ACTIVE list position make the engine
 * treat that reference as non-existent — MBs predicted from ref_idx>0
 * get garbage motion compensation (observed: P slices with 2 active refs
 * decode ~10\r\n% of the frame wrong from AU 2 onwards). */
bool vcsCmdG12AvcRefIdxList(MyIntelVCSCmdBuf *buf, uint32_t list, uint32_t baseIndex, uint32_t activeCount) {
    uint32_t d[10];
    memset(d, 0, sizeof(d));
    d[0] = 0x71040008;
    d[1] = list & 1u;
    uint8_t *e = (uint8_t *)&d[2];
    for (uint32_t i = 0; i < 32u; i++) {
        if (i < activeCount && (baseIndex + i) < 16u)
            e[i] = (uint8_t)(((baseIndex + i) & 0xFu) << 1);
        else
            e[i] = 0x80;
    }
    return vcsCmdEmitBatch(buf, d, 10);
}

bool vcsCmdG12AvcRefIdxMap(MyIntelVCSCmdBuf *buf, uint32_t list, const uint32_t frameStoreIds[16], uint32_t baseIndex,
                           uint32_t activeCount) {
    uint32_t d[10];
    memset(d, 0, sizeof(d));
    d[0] = 0x71040008;
    d[1] = list & 1u;
    uint8_t *e = (uint8_t *)&d[2];
    for (uint32_t i = 0; i < 32u; i++) {
        if (i < activeCount && (baseIndex + i) < 16u)
            e[i] = (uint8_t)((frameStoreIds[baseIndex + i] & 0xFu) << 1);
        else
            e[i] = 0x80;
    }
    return vcsCmdEmitBatch(buf, d, 10);
}

bool vcsCmdG12AvcSliceState(MyIntelVCSCmdBuf *buf, uint32_t sliceType, uint32_t directSpatialMvPred, uint32_t startMb,
                            uint32_t widthMb, uint32_t heightMb, uint32_t sliceQp, uint32_t cabacInitIdc,
                            uint32_t disableDeblock, int32_t alphaDiv2, int32_t betaDiv2, uint32_t numRefL0Count,
                            uint32_t numRefL1Count, uint32_t nextFirstMb, bool lastSlice,
                            uint32_t weightedPredIndicator, uint32_t lumaLog2WeightDenom,
                            uint32_t chromaLog2WeightDenom) {
    /* 11 dwords
     * Fix 2026-08-21 เทียบ media-driver mhw_vdbox_mfx_generic.h AddMfxDecodeAvcSlice:
     *  - DW5 NextSlice: last slice → V=frameFieldHeightInMb, H=0 (เดิมเราปล่อย 0/0
     *    = ช่วง MB ที่ decode ว่างเปล่า → VDBOX เขียนแค่ status 4 bytes!)
     *  - DW9 Roundintra=5/ena=1, Roundinter=2 (driver เขียนเสมอ, เดิมเรา 0)
     *  - DW2 NumRef: I-slice = 0; P/B = count (minus1+1) — H.264 slice_type map
     *    {P,B,I,P,I,P,B,I,P,I} เหมือน AvcBsdSliceType[] */
    static const uint32_t sBsdSliceType[10] = {0, 1, 2, 0, 2, 0, 1, 2, 0, 2};
    uint32_t st = sBsdSliceType[sliceType % 10];
    uint32_t d[11];
    memset(d, 0, sizeof(d));
    d[0] = 0x71030009; /* len=9 → 11 dwords total */
    d[1] = st & 0xF;
    /* DW2: Log2WeightDenomLuma bits[0:2], Log2WeightDenomChroma bits[8:10],
     * NumberOfReferencePicturesInInterPredictionList0 bits[16:21], List1 bits[24:29]. */
    d[2] = (lumaLog2WeightDenom & 0x7u) | ((chromaLog2WeightDenom & 0x7u) << 8);
    if (st == 0) /* P-slice */
        d[2] |= ((numRefL0Count == 0 ? 1 : numRefL0Count) & 0x3F) << 16;
    else if (st == 1) /* B-slice */
        d[2] |= (((numRefL0Count == 0 ? 1 : numRefL0Count) & 0x3F) << 16) |
                (((numRefL1Count == 0 ? 1 : numRefL1Count) & 0x3F) << 24);
    /* I-slice → d[2] = 0 ตาม driver */
    /* DW3[29]: H.264 direct_spatial_mv_pred_flag (B slices only). */
    d[3] = ((uint32_t)(alphaDiv2 & 0xF)) | ((uint32_t)(betaDiv2 & 0xF) << 8) | ((sliceQp & 0x3F) << 16) |
           ((cabacInitIdc & 3) << 24) | ((disableDeblock & 3) << 27) |
           ((st == 1 ? (directSpatialMvPred & 1u) : 0u) << 29) |
           ((weightedPredIndicator & 0x3u) << 30);
    d[4] = (startMb & 0x7FFF) | (((startMb % widthMb) & 0xFF) << 16) | (((startMb / widthMb) & 0xFF) << 24);
    if (lastSlice)
        d[5] = (heightMb & 0x1FF) << 16; /* NextSliceV=frameHeightMB, H=0 */
    else
        d[5] = ((nextFirstMb / widthMb) & 0x1FF) << 16 |
               ((nextFirstMb % widthMb) & 0x1FF); /* NextSlice V<<16 | H bits0-8 */
    d[6] = lastSlice ? (1u << 19) : 0;            /* IsLastSlice */
    d[9] = (5u << 24) | (1u << 27) | (2u << 28);  /* Roundintra=5 ena=1 Roundinter=2 */
    return vcsCmdEmitBatch(buf, d, 11);
}

bool vcsCmdG12AvcWeightOffset(MyIntelVCSCmdBuf *buf, uint32_t list,
                              uint32_t lumaDenom, uint32_t chromaDenom,
                              const int32_t *lumaWeight, const int32_t *lumaOffset,
                              const int32_t *chromaWeight, const int32_t *chromaOffset,
                              uint32_t activeCount) {
    /* MFX_AVC_WEIGHTOFFSET_STATE: DW0 (opcode 0x71050060, DwordLength=96),
     * DW1 WeightAndOffsetSelect, then Weightoffset[96] = 32 refs x 3 planes,
     * each dword = weight[15:0] | offset[31:16]. Refs beyond activeCount are
     * filled with the identity value (1 << denom). */
    uint32_t d[98];
    memset(d, 0, sizeof(d));
    d[0] = 0x71050060;
    d[1] = list & 1u;
    for (uint32_t i = 0; i < 32; i++) {
        int32_t lw = (i < activeCount) ? lumaWeight[i] : (int32_t)(1u << lumaDenom);
        int32_t lo = (i < activeCount) ? lumaOffset[i] : 0;
        int32_t cw0 = (i < activeCount) ? chromaWeight[2 * i]     : (int32_t)(1u << chromaDenom);
        int32_t co0 = (i < activeCount) ? chromaOffset[2 * i]     : 0;
        int32_t cw1 = (i < activeCount) ? chromaWeight[2 * i + 1] : (int32_t)(1u << chromaDenom);
        int32_t co1 = (i < activeCount) ? chromaOffset[2 * i + 1] : 0;
        d[2 + 3 * i + 0] = ((uint32_t)lw & 0xFFFFu) | (((uint32_t)lo & 0xFFFFu) << 16);
        d[2 + 3 * i + 1] = ((uint32_t)cw0 & 0xFFFFu) | (((uint32_t)co0 & 0xFFFFu) << 16);
        d[2 + 3 * i + 2] = ((uint32_t)cw1 & 0xFFFFu) | (((uint32_t)co1 & 0xFFFFu) << 16);
    }
    return vcsCmdEmitBatch(buf, d, 98);
}

bool vcsCmdG12BsdObject(MyIntelVCSCmdBuf *buf, uint32_t sliceOffset, uint32_t sliceSize, uint32_t headerBytes,
                        uint32_t dataBitOffset, uint32_t nalType, bool lastSlice) {
    (void)nalType;
    /* 7 dwords */
    uint32_t d[7];
    memset(d, 0, sizeof(d));
    d[0] = 0x71280005;                     /* len=5 → 7 dwords total */
    d[1] = sliceSize;                      /* Indirect BSD Data Length */
    d[2] = sliceOffset & 0x1FFFFFFF;       /* start address (offset จาก indirect base) */
    d[3] = (1u << 29);                     /* IntraPredmode 4x4/8x8 luma error control */
    d[4] = (dataBitOffset & 7) |           /* First MB bit offset */
           (lastSlice ? (1u << 3) : 0) |   /* LASTSLICE_FLAG */
           (1u << 7) |                     /* FixPrevMbSkipped */
           ((headerBytes & 0xFFFF) << 16); /* First MB byte offset of slice data */
    /* EPB bit4 = 0 ตาม PRM + Xe_LPM_plus driver: 0 = "H/W needs to perform
     * Emulation Byte Removal" (buffer ดิบยังมี 00 00 03 → ต้องให้ HW strip)
     * 1 = ข้อมูลสะอาดแล้วไม่ต้อง strip — เคยตั้ง 1 แล้ว CABAC พังเพราะกิน EPB เป็นข้อมูล */
    d[5] = (1u << 0) | (1u << 1) | (1u << 31); /* intra concealment control bits */
    d[6] = 0; /* DW6: driver decode เขียน 0 — NAL type override ทำให้ parser เชื่อ
               * byte ที่เราป้อนแทนบิตสตรีมจริง */
    return vcsCmdEmitBatch(buf, d, 7);
}

bool vcsCmdG12DirectMode(MyIntelVCSCmdBuf *buf, const uint32_t readDmv[16], uint32_t temporalGgtt,
                         const int32_t pocList[34]) {
    /* 71 dwords — direct MV buffers: DW1..DW32 read (16 refs, 2dw ต่ออัน),
     * DW33 MOCS ของ read, DW34-35 = write buffer (bits6-31), DW36 MOCS,
     * DW37..DW70 = POCList[34]
     * read[i] = DMV buffer with the collocated MVs of the picture at
     * RefFrameList position i; temporalGgtt = the current picture's DMV
     * buffer (engine writes current MVs there). IDR ไม่มี ref → read
     * entries ชี้ write buffer (valid address).
     * MOCS index 2 = WB L3+LLC เหมือน buffer อื่น */
    const uint32_t kMocsWb = 2;
    uint32_t d[71];
    memset(d, 0, sizeof(d));
    d[0] = 0x71020045; /* len=69 → 71 dwords total */
    for (int i = 0; i < 16; i++) {
        d[1 + i * 2] = readDmv[i] & ~0x3Fu; /* DW1..DW32 read buffers */
    }
    d[33] = kMocsWb;           /* read attributes */
    d[34] = temporalGgtt & ~0x3Fu; /* write buffer */
    d[36] = kMocsWb;           /* write attributes */
    /* DW37..DW70 POCList[34]: POC of each RefFrameList entry (top/bottom
     * copies); POCList[32..33] = current picture's POC. */
    for (int i = 0; i < 34; i++)
        d[37 + i] = (uint32_t)pocList[i];
    return vcsCmdEmitBatch(buf, d, 71);
}

/*
 * ─────────────────────────────────────
 *  Generic command buffer helpers
 * ─────────────────────────────────────
 */

bool vcsCmdInit(MyIntelVCSCmdBuf *buf, uint32_t codec) {
    if (!buf)
        return false;
    buf->count = 0;
    buf->codec = codec;
    return true;
}

bool vcsCmdEmit(MyIntelVCSCmdBuf *buf, uint32_t dword) {
    if (!buf || buf->count >= VCS_CMD_MAX_DWORDS)
        return false;
    buf->cmds[buf->count++] = dword;
    return true;
}

bool vcsCmdEmitBatch(MyIntelVCSCmdBuf *buf, const uint32_t *dwords, uint32_t count) {
    if (!buf || !dwords)
        return false;
    if (buf->count + count > VCS_CMD_MAX_DWORDS)
        return false;

    for (uint32_t i = 0; i < count; i++) {
        buf->cmds[buf->count++] = dwords[i];
    }
    return true;
}

bool vcsCmdBatchStart(MyIntelVCSCmdBuf *buf, uint32_t ggttOffset) {
    uint32_t cmd = 0x18800000; /* MI_BATCH_BUFFER_START */
    cmd |= (1U << 6);          /* GGTT bit */
    return vcsCmdEmit(buf, cmd) && vcsCmdEmit(buf, ggttOffset);
}

bool vcsCmdBatchEnd(MyIntelVCSCmdBuf *buf) { return vcsCmdEmit(buf, 0x05000000); /* MI_BATCH_BUFFER_END */ }

bool vcsCmdFlushMedia(MyIntelVCSCmdBuf *buf) {
    uint32_t dwords[4] = {0};
    dwords[0] = 0x13000002;             /* MI_FLUSH_DW len=2 → 4 dwords total */
    dwords[1] = (7U << 24) | (1U << 1); /* store_data_index=7, MEDIA_FLUSH */
    dwords[2] = 0;
    dwords[3] = 0;
    return vcsCmdEmitBatch(buf, dwords, 4);
}

bool vcsCmdWaitMedia(MyIntelVCSCmdBuf *buf) { return vcsCmdEmit(buf, 0x68000000u); /* MFX_WAIT: 1 dword per Gen12 codegen */ }

/* VEBOX (Video Enhancement Box) + SFC (Scalable Format Converter) — GEN12 layout.
 * Opcodes/dwSize from mhw_vdbox_vebox_hwcmd_g12_X.h (Intel media-driver codegen):
 *   VEBOX_STATE_CMD      0x74020011 (dwSize=19 -> DwordLength=0x11)
 *   VEBOX_SURFACE_STATE  0x74000007 (dwSize=9  -> DwordLength=0x07)
 *   VEBOX_IND_OBJ        0x74010001 (BSD/object pointer for slice data) UNVALIDATED
 *   SFC_STATE            0x70010030 (dwSize=50, MediaCommandOpcode 0) UNVALIDATED
 * Field semantics below follow the G12 media-driver structs; every field is
 * marked UNVALIDATED until a VEBOX post-process clip verifies it on silicon.
 * Address fields use 64-byte alignment (addr & ~0x3F, in-place bits[31:6]) per
 * MHW_VDBOX_MFX_GENERAL_STATE_SHIFT=6. */
bool vcsCmdVeboxInit(MyIntelVCSCmdBuf *buf) {
    return vcsCmdVeboxInitEx(buf, 0u); /* VEBOX0 default */
}

bool vcsCmdVeboxInitEx(MyIntelVCSCmdBuf *buf, uint32_t veboxIndex) {
    uint32_t d[19];
    memset(d, 0, sizeof(d));
    /* VEBOX_STATE_CMD, dwSize=19 -> DwordLength=0x11 (19 dwords total). */
    d[0] = 0x74020011;
    /* DW1: VeboxIndex[2:0], VeboxEnable[3]=1, PassThrough[4]=0 (enhance path).
     * UNVALIDATED: exact bit positions per g12 struct. */
    d[1] = (veboxIndex & 0x7u) | (1u << 3);
    /* DW2: ColorTransfer[6:0] (0 = identity/linear), ColorInfoPresent[7]=0. */
    d[2] = 0;
    /* DW3: OutputSurface format (NV12=4, P010=9 default NV12). */
    d[3] = 4u;
    /* DW4-DW18: reserved (0). */
    return vcsCmdEmitBatch(buf, d, 19);
}

bool vcsCmdVeboxPictureStart(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t format,
                             uint32_t veboxIndex) {
    return vcsCmdVeboxPictureStartEx(buf, width, height, format, 0u, veboxIndex, false);
}

bool vcsCmdVeboxPictureStartEx(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t format,
                               uint32_t ggttOffset, uint32_t veboxIndex, bool linear) {
    uint32_t bytesPerSample = (format == 9u) ? 2u : 1u; /* NV12=1, P010=2 */
    uint32_t pitch = width * bytesPerSample;
    uint32_t w = (width > 0u) ? (width - 1u) : 0u;
    uint32_t h = (height > 0u) ? (height - 1u) : 0u;

    uint32_t d[9];
    memset(d, 0, sizeof(d));
    /* VEBOX_SURFACE_STATE, dwSize=9 -> DwordLength=0x07 (9 dwords total). */
    d[0] = 0x74000007;
    /* DW1: SurfacePitchMinus1[16:0] | VeboxIndex[19:17]? UNVALIDATED. */
    d[1] = ((pitch - 1u) & 0x1FFFFu) | ((veboxIndex & 0x7u) << 17);
    /* DW2: WidthMinus1[14:0] | HeightMinus1[31:17]. */
    d[2] = (w & 0x7FFFu) | ((h & 0x7FFFu) << 17);
    /* DW3: SurfaceFormat[4:0] (NV12=4, P010=9) | Linear[5] | Tiled[6]. UNVALIDATED. */
    d[3] = (format & 0x1Fu) | (linear ? (1u << 5) : (1u << 6));
    /* DW4: SurfaceStartAddress (64B-aligned in-place) per MFX shift=6. */
    d[4] = ggttOffset & ~0x3Fu;
    /* DW5: YOffsetForUCb = height (UV plane offset). */
    d[5] = height & 0x7FFFu;
    /* DW6-DW8: reserved (0). */
    return vcsCmdEmitBatch(buf, d, 9);
}

bool vcsCmdVeboxSliceData(MyIntelVCSCmdBuf *buf, uint32_t sliceAddr, uint32_t sliceSize) {
    /* VEBOX slice/indirect-object: emits a 3-dword pointer object so the
     * caller can submit bitstream/surface data through VEBOX.
     * UNVALIDATED opcode 0x74010001 — needs gen12 vebox ind-obj reference. */
    uint32_t d[3];
    memset(d, 0, sizeof(d));
    d[0] = 0x74010001; /* VEBOX_IND_OBJ, len=1 -> 3 dwords */
    d[1] = sliceSize;  /* IndirectDataLength */
    d[2] = sliceAddr & ~0x3Fu; /* IndirectDataStartAddress (64B-aligned) */
    return vcsCmdEmitBatch(buf, d, 3);
}

bool vcsCmdVeboxPictureEnd(MyIntelVCSCmdBuf *buf) {
    uint32_t d[19];
    memset(d, 0, sizeof(d));
    /* VEBOX_STATE_CMD flush/complete: same opcode as init, FlushBit set. */
    d[0] = 0x74020011;
    d[1] = (1u << 3) | (1u << 4); /* VeboxEnable | FlushAbove */
    return vcsCmdEmitBatch(buf, d, 19);
}

bool vcsCmdSfcState(MyIntelVCSCmdBuf *buf) {
    return vcsCmdSfcStateEx(buf, 0u, 0u, 4u, 0u, false); /* no scaling, NV12 */
}

bool vcsCmdSfcStateEx(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t format,
                      uint32_t ggttOffset, bool linear) {
    /* SFC_OUTPUT_SURFACE_STATE inside VEBOX: 50 dwords (gen12 dwSize=50).
     * MediaCommandOpcode=0 in DW0 high byte. UNVALIDATED layout. */
    uint32_t bytesPerSample = (format == 9u) ? 2u : 1u;
    uint32_t pitch = width * bytesPerSample;
    uint32_t w = (width > 0u) ? (width - 1u) : 0u;
    uint32_t h = (height > 0u) ? (height - 1u) : 0u;

    uint32_t d[50];
    memset(d, 0, sizeof(d));
    d[0] = 0x70010030; /* SFC_STATE, len=0x30=48 -> 50 dwords */
    /* DW1: SfcFormat[4:0], PlaneCount[6:5]. */
    d[1] = (format & 0x1Fu) | (1u << 5);
    /* DW2: OutputPitchMinus1[16:0]. */
    if (pitch > 0u)
        d[2] = (pitch - 1u) & 0x1FFFFu;
    /* DW3: OutputWidthMinus1[15:0] | OutputHeightMinus1[31:16]. */
    d[3] = (w & 0xFFFFu) | ((h & 0xFFFFu) << 16);
    /* DW4: InputSurface format + input pitch (assume same as output). */
    d[4] = (format & 0x1Fu) | (pitch ? ((pitch - 1u) & 0x1FFFFu) : 0u);
    /* DW5: OutputSurfaceStartAddress (64B-aligned). */
    d[5] = ggttOffset & ~0x3Fu;
    /* DW6: U/V offsets = height. */
    d[6] = height & 0x7FFFu;
    /* DW7-DW49: reserved (0). */
    (void)linear;
    return vcsCmdEmitBatch(buf, d, 50);
}

bool vcsCmdAv1PipeModeSelect(MyIntelVCSCmdBuf *buf, bool decode) {
    (void)buf;
    (void)decode;
    return false;
}

bool vcsCmdAv1PicState(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height) {
    (void)buf;
    (void)width;
    (void)height;
    return false;
}

bool vcsCmdAv1TileState(MyIntelVCSCmdBuf *buf, uint32_t numTilesX, uint32_t numTilesY) {
    (void)buf;
    (void)numTilesX;
    (void)numTilesY;
    return false;
}

bool vcsCmdAv1BsdObject(MyIntelVCSCmdBuf *buf, uint32_t sliceOffset, uint32_t sliceSize) {
    (void)buf;
    (void)sliceOffset;
    (void)sliceSize;
    return false;
}

/* VP9 on Gen12 runs through the HCP pipeline; only the pipe-mode-select
 * CodecStandardSelect field differs (VP9 = 1 vs HEVC = 0). The remaining
 * commands reuse the HCP surface/pic/slice state layouts. DRAFT: needs
 * hardware validation before claiming VP9 decode. */
bool vcsCmdVp9PipeModeSelect(MyIntelVCSCmdBuf *buf, bool decode) {
    uint32_t d[7] = {0};
    d[0] = 0x73800005; /* HCP_PIPE_MODE_SELECT, len=5 -> 7 dwords */
    d[1] = 0;
    /* VP9 standard select = 1 (bits[7:5]); decode sets CodecSelect=0 */
    d[2] = (decode ? 0u : (1u << 0)) | (1u << 5);
    d[3] = 0;
    d[4] = 0;
    d[5] = 0;
    d[6] = 0;
    return vcsCmdEmitBatch(buf, d, 7);
}


bool vcsCmdG12PipelineInit(MyIntelVCSCmdBuf *buf, uint32_t codec) {
    if (!buf || buf->count > VCS_CMD_MAX_DWORDS)
        return false;

    uint32_t requiredDwords;
    switch (codec) {
    case VCS_CODEC_H264:
        requiredDwords = 7; /* MFX_WAIT + MFX_PIPE_MODE_SELECT + MFX_WAIT */
        break;
    case VCS_CODEC_HEVC:
        requiredDwords = 14; /* VD_CONTROL init + HCP pipe mode select (+waits) */
        break;
    case VCS_CODEC_VP9:
        requiredDwords = 10; /* HCP pipeline init + VP9 HCP pipe mode */
        break;
    default:
        return false;
    }

    if (buf->count > VCS_CMD_MAX_DWORDS - requiredDwords)
        return false;

    switch (codec) {
    case VCS_CODEC_H264:
        return vcsCmdG12PipeModeSelect(buf, false);
    case VCS_CODEC_HEVC:
        /* Gen12 HEVC decode emits NO MFX_PIPE_MODE_SELECT at all
         * (media-driver codechal_decode_hevc_g12.cpp — no call site);
         * the HCP pipe mode select alone dispatches the HCP engine.
         * MFX wait before and after HCP pipe mode select per gen12
         * 'Gen11+ needs MFX wait around HCP PipemodeSelect'. */
        return vcsCmdG12MfxWait(buf) && vcsCmdG12HcpVdControlState(buf, true, false) &&
               vcsCmdG12MfxWait(buf) && vcsCmdG12HcpPipeModeSelect(buf, true) && vcsCmdG12MfxWait(buf);
    case VCS_CODEC_VP9:
        return vcsCmdG12HcpVdControlState(buf, true, false) && vcsCmdVp9PipeModeSelect(buf, true);
    default:
        return false;
    }
}

bool vcsCmdMpeg2PipeModeSelect(MyIntelVCSCmdBuf *buf, bool decode) {
    (void)buf;
    (void)decode;
    return false;
}

bool vcsCmdMpeg2PicState(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height) {
    (void)buf;
    (void)width;
    (void)height;
    return false;
}

bool vcsCmdVc1PipeModeSelect(MyIntelVCSCmdBuf *buf, bool decode) {
    (void)buf;
    (void)decode;
    return false;
}

bool vcsCmdVc1PicState(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height) {
    (void)buf;
    (void)width;
    (void)height;
    return false;
}

extern "C" bool myintel_vcs_sfc_bcs_plan(uint32_t width, uint32_t height, uint32_t srcGgtt, uint32_t dstGgtt, MyIntelSfcBcsPlan *out) {
    if (!out || width == 0 || height == 0)
        return false;

    out->width = width;
    out->height = height;
    out->srcGgtt = srcGgtt;
    out->dstGgtt = dstGgtt;
    out->format = 4u;
    out->scaling = false;
    out->sfcDwordCount = 1u;
    out->bcsDwordCount = 1u;

    return true;
}
