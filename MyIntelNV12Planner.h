#ifndef __MY_INTEL_NV12_PLANNER_H__
#define __MY_INTEL_NV12_PLANNER_H__

#include <stdint.h>

#ifndef __cplusplus
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

struct MyIntelNV12PlaneRegs {
    uint32_t planeBase;
    uint32_t ctlReg;
    uint32_t strideReg;
    uint32_t sizeReg;
    uint32_t surfReg;
    uint32_t ctl;
    uint32_t stride;
    uint32_t size;
    uint32_t surf;
    uint32_t savedCtl;
    uint32_t savedStride;
    uint32_t savedSize;
    uint32_t savedSurf;
    uint32_t savedColorCtl;
    uint32_t savedOffset;
    uint32_t savedAuxDist;
    uint32_t savedAuxOffset;
    uint32_t savedMask;
};

bool myintel_nv12_plane_regs(uint32_t planeBase, uint32_t width, uint32_t height, uint32_t ggttOffset,
                             struct MyIntelNV12PlaneRegs *out);

#ifdef __cplusplus
}
#endif

#endif /* __MY_INTEL_NV12_PLANNER_H__ */
