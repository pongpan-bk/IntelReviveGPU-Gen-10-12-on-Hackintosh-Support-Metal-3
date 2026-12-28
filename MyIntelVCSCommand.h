#ifndef __MY_INTEL_VCS_COMMAND_H__
#define __MY_INTEL_VCS_COMMAND_H__

#include <stdint.h>
#include <stdbool.h> /* bool for C consumers (bridge dylib) */

#ifdef __cplusplus
extern "C" {
#endif

/*
 * VCS Command Builder — H.264/HEVC decode command stream
 *
 * Builds MI batch buffer commands for VCS0 ring submission.
 * Each function appends dwords to a command buffer.
 *
 * Reference:
 *   mhw_vdbox_mfx_hwcmd_g12_X.h  — MFX (H.264) commands
 *   mhw_vdbox_hcp_hwcmd_g12_X.h  — HCP (HEVC) commands
 *   codechal_decode_hevc_g12.cpp  — HEVC decode pipeline
 *   codechal_decode_avc_g12.cpp   — H.264 decode pipeline
 */

#define VCS_CMD_MAX_DWORDS 16384

typedef struct {
    uint32_t cmds[VCS_CMD_MAX_DWORDS];
    uint32_t count;
    uint32_t codec; /* VCS_CMD_H264_DECODE or VCS_CMD_HEVC_DECODE */
} MyIntelVCSCmdBuf;

bool vcsCmdInit(MyIntelVCSCmdBuf *buf, uint32_t codec);
bool vcsCmdEmit(MyIntelVCSCmdBuf *buf, uint32_t dword);
bool vcsCmdEmitBatch(MyIntelVCSCmdBuf *buf, const uint32_t *dwords, uint32_t count);
bool vcsCmdBatchStart(MyIntelVCSCmdBuf *buf, uint32_t ggttOffset);
bool vcsCmdBatchEnd(MyIntelVCSCmdBuf *buf);

bool vcsCmdMfxPipeModeSelect(MyIntelVCSCmdBuf *buf, uint32_t codec, bool decode);
bool vcsCmdMfxSurfaceState(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t format, uint32_t ggttOffset,
                           bool linear);
bool vcsCmdMfxPipeBufAddrState(MyIntelVCSCmdBuf *buf, uint32_t surfaces[8], uint32_t count);
bool vcsCmdMfxIndObjBaseAddrState(MyIntelVCSCmdBuf *buf, uint32_t ggttOffset, uint32_t size);
bool vcsCmdMfxPicState(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t picParamGgtt);
bool vcsCmdMfxSliceState(MyIntelVCSCmdBuf *buf, uint32_t sliceCount);
bool vcsCmdMfxRefIdxState(MyIntelVCSCmdBuf *buf, uint32_t frameNum, uint32_t picId);

/* Codec type for HCP/MFX pipe mode select */
#define VCS_CODEC_H264 0
#define VCS_CODEC_HEVC 1
#define VCS_CODEC_VP9 2
#define VCS_CODEC_VEBOX 3
#define VCS_CODEC_AV1 12

/* Emit the decode pipeline's engine-specific initialization packets.
 * Returns false without modifying the buffer for unsupported codecs, including AV1. */
bool vcsCmdG12PipelineInit(MyIntelVCSCmdBuf *buf, uint32_t codec);

/* Parsed HEVC picture parameters for HCP_PIC_STATE (from real SPS/PPS). */
typedef struct {
    uint32_t width, height;
    uint32_t chromaFormatIdc; /* 1 = 4:2:0, 2 = 4:2:2, 3 = 4:4:4 */
    uint32_t bitDepthLumaMinus8;
    uint32_t bitDepthChromaMinus8;
    uint32_t minCbLog2SizeY;
    uint32_t ctbLog2SizeY;
    uint32_t log2MinTransformBlockSizeMinus2;
    uint32_t log2MaxTransformBlockSizeMinus2;
    uint32_t log2MaxTransformSkipSize;
    uint32_t sampleAdaptiveOffsetEnabled;
    uint32_t pcmEnabled;
    uint32_t cuQpDeltaEnabled;
    uint32_t diffCuQpDeltaDepth;
    uint32_t log2ParallelMergeLevelMinus2;
    uint32_t signDataHidingEnabled;
    uint32_t loopFilterAcrossTilesEnabled;
    uint32_t entropyCodingSyncEnabled;
    uint32_t constrainedIntraPred;
    uint32_t strongIntraSmoothingEnabled;
    uint32_t transformSkipEnabled;
    uint32_t ampEnabled;
    uint32_t transquantBypassEnabled;
    /* Phase 2 additions */
    int32_t cbQpOffset;
    int32_t crQpOffset;
    uint32_t temporalMvpEnabled;
    uint32_t maxTransformHierarchyDepthIntra;
    uint32_t maxTransformHierarchyDepthInter;
    uint32_t weightedPred;
    uint32_t weightedBipred;
    uint32_t tilesEnabled;
} VcsHevcPicParams;

bool vcsCmdG12HcpPicStateEx(MyIntelVCSCmdBuf *buf, const VcsHevcPicParams *pp, uint32_t picParamGgtt);

/* Parsed slice-header values for HCP_SLICE_STATE (from real slice segment). */
typedef struct {
    uint32_t sliceType; /* 0 = B, 1 = P, 2 = I */
    uint32_t sliceQp;   /* init_qp + slice_qp_delta, 0..51 */
    uint32_t sliceStartCtbX;
    uint32_t sliceStartCtbY;
    uint32_t lastSliceOfPic;
    uint32_t lastSliceOfTile;
    uint32_t lastSliceOfTileColumn;
    uint32_t dependentSliceFlag;
    uint32_t sliceHeaderLength;
    int32_t sliceCbQpOffset;
    int32_t sliceCrQpOffset;
    uint32_t saoLumaFlag;
    uint32_t saoChromaFlag;
    uint32_t disableDeblockingFilterFlag;
    uint32_t sliceLoopFilterAcrossSlicesEnabled;
    uint32_t collocatedFromL0Flag;
    uint32_t collocatedRefIdx; /* DW4[26:28] - indexes ReferencePicture / DW66..81 pair */
    uint32_t cabacInitFlag; /* DW4[22] */
    uint32_t maxmergeidx;   /* DW4[25:23] = 4 - five_minus_max_num_merge_cand */
    uint32_t isLowDelay;    /* DW4[14] */
    uint32_t mvdL1ZeroFlag; /* DW4[13] */
    /* Phase 2 SLICE_STATE additions */
    uint32_t temporalMvpEnabled; /* DW3[5] SliceTemporalMvpEnableFlag */
    uint32_t tcOffsetDiv2;       /* DW4[16:19] SliceTcOffsetDiv2 */
    uint32_t betaOffsetDiv2;     /* DW4[8:11] SliceBetaOffsetDiv2 */
    uint32_t lumaLog2WeightDenom;    /* DW4[19:21] (iHD: sliceParams->luma_log2_weight_denom) */
    uint32_t chromalog2Weightdenom;  /* DW4[16:18] (iHD: luma + delta_chroma) */
} VcsHevcSliceParams;

bool vcsCmdG12HcpSliceStateEx(MyIntelVCSCmdBuf *buf, const VcsHevcSliceParams *sp);

bool vcsCmdG12HcpVdControlState(MyIntelVCSCmdBuf *buf, bool initialization, bool memoryImplicitFlush);
bool vcsCmdG12HcpPipeModeSelect(MyIntelVCSCmdBuf *buf, bool decode);
bool vcsCmdG12HcpSurfaceState(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t format,
                              uint32_t ggttOffset, bool linear);
bool vcsCmdG12HcpSurfaceStateEx(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t format,
                                uint32_t surfaceId);
bool vcsCmdG12HcpPipeBufAddr(MyIntelVCSCmdBuf *buf, uint32_t dstGgtt, uint32_t scratchGgtt, uint32_t refGgtt);
bool vcsCmdG12HcpPipeBufAddrRefs8(MyIntelVCSCmdBuf *buf, uint32_t dstGgtt, uint32_t scratchGgtt, const uint32_t refs[8],
                                 uint32_t collocatedMvGgtt);
bool vcsCmdG12HcpIndObj(MyIntelVCSCmdBuf *buf, uint32_t ggtt, uint32_t size);
bool vcsCmdG12HcpQmState(MyIntelVCSCmdBuf *buf);
bool vcsCmdG12HcpPicState(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t picParamGgtt);
bool vcsCmdG12HcpTileState(MyIntelVCSCmdBuf *buf, uint32_t numTilesX, uint32_t numTilesY);
bool vcsCmdG12HcpTileCoding(MyIntelVCSCmdBuf *buf, uint32_t numTileColumns, uint32_t numTileRows,
                            uint32_t tileRow, uint32_t tileColumn, bool isLastTileOfColumn,
                            bool isLastTileOfRow);
bool vcsCmdG12HcpTileCodingEx(MyIntelVCSCmdBuf *buf, uint32_t numActivePipes, uint32_t numTileColumns,
                              uint32_t tileRow, uint32_t tileColumn, bool isLastTileOfColumn, bool isLastTileOfRow,
                              uint32_t tileHeightMinCbMinus1, uint32_t tileWidthMinCbMinus1);
bool vcsCmdG12HcpRefIdx(MyIntelVCSCmdBuf *buf, uint32_t frameNum, uint32_t picId);
bool vcsCmdG12HcpRefIdxEx(MyIntelVCSCmdBuf *buf, uint32_t listNum, uint32_t activeCount,
                          const int8_t tbValues[], const uint8_t refSlots[]);
/* Dummy reference: an all-zero HCP_REF_IDX_STATE, the command the Intel
 * driver emits for an I-frame (mhw_vdbox_hcp_generic.h: bDummyReference). */
bool vcsCmdG12HcpRefIdxDummyEx(MyIntelVCSCmdBuf *buf);
bool vcsCmdG12HcpWeightOffset(MyIntelVCSCmdBuf *buf, uint32_t listNum,
                              const int8_t *lumaWeight, const int16_t *lumaOffset,
                              const int8_t *chromaWeight, const int16_t *chromaOffset,
                              uint32_t chromaDenom, uint32_t activeCount);
bool vcsCmdG12HcpSliceState(MyIntelVCSCmdBuf *buf, uint32_t sliceCount);
bool vcsCmdG12HcpBsdObject(MyIntelVCSCmdBuf *buf, uint32_t sliceOffset, uint32_t sliceSize, uint32_t headerBytes,
                           uint32_t dataBitOffset, bool lastSlice);

/*
 * ─── Gen12 HuC S2L (slice-to-line) front-end commands ──────────────────
 *  HEVC on Gen12 mandates the HuC bitstream-parser before the HCP
 *  long-format picture commands (codechal_decode_hevc_g12.cpp:1387
 *  AddPictureS2LCmds is called unconditionally). Without these the HCP
 *  core runs with no slice data → decoded surface stays all-zero (no fault).
 *
 *  Ground truth: mhw_vdbox_huc_hwcmd_g12_X.{h,cpp} + mhw_vdbox_huc_generic.h
 *    HUC_PIPE_MODE_SELECT      0x75800001   dwSize  3 (DL=1)
 *    HUC_IMEM_STATE            0x75810003   dwSize  5 (DL=3)
 *    HUC_DMEM_STATE            0x75820004   dwSize  6 (DL=4)
 *    HUC_VIRTUAL_ADDR_STATE    0x7584002f   dwSize 49 (DL=47)
 *    HUC_IND_OBJ_BASE_ADDR     0x75850009   dwSize 11 (DL=9)
 *  Address shifts: HUC_GENERAL_STATE_SHIFT=6, HUC_UPPER_BOUND_STATE_SHIFT=12.
 */
bool vcsCmdG12HucPipeModeSelect(MyIntelVCSCmdBuf *buf, bool streamOutEnable);
bool vcsCmdG12HucImemState(MyIntelVCSCmdBuf *buf, uint32_t kernelDescriptor);
bool vcsCmdG12HucDmemState(MyIntelVCSCmdBuf *buf, uint32_t dmemSrcGgtt, uint32_t dmemOffset, uint32_t dataLength);
bool vcsCmdG12HucVirtualAddrState(MyIntelVCSCmdBuf *buf, uint32_t region0Ggtt);
bool vcsCmdG12HucIndObjBaseAddr(MyIntelVCSCmdBuf *buf, uint32_t bitstreamGgtt, uint32_t dataSize);

bool vcsCmdFlushMedia(MyIntelVCSCmdBuf *buf);
bool vcsCmdWaitMedia(MyIntelVCSCmdBuf *buf);

/*
 * VEBOX/AV1/VP9/MPEG2/VC1 declarations.
 *  - VP9: drafted via HCP reuse (pipe-mode-select VP9 codec select);
 *    needs hardware validation before claiming VP9 decode.
 *  - VEBOX/SFC: real GEN12 builders (STATE/SURFACE/IND_OBJ, SFC 50 DW),
 *    all UNVALIDATED on silicon; no hardware clip yet.
 *  - AV1/MPEG2/VC1: still return false (not implemented).
 */
bool vcsCmdVeboxInit(MyIntelVCSCmdBuf *buf);
bool vcsCmdVeboxInitEx(MyIntelVCSCmdBuf *buf, uint32_t veboxIndex);
bool vcsCmdVeboxPictureStart(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t format,
                             uint32_t veboxIndex);
bool vcsCmdVeboxPictureStartEx(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t format,
                               uint32_t ggttOffset, uint32_t veboxIndex, bool linear);
bool vcsCmdVeboxSliceData(MyIntelVCSCmdBuf *buf, uint32_t sliceAddr, uint32_t sliceSize);
bool vcsCmdVeboxPictureEnd(MyIntelVCSCmdBuf *buf);
bool vcsCmdSfcState(MyIntelVCSCmdBuf *buf);
bool vcsCmdSfcStateEx(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t format,
                      uint32_t ggttOffset, bool linear);

bool vcsCmdAv1PipeModeSelect(MyIntelVCSCmdBuf *buf, bool decode);
bool vcsCmdAv1PicState(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height);
bool vcsCmdAv1TileState(MyIntelVCSCmdBuf *buf, uint32_t numTilesX, uint32_t numTilesY);
bool vcsCmdAv1BsdObject(MyIntelVCSCmdBuf *buf, uint32_t sliceOffset, uint32_t sliceSize);

bool vcsCmdVp9PipeModeSelect(MyIntelVCSCmdBuf *buf, bool decode);
bool vcsCmdVp9SurfaceState(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t format, uint32_t ggttOffset,
                           bool linear);
bool vcsCmdVp9PicState(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t picParamGgtt);
bool vcsCmdVp9SliceState(MyIntelVCSCmdBuf *buf, uint32_t sliceCount);

bool vcsCmdMpeg2PipeModeSelect(MyIntelVCSCmdBuf *buf, bool decode);
bool vcsCmdMpeg2PicState(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height);
bool vcsCmdVc1PipeModeSelect(MyIntelVCSCmdBuf *buf, bool decode);
bool vcsCmdVc1PicState(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height);

/*
 * ─── Phase 10 — Gen12-accurate MFX AVC decode sequence ───────────
 *  อ้างอิง layout จริงจาก mhw_vdbox_mfx_hwcmd_g12_X.h (Intel media-driver)
 *  DW0 opcodes คำนวณจาก codegen enums:
 *    PIPE_MODE_SELECT  0x70000004  (5  dwords)
 *    SURFACE_STATE     0x70010005  (6  dwords)
 *    PIPE_BUF_ADDR     0x70020043  (68 dwords)
 *    IND_OBJ_BASE_ADDR 0x70030019  (26 dwords)
 *    BSP_BUF_BASE_ADDR 0x70040008  (10 dwords)
 *    QM_STATE          0x70070010  (18 dwords × 4)
 *    AVC_IMG_STATE     0x71000014  (21 dwords)
 *    AVC_SLICE_STATE   0x7103000A  (11 dwords)
 *    AVC_BSD_OBJECT    0x71280006  (7  dwords)
 *    AVC_DIRECTMODE    0x71020046  (71 dwords)
 */
bool vcsCmdG12PipeModeSelect(MyIntelVCSCmdBuf *buf, bool hevc);
bool vcsCmdG12SurfaceState(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t pitch);
/* Format-aware surface state: surfFmt = MYVCS_SURF_FMT_NV12 (4) or
 * MYVCS_SURF_FMT_P010 (9). NV12 default via vcsCmdG12SurfaceState. */
bool vcsCmdG12SurfaceStateFmt(MyIntelVCSCmdBuf *buf, uint32_t width, uint32_t height, uint32_t pitch, uint32_t surfFmt);
bool vcsCmdG12PipeBufAddr(MyIntelVCSCmdBuf *buf, uint32_t dstGgtt, uint32_t scratchGgtt, uint32_t refGgtt);
/* DPB variant: caller supplies 16 pre-masked reference GGTT addresses */
bool vcsCmdG12PipeBufAddrRefs(MyIntelVCSCmdBuf *buf, uint32_t dstGgtt, uint32_t scratchGgtt, const uint32_t refs[16]);
int vcsDpbSanityCheck(const uint32_t refs[16]);
bool vcsCmdG12IndObj(MyIntelVCSCmdBuf *buf, uint32_t ggtt, uint32_t size, uint32_t mvGgtt, uint32_t mvSize);
bool vcsCmdG12BspBufBaseAddr(MyIntelVCSCmdBuf *buf, uint32_t bsdMpcGgtt, uint32_t mprGgtt);
bool vcsCmdG12QmState(MyIntelVCSCmdBuf *buf);
bool vcsCmdG12AvcImgState(MyIntelVCSCmdBuf *buf, uint32_t widthMb, uint32_t heightMb, uint32_t entropy,
                          uint32_t transform8x8, uint32_t direct8x8, uint32_t chromaIdc, uint32_t log2MaxFrameNumM4,
                          uint32_t pocType, uint32_t log2MaxPocLsbM4, uint32_t picOrderPresent,
                          uint32_t deltaPocAlwaysZero, int32_t picInitQp, uint32_t frameNum, uint32_t numRefFrames,
                          uint32_t numRefL0Active, uint32_t numRefL1Active, uint32_t deblockCtrlPresent,
                          int32_t chromaQpIndexOffset, int32_t secondChromaQpIndexOffset,
                          uint32_t weightedPredFlag, uint32_t weightedBipredIdc);
bool vcsCmdG12AvcWeightOffset(MyIntelVCSCmdBuf *buf, uint32_t list,
                              uint32_t lumaLog2WeightDenom, uint32_t chromaLog2WeightDenom,
                              const int32_t *lumaWeight, const int32_t *lumaOffset,
                              const int32_t *chromaWeight, const int32_t *chromaOffset,
                              uint32_t activeCount);
bool vcsCmdG12AvcPicIdState(MyIntelVCSCmdBuf *buf, const uint16_t picIdList[16], bool remappingDisable);
/* MFD_AVC_DPB_STATE (27 dwords): tells the engine which frame_num every one of
   the 16 frame stores holds, plus per-store "used for reference" and "no longer
   exists" flags. A reference is identified by frame_num in the bitstream, so
   without this the engine cannot resolve a multi-reference list entry. */
bool vcsCmdG12MfdAvcDpbState(MyIntelVCSCmdBuf *buf, const uint16_t frameNums[16], uint32_t usedForRefFlags,
                             uint32_t nonExistingFlags, uint32_t longTermFlags,
                             const uint16_t viewIdList[16], const uint8_t viewOrderL0[16], const uint8_t viewOrderL1[16]);
/* MFX_AVC_REF_IDX_STATE (10 dwords): per reference-list entry the frame store id
   it refers to. Entry layout: bottomField:1 | frameStoreID:4 | fieldPicFlag:1 |
   longTermFlag:1 | nonExisting:1 (0x80 = the picture does not exist). */
bool vcsCmdG12MfxAvcRefIdxState(MyIntelVCSCmdBuf *buf, uint32_t listSelect, const uint8_t *entries,
                                uint32_t activeCount);
bool vcsCmdG12AvcRefIdxDummy(MyIntelVCSCmdBuf *buf);
bool vcsCmdG12AvcRefIdxList(MyIntelVCSCmdBuf *buf, uint32_t list, uint32_t baseIndex, uint32_t activeCount);
bool vcsCmdG12AvcRefIdxMap(MyIntelVCSCmdBuf *buf, uint32_t list, const uint32_t frameStoreIds[16], uint32_t baseIndex,
                           uint32_t activeCount);
bool vcsCmdG12AvcSliceState(MyIntelVCSCmdBuf *buf, uint32_t sliceType, uint32_t directSpatialMvPred, uint32_t startMb,
                            uint32_t widthMb, uint32_t heightMb, uint32_t sliceQp, uint32_t cabacInitIdc,
                            uint32_t disableDeblock, int32_t alphaDiv2, int32_t betaDiv2, uint32_t numRefL0Count,
                            uint32_t numRefL1Count,                             uint32_t nextFirstMb, bool lastSlice,
                            uint32_t weightedPredIndicator, uint32_t lumaLog2WeightDenom,
                            uint32_t chromaLog2WeightDenom);
bool vcsCmdG12BsdObject(MyIntelVCSCmdBuf *buf, uint32_t sliceOffset, uint32_t sliceSize, uint32_t headerBytes,
                        uint32_t dataBitOffset, uint32_t nalType, bool lastSlice);
bool vcsCmdG12DirectMode(MyIntelVCSCmdBuf *buf, const uint32_t readDmv[16], uint32_t temporalGgtt, const int32_t pocList[34]);

struct MyIntelSfcBcsPlan {
    uint32_t width;
    uint32_t height;
    uint32_t srcGgtt;
    uint32_t dstGgtt;
    uint32_t format;
    bool scaling;
    uint32_t sfcDwordCount;
    uint32_t bcsDwordCount;
};

bool myintel_vcs_sfc_bcs_plan(uint32_t width, uint32_t height, uint32_t srcGgtt, uint32_t dstGgtt, struct MyIntelSfcBcsPlan *out);

#ifdef __cplusplus
}
#endif

#endif /* __MY_INTEL_VCS_COMMAND_H__ */
