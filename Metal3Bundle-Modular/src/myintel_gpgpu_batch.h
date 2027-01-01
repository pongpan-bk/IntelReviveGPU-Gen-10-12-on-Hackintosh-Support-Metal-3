/* myintel_gpgpu_batch.h - Gen12 GPGPU_WALKER batch builder + offline validator.
 * Uses gen12_pack.h field definitions as reference; emits dwords manually for
 * portability in ObjC++ driver code. No RCS0 submission here.
 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Gen12 opcodes (aligned to mesa_registry/gen12_pack.h / i915) */
#define MYI_MI_NOOP                     0x00000000u
#define MYI_MI_BATCH_BUFFER_END         0x05000000u
#define MYI_PIPE_CONTROL_6D             0x7A000004u /* len 6 (header + 4) */
#define MYI_PIPELINE_SELECT             0x69000000u /* length 1 */
#define MYI_PIPELINE_SELECT_GPGPU       0x69000004u /* GPGPU bit set (per IrisXeCompute.inc: 0x69040302 variant used) */
#define MYI_STATE_BASE_ADDRESS          0x61010000u /* 3DSTATE_BASE_ADDRESS; length-2 encoded */
#define MYI_MEDIA_VFE_STATE             0x70000000u /* MEDIA_VFE_STATE; opcode 0x7000 */
#define MYI_MEDIA_CURBE_LOAD            0x70010000u
#define MYI_MEDIA_INTERFACE_DESCRIPTOR_LOAD 0x70020000u
#define MYI_MEDIA_STATE_FLUSH           0x70040000u
#define MYI_GPGPU_WALKER                0x71000000u /* GPGPU_WALKER; opcode 0x7105 style */

typedef struct {
    uint64_t stateGgtt;      /* GEM GGTT/PPGTT identity VA for state buffer */
    uint64_t batchGgtt;      /* batch buffer GGTT VA (for debug) */
    uint64_t kernelGgtt;     /* kernel code GGTT VA (inside state buffer) */
    uint64_t iddGgtt;        /* interface descriptor GGTT VA */
    uint64_t curbeGgtt;      /* CURBE GGTT VA */
    uint64_t surfaceStateGgtt; /* surface state base / binding table */
    uint64_t dynamicStateGgtt; /* dynamic state base */
    const uint32_t *kernelDwords;
    uint32_t kernelDwordCount;
    uint32_t groupX, groupY, groupZ;
    uint32_t simdSize;       /* 8,16,32 */
    uint32_t threadsPerGroup; /* total threads */
    uint32_t curbeBytes;
    uint32_t slmBytes;
    uint32_t barrierId;      /* 0 for none */
} myintel_gpgpu_batch_desc;

typedef struct {
    uint32_t dwords[256];
    uint32_t dwCount;
    uint32_t stateBaseOffset; /* index of STATE_BASE_ADDRESS header */
    uint32_t walkerOffset;    /* index of GPGPU_WALKER header */
    uint32_t vfeOffset;
    char     error[128];
    bool     ok;
} myintel_gpgpu_batch_out;

static inline void myintel_gpgpu_emit_pipe_control(uint32_t *dw, uint32_t *n,
                                                   uint32_t dword1_flags,
                                                   uint64_t postSyncGgtt,
                                                   uint32_t postSyncData0,
                                                   uint32_t postSyncData1) {
    dw[(*n)++] = MYI_PIPE_CONTROL_6D; /* 0x7A000004 */
    dw[(*n)++] = dword1_flags;
    dw[(*n)++] = (uint32_t)postSyncGgtt;
    dw[(*n)++] = (uint32_t)(postSyncGgtt >> 32);
    dw[(*n)++] = postSyncData0;
    dw[(*n)++] = postSyncData1;
}

/* Validate a command buffer for basic Gen12 GPGPU submission safety.
 * Checks: non-empty, ends with BB_END, has PIPELINE_SELECT(GPGPU), has STATE_BASE_ADDRESS,
 * has MEDIA_VFE_STATE, has GPGPU_WALKER, has PIPELINE_SELECT(3D) before BB_END,
 * 64-byte alignment of total size, no zero-length runaway, and dword lengths sane.
 */
static inline bool myintel_gpgpu_validate(const uint32_t *dw, uint32_t count,
                                          char *err, size_t errLen) {
    if (!dw || count == 0) { snprintf(err, errLen, "empty batch"); return false; }
    if (count > 4096) { snprintf(err, errLen, "batch too large: %u dwords", count); return false; }
    /* 64-byte alignment */
    if (((count * 4u) & 63u) != 0) { snprintf(err, errLen, "batch not 64B aligned: %u bytes", count*4u); return false; }
    /* ends with MI_BATCH_BUFFER_END */
    bool hasEnd = false;
    for (uint32_t i = 0; i < count; i++) { if (dw[i] == MYI_MI_BATCH_BUFFER_END) { hasEnd = true; if (i != count-1) { /* allow padding NOPs after? prefer end at last meaningful */ } break; } }
    /* scan last non-nop */
    uint32_t lastMeaningful = count;
    while (lastMeaningful > 0 && dw[lastMeaningful-1] == MYI_MI_NOOP) lastMeaningful--;
    if (lastMeaningful == 0 || dw[lastMeaningful-1] != MYI_MI_BATCH_BUFFER_END) {
        snprintf(err, errLen, "missing MI_BATCH_BUFFER_END at tail (last=0x%08x)", lastMeaningful?dw[lastMeaningful-1]:0);
        return false;
    }
    (void)hasEnd;

    bool hasGpgpuSelect = false, has3dSelectAfterWalker = false;
    bool hasSba = false, hasVfe = false, hasWalker = false;
    uint32_t walkerIdx = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < count; ) {
        uint32_t cmd = dw[i];
        /* MI_NOOP */
        if (cmd == MYI_MI_NOOP) { i++; continue; }
        if (cmd == MYI_MI_BATCH_BUFFER_END) break;

        uint32_t opHi = (cmd >> 29) & 7;
        uint32_t type3d = (cmd >> 24) & 0x1Fu; /* for 3D/Media */
        uint32_t subop = (cmd >> 16) & 0xFFu;
        uint32_t opcode = (cmd >> 23) & 0x3Fu; /* varies; be conservative */

        /* PIPELINE_SELECT: 0x69xxxxxx (Gen12) - 1 dword in observed ref stream */
        if ((cmd & 0xFFFF0000u) == 0x69040000u || (cmd & 0xFFFF0000u) == 0x69000000u) {
            uint32_t pipeline = (cmd >> 0) & 0x3u; /* bits [1:0] mask in this encoding */
            /* ref: 0x69040302 => GPGPU, 0x69040000 => 3D */
            if ((cmd & 0x00000F00u) == 0x00000300u || (cmd & 0x0000000Fu) == 0x00000002u) hasGpgpuSelect = true;
            if ((cmd & 0x00000F00u) == 0x00000000u && (cmd & 0x0000000Fu) == 0x00000000u) {
                if (walkerIdx != 0xFFFFFFFFu && i > walkerIdx) has3dSelectAfterWalker = true;
            }
            /* also accept explicit GPGPU/3D by common masks */
            if ((cmd & 0xFFu) == 0x02u || ((cmd >> 8) & 0xFu) == 0x3u) hasGpgpuSelect = true;
            if (walkerIdx != 0xFFFFFFFFu && i > walkerIdx && ((cmd & 0xFFu) == 0x00u)) has3dSelectAfterWalker = true;
            i += 1; continue;
        }
        /* STATE_BASE_ADDRESS 0x6101xxxx */
        if ((cmd & 0xFFFF0000u) == 0x61010000u) {
            uint32_t len = (cmd & 0xFFu) + 2;
            if (len < 10 || len > 32) { snprintf(err, errLen, "SBA bad len %u at %u", len, i); return false; }
            hasSba = true; i += len; continue;
        }
        /* PIPE_CONTROL 0x7A000004 */
        if ((cmd & 0xFFFFFF00u) == 0x7A000000u) {
            uint32_t len = (cmd & 0xFFu) + 2;
            if (len != 6) { snprintf(err, errLen, "PIPE_CONTROL bad len %u at %u", len, i); return false; }
            i += len; continue;
        }
        /* MEDIA_VFE_STATE 0x70000007 style */
        if ((cmd & 0xFFFF0000u) == 0x70000000u) {
            uint32_t len = (cmd & 0xFFu) + 2;
            hasVfe = true; i += len; continue;
        }
        /* MEDIA_CURBE_LOAD 0x700100xx */
        if ((cmd & 0xFFFF0000u) == 0x70010000u) { uint32_t len=(cmd&0xFFu)+2; i+=len; continue; }
        /* MEDIA_INTERFACE_DESCRIPTOR_LOAD 0x700200xx */
        if ((cmd & 0xFFFF0000u) == 0x70020000u) { uint32_t len=(cmd&0xFFu)+2; i+=len; continue; }
        /* MEDIA_STATE_FLUSH 0x70040000 */
        if ((cmd & 0xFFFF0000u) == 0x70040000u) { uint32_t len=(cmd&0xFFu)+2; if(len<2) len=2; i+=len; continue; }
        /* GPGPU_WALKER 0x7105xxxx */
        if ((cmd & 0xFFFF0000u) == 0x71050000u) {
            uint32_t len = (cmd & 0xFFu) + 2;
            if (len != 15) { snprintf(err, errLen, "GPGPU_WALKER bad len %u at %u", len, i); return false; }
            hasWalker = true; walkerIdx = i; i += len; continue;
        }
        /* 3DSTATE_* or other: use length from bits 7:0 when type is 3D command (0x7...) or (0x6...) */
        if ((cmd & 0xE0000000u) == 0x60000000u || (cmd & 0xE0000000u) == 0x70000000u) {
            uint32_t len = (cmd & 0xFFu) + 2;
            if (len < 2 || len > 256) { snprintf(err, errLen, "cmd 0x%08x bad len %u at %u", cmd, len, i); return false; }
            i += len; continue;
        }
        /* MI commands */
        if ((cmd & 0xF8000000u) == 0x00000000u) { i++; continue; } /* MI_NOOP-like */
        /* fallback: consume 1 to avoid infinite loop */
        i++;
        (void)opHi; (void)type3d; (void)subop; (void)opcode;
    }

    if (!hasGpgpuSelect) { snprintf(err, errLen, "missing PIPELINE_SELECT GPGPU"); return false; }
    if (!hasSba) { snprintf(err, errLen, "missing STATE_BASE_ADDRESS"); return false; }
    if (!hasVfe) { snprintf(err, errLen, "missing MEDIA_VFE_STATE"); return false; }
    if (!hasWalker) { snprintf(err, errLen, "missing GPGPU_WALKER"); return false; }
    if (!has3dSelectAfterWalker) { snprintf(err, errLen, "missing PIPELINE_SELECT 3D after walker"); return false; }
    snprintf(err, errLen, "OK");
    return true;
}


/* Build a minimal Gen12 GPGPU batch (offline-safe). Writes dwords into out.
 * Layout follows IrisXeGPU.cpp / IrisXeCompute.inc / i915 executor_genx.c.
 * State (IDD/CURBE/kernel/surface) is expected to already be placed in stateGgtt buffer.
 */
static inline void myintel_gpgpu_build_batch(const myintel_gpgpu_batch_desc *d,
                                             myintel_gpgpu_batch_out *out) {
    memset(out, 0, sizeof(*out));
    uint32_t *c = out->dwords;
    uint32_t n = 0;
    const uint32_t maxn = (uint32_t)(sizeof(out->dwords)/sizeof(out->dwords[0]));
    if (!d) { snprintf(out->error,sizeof(out->error),"bad desc"); return; }

    /* 1) PIPE_CONTROL: CS stall + post-sync write + TLB/cache invalidate (Gen12) */
    myintel_gpgpu_emit_pipe_control(c,&n,
        (1u<<20)/*CS stall*/ | (1u<<14)/*QW write*/ | (1u<<24)/*global GTT? ref uses*/ | (1u<<18)/*TLB invalidate*/ |
        (1u<<11)/*instruction cache*/ | (1u<<10)/*state cache*/ | (1u<<3)/*texture*/ | (1u<<2)/*constant*/,
        0, 0, 0);

    /* 2) PIPE_CONTROL (command streamer flush) - matches ref */
    c[n++] = MYI_PIPE_CONTROL_6D;
    c[n++] = 0x00100080; /* CS stall + command cache invalidate */
    c[n++] = 0; c[n++] = 0; c[n++] = 0; c[n++] = 0;

    /* 3) PIPELINE_SELECT GPGPU (3 dwords) - ref: 0x69040302 */
    c[n++] = 0x69040302u; /* PIPELINE_SELECT, pipeline=GPGPU */

    /* 4) PIPE_CONTROL again */
    c[n++] = MYI_PIPE_CONTROL_6D;
    c[n++] = 0x00100080;
    c[n++] = 0; c[n++] = 0; c[n++] = 0; c[n++] = 0;

    /* 5) STATE_BASE_ADDRESS (22 dwords) */
    out->stateBaseOffset = n;
    c[n++] = 0x61010014u; /* length-2 = 20 */
    c[n++] = 0x00000041u;
    c[n++] = 0x00000000u;
    c[n++] = 0x00040000u;
    { uint64_t ss = d->surfaceStateGgtt ? d->surfaceStateGgtt : d->stateGgtt;
      uint64_t ds = d->dynamicStateGgtt ? d->dynamicStateGgtt : d->stateGgtt;
      c[n++] = (uint32_t)ss | 0x41u; c[n++] = (uint32_t)(ss >> 32);
      c[n++] = (uint32_t)ds | 0x41u; c[n++] = (uint32_t)(ds >> 32);
      c[n++] = (uint32_t)d->stateGgtt | 0x41u; c[n++] = (uint32_t)(d->stateGgtt >> 32);
      c[n++] = (uint32_t)(d->kernelGgtt ? d->kernelGgtt : d->stateGgtt) | 0x41u; c[n++] = (uint32_t)((d->kernelGgtt ? d->kernelGgtt : d->stateGgtt) >> 32);
    }
    c[n++] = 0xFFFFF001u; c[n++] = 0xFFFFF001u; c[n++] = 0xFFFFF001u; c[n++] = 0xFFFFF001u;
    c[n++] = 0x00000040u; c[n++] = 0x00000000u; c[n++] = 0x00000000u;
    c[n++] = 0x00000040u; c[n++] = 0x00000000u; c[n++] = 0x00000000u;

    /* 6) MEDIA_VFE_STATE (9 dwords) */
    out->vfeOffset = n;
    c[n++] = 0x70000007u;
    c[n++] = 0x00000000u; c[n++] = 0x00000000u;
    c[n++] = (2u << 8) | ((d->threadsPerGroup ? d->threadsPerGroup : 64u) << 16);
    c[n++] = 0x00000000u;
    c[n++] = 0x00020000u | ((d->curbeBytes ? (d->curbeBytes/32u) : 2u) & 0xFFFFu);
    c[n++] = 0x00000000u; c[n++] = 0x00000000u; c[n++] = 0x00000000u;

    /* 7) PIPE_CONTROL */
    c[n++] = MYI_PIPE_CONTROL_6D;
    c[n++] = 0x00100080;
    c[n++] = 0; c[n++] = 0; c[n++] = 0; c[n++] = 0;

    /* 8) MEDIA_CURBE_LOAD */
    c[n++] = 0x70010002u; c[n++] = 0x00000000u;
    c[n++] = d->curbeBytes ? d->curbeBytes : 64u;
    c[n++] = (uint32_t)(d->curbeGgtt ? d->curbeGgtt : (d->stateGgtt + 0x1000));

    /* 9) MEDIA_INTERFACE_DESCRIPTOR_LOAD */
    c[n++] = 0x70020002u; c[n++] = 0x00000000u;
    c[n++] = 0x00000020u;
    c[n++] = (uint32_t)(d->iddGgtt ? d->iddGgtt : (d->stateGgtt + 0xF80));

    /* 10) GPGPU_WALKER */
    out->walkerOffset = n;
    c[n++] = 0x7105000Du;
    c[n++] = 0x00000000u;
    c[n++] = 0x00000000u;
    c[n++] = 0x00000000u;
    c[n++] = (d->threadsPerGroup ? d->threadsPerGroup : 1u) - 1u;
    c[n++] = 0x00000000u;
    c[n++] = 0x00000000u;
    c[n++] = d->groupX ? d->groupX : 1u;
    c[n++] = 0x00000000u; c[n++] = 0x00000000u;
    c[n++] = d->groupY ? d->groupY : 1u;
    c[n++] = 0x00000000u;
    c[n++] = d->groupZ ? d->groupZ : 1u;
    c[n++] = 0xFFFFFFFFu; c[n++] = 0xFFFFFFFFu;

    /* 11) MEDIA_STATE_FLUSH */
    c[n++] = 0x70040000u; c[n++] = 0x00000000u;

    /* 12) PIPE_CONTROL DC flush / CS stall / HDC pipeline flush */
    c[n++] = 0x7A000004u | (1u << 9);
    c[n++] = (1u<<20)|(1u<<27)|(1u<<5)|(1u<<7);
    c[n++] = 0; c[n++] = 0; c[n++] = 0; c[n++] = 0;

    /* 13) PIPELINE_SELECT 3D (return to 3D before end) */
    c[n++] = 0x69040000u; /* PIPELINE_SELECT: pipeline=3D */

    /* 14) MI_BATCH_BUFFER_END */
    c[n++] = MYI_MI_BATCH_BUFFER_END;
    while ((n * 4u) & 63u) c[n++] = MYI_MI_NOOP;

    out->dwCount = n;
    out->ok = (n <= maxn);
    if (!out->ok) snprintf(out->error,sizeof(out->error),"overflow %u", n);
    else snprintf(out->error,sizeof(out->error),"OK");
    (void)maxn;
}

#ifdef __cplusplus
}
#endif
