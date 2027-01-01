// ============================================================================
// Surface/IOSurfaceBridge.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================

/* =========================================================================
 *  MyIntelGPUMTLTexture — real MTLTexture with a CPU/IOSurface backing store.
 *
 *  Why this exists: -newTextureWithDescriptor: returned nil. CoreDisplay /
 *  WindowServer treat a nil texture as a driver failure and take the
 *  MTLReleaseAssertionFailure -> abort() path (commits 34eaf35 / ba70ccc).
 *  This class returns a non-nil object that answers the MTLTexture/MTLResource
 *  contract from a real backing store:
 *
 *    - IOSurface-backed descriptors wrap that IOSurface (the compositor-shared
 *      storage; -iosurface returns it) and lock/unlock it per access.
 *    - every other descriptor gets a zero-filled malloc'd CPU store.
 *
 *  Honesty: this device has no sampler, texture unit or render-target hardware
 *  path. -replaceRegion:/-getBytes: are real CPU memory operations, and
 *  MTLTextureUsageRenderTarget is NOT honoured (see -usage, which reports what
 *  the descriptor asked for but no draw ever reads it).
 * ========================================================================= */

/* The IOSurface C API lives in IOSurface.framework, which this dylib does not
 * link (the Makefile rule links only Metal/Foundation/IOKit and is out of scope
 * for this change). Resolve it lazily rather than adding a link dependency. */
static void *myintel_isurface_sym(const char *name) {
    static void *handle = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        handle = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface",
                        RTLD_LAZY | RTLD_LOCAL);
    });
    void *sym = dlsym(RTLD_DEFAULT, name);
    if (!sym && handle) sym = dlsym(handle, name);
    return sym;
}

typedef void    *(*MyIntelISBaseFn)(IOSurfaceRef, size_t);
typedef size_t   (*MyIntelISSizeFn)(IOSurfaceRef, size_t);
typedef int32_t  (*MyIntelISLockFn)(IOSurfaceRef, uint32_t, void *);

static void *myintel_is_base(IOSurfaceRef s, size_t plane) {
    static MyIntelISBaseFn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = (MyIntelISBaseFn)myintel_isurface_sym("IOSurfaceGetBaseAddressOfPlane"); });
    return fn ? fn(s, plane) : NULL;
}
static size_t myintel_is_bpr(IOSurfaceRef s, size_t plane) {
    static MyIntelISSizeFn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = (MyIntelISSizeFn)myintel_isurface_sym("IOSurfaceGetBytesPerRowOfPlane"); });
    return fn ? fn(s, plane) : 0;
}
static size_t myintel_is_width(IOSurfaceRef s, size_t plane) {
    static MyIntelISSizeFn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = (MyIntelISSizeFn)myintel_isurface_sym("IOSurfaceGetWidthOfPlane"); });
    return fn ? fn(s, plane) : 0;
}
static size_t myintel_is_height(IOSurfaceRef s, size_t plane) {
    static MyIntelISSizeFn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = (MyIntelISSizeFn)myintel_isurface_sym("IOSurfaceGetHeightOfPlane"); });
    return fn ? fn(s, plane) : 0;
}
static int32_t myintel_is_lock(IOSurfaceRef s, uint32_t opts) {
    static MyIntelISLockFn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = (MyIntelISLockFn)myintel_isurface_sym("IOSurfaceLock"); });
    return fn ? fn(s, opts, NULL) : -1;
}
static int32_t myintel_is_unlock(IOSurfaceRef s) {
    static MyIntelISLockFn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = (MyIntelISLockFn)myintel_isurface_sym("IOSurfaceUnlock"); });
    return fn ? fn(s, 0, NULL) : -1;
}
typedef uint32_t (*MyIntelISIDFn)(IOSurfaceRef);
static uint32_t myintel_is_id(IOSurfaceRef s) {
    static MyIntelISIDFn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = (MyIntelISIDFn)myintel_isurface_sym("IOSurfaceGetID"); });
    return fn ? fn(s) : 0;
}
static uint32_t myintel_is_pixel_format(IOSurfaceRef s) {
    static MyIntelISIDFn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = (MyIntelISIDFn)myintel_isurface_sym("IOSurfaceGetPixelFormat"); });
    return fn ? fn(s) : 0;
}
typedef void (*MyIntelISUseFn)(IOSurfaceRef);
static void myintel_is_use_count(IOSurfaceRef s, int delta) {
    static MyIntelISUseFn inc, dec;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
      inc = (MyIntelISUseFn)myintel_isurface_sym("IOSurfaceIncrementUseCount");
      dec = (MyIntelISUseFn)myintel_isurface_sym("IOSurfaceDecrementUseCount");
    });
    if (delta > 0 && inc) inc(s);
    else if (delta < 0 && dec) dec(s);
}

/* Uncompressed pixel size. Compressed formats fall back to 4 (their true size
 * is block-based and only matters for the default bytesPerRow, which callers
 * normally supply themselves). */
static NSUInteger myintel_pixel_format_bytes(MTLPixelFormat fmt) {
    switch (fmt) {
        case MTLPixelFormatA8Unorm:
        case MTLPixelFormatR8Unorm:
        case MTLPixelFormatR8Unorm_sRGB:
        case MTLPixelFormatR8Uint:
        case MTLPixelFormatR8Sint:
        case MTLPixelFormatStencil8:
            return 1;
        case MTLPixelFormatR16Unorm:
        case MTLPixelFormatR16Float:
        case MTLPixelFormatR16Uint:
        case MTLPixelFormatR16Sint:
        case MTLPixelFormatDepth16Unorm:
        case MTLPixelFormatRG8Unorm:
        case MTLPixelFormatRG8Unorm_sRGB:
            return 2;
        case MTLPixelFormatR32Uint:
        case MTLPixelFormatR32Sint:
        case MTLPixelFormatR32Float:
        case MTLPixelFormatRG16Unorm:
        case MTLPixelFormatRG16Float:
        case MTLPixelFormatRG16Uint:
        case MTLPixelFormatRGBA8Unorm:
        case MTLPixelFormatRGBA8Unorm_sRGB:
        case MTLPixelFormatBGRA8Unorm:
        case MTLPixelFormatBGRA8Unorm_sRGB:
        case MTLPixelFormatRGBA8Uint:
        case MTLPixelFormatRGBA8Sint:
        case MTLPixelFormatRGB10A2Unorm:
        case MTLPixelFormatBGR10A2Unorm:
        case MTLPixelFormatRGB9E5Float:
        case MTLPixelFormatDepth32Float:
        case MTLPixelFormatDepth24Unorm_Stencil8:
        case MTLPixelFormatX32_Stencil8:
            return 4;
        case MTLPixelFormatRGBA16Unorm:
        case MTLPixelFormatRGBA16Float:
        case MTLPixelFormatRG32Float:
        case MTLPixelFormatDepth32Float_Stencil8:
            return 8;
        case MTLPixelFormatRGBA32Float:
            return 16;
        default:
            return 4;
    }
}


#include <immintrin.h>

static inline uint16_t myintel_f32_to_f16(float f) {
    __m128 v = _mm_set_ss(f);
    return (uint16_t)_mm_extract_epi16(_mm_cvtps_ph(v, 0), 0);
}

static inline float myintel_f16_to_f32(uint16_t h) {
    __m128i v = _mm_cvtsi32_si128(h);
    return _mm_cvtss_f32(_mm_cvtph_ps(v));
}
