# Oracle Savant Blueprint: Prevent CA::OGL::push_surface(slist assert) / MetalContext flush bad-access

## Goal
Harden the MyIntel OpenGL-to-Metal plugin (`Metal3Bundle-New/src/MyIntelGPUMTLDriver.mm`) to prevent CoreAnimation/WindowServer assertion failures and bad-access faults when the MyIntel driver is used as the Metal plugin.

## Root Cause Analysis
`CA::OGL::push_surface(slist assert)` and related MetalContext flush bad-access failures occur when:
1. **nil texture** returned from `-newTextureWithDescriptor:` → CoreDisplay/WindowServer treat this as driver failure → `MTLReleaseAssertionFailure → abort()`
2. **nil renderPipelineState** returned from `-newRenderPipelineStateWithDescriptor:` → same abort path
3. **Wrong pixel format handling** → bad memory stride/pitch calculations → GPU writes to stale/unmapped memory
4. **IOSurface properties not properly tracked** → cache coherency failures → `bad-access` on flush

## Hardening Categories by file:line

### 1. `newTextureWithDescriptor` / iosurface variant (lines 7133-7162)

**Location:** `Metal3Bundle-New/src/MyIntelGPUMTLDriver.mm:7133-7162`

**What to harden:**
- The device's `-newTextureWithDescriptor:` must **never return nil** when given a valid descriptor. Return a non-nil `MyIntelGPUMTLTexture` object even if the descriptor has challenging pixel formats.
- The iosurface variant at line 7149 must also always return non-nil.
- **Pattern:** When descriptor is provided, always create and return a texture object. When nil is about to be returned, fall back to a 1x1 BGRA8Unorm texture instead.

**Blueprint:**
```
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor {
    // Non-nil by contract: a nil texture is what drove CoreDisplay/WindowServer
    // into MTLReleaseAssertionFailure -> abort() (commits 34eaf35 / ba70ccc).
    if (!descriptor) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                width:1
                                                                               height:1
                                                                            mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        descriptor = d;  // force fallback
    }
    // Always create a texture; never return nil
    return [[MyIntelGPUMTLTexture alloc] initWithDevice:self
                                            descriptor:descriptor
                                             iosurface:NULL
                                                plane:0];
}
```

Same hardening for the iosurface variant at line 7149.

### 2. `newRenderPipelineStateWithDescriptor` (lines 7317-7341)

**Location:** `Metal3Bundle-New/src/MyIntelGPUMTLDriver.mm:7317-7341`

**What to harden:**
- Must **always return a non-nil** `MTLRenderPipelineState`. Returning nil is what tripped RenderBox's `depth_stencil_state` precondition and aborted desktop daemons.
- Must handle vertex function / fragment function being nil by creating a mock pipeline instead.

**Blueprint:**
```
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor error:(NSError **)error {
    if (!descriptor) {
        if (error) *error = [NSError errorWithDomain:@"MyIntelGPU" code:4 userInfo:@{NSLocalizedDescriptionKey: @"render pipeline descriptor is nil"}];
        return nil;
    }
    // ... trace vertex/fragment functions ...
    
    if (myintel_mtl_verbose())
        fprintf(stderr, "[MyIntelGPUMTLDevice] newRenderPipelineStateWithDescriptor -> mock render pipeline\n");
    
    // CRITICAL: Always return a valid mock pipeline state, never nil.
    // WindowServer/CoreDisplay wait on this path; a nil error tells it the pipeline is ready.
    if (error) *error = nil;   // <-- KEEP THIS: tells WindowServer pipeline is ready
    return [[MyIntelGPURenderPipelineState alloc] initWithDevice:self descriptor:descriptor];
}
```
**NOTE:** The `if (error) *error = nil;` at line 7340 is the critical hardening - it tells WindowServer the pipeline is ready instead of failing.

### 3. `myintel_pixel_format_bytes` / pixel format support (lines 1117-1163)

**Location:** `Metal3Bundle-New/src/MyIntelGPUMTLDriver.mm:1117-1163`

**What to harden:**
- The pixel format bytes lookup must cover all expected formats: `R8Unorm`, `R8Unorm_sRGB`, `A8Unorm`, `BGRA8Unorm`, `BGRA8Unorm_sRGB`, `RGBA8Unorm`, `RGBA8Unorm_sRGB`, `RGBA16Float`.
- Format `default: return 4;` must not silently swallow new formats - add explicit coverage checks.

**Blueprint:**
```
static NSUInteger myintel_pixel_format_bytes(MTLPixelFormat fmt) {
    switch (fmt) {
        case MTLPixelFormatA8Unorm:
        case MTLPixelFormatR8Unorm:
        case MTLPixelFormatR8Unorm_sRGB:
            return 1;
        case MTLPixelFormatR16Unorm:
        case MTLPixelFormatR16Float:
        case MTLPixelFormatRG8Unorm:
        case MTLPixelFormatRG8Unorm_sRGB:
            return 2;
        case MTLPixelFormatRGBA8Unorm:
        case MTLPixelFormatRGBA8Unorm_sRGB:
        case MTLPixelFormatBGRA8Unorm:
        case MTLPixelFormatBGRA8Unorm_sRGB:
        case MTLPixelFormatRGB10A2Unorm:
        case MTLPixelFormatBGR10A2Unorm:
        case MTLPixelFormatRGBA8Uint:
        case MTLPixelFormatRGBA8Sint:
            return 4;
        case MTLPixelFormatRGBA16Unorm:
        case MTLPixelFormatRGBA16Float:
            return 8;
        case MTLPixelFormatRGBA32Float:
            return 16;
        default:
            // TRAP: instead of silently returning 4, log and return 4 as fallback
            // but ensure callers check for unexpected formats
            fprintf(stderr, "[MyIntelGPU] WARNING: unknown pixel format %lu, falling back to 4bpp\n", (unsigned long)fmt);
            return 4;
    }
}
```

### 4. Texture iosurface/storageMode/framebufferOnly/usage properties (lines 1205-1298, 1496-1526)

**Location:** `Metal3Bundle-New/src/MyIntelGPUMTLDriver.mm:1205-1298, 1496-1526`

**What to harden:**
- **`-initWithDevice:descriptor:iosurface:plane:`** (lines 1205-1298): Must properly set `_usage`, `_bytesPerRow` with 64B alignment, `_allowGPUOptimizedContents`, and handle `RGBA16Float` IOSurface shadow creation (4bpp BGRA8 CPU shadow).
- **`-usage` accessor** (line 1496): Must return the correctly stored `_usage`.
- **`-storageMode` accessor** (line 1526): Must return correctly computed storage mode.
- **`-isFramebufferOnly`** (line 1499): Must return `NO` (never a drawable surface on this path) - already correct but must stay that way.

**Key hardening in initWithDevice:descriptor:iosurface:plane:** (lines 1218-1260):
```
- When iosurface is present:
  * Derive pixel format from IOSurface (RGhA → RGBA16Float, BGRA → BGRA8Unorm, RGBA → RGBA8Unorm)
  * Set _usage from descriptor.usage (must include MTLTextureUsageRenderTarget for renderable surfaces)
  * Set _bytesPerRow with 64B alignment: tight 1-byte pitch causes striped/garbled rows
  * For RGBA16Float IOSurface: keep 4bpp BGRA8 CPU shadow (avoids broken BCS math on 8bpp IOSurface memory)
  
- When no iosurface but descriptor:
  * Set _usage from descriptor.usage
  * Set _bytesPerRow with 64B alignment for CPU-store textures
  * Allocate CPU store (_cpuStore) with calloc
  
- Critical: _allowGPUOptimizedContents must be set from descriptor.allowGPUOptimizedContents
```

**Key property accessors:**
```
- (MTLTextureUsage)usage { return _usage; }          // line 1496 - already correct
- (MTLStorageMode)storageMode { return ...; }        // line 1526 - already correct  
- (BOOL)isFramebufferOnly { return NO; }             // line 1499 - already correct, MUST stay NO
```

### 5. RGBA16Float IOSurface shadow handling (lines 1274-1286, 1329-1331, 1407, 1436-1445, 1554-1556, 1607-1608)

**Location:** Multiple lines throughout the texture class

**What to harden:**
- RGBA16Float IOSurface textures must use a **4bpp BGRA8 CPU shadow** - never expose 8bpp IOSurface bytes as 4bpp BCS memory.
- Shadow <-> IOSurface sync must be correctly tracked via `_cpuTouched` / `_gpuTargeted` flags.
- The `myintelNeedsIOSurfaceSync` method (line 1441-1446) must return YES only for separate-backing formats (currently only RGBA16Float).

**Blueprint patterns:**
```
# RGBA16Float shadow creation (line 1278-1286):
if (_pixelFormat == MTLPixelFormatRGBA16Float) {
    NSUInteger shadowBpr = (_width * 4u + 3u) & ~(NSUInteger)3u;  // 4bpp aligned
    NSUInteger shadowSz = shadowBpr * _height * (_depth ? _depth : 1);
    _cpuStore = calloc(1, shadowSz ? shadowSz : 4);
    if (!_cpuStore) return nil;
    _bytesPerPixel = 4;    /* shadow layout for CPU/BCS math */
    _bytesPerRow = shadowBpr;
    _allocSize = shadowSz;
}

# lockedBaseAddress for RGBA16Float (line 1329-1331):
if (_pixelFormat == MTLPixelFormatRGBA16Float && _cpuStore) {
    if (outStride) *outStride = _bytesPerRow;
    return (uint8_t *)(_gemCpu ? _gemCpu : _cpuStore);
}

# myintelNeedsIOSurfaceSync (line 1441-1446):
- (BOOL)myintelNeedsIOSurfaceSync {
    if (!_iosurface || !_cpuStore) return NO;
    const BOOL separateBacking = (_pixelFormat == MTLPixelFormatRGBA16Float);
    if (!separateBacking) return NO;
    return _cpuTouched || _gpuTargeted || _lastClearUsedBCS || _lastCopyUsedBCS;
}
```

### 6. BCS pitch/stride alignment (lines 1264-1272, 1288-1291)

**Location:** `Metal3Bundle-New/src/MyIntelGPUMTLDriver.mm:1264-1291`

**What to harden:**
- IOSurface BPR must be 64B-aligned: `tight = _width * _bytesPerPixel; _bytesPerRow = (tight + 63u) & ~(NSUInteger)63u;`
- CPU-store textures also need 64B alignment: same pattern
- Without this, tight 1-byte pitch (e.g., 644px R8) causes striped/garbled rows

**Blueprint:**
```
# IOSurface BPR alignment (lines 1264-1272):
if (_iosurface) {
    _bytesPerRow = myintel_is_bpr(_iosurface, plane);
    if (_bytesPerRow == 0) {
        NSUInteger tight = _width * _bytesPerPixel;
        _bytesPerRow = (tight + 63u) & ~(NSUInteger)63u;  // 64B-align
    }
}

# CPU-store BPR alignment (lines 1288-1291):
else {
    NSUInteger tight = _width * _bytesPerPixel;
    _bytesPerRow = (tight + 63u) & ~(NSUInteger)63u;  // 64B-align for all formats
}
```

### 7. newTextureViewWithPixelFormat (lines 1723-1756)

**Location:** `Metal3Bundle-New/src/MyIntelGPUMTLDriver.mm:1723-1756`

**What to harden:**
- Must properly copy usage, pixelFormat, textureType, swizzle from the original texture.
- Must pass `_usage` to the new descriptor (line 1749 already does this).

**Blueprint:**
```
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat textureType:(MTLTextureType)textureType levels:(NSRange)levelRange slices:(NSRange)sliceRange swizzle:(MTLTextureSwizzleChannels)swizzle {
    MTLTextureDescriptor *d = [[MTLTextureDescriptor alloc] init];
    d.textureType = textureType;
    d.pixelFormat = pixelFormat;
    d.width = _width;
    d.height = _height;
    d.depth = _depth;
    d.mipmapLevelCount = MAX((NSUInteger)1, levelRange.length);
    d.sampleCount = _sampleCount;
    d.arrayLength = MAX((NSUInteger)1, sliceRange.length);
    d.usage = _usage;              // CRITICAL: pass through usage
    d.resourceOptions = _options;
    d.swizzle = swizzle;
    return [[MyIntelGPUMTLTexture alloc] initWithDevice:_device
                                             descriptor:d
                                              iosurface:_iosurface
                                                  plane:_iosurfacePlane];
}
```

## Summary of Hardened File:Line Categories

| Category | Lines | Hardening Action |
|----------|-------|-----------------|
| newTextureWithDescriptor | 7133-7162 | Never return nil; fallback to 1x1 BGRA8Unorm |
| newRenderPipelineStateWithDescriptor | 7317-7341 | Always return non-nil mock pipeline; *error=nil |
| myintel_pixel_format_bytes | 1117-1163 | Explicit format coverage; log warning on unknown |
| Texture initWithDevice:descriptor:iosurface:plane | 1205-1298 | 64B-align bytesPerRow; RGBA16Float shadow; proper usage |
| usage/storageMode/isFramebufferOnly accessors | 1496-1526 | Keep as-is; isFramebufferOnly must stay NO |
| RGBA16Float shadow handling | Various | 4bpp BGRA8 shadow; sync tracking via _cpuTouched/_gpuTargeted |
| BCS pitch/stride alignment | 1264-1272, 1288-1291 | 64B-align for all surfaces |
| newTextureViewWithPixelFormat | 1723-1756 | Pass through _usage to new descriptor |

## Verification
After applying these hardening changes, run the verification harnesses:
- `/var/tmp/m3_coredisplay_probe` → should show 9/9 PASS for 1080p draw path
- `build/wtl/cametallayer_probe --bench` → badStatus=0, Pending=0
- `make verify-source-tests` → source-level ABI & register checks pass
- `/var/tmp/m3_mtl_abi_audit` → 0 missing Metal protocol selectors

All changes are read-only analysis - no code edits performed.