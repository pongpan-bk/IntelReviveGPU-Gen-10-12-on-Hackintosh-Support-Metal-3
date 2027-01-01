// ============================================================================
// Device/IGAccelDevice.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// MODULE: MTLIGAccelDevice / MyIntelGPUMTLDevice capability core: registryID,
//         maxTextureSize=16384, Metal 3 feature/limit/SPI answers, sample-count
//         and family support, queue/resource factory entry points. Lifecycle
//         (+createDevice/init/dealloc) is DeviceLifecycle.mm; the principal
//         MTLIGAccelDevice subclass + +load is MTLIGAccelDevice.mm; concrete
//         newBuffer/newTexture/newLibrary/pipeline factories are DeviceFactory.mm.
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
- (void)updateResourcePoolPurgeability {
    Class io = objc_getClass("MTLIOAccelDevice");
    Ivar piv = io ? class_getInstanceVariable(io, "_commandBufferStoragePool") : NULL;
    void *pool = piv ? *(void **)((uint8_t *)(__bridge void *)self + ivar_getOffset(piv)) : NULL;
    if (!io || !piv || !pool) {
        return;
    }
    Ivar srcIv = class_getInstanceVariable(io, "_device_pool_cleanup_source");
    void *src = srcIv ? *(void **)((uint8_t *)(__bridge void *)self + ivar_getOffset(srcIv)) : NULL;
    if (!src) {
        return;
    }
    struct objc_super sup;
    sup.receiver = self;
    sup.super_class = class_getSuperclass([MyIntelGPUMTLDevice class]);
    ((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, _cmd);
}

/* Refuse BEFORE allocating memory: a rejected process then owns no object, so
 * no -init and no -dealloc can run on half-initialized state. */
+ (id)allocWithZone:(NSZone *)zone {
    MyIntelInstallWSRenderLockIfNeeded();
    if (MyIntelGPUMTLDeviceShouldRejectProcess()) {
        NSLog(@"[MyIntelGPUMTLDevice] allocWithZone: refusing in %@ (rejected process)",
              [[NSProcessInfo processInfo] processName]);
        return nil;
    }
    return [super allocWithZone:zone];
}

- (instancetype)initWithAcceleratorPort:(io_service_t)accelService {
    MyIntelInstallWSRenderLockIfNeeded();
    /* NOTE (measured 2026-12-23): calling the Apple designated initializer first
     * makes MTLCopyAllDevices return 0 even when it succeeds -- the THIN_BRIDGE
     * accelerator is not an Apple IOAccelerator, so the IOAccel service open
     * fails (0xe00002c7) and leaves the global Metal context half registered.
     * The plain initializer is the one that works on this stack. */
    self = [super init];
    if (!self)
        return nil;

    [self myintelFillDispatchState];
    [self myintelConfigureLimits];

    if (MyIntelGPUMTLDeviceShouldRejectProcess()) {
        /* Safe to refuse: the superclass state is coherent, so the release the
         * caller does after a nil return cannot hit dispatch_release(NULL). */
        NSLog(@"[MyIntelGPUMTLDevice] initWithAcceleratorPort: skipping in %@ (rejected process)",
              [[NSProcessInfo processInfo] processName]);
        return nil;
    }

    io_connect_t conn = 0;
    if (accelService != 0) {
        kern_return_t kr = IOServiceOpen(accelService, mach_task_self(),
                                         kMyIntelAccelXGDRClientType, &conn);
        if (kr != KERN_SUCCESS)
            conn = 0;
    }
    _accelConnection = conn;
    _connection = 0; /* GEM connection stays lazy */
    _gemAllocCount = 0;
    return self;
}

- (instancetype)initWithOpenedConnection:(io_connect_t)accelService {
    MyIntelInstallWSRenderLockIfNeeded();
    if (MyIntelGPUMTLDeviceShouldRejectProcess()) {
        NSString *proc = [[NSProcessInfo processInfo] processName];
        NSLog(@"[MyIntelGPUMTLDevice] initWithAcceleratorPort: skipping in %@", proc);
        return nil;
    }

    self = [super init];
    if (!self) return nil;

    [self myintelFillDispatchState];
    [self myintelConfigureLimits];

    /* Store the accelerator connection passed from createDevice. It is the
     * io_connect_t (port) obtained from IOServiceOpen(MyIntelAccelerator, type5),
     * used for the M2C handshake. The device owns it and closes it exactly once
     * in -dealloc. */
    _accelConnection = (io_connect_t)(uintptr_t)accelService;

    /* The GEM connection (_connection) is opened lazily by ensureGEMConnection()
     * on the first buffer/command — not here, so we don't hold two open ports
     * for a device that may never issue a GEM command. */
    _connection = 0;
    _gemAllocCount = 0;

    NSLog(@"[MyIntelGPUMTLDevice] init: accelConnection=%u gemConnection=0 (lazy)",
          (unsigned)_accelConnection);
    return self;
}

// Port cleanup: release both Mach connections acquired in -initWithAcceleratorPort:
// (_connection = GEM user client, _accelConnection = accelerator type-5 client)
// so Metal's device teardown does not leak io_connect_t.
- (void)dealloc {
    if (_connection) {
        /* Static narrow-fill scratch belongs to this GEM connection: drop it
         * before closing so a later device on a fresh connection never reuses
         * stale pointers/handles from a closed connection. */
        if (sNarrowScratchConn == _connection) {
            sNarrowScratch = nil;
            sNarrowScratchLen = 0;
            sNarrowScratchConn = 0;
            sNarrowScratchColor = 0;
            sNarrowScratchHasColor = NO;
            sNarrowScratchFilled = 0;
        }
        if (_gemSlabPool) {
            MyIntelGemSlabPool *pool = (MyIntelGemSlabPool *)_gemSlabPool;
            pthread_mutex_destroy(&pool->lock);
            free(pool);
            _gemSlabPool = NULL;
        }
        /* IOServiceClose tears down all IOConnectMapMemory mappings owned by
         * this connection in IOKit (slabs, dedicated GEMs and sel-27 maps). */
        IOServiceClose(_connection);
        _connection = 0;
    }
    if (_accelConnection) {
        IOServiceClose(_accelConnection);
        _accelConnection = 0;
    }
}

- (NSString *)name {
    return @"Intel Iris Xe 80EU";
}

/* VFX material registry keys on MTLCopyDeviceForRegistryID([device registryID])
 * (VFX +0x146608: registryID -> MTLCopyDeviceForRegistryID -> weakToStrong map key).
 * A fake registryID makes MTLCopyDeviceForRegistryID return nil -> nil map key ->
 * stale/freed VFXMaterial entry -> objc_msgSend(incrementUsageCount) SIGSEGV at
 * isa+0x18. Return the real MyIntelAccelMTL IORegistry entry ID so Metal/VFX resolve
 * this device. */
- (uint64_t)registryID {
    static uint64_t cached = 0;
    if (cached)
        return cached;
    // Try to find the accelerator service via IOKit
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                    IOServiceMatching("MyIntelAccelMTL"));
    if (!svc)
        svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                          IOServiceMatching("MyIntelAccelerator"));
    if (svc) {
        IORegistryEntryGetRegistryEntryID(svc, &cached);
        IOObjectRelease(svc);
    }
    // Fallback: compose ID from pointer + stable magic if service not yet bound
    if (!cached && _accelConnection != 0)
        cached = ((uint64_t)_accelConnection << 32) | 0x4958454D554944ULL;
    if (!cached)
        cached = ((uint64_t)(uintptr_t)self ^ 0x4958454D554944ULL) | 1ULL;
    // Never return 0xffff — force a valid nonzero value
    if (cached == 0xFFFFFFFFFFFFFFFFULL)
        cached = 0xA7AC000100000001ULL;
    return cached;
}

- (NSString *)vendorName {
    return @"Intel";
}

- (BOOL)isLowPower {
    return YES;
}

- (NSString *)deviceName {
    return @"Intel Iris Xe 80EU";
}

- (BOOL)isHeadless {
    return NO;
}

- (BOOL)hasUnifiedMemory {
    return YES;
}

- (BOOL)supportsFamily:(MTLGPUFamily)family {
    // Metal queries the macOS families (Mac1/Mac2) and the family-agnostic
    // Common tiers while it sets up a device; answering NO for all of them made
    // it fall back to legacy feature paths that expect device state this
    // synthetic device does not have. Mac2 is the family that matches the
    // featureProfile reported below (MTLFeatureSet_macOS_GPUFamily1_v2), and
    // Common1-3 + Metal3 match argumentBuffersSupport == Tier2. Apple1/Apple2
    // are kept because earlier revisions advertised them and initLimits passed.
    switch (family) {
        case MTLGPUFamilyApple1:
        case MTLGPUFamilyApple2:
        case MTLGPUFamilyMac2:
        case MTLGPUFamilyCommon1:
        case MTLGPUFamilyCommon2:
        case MTLGPUFamilyCommon3:
        case MTLGPUFamilyMetal3:
            return YES;
        default:
            break;
    }
    // MTLGPUFamilyMac1 (raw 2001) is deprecated in favour of Mac2, but older
    // clients still probe it. Comparing the raw value avoids the deprecation
    // warning without dropping the answer.
    return (NSInteger)family == 2001;
}

// MTLLoader sliceIDForDevice: queries device.architecture (macOS 14+). Returning
// nil makes Metal's binary-archive loader assert (Spotlight/iconservicesagent/
// dock.extra SIGABRT). We do not support binary archives, but system frameworks
// (RenderBox) may still load prebuilt archives from URL; a valid-looking
// architecture object prevents the assert and lets Metal reject the slice cleanly.
- (id)architecture {
    static id arch = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        // Shim responds to -name/-revision; enough for MTLLoader sliceID checks.
        arch = [[MyIntelMTLArchShim alloc] init];
    });
    return arch;
}

- (BOOL)supportsBinaryArchives { return NO; }

- (nullable id)newBinaryArchiveWithDescriptor:(id)descriptor error:(NSError **)error {
    (void)descriptor;
    if (error) {
        *error = [NSError errorWithDomain:@"MyIntelGPU" code:1
                                 userInfo:@{NSLocalizedDescriptionKey: @"Binary archives not supported"}];
    }
    return nil;
}

#pragma mark - Metal SPI/limits contract (-[_MTLDevice initLimits])

// macOS 15 Metal calls exactly three selectors on the device from
// -[_MTLDevice initLimits] (called by MTLAddDevice): featureProfile,
// argumentBuffersSupport (8x) and maxBufferLength. The class must implement all
// three or the message send throws NSInvalidArgumentException
// (-[NSObject doesNotRecognizeSelector:]) and the process crashes (WindowServer,
// loginwindow, SecurityAgent at boot). Values are chosen so the limit tables in
// initLimits produce the same non-zero limits as a real macOS GPU.

- (NSUInteger)featureProfile {
    // SPI queried by -[_MTLDevice initLimits]; compared against the macOS
    // MTLFeatureSet values 10000/10001/10002 and the iOS tables {6,7,8,9}.
    // 10001 = MTLFeatureSet_macOS_GPUFamily1_v2 (macOS 10.12). Verified:
    // 10004 computes maxColorAttachments == 0 and trips the
    // "_limits.maxColorAttachments > 0" release assertion in initLimits;
    // 10001 does not.
    return 10001;
}

- (MTLArgumentBuffersTier)argumentBuffersSupport {
    // initLimits requires raw 0 (skip indirect-limits block) or raw 1
    // (full limits); any other value trips MTLReleaseAssertionFailure
    // ("_limits.maxIndirectBuffers/Textures/Samplers > 0"). Tier2 is what
    // real macOS GPUs report (public API since macOS 10.13).
    return MTLArgumentBuffersTier2;
}

- (NSUInteger)maxBufferLength {
    // Public MTLDevice property queried by -[_MTLDevice initLimits]; stored
    // verbatim into _limits.maxBufferLength. 1 GiB is comfortably below the
    // dynamic-VRAM budget of this iGPU (system_profiler: 4096 MB).
    return (NSUInteger)1024UL * 1024UL * 1024UL;
}

- (NSUInteger)maxTextureSize {
    // Gen12/Xe-LP (RPL-U A7AC) supports 16384x16384 2D render/sample surfaces.
    // Measured on 5.0.470: the MTLIOAccelDevice superclass returns 0 here because
    // the accelerator dictionary never publishes a texture limit. A zero value
    // made clients abort ("width 256 > maximum allowed size of 0", recorded
    // 2026-12-16) and is an invalid device contract for QuartzCore surface
    // setup. Never report 0 for real silicon; 16384 is the hardware truth.
    return (NSUInteger)16384;
}

#pragma mark - Public MTLDevice properties queried at startup

// Runtime introspection (2026-11-14): neither _MTLDevice nor MTLIOAccelDevice
// implements -maxThreadsPerThreadgroup, so the first Metal client that asks
// aborts with "-[MyIntelGPUMTLDevice maxThreadsPerThreadgroup]: unrecognized
// selector". The other three are inherited, but their values are read from the
// accelerator dictionary this synthetic device never populates, so pin them to
// Gen12/Xe constants instead.

- (MTLSize)maxThreadsPerThreadgroup {
    // Xe-LP maximum thread-group size per dimension.
    return MTLSizeMake(1024, 1024, 64);
}

- (uint64_t)recommendedMaxWorkingSetSize {
    // 1 GiB: conservative share of the 4096 MB dynamic-VRAM budget.
    return (uint64_t)1 << 30;
}

- (NSUInteger)currentAllocatedSize {
    return 0;
}

- (MTLDeviceLocation)location {
    return MTLDeviceLocationBuiltIn;
}


#pragma mark - unimplemented fast-fail stubs
// Measured 2026-11-14 on 5.0.327: newEvent works, but newCommandQueue blocks
// forever (superclass waits on the accelerator) and buffer/sampler/heap raise
// "unrecognized selector" while fence segfaults. Any Metal client -- including
// WindowServer -- would therefore hang or crash. Returning nil is the contract
// Metal clients are required to handle, so these fail fast and stay honest.

/* ── ABI completeness (M3 audit) ────────────────────────────────────────────
 * Every selector below is REQUIRED by MTLDevice / MTLDeviceSPI and was missing,
 * which means a real Metal client querying it would hit
 * -[NSObject doesNotRecognizeSelector:] and die. Values report what this
 * software-composed device honestly supports; where a client divides by the
 * result (alignment) we never return 0. */
- (NSUInteger)maxThreadgroupMemoryLength { return 32768; } /* 32 KB Gen12 SLM */
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format {
    (void)format;
    return 256; /* never 0: callers divide by this */
}
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format {
    (void)format;
    return 64; /* Gen12 cacheline / matches _limits.linearTextureAlignmentBytes; never 0 */
}
- (NSUInteger)minLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format {
    return [self minimumLinearTextureAlignmentForPixelFormat:format];
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length
                                          options:(MTLResourceOptions)options {
    (void)options;
    MTLSizeAndAlign r;
    r.size = (length + 4095u) & ~(NSUInteger)4095u; /* page rounded */
    r.align = 4096;                                /* never 0 */
    return r;
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)desc {
    NSUInteger w = 1, h = 1, d = 1, mips = 1, bpp = 4;
    if (desc) {
        if (desc.width) w = desc.width;
        if (desc.height) h = desc.height;
        if (desc.depth) d = desc.depth;
        if (desc.mipmapLevelCount) mips = desc.mipmapLevelCount;
        if (desc.pixelFormat) bpp = 4; /* RGBA8/BGRA8 class surfaces */
    }
    const NSUInteger bytes = w * h * d * bpp * mips;
    MTLSizeAndAlign r;
    r.size = (bytes + 4095u) & ~(NSUInteger)4095u;
    r.align = 4096;
    return r;
}
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
                             pixelFormat:(MTLPixelFormat)pixelFormat
                             sampleCount:(NSUInteger)sampleCount {
    (void)textureType; (void)pixelFormat; (void)sampleCount;
    return MTLSizeMake(64, 64, 1); /* non-zero: dense fallback tile */
}
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
                             pixelFormat:(MTLPixelFormat)pixelFormat
                             sampleCount:(NSUInteger)sampleCount
                         sparsePageSize:(MTLSparsePageSize)sparsePageSize {
    (void)textureType; (void)pixelFormat; (void)sampleCount; (void)sparsePageSize;
    return MTLSizeMake(64, 64, 1);
}
/* ── MTLDeviceSPI ── */
- (BOOL)supportsSampleCount:(NSUInteger)sampleCount { return sampleCount == 1; }
- (unsigned)singleFPConfig { return 0xE; } /* Denorm|InfNaN|SignedZero (no FastMath claim) */
- (unsigned)halfFPConfig { return 0xE; }
- (unsigned)doubleFPConfig { return 0; } /* no FP64 pipe on this path */
- (BOOL)metalAssertionsEnabled { return gMyIntelMetalAssertions; }
- (void)setMetalAssertionsEnabled:(BOOL)enabled { gMyIntelMetalAssertions = enabled; }
- (id)newIndirectCommandBufferWithDescriptor:(id)descriptor
                                   maxCount:(NSUInteger)maxCount
                                    options:(MTLResourceOptions)options {
    (void)descriptor; (void)maxCount; (void)options;
    return nil; /* contract-legal: clients handle a nil ICB */
}
- (id)newIndirectRenderCommandEncoderWithBuffer:(id)buffer { (void)buffer; return nil; }
- (id)newIndirectComputeCommandEncoderWithBuffer:(id)buffer { (void)buffer; return nil; }
- (id)newVisibleFunctionTableWithDescriptor:(id)descriptor { (void)descriptor; return nil; }

- (id<MTLCommandQueue>)newCommandQueue {
    CATRACE("newCommandQueue\n");
    if (myintel_mtl_verbose())
        fprintf(stderr, "[MyIntelGPUMTLDevice] newCommandQueue -> real queue (Gen12 BCS path)\n");
    return [[MyIntelGPUMTLCommandQueue alloc] initWithDevice:self];
}
- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count {
    MyIntelGPUMTLCommandQueue *q = [[MyIntelGPUMTLCommandQueue alloc] initWithDevice:self];
    q.maxCommandBufferCount = count;
    if (myintel_mtl_verbose())
        fprintf(stderr, "[MyIntelGPUMTLDevice] newCommandQueue(max=%lu) -> real queue (Gen12 BCS path)\n", (unsigned long)count);
    return q;
}
- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(MTLCommandQueueDescriptor *)descriptor {
    /* No descriptor fields change the software queue: same command buffer
     * pipeline, same BCS submission path. */
    (void)descriptor;
    if (myintel_mtl_verbose())
        fprintf(stderr, "[MyIntelGPUMTLDevice] newCommandQueueWithDescriptor -> real queue\n");
    return [[MyIntelGPUMTLCommandQueue alloc] initWithDevice:self];
}
