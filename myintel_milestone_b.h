/*
 * myintel_milestone_b.h — Milestone B ABI: RCS real-pixel fill + BCS copy.
 *
 * Shared by the kext and the userspace probes.  The surface is capped at
 * 128x128 RGBA8 (64 KB) so a single 256 KB RCS batch can hold the whole
 * command stream and the probe can verify every byte against a GPU fence.
 * Pixels are never carried in structureOutput (XNU's in-band limit is 4096
 * bytes); the probe maps them through clientMemoryForType.
 *
 * All multi-byte fields are native little-endian (x86_64 host and GPU).
 */
#ifndef MYINTEL_MILESTONE_B_H
#define MYINTEL_MILESTONE_B_H

#include <stdint.h>

/* Info-client selector 0x201 (diagnostic client type 0x100). */
#define kMyIntelAccelSelectorMilestoneB 0x201u

/* Input magic distinguishes the Milestone B Type 5 selector-1 call from the
 * legacy Metal submitCommandBuffers path. */
#define MYINTEL_MB_MAGIC 0x4D423230u /* "MB20" */
#define MYINTEL_MB_VERSION 1u

#define MYINTEL_MB_MAX_DIM 128u
#define MYINTEL_MB_MAX_BYTES (MYINTEL_MB_MAX_DIM * MYINTEL_MB_MAX_DIM * 4u)

/* Pattern selectors. */
#define MYINTEL_MB_PATTERN_SOLID 0u
#define MYINTEL_MB_PATTERN_CHECKER 1u
#define MYINTEL_MB_PATTERN_GRADIENT 2u

/* Input flags. */
#define MYINTEL_MB_FLAG_BCS_COPY 0x1u

/* clientMemoryForType IDs for the two persistent surfaces. */
#define MYINTEL_MB_MEMORY_TYPE_SURFACE 0x201u
#define MYINTEL_MB_MEMORY_TYPE_COPY 0x202u

/* Result flags. */
#define MYINTEL_MB_RESULT_SURFACE_READY 0x1u /* surface fence observed */
#define MYINTEL_MB_RESULT_BCS_DONE 0x2u      /* BCS copy fence observed */

struct MyIntelMilestoneBSubmit {
    uint32_t magic;      /* MYINTEL_MB_MAGIC */
    uint32_t version;    /* MYINTEL_MB_VERSION */
    uint32_t width;      /* 1..MYINTEL_MB_MAX_DIM pixels */
    uint32_t height;     /* 1..MYINTEL_MB_MAX_DIM pixels */
    uint32_t color0;     /* solid/checker color 0, packed RGBA8 */
    uint32_t color1;     /* checker color 1, packed RGBA8 */
    uint32_t pattern;    /* MYINTEL_MB_PATTERN_* */
    uint32_t flags;      /* MYINTEL_MB_FLAG_* */
    uint32_t fenceMagic; /* non-zero value written after all pixels */
    uint32_t timeoutMs;  /* 0 = default (2000 ms) */
};

struct MyIntelMilestoneBResult {
    uint32_t fenceObserved; /* last value read from the RCS fence slot */
    uint32_t surfaceBytes;  /* width * height * 4 */
    uint32_t checksum;      /* FNV-1a over the surface bytes */
    uint32_t copyBytes;     /* BCS copy byte count (0 when not requested) */
    uint32_t copyChecksum;  /* FNV-1a over the BCS copy bytes */
    uint32_t flags;         /* MYINTEL_MB_RESULT_* */
    uint32_t width;
    uint32_t height;
};

typedef struct MyIntelMilestoneBSubmit MyIntelMilestoneBSubmit;
typedef struct MyIntelMilestoneBResult MyIntelMilestoneBResult;

static inline uint32_t myintel_mb_rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

static inline uint32_t myintel_mb_pixel(uint32_t pattern, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                        uint32_t color0, uint32_t color1) {
    switch (pattern) {
    case MYINTEL_MB_PATTERN_CHECKER:
        return ((((x >> 3) + (y >> 3)) & 1u) != 0u) ? color1 : color0;
    case MYINTEL_MB_PATTERN_GRADIENT: {
        const uint32_t r = (w > 1u) ? (x * 255u) / (w - 1u) : 0u;
        const uint32_t g = (h > 1u) ? (y * 255u) / (h - 1u) : 0u;
        return myintel_mb_rgba((uint8_t)r, (uint8_t)g, 0x40u, 0xFFu);
    }
    case MYINTEL_MB_PATTERN_SOLID:
    default:
        return color0;
    }
}

static inline uint32_t myintel_mb_checksum(const void *data, uint32_t bytes) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0; i < bytes; i++) {
        hash ^= p[i];
        hash *= 16777619u;
    }
    return hash;
}

#endif /* MYINTEL_MILESTONE_B_H */
