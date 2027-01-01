// ============================================================================
// Queue/BlitCopyOp.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================

@interface MyIntelGPUMTLBlitCopyOp : NSObject
@property(nonatomic, assign) uint64_t srcHandle;
@property(nonatomic, assign) uint64_t dstHandle;
@property(nonatomic, assign) void *srcContents;   // user mapping of the source buffer, for cache flushes
@property(nonatomic, assign) void *dstContents;
@property(nonatomic, assign) NSUInteger srcLength;
@property(nonatomic, assign) NSUInteger dstLength;
@property(nonatomic, assign) NSUInteger srcOffset;
@property(nonatomic, assign) NSUInteger dstOffset;
/* Byte offset of this sub-allocation inside its slab GEM object (0 for IOSurface
 * sel-27 handles and dedicated GEM). srcContents/dstContents are already biased
 * by subOff, so CPU copy/flush keeps using the local srcOffset/dstOffset while
 * kernel selectors that add to GEM base receive subOff + localOffset. */
@property(nonatomic, assign) uint64_t srcSubOff;
@property(nonatomic, assign) uint64_t dstSubOff;
@property(nonatomic, assign) NSUInteger size;
@property(nonatomic, assign) BOOL isFill;         // YES: BCS XY_COLOR_BLT, src fields unused
@property(nonatomic, assign) uint8_t fillValue;
@property(nonatomic, assign) BOOL hasFillDword;   // YES: fillDword is the exact 32-bit pattern
@property(nonatomic, assign) uint32_t fillDword;  // per-pixel dword for XY_COLOR_BLT
/* Rect geometry for the copy path. The kernel's BcsCopyRect takes ONE pitch for
 * both surfaces, so a rect is only submittable when srcPitch == dstPitch; the
 * encoder refuses to enqueue it otherwise (CPU copy stays the honest fallback). */
@property(nonatomic, assign) NSUInteger srcPitch;
@property(nonatomic, assign) NSUInteger dstPitch;
@property(nonatomic, assign) uint32_t rectX;      // source/destination x in pixels
@property(nonatomic, assign) uint32_t rectY;      // source y in rows
@property(nonatomic, assign) uint32_t rectDX;     // destination x in pixels
@property(nonatomic, assign) uint32_t rectDY;     // destination y in rows
@property(nonatomic, assign) uint32_t rectW;      // width in pixels
@property(nonatomic, assign) uint32_t rectH;      // height in rows
/* Cache maintenance plan decided when the op is enqueued (see the texture's
 * _cpuTouched flag): flushes only the ranges the CPU may hold lines for. */
@property(nonatomic, assign) BOOL srcNeedsFlush;
@property(nonatomic, assign) BOOL dstNeedsFlush;
/* Narrow-rect fill: a rect that does not span a full row cannot be one
 * XY_COLOR_BLT (the fill ABI is a byte range). It is drawn by the blitter as
 * one XY_SRC_COPY_BLT from a solid-colour scratch surface that the BCS fills
 * first (see the commit path); the CPU path survives only as the emergency
 * fallback when the hardware call itself fails. */
@property(nonatomic, assign) BOOL isNarrowFill;
@property(nonatomic, strong) id dstTexture;   // only the CPU emergency fallback uses it
@end
@implementation MyIntelGPUMTLBlitCopyOp
@end
