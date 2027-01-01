// ============================================================================
// Surface/Texture.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
@implementation MyIntelGPUMTLTexture {
    id<MTLDevice> _device;
    NSString *_label;
    MTLTextureType _textureType;
    MTLPixelFormat _pixelFormat;
    NSUInteger _width, _height, _depth, _mipmapLevelCount, _sampleCount, _arrayLength;
    MTLTextureUsage _usage;
    MTLResourceOptions _options;
    MTLTextureSwizzleChannels _swizzle;
    BOOL _allowGPUOptimizedContents;
    IOSurfaceRef _iosurface;
    NSUInteger _iosurfacePlane;
    uint32_t _iosurfaceID;      // IOSurfaceGetID(_iosurface), 0 when not IOSurface-backed
    void *_cpuStore;            // malloc'd when not IOSurface-backed
    void *_gemCpu;              // GEM-backed store (selector 0/1 + IOConnectMapMemory)
    uint64_t _gemHandle;        // kernel GEM handle, 0 = not GEM-backed
    uint64_t _gemGgtt;          // GGTT offset from MapGTT (already includes _gemSubOff)
    NSUInteger _gemSize;
    NSUInteger _gemSubOff;      // byte offset of _gemCpu within its slab GEM object (0 for IOSurface/dedicated)
    NSUInteger _bytesPerPixel;
    NSUInteger _bytesPerRow;    // level 0 of this texture's own store
    NSUInteger _allocSize;
    BOOL _lastClearUsedBCS;   // last -endEncoding clear went through the BCS
    BOOL _lastCopyUsedBCS;    // last blit copy went through the BCS (selector 25)
    BOOL _cpuTouched;        // CPU wrote this store since the last flush (arms pre-submit clflush)
    BOOL _gpuTargeted;       // encoder/GPU wrote this texture since last CPU readback/present
}

- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLTextureDescriptor *)descriptor
                     iosurface:(IOSurfaceRef)iosurface
                         plane:(NSUInteger)plane {
    self = [super init];
    if (!self) return nil;

    _device = device;
    _iosurface = iosurface ? (IOSurfaceRef)CFRetain(iosurface) : NULL;
    _iosurfacePlane = plane;
    _iosurfaceID = _iosurface ? myintel_is_id(_iosurface) : 0;
    if (_iosurface) myintel_is_use_count(_iosurface, +1);

    if (descriptor) {
        _textureType = descriptor.textureType;
        _pixelFormat = descriptor.pixelFormat;
        _width = MAX((NSUInteger)1, descriptor.width);
        _height = MAX((NSUInteger)1, descriptor.height);
        _depth = MAX((NSUInteger)1, descriptor.depth);
        _mipmapLevelCount = MAX((NSUInteger)1, descriptor.mipmapLevelCount);
        _sampleCount = MAX((NSUInteger)1, descriptor.sampleCount);
        _arrayLength = MAX((NSUInteger)1, descriptor.arrayLength);
        _usage = descriptor.usage;
        _options = descriptor.resourceOptions;
        _swizzle = descriptor.swizzle;
        _allowGPUOptimizedContents = descriptor.allowGPUOptimizedContents;
        /* IOSurface-backed textures must be Shared for CA/WindowServer contracts. */
        if (_iosurface) {
            _options = (_options & ~MTLResourceStorageModeMask) | MTLResourceStorageModeShared;
            uint32_t iosPf = myintel_is_pixel_format(_iosurface);
            if (iosPf == 0x52476841 /* 'RGhA' */)
                _pixelFormat = MTLPixelFormatRGBA16Float;
        }
    } else if (_iosurface) {
        // No descriptor: describe the IOSurface plane itself rather than
        // inventing a 1x1 texture the compositor would then draw into.
        _textureType = MTLTextureType2D;
        /* Derive pixel format from IOSurface when descriptor is absent.
         * 'RGhA' (RGBA16Float) is used by IconServices/Dock dynamic tiles. */
        uint32_t iosPf = myintel_is_pixel_format(_iosurface);
        if (iosPf == 0x52476841 /* 'RGhA' */) _pixelFormat = MTLPixelFormatRGBA16Float;
        else if (iosPf == 0x42475241 /* 'BGRA' */) _pixelFormat = MTLPixelFormatBGRA8Unorm;
        else if (iosPf == 0x52474241 /* 'RGBA' */) _pixelFormat = MTLPixelFormatRGBA8Unorm;
        else _pixelFormat = MTLPixelFormatBGRA8Unorm;
        _width = MAX((NSUInteger)1, (NSUInteger)myintel_is_width(_iosurface, plane));
        _height = MAX((NSUInteger)1, (NSUInteger)myintel_is_height(_iosurface, plane));
        _depth = 1;
        _mipmapLevelCount = 1;
        _sampleCount = 1;
        _arrayLength = 1;
        _usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        _options = MTLResourceStorageModeShared;
        _swizzle = MTLTextureSwizzleChannelsDefault;
        _allowGPUOptimizedContents = YES;
    } else {
        return nil; // no descriptor and no IOSurface: nothing to describe
    }

    _bytesPerPixel = myintel_pixel_format_bytes(_pixelFormat);

    if (_iosurface) {
        _bytesPerRow = myintel_is_bpr(_iosurface, plane);
        if (_bytesPerRow == 0) {
            /* When IOSurface BPR is unavailable, use 64B-aligned pitch for all formats.
             * Gen12 linear render/sampled surfaces and BCS copies need a stable aligned
             * row stride; a tight 1-byte pitch (e.g. 644px R8) causes striped/garbled rows. */
            NSUInteger tight = _width * _bytesPerPixel;
            _bytesPerRow = (tight + 63u) & ~(NSUInteger)63u;
        }
        _allocSize = _bytesPerRow * _height * _depth;
        /* RGBA16Float IOSurface (Dock/IconServices): keep a 4bpp BGRA8 CPU shadow.
         * Renders/clears operate on the shadow using the existing 4bpp paths; we
         * sync shadow -> IOSurface as IEEE half-float RGBA on endEncoding/present.
         * This avoids broken 4bpp BCS math on 8bpp IOSurface memory. */
        if (_pixelFormat == MTLPixelFormatRGBA16Float) {
            NSUInteger shadowBpr = (_width * 4u + 3u) & ~(NSUInteger)3u;
            NSUInteger shadowSz = shadowBpr * _height * (_depth ? _depth : 1);
            _cpuStore = calloc(1, shadowSz ? shadowSz : 4);
            if (!_cpuStore) return nil;
            _bytesPerPixel = 4; /* shadow layout for CPU/BCS math */
            _bytesPerRow = shadowBpr;
            _allocSize = shadowSz;
        }
    } else {
        NSUInteger tight = _width * _bytesPerPixel;
        /* Use 64B-aligned pitch for CPU-store textures too. GPU 3D/BCS paths treat
         * rowBytes as RENDER_SURFACE_STATE pitch; tight 8-bit pitch causes striping. */
        _bytesPerRow = (tight + 63u) & ~(NSUInteger)63u;
        NSUInteger images = _depth * _arrayLength * _mipmapLevelCount;
        _allocSize = _bytesPerRow * _height * MAX((NSUInteger)1, images);
        _cpuStore = calloc(1, _allocSize ? _allocSize : 4);
        if (!_cpuStore) return nil;
    }
    return self;
}

- (void)dealloc {
    if (_cpuStore) { free(_cpuStore); _cpuStore = NULL; }
    if (_iosurface) {
        myintel_is_use_count(_iosurface, -1);
        CFRelease(_iosurface);
        _iosurface = NULL;
    }
}

// Lock (when IOSurface-backed) and hand out the base address + row stride.
- (uint8_t *)lockedBaseAddress:(BOOL)forWrite stride:(NSUInteger *)outStride {
    if (forWrite) _cpuTouched = YES;   /* only a CPU write arms the pre-submit flush */
    if (_iosurface) {
        /* RGBA16Float IOSurface uses a 4bpp BGRA8 shadow for all CPU/BCS math.
         * Sync converts shadow -> IOSurface half-float; never expose 8bpp IOSurface
         * bytes as a 4bpp shadow. When GEM backing exists, BCS/GPU writes land in
         * _gemCpu so readers must see _gemCpu, not stale _cpuStore. */
        if (_pixelFormat == MTLPixelFormatRGBA16Float && _cpuStore) {
            if (outStride) *outStride = _bytesPerRow;
            return (uint8_t *)(_gemCpu ? _gemCpu : _cpuStore);
        }
        if (myintel_is_lock(_iosurface, forWrite ? 0 : kIOSurfaceLockReadOnly) != 0) return NULL;
        if (outStride) *outStride = _bytesPerRow;
        return (uint8_t *)myintel_is_base(_iosurface, _iosurfacePlane);
    }
    if (outStride) *outStride = _bytesPerRow;
    /* A GEM-backed store is the same DRAM the BCS writes; the CPU mapping is
     * the one IOConnectMapMemory handed out for this texture's GEM slot. */
    return (uint8_t *)(_gemCpu ? _gemCpu : _cpuStore);
}

/* Lazily turn this texture's CPU store into a GEM-backed store so the BCS can
 * write it (selector 26 needs a kernel GEM handle). IOSurface-backed textures
 * are excluded: their memory belongs to the surface owner, not to a GEM object
 * this client allocated. Returns YES when a GEM handle is available. */
- (BOOL)myintelEnsureGemBacking {
    if (_gemHandle) return YES;
    /* RGBA16Float IOSurface shadow needs GEM backing for 4bpp BCS path. */
    const BOOL shadow16 = (_iosurface && _pixelFormat == MTLPixelFormatRGBA16Float && _cpuStore);
    if ((_iosurface && !shadow16) || _allocSize == 0) return NO;
    MyIntelGPUMTLDevice *dev = (MyIntelGPUMTLDevice *)_device;
    uint64_t handle = 0, ggtt = 0, subOff = 0;
    void *cpu = NULL;
    if (_allocSize > (NSUIntegerMax - 4095u)) return NO;
    NSUInteger alignedAlloc = (_allocSize + 4095u) & ~(NSUInteger)4095u;
    if (![dev allocateGemLength:alignedAlloc handle:&handle ggtt:&ggtt cpu:&cpu subOffset:&subOff]) return NO;
    if (cpu) {
        /* Zero-init fresh GEM sub-allocation to avoid stale slab bytes. */
        memset(cpu, 0, alignedAlloc);
        if (_cpuStore && _allocSize) memcpy(cpu, _cpuStore, _allocSize);
        myintel_clflush_range(cpu, alignedAlloc);
    }
    _gemHandle = handle;
    _gemGgtt = ggtt;
    _gemCpu = cpu;
    _gemSize = alignedAlloc;
    _gemSubOff = (NSUInteger)subOff;
    if (myintel_mtl_verbose())
        fprintf(stderr, "[MyIntelGPUMTLTexture] GEM-backed clear store handle=0x%llx ggtt=0x%llx size=%lu subOff=0x%llx\n",
                handle, ggtt, (unsigned long)_gemSize, (unsigned long long)subOff);
    return YES;
}
- (uint64_t)myintelGemHandle { return _gemHandle; }
/* Offset to pass to kernel selectors relative to GEM base: sel-27 IOSurface
 * handles wrap their own external GGTT range (no slab offset), whereas slab-backed
 * GEM handles (including the RGBA16Float 4bpp shadow) live at _gemSubOff. */
- (uint64_t)myintelBcsSubOffset {
    return (_iosurfaceID && !(_pixelFormat == MTLPixelFormatRGBA16Float && _cpuStore)) ? 0 : (uint64_t)_gemSubOff;
}
- (uint64_t)myintelGemGgtt { return _gemGgtt; }
- (NSUInteger)myintelRowPitch { return _bytesPerRow; }
- (uint32_t)myintelIOSurfaceID { return _iosurfaceID; }
- (NSUInteger)myintelAllocSize { return _allocSize; }
- (BOOL)myintelResolveBcsHandle:(uint64_t *)outHandle
                       surfSize:(NSUInteger *)outSize
                     pageOffset:(uint32_t *)outPageOff
                        cpuBase:(uint8_t **)outCpuBase {
    return [self myintelResolveBcsHandle:outHandle surfSize:outSize pageOffset:outPageOff
                                cpuBase:outCpuBase ggtt:NULL];
}

/* Same resolve, plus the GGTT address the GPU must name in a surface state
 * (selector 27 out[1] for IOSurface-backed stores, _gemGgtt for GEM-backed
 * ones). The BCS path only needs the handle; the 3D path needs the address. */
- (BOOL)myintelResolveBcsHandle:(uint64_t *)outHandle
                       surfSize:(NSUInteger *)outSize
                     pageOffset:(uint32_t *)outPageOff
                        cpuBase:(uint8_t **)outCpuBase
                           ggtt:(uint64_t *)outGgtt {
    MyIntelGPUMTLDevice *dev = (MyIntelGPUMTLDevice *)_device;
    io_connect_t conn = dev ? [dev gemConnectionForCommands] : 0;
    if (outGgtt) *outGgtt = 0;
    if (!conn) return NO;
    /* RGBA16Float IOSurface shadow is a 4bpp CPU store (not IOSurface bytes).
     * Do not map the 8bpp IOSurface as 4bpp BCS memory; fall through to GEM/CPU. */
    if (_iosurfaceID && !(_pixelFormat == MTLPixelFormatRGBA16Float && _cpuStore)) {
        uint8_t *rawBase = [self lockedBaseAddress:NO stride:NULL];
        [self unlockBaseAddress];
        if (!rawBase) return NO;
        uint64_t h = 0; NSUInteger sz = 0; uint32_t po = 0;
        if (!myintel_surf_cache_lookup_or_map(conn, _iosurfaceID, rawBase, _allocSize, _bytesPerRow,
                                              _iosurface,
                                             &h, &sz, &po, outGgtt))
            return NO;
        *outHandle = h; *outSize = sz; *outPageOff = po; *outCpuBase = rawBase;
        return YES;
    }
    if (![self myintelEnsureGemBacking] || !_gemCpu) return NO;
    *outHandle = _gemHandle;
    *outSize = _gemSize;
    *outPageOff = 0;
    *outCpuBase = (uint8_t *)_gemCpu;
    if (outGgtt) *outGgtt = _gemGgtt;
    return YES;
}
- (BOOL)myintelLastClearUsedBCS { return _lastClearUsedBCS; }
- (BOOL)myintelLastCopyUsedBCS { return _lastCopyUsedBCS; }
- (BOOL)myintelCPUTouched { return _cpuTouched; }
- (void)myintelSetCPUTouched:(BOOL)v { _cpuTouched = v; }
- (BOOL)myintelGPUTargeted { return _gpuTargeted; }
- (void)myintelSetGPUTargeted:(BOOL)v { _gpuTargeted = v; }
- (void)myintelSetLastCopyUsedBCS:(BOOL)v { _lastCopyUsedBCS = v; }
- (void)myintelSetLastClearUsedBCS:(BOOL)v { _lastClearUsedBCS = v; }
/* Dirty-tracked IOSurface sync:
 * - Separate backing buffer (shadow) != IOSurface memory => must sync before present.
 *   (Currently RGBA16Float 'RGhA' uses a 4bpp BGRA8 shadow.)
 * - Direct IOSurface-backed formats (BGRA8/RGBX8 where lockedBaseAddress returns
 *   IOSurface base and BCS/CPU writes land in IOSurface pages) => no memcpy needed.
 * If BCS wrote directly to IOSurface last, keep zero-copy (no sync). If CPU/SW
 * render wrote a separate backing buffer, sync every affected format. */
- (BOOL)myintelNeedsIOSurfaceSync {
    if (!_iosurface || !_cpuStore) return NO;
    const BOOL separateBacking = (_pixelFormat == MTLPixelFormatRGBA16Float);
    if (!separateBacking) return NO;
    return _cpuTouched || _gpuTargeted || _lastClearUsedBCS || _lastCopyUsedBCS;
}

- (void)unlockBaseAddress {
    if (_iosurface) {
        if (_pixelFormat == MTLPixelFormatRGBA16Float && _cpuStore) return; /* shadow, no IOSurface lock */
        myintel_is_unlock(_iosurface);
    }
}

- (void)flushCPUCache {
    /* Coherency barrier for WB-mapped GEM/IOSurface memory on non-LLC Gen12.
     * clflushopt/clflush invalidates stale CPU cachelines (needed before CPU reads
     * GPU-written memory) and writes back dirty CPU lines (needed before GPU reads
     * CPU-written memory). Gate on cpuTouched||gpuTargeted to avoid full-surface
     * stalls on untouched resources (f43cd08 perf goal), but never skip when GPU
     * wrote (gpuTargeted) because readback/present would then see stale cachelines. */
    if (!_cpuTouched && !_gpuTargeted) return;
    NSUInteger stride = 0;
    uint8_t *base = [self lockedBaseAddress:NO stride:&stride];
    if (!base || !stride) { if (base) [self unlockBaseAddress]; return; }
    myintel_clflush_range(base, stride * (_height ? _height : 1) * (_depth ? _depth : 1));
    [self unlockBaseAddress];
    _cpuTouched = NO;
    _gpuTargeted = NO;
}

// Clamp a caller region to this texture's level-0 extent.
- (MTLRegion)clampedRegion:(MTLRegion)region {
    MTLRegion r = region;
    if (r.origin.x >= _width) r.origin.x = 0;
    if (r.origin.y >= _height) r.origin.y = 0;
    r.size.width = MIN(r.size.width, _width - r.origin.x);
    r.size.height = MIN(r.size.height, _height - r.origin.y);
    r.size.depth = MIN(MAX((NSUInteger)1, r.size.depth), _depth);
    return r;
}

#pragma mark MTLTexture / MTLResource / MTLAllocation conformance

