#include "MyIntelNV12Planner.h"

extern "C" bool myintel_nv12_plane_regs(uint32_t planeBase, uint32_t width, uint32_t height, uint32_t ggttOffset,
                                        MyIntelNV12PlaneRegs *out) {
    if (!out || width == 0 || height == 0)
        return false;

    const uint32_t ctlOffset = 0x80u;
    const uint32_t strideOffset = 0x88u;
    const uint32_t sizeOffset = 0x90u;
    const uint32_t surfOffset = 0x9Cu;

    out->planeBase = planeBase;
    out->ctlReg = planeBase + ctlOffset;
    out->strideReg = planeBase + strideOffset;
    out->sizeReg = planeBase + sizeOffset;
    out->surfReg = planeBase + surfOffset;

    out->ctl = (1u << 31) | (1u << 24) | (4u << 10);
    out->stride = width / 64u;
    out->size = ((height - 1u) << 16) | (width - 1u);
    out->surf = ggttOffset;

    out->savedCtl = out->ctl;
    out->savedStride = out->stride;
    out->savedSize = out->size;
    out->savedSurf = out->surf;
    out->savedColorCtl = 0;
    out->savedOffset = 0;
    out->savedAuxDist = 0;
    out->savedAuxOffset = 0;
    out->savedMask = 0xFFu;

    return true;
}
