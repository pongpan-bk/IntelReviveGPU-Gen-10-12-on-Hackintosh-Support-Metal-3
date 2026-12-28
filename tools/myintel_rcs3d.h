/*
 * myintel_rcs3d.h -- Gen12 (Xe-LP) 3D pipeline command builder for RCS0.
 *
 * Sources (all offline, all in this repo):
 *   - Opcode/field constants: ETC/linux-xe/instructions/xe_gfxpipe_commands.h,
 *     ETC/linux-xe/instructions/xe_gpu_commands.h,
 *     ETC/linux-i915/gt/intel_gpu_commands.h
 *   - Command ORDER and proven field values: the reference Gen12 draw in
 *     gpu-accel-refs/IrisXeMetal-Driver-macOS (tools/shadergen/render.c and the
 *     generated src/IrisXeRender.inc, kRender2Cmds = "draw B", the real
 *     pipeline with VS + SBE + PS + 3DPRIMITIVE).
 *
 * The builder only produces a command stream. Where it runs, and whether the
 * engine fetches it, is the caller's problem: see rcs_quad_probe.c.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MYINTEL_RCS3D_MAX_DW 4096

/* ---- Verified Gen12 (Gen12LP / Iris Xe 0xA7AC) ISL format enum values ----
 * Source: Mesa-3D-master/src/intel/isl/isl.h (isl_format). The RENDER_SURFACE_STATE
 * SurfaceFormat field carries this enum value directly (10 bits, bits 18:27). */
#define MYINTEL_ISL_FORMAT_R16G16B16A16_FLOAT  132u
#define MYINTEL_ISL_FORMAT_B8G8R8A8_UNORM      192u
#define MYINTEL_ISL_FORMAT_R8G8B8A8_UNORM      199u
#define MYINTEL_ISL_FORMAT_R8_UNORM            320u
#define MYINTEL_ISL_FORMAT_A8_UNORM            324u
#define MYINTEL_ISL_FORMAT_L8_UNORM            326u

/* Shader Channel Select (SCS) values, Gen12 RENDER_SURFACE_STATE DW7 bits 16:28.
 * Source: Mesa gen12.xml "Shader Channel Select" / isl.h isl_channel_select. */
#define MYINTEL_SCS_ZERO   0u
#define MYINTEL_SCS_ONE    1u
#define MYINTEL_SCS_RED    4u
#define MYINTEL_SCS_GREEN  5u
#define MYINTEL_SCS_BLUE   6u
#define MYINTEL_SCS_ALPHA  7u

/* SAMPLER_STATE filter enums (Gen12 gen12.xml). */
#define MYINTEL_MAPFILTER_NEAREST     0u
#define MYINTEL_MAPFILTER_LINEAR      1u
#define MYINTEL_MAPFILTER_ANISOTROPIC 2u
#define MYINTEL_MIPFILTER_NONE        0u
#define MYINTEL_MIPFILTER_NEAREST     1u
#define MYINTEL_MIPFILTER_LINEAR      3u  /* value 2 unused on Gen12 */

/* Texture Coordinate Mode (TCM) / address control (Gen12 gen12.xml). */
#define MYINTEL_TCM_WRAP         0u
#define MYINTEL_TCM_MIRROR       1u
#define MYINTEL_TCM_CLAMP        2u  /* clamp-to-edge */
#define MYINTEL_TCM_CUBE         3u
#define MYINTEL_TCM_CLAMP_BORDER 4u
#define MYINTEL_TCM_MIRROR_ONCE  5u
#define MYINTEL_TCM_HALF_BORDER  6u
#define MYINTEL_TCM_MIRROR_101   7u

/* A growable-by-construction command stream over caller storage. Every emit is
 * bounds-checked: a command that does not fit is dropped whole (never half) and
 * counted in `dropped`, so a truncated stream can only lose trailing commands. */
typedef struct {
    uint32_t *dw;
    uint32_t  count;
    uint32_t  cap;
    uint32_t  dropped;
    uint32_t  prims;      /* 3DPRIMITIVE commands emitted (0 before S4) */
} myintel_rcs3d_stream;

/* Everything the draw needs to point at. Addresses are GGTT identity offsets
 * (the same address space the RCS ring runs in). */
typedef struct {
    uint32_t stage;          /* 2 state only, 3 +vertex state, 4/5 +PS and the draw */
    uint32_t surf_base;      /* surface states, binding tables, vertex data */
    uint32_t dyn_base;       /* dynamic state: viewport, scissor, blend, colour calc */
    uint32_t inst_base;      /* shader instruction base */
    uint32_t state_size;     /* bytes each of the three bases spans (power of 2 - 1 used) */

    uint32_t rt_base;        /* render target surface base address (GGTT) */
    uint32_t rt_off;         /* render target surface STATE offset inside surf_base */
    uint32_t rt_width;
    uint32_t rt_height;
    uint32_t rt_pitch;       /* bytes per row */

    /* Optional sampled 2D texture (stage D). When tex_base is nonzero the
     * stream also emits the sampler-state pointer and declares one sampler. */
    uint32_t tex_base;       /* texture surface base address (GGTT) */
    uint32_t tex_off;        /* texture surface STATE offset inside surf_base */
    uint32_t tex_width;
    uint32_t tex_height;
    uint32_t tex_pitch;
    uint32_t tex_fmt;        /* ISL format (192 = B8G8R8A8_UNORM for our BGRA8 memory) */
    uint32_t samp_off;       /* SAMPLER_STATE offset inside dyn_base */
    uint32_t bt_tex_index;   /* binding-table entry the PS texture uses */

    uint32_t vb_addr;        /* vertex buffer (GGTT) */
    uint32_t vb_bytes;
    uint32_t vb_pitch;
    uint32_t ve_count;       /* VERTEX_ELEMENT_STATE entries (default 2: pos + colour) */
    uint32_t ve_fmt[8];      /* per-element surface format (0 = R32G32B32A32_FLOAT).
                              * The QuartzCore VS takes colour as half4, so the
                              * element that feeds it must not be a float4 or
                              * the half components decode as zero. */

    uint32_t vs_off;         /* shader offsets inside inst_base */
    uint32_t ps_off;
    uint32_t vs_dw;
    uint32_t ps_dw;
    uint32_t vs_ksp;         /* kernel start pointer >> 6, from the shader address */
    uint32_t ps_ksp;
    uint32_t vs_grf;         /* total GRF registers the VS needs */
    uint32_t ps_grf;
    uint32_t vs_urb_read_len; /* URB read length in registers */
    uint32_t ps_urb_read_len;

    uint32_t sbe_num_attr;   /* SBE: number of varyings to the PS */
    uint32_t sbe_read_len;
    uint32_t sbe_read_off;   /* SBE: Vertex URB Entry Read Offset (256-bit units) */
    uint32_t sbe_swiz[16];

    uint32_t urb_vs_start;
    uint32_t urb_vs_entries;
    uint32_t urb_vs_entry_dw; /* allocation size in 64-byte units */

    uint32_t sf_vp_off;      /* dynamic-state offsets */
    uint32_t cc_vp_off;
    uint32_t blend_off;
    uint32_t cc_off;
    uint32_t scissor_off;
    uint32_t clip_x0, clip_y0, clip_x1, clip_y1;
    uint32_t blend_enable;

    uint32_t bt_vs_off;      /* binding table offsets inside surf_base */
    uint32_t bt_ps_off;

    uint32_t prim_count;     /* vertices in the 3DPRIMITIVE */
    uint32_t prim_topology;  /* _3DPRIM_* (4 = TRIANGLESTRIP per the reference) */

    uint32_t cp_alloc[5];    /* 3DSTATE_PUSH_CONSTANT_ALLOC VS/HS/DS/GS/PS payload */

    /* Push-constant tables (the "constant table" a shader reads through the
     * stateless surface). A shader argument in constant/device address space
     * is a plain 32-bit GPU address living in one dword of the push-constant
     * GRF, so the table must hold real GGTT addresses, not data.
     * 0 = do not emit the 3DSTATE_CONSTANT_* packet (reference draws). */
    uint32_t const_vs_addr;  /* GGTT of the VS push-constant block */
    uint32_t const_ps_addr;  /* GGTT of the PS push-constant block */
    uint32_t const_vs_len;   /* Buffer 0 read length, 32-byte units */
    uint32_t const_ps_len;

    uint32_t ps_setup_grf;   /* 3DSTATE_PS Dispatch GRF Start for Constant/Setup */

    uint32_t fence_addr_lo; /* optional PIPE_CONTROL qword-write oracle (0 = none) */
    uint32_t fence_addr_hi;
    uint32_t fence_value;
} myintel_rcs3d_desc;

/* ---- push-constant table layout for the m3_air (QuartzCore) kernels ----
 *
 * The kernels place every buffer argument in the push-constant GRF
 * (xe_compile.cpp bindRender: bufReg = 2 for VS and PS, pushRegs = 1 = one
 * 32-byte register = 8 dwords) and dereference it with the stateless surface
 * (btiOf -> BTI_A32). Slot k of the table therefore holds the GGTT address of
 * the data the shader expects at Metal buffer k. */
#define MYINTEL_RCS3D_PC_DW 8

/* Data page the table points at (one page, every entry 16-byte aligned). */
#define MYINTEL_RCS3D_CD_MVP       0x000u   /* VS buffer 2: float4x4  (64 B) */
#define MYINTEL_RCS3D_CD_TEXMTX    0x040u   /* VS buffer 3: float4    (16 B) */
#define MYINTEL_RCS3D_CD_CHROMMTX  0x050u   /* VS buffer 4: float4    (16 B) */
#define MYINTEL_RCS3D_CD_FSCONFIG  0x100u   /* PS buffer 0: config    (52 B) */
#define MYINTEL_RCS3D_CD_UNIFORM   0x140u   /* PS buffer 1: uniform  (256 B) */
#define MYINTEL_RCS3D_CD_LODBIAS   0x240u   /* PS buffer 2: float      (4 B) */
#define MYINTEL_RCS3D_CD_YCBCR     0x244u   /* PS buffer 3: half4      (8 B) */
#define MYINTEL_RCS3D_CD_COLORP    0x250u   /* PS buffer 4: half4     (16 B) */
#define MYINTEL_RCS3D_CD_NOISE     0x260u   /* PS buffer 5: half       (2 B) */
#define MYINTEL_RCS3D_CD_BYTES     0x280u   /* everything above needs this much */

/* Fill the data page: identity matrices and zeroed config structures, i.e. the
 * minimal path (function constants all 0) the embedded kernels were compiled
 * for. `dwords` is the page size in dwords. */
void myintel_rcs3d_const_data(uint32_t *page, uint32_t dwords);

/* Fill the two push-constant blocks (MYINTEL_RCS3D_PC_DW dwords each) with the
 * GGTT addresses of the data page entries. `data_base` is the GGTT address of
 * the page filled by myintel_rcs3d_const_data. */
void myintel_rcs3d_const_table(uint32_t *vs, uint32_t *ps, uint32_t data_base);

/* 3DSTATE_CONSTANT_VS / _PS: 11 dwords, Buffer 0 = the push-constant block.
 * Emits nothing when the corresponding desc address is 0. */
uint32_t myintel_rcs3d_constant_vs(myintel_rcs3d_stream *s, const myintel_rcs3d_desc *d);
uint32_t myintel_rcs3d_constant_ps(myintel_rcs3d_stream *s, const myintel_rcs3d_desc *d);

/* ---- optional 2D texture sampling (stage D) ----
 * myintel_rcs3d_surface_state_tex fills a 16-dword RENDER_SURFACE_STATE for a
 * sampled 2D texture at d->tex_off inside surf_base; myintel_rcs3d_sampler_state
 * fills 4 dwords of SAMPLER_STATE at d->samp_off inside dyn_base; and
 * myintel_rcs3d_sampler_pointers emits 3DSTATE_SAMPLER_STATE_POINTERS_PS when a
 * texture is bound. 3DSTATE_PS then declares one sampler. The caller owns the
 * binding-table entry at d->bt_tex_index. */
uint32_t myintel_rcs3d_surface_state_tex(uint32_t *dw, const myintel_rcs3d_desc *d);
uint32_t myintel_rcs3d_tex_bpp(uint32_t fmt); /* bytes per pixel for supported sampled formats */

/* Sampler state descriptor (maps MTLSamplerDescriptor -> Gen12 SAMPLER_STATE).
 * Defaults (0/0/0/CLAMP/CLAMP/CLAMP/0/14, normalized=1) = nearest, clamp-to-edge, mip0. */
typedef struct {
    uint32_t min_filter; /* MYINTEL_MAPFILTER_* */
    uint32_t mag_filter; /* MYINTEL_MAPFILTER_* */
    uint32_t mip_filter; /* MYINTEL_MIPFILTER_* */
    uint32_t addr_u;     /* MYINTEL_TCM_* (TCX) */
    uint32_t addr_v;     /* MYINTEL_TCM_* (TCY) */
    uint32_t addr_w;     /* MYINTEL_TCM_* (TCZ) */
    float    min_lod;
    float    max_lod;
    uint32_t normalized_coords; /* 1=normalized (default), 0=non-normalized (DW3 bit 10) */
} myintel_rcs3d_sampler_desc;

uint32_t myintel_rcs3d_sampler_state(uint32_t *dw, const myintel_rcs3d_sampler_desc *sd);
uint32_t myintel_rcs3d_sampler_pointers(myintel_rcs3d_stream *s, const myintel_rcs3d_desc *d);

/* Fill in the reference draw's proven defaults (64x64 BGRA8 RT, 12-byte
 * vertices, one PS binding-table entry). Addresses are left at 0: the caller
 * must set surf_base/dyn_base/inst_base/vb_addr and the shader KSPs. */
void myintel_rcs3d_desc_default(myintel_rcs3d_desc *d);

/* Bind the stream to caller storage. */
void myintel_rcs3d_init(myintel_rcs3d_stream *s, uint32_t *dw, uint32_t cap);

/* Build the whole draw (state + vertex fetch + VS/SBE/PS + 3DPRIMITIVE + flush).
 * Returns the number of dwords emitted (s->count). */
uint32_t myintel_rcs3d_build_quad(myintel_rcs3d_stream *s, const myintel_rcs3d_desc *d);

/* Walk the stream the same way the command streamer does (DW0 length field) and
 * check that every command is complete, that at most one 3DPRIMITIVE is present
 * (the caller checks the stage's expectation via s->prims), and that the stream
 * ends with MI_BATCH_BUFFER_END.
 * Returns true when the stream is well formed; `why` gets the first problem. */
bool myintel_rcs3d_validate(const myintel_rcs3d_stream *s, char *why, size_t whyLen);

/* Human-readable opcode name for a DW0 ("3DSTATE_VS", "PIPE_CONTROL", ...). */
const char *myintel_rcs3d_name(uint32_t dw0);

/* Print "<index> <name> <dwords>" for every command (diagnostics). */
void myintel_rcs3d_disassemble(const myintel_rcs3d_stream *s);

/* RENDER_SURFACE_STATE for the render target: writes `dwords` (16) and returns
 * the count. Only the fields this builder can source are set; every other field
 * is 0 (documented as such in the .c). */
uint32_t myintel_rcs3d_surface_state_rt(uint32_t *dwords, const myintel_rcs3d_desc *d);

/* BINDING_TABLE_STATE entry: bits 31:5 = surface state offset >> 5. */
uint32_t myintel_rcs3d_binding_table_entry(uint32_t surface_state_off);

/* Fill the dynamic state page (BLEND_STATE, COLOR_CALC_STATE, CC_VIEWPORT,
 * SF_CLIP_VIEWPORT) at the offsets in `d`. `dyn` must span at least
 * sf_vp_off/4 + 16 dwords. Every value is the reference draw's (see the .c). */
void myintel_rcs3d_dynamic_state(uint32_t *dyn, const myintel_rcs3d_desc *d);

/* Gen12 SIMD8 kernels compiled by tools/m3_air (see the .c for provenance).
 * Returns the dword count and stores the code pointer. */
uint32_t myintel_rcs3d_vs_code(const uint32_t **code);
uint32_t myintel_rcs3d_ps_code(const uint32_t **code);

/* The reference driver's proven minimal VS/PS (re-encoded from
 * gpu-accel-refs/IrisXeMetal-Driver-macOS render_vs.asm / render_ps2.asm).
 * Same ABI as above; the probe uses them for the draw because they are the
 * pair the reference draw B ran on silicon with this exact state sequence. */
uint32_t myintel_rcs3d_ref_vs_code(const uint32_t **code);
uint32_t myintel_rcs3d_ref_vs_2attr_code(const uint32_t **code);
uint32_t myintel_rcs3d_ref_ps_code(const uint32_t **code);
uint32_t myintel_rcs3d_ref_tex_ps_code(const uint32_t **code);
uint32_t myintel_rcs3d_ref_tex_tint_ps_code(const uint32_t **code);

/* 3DSTATE_VS with every field zero (the VS disabled), the packet the
 * reference emits after its draw so the next job does not inherit a VS. */
uint32_t myintel_rcs3d_vs_disable(myintel_rcs3d_stream *s);

#ifdef __cplusplus
}
#endif
