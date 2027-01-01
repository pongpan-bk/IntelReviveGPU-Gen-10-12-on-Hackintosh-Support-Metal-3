// ============================================================================
// Device/DeviceLifecycle.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================

extern "C" void MyIntelInstallWSRenderLockIfNeeded(void);
extern "C" uint32_t MyIntelWSRenderLockHookedCount(void);

@implementation MyIntelGPUMTLDevice

+ (void)load {
    // Earliest ObjC retry after the WSRenderLock Mach-O constructor.  The
    // production gate inside this call limits GOT patching to WindowServer.
    MyIntelInstallWSRenderLockIfNeeded();

    // Runtime guard: ensure MTLDevice + MTLDeviceSPI conformance BEFORE MTLAddDevice asserts.
    // MTLIOAccelDevice/_MTLDevice do NOT declare <MTLDevice> (verified 13.7.7 class_conformsToProtocol=0).
    Protocol *mtlDeviceProto = objc_getProtocol("MTLDevice");
    Protocol *mtlDeviceSPIProto = objc_getProtocol("MTLDeviceSPI");
    Class cls = NSClassFromString(@"MyIntelGPUMTLDevice");
    if (mtlDeviceProto && cls && !class_conformsToProtocol(cls, mtlDeviceProto)) {
        class_addProtocol(cls, mtlDeviceProto);
    }
    if (mtlDeviceSPIProto && cls && !class_conformsToProtocol(cls, mtlDeviceSPIProto)) {
        class_addProtocol(cls, mtlDeviceSPIProto);
        NSLog(@"[MyIntelGPUMTLDevice] Added MTLDeviceSPI conformance at runtime");
    }
}

+ (id)createDevice {
    MyIntelInstallWSRenderLockIfNeeded();
    if (MyIntelGPUMTLDeviceShouldRejectProcess()) {
        NSString *proc = [[NSProcessInfo processInfo] processName];
        NSLog(@"[MyIntelGPUMTLDevice] createDevice: skipping in %@ (rejected process)", proc);
        return nil;
    }

    /* STEP 1: open MyIntelAccel as an 'XGDR' (0x58474452) client, with fallback
     * to legacy MyIntelAccelerator (type 5) only if MyIntelAccel is absent. */
    io_connect_t accelConn = 0;
    const char *matchedNode = "MyIntelAccel";
    io_service_t accelService = IOServiceGetMatchingService(kIOMainPortDefault,
        IOServiceMatching("MyIntelAccel"));
    if (accelService) {
        kern_return_t kr = IOServiceOpen(accelService, mach_task_self(),
                                         kMyIntelAccelXGDRClientType, &accelConn);
        IOObjectRelease(accelService);
        if (kr != KERN_SUCCESS || accelConn == 0) {
            NSLog(@"[MyIntelGPUMTLDevice] createDevice: IOServiceOpen(MyIntelAccel,'XGDR') kr=0x%x", kr);
            gMyIntelDeviceFailures++;
            return nil;
        }
    } else {
        matchedNode = "MyIntelAccelerator";
        accelService = IOServiceGetMatchingService(kIOMainPortDefault,
            IOServiceMatching("MyIntelAccelerator"));
        if (!accelService) {
            NSLog(@"[MyIntelGPUMTLDevice] createDevice: MyIntelAccel service not found");
            gMyIntelDeviceFailures++;
            return nil;
        }
        kern_return_t kr = IOServiceOpen(accelService, mach_task_self(),
                                         kMyIntelAccelMetalClientType, &accelConn);
        IOObjectRelease(accelService);
        if (kr != KERN_SUCCESS || accelConn == 0) {
            NSLog(@"[MyIntelGPUMTLDevice] createDevice: IOServiceOpen(MyIntelAccelerator,type5) kr=0x%x", kr);
            gMyIntelDeviceFailures++;
            return nil;
        }
    }

    /* STEP 2: M2C handshake (sel=9 + sel=2). Non-fatal on MyIntelAccel 'XGDR'
     * so MTLIGAccelDevice proceeds immediately through the lazy GEM pipe. */
    BOOL m2cOk = myintel_m2c_handshake(accelConn);
    if (!m2cOk) {
        NSLog(@"[MyIntelGPUMTLDevice] createDevice: %s M2C non-fatal, proceeding via lazy GEM", matchedNode);
    }

    /* STEP 3: instantiate MTLIGAccelDevice (or subclass receiver), keeping GEM
     * connection lazy (_connection = 0 until ensureGEMConnection()). */
    Class targetCls = self;
    if (targetCls == [MyIntelGPUMTLDevice class]) {
        Class subCls = NSClassFromString(@"MTLIGAccelDevice");
        if (subCls) targetCls = subCls;
    }
    MyIntelGPUMTLDevice *dev = [[targetCls alloc] initWithOpenedConnection:(io_connect_t)accelConn];
    if (!dev) {
        IOServiceClose(accelConn);
        gMyIntelDeviceFailures++;
        return nil;
    }
    gMyIntelDeviceFailures = 0; /* healthy device: close the breaker again */
    NSLog(@"[MyIntelGPUMTLDevice] createDevice: %@ ready via %s (m2c=%s, lazy GEM)",
          NSStringFromClass([dev class]), matchedNode, m2cOk ? "OK" : "lazy-only");
    return dev;
}

- (BOOL)ensureGEMConnection {
    if (_connection)
        return YES;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault,
        IOServiceMatching("MyIntelGPU"));
    if (!service) {
        fprintf(stderr, "[MyIntelGPUMTLDevice] ensureGEMConnection: MyIntelGPU service not found\n");
        return NO;
    }
    io_connect_t c = 0;
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &c);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS || c == 0) {
        fprintf(stderr, "[MyIntelGPUMTLDevice] ensureGEMConnection: IOServiceOpen kr=0x%x\n", kr);
        return NO;
    }
    _connection = c;
    return YES;
}

- (instancetype)init {
    /* Every entry point must pass the process gate: Metal may instantiate the
     * plugin class directly, without going through +createDevice. */
    if (MyIntelGPUMTLDeviceShouldRejectProcess()) {
        NSLog(@"[MyIntelGPUMTLDevice] init: skipping in %@ (rejected process)",
              [[NSProcessInfo processInfo] processName]);
        return nil;
    }
    return [self initWithOpenedConnection:0];
}

- (instancetype)initWithAcceleratorPort:(io_service_t)accelService options:(id)options {
    /* Defensive entry point: some Metal versions open the accelerator with an
     * options dictionary. Same gate, options are ignored. */
    (void)options;
    return [self initWithAcceleratorPort:accelService];
}

/* _MTLDevice->_limits is a 64-field C struct (field order taken from the live
 * ivar encoding) and every Metal object validation reads it: with all fields 0,
 * `-[MTLTextureDescriptorInternal validateWithDevice:]` aborts on
 * "width (128) greater than the maximum allowed size of 0". All fields are
 * 32-bit except the trailing 64-bit maxBufferLength, so a field is just
 * index*4 from the struct base. */
static void myintel_limit_u32(void *base, unsigned idx, uint32_t v) {
    ((uint32_t *)base)[idx] = v;
}

- (void)myintelConfigureLimits {
    Ivar iv = class_getInstanceVariable(objc_getClass("_MTLDevice"), "_limits");
    if (!iv)
        return;
    void *lim = (uint8_t *)(__bridge void *)self + ivar_getOffset(iv);

    myintel_limit_u32(lim, 0, 64);      /* maxFramebufferStorageBits */
    myintel_limit_u32(lim, 1, 64);      /* linearTextureArrayAlignmentBytes */
    myintel_limit_u32(lim, 2, 64);      /* linearTextureArrayAlignmentSlice */
    myintel_limit_u32(lim, 8, 8);       /* maxColorAttachments */
    myintel_limit_u32(lim, 9, 31);      /* maxVertexAttributes */
    myintel_limit_u32(lim, 10, 31);     /* maxVertexBuffers */
    myintel_limit_u32(lim, 11, 31);     /* maxVertexTextures */
    myintel_limit_u32(lim, 12, 16);     /* maxVertexSamplers */
    myintel_limit_u32(lim, 13, 4096);   /* maxVertexInlineDataSize */
    myintel_limit_u32(lim, 16, 31);     /* maxFragmentTextures */
    myintel_limit_u32(lim, 17, 16);     /* maxFragmentSamplers */
    myintel_limit_u32(lim, 19, 31);     /* maxComputeBuffers */
    myintel_limit_u32(lim, 20, 31);     /* maxComputeTextures */
    myintel_limit_u32(lim, 21, 16);     /* maxComputeSamplers */
    myintel_limit_u32(lim, 24, 1024);   /* maxTotalComputeThreadsPerThreadgroup */
    myintel_limit_u32(lim, 25, 32768);  /* maxComputeThreadgroupMemory */
    myintel_limit_u32(lim, 26, 0x3F800000); /* maxLineWidth = 1.0f */
    myintel_limit_u32(lim, 27, 0x43FF0000); /* maxPointSize = 511.0f */
    myintel_limit_u32(lim, 30, 64);     /* minConstantBufferAlignmentBytes */
    myintel_limit_u32(lim, 31, 4096);   /* minBufferNoCopyAlignmentBytes */
    myintel_limit_u32(lim, 32, 16384);  /* maxTextureWidth1D */
    myintel_limit_u32(lim, 33, 16384);  /* maxTextureWidth2D */
    myintel_limit_u32(lim, 34, 16384);  /* maxTextureHeight2D */
    myintel_limit_u32(lim, 35, 2048);   /* maxTextureWidth3D */
    myintel_limit_u32(lim, 36, 2048);   /* maxTextureHeight3D */
    myintel_limit_u32(lim, 37, 2048);   /* maxTextureDepth3D */
    myintel_limit_u32(lim, 38, 16384);  /* maxTextureDimensionCube */
    myintel_limit_u32(lim, 39, 2048);   /* maxTextureLayers */
    myintel_limit_u32(lim, 40, 64);     /* linearTextureAlignmentBytes */
    myintel_limit_u32(lim, 41, 4096);   /* iosurfaceTextureAlignmentBytes */
    myintel_limit_u32(lim, 42, 4096);   /* iosurfaceReadOnlyTextureAlignmentBytes */
    myintel_limit_u32(lim, 43, 64);     /* deviceLinearTextureAlignmentBytes */
    myintel_limit_u32(lim, 44, 64);     /* deviceLinearReadOnlyTextureAlignmentBytes */
    myintel_limit_u32(lim, 45, 64);     /* maxFunctionConstantIndices */
    myintel_limit_u32(lim, 46, 16);     /* maxComputeThreadgroupMemoryAlignmentBytes */
    myintel_limit_u32(lim, 53, 8);      /* maxFenceInstances */
    myintel_limit_u32(lim, 54, 16);     /* maxViewportCount */
    myintel_limit_u32(lim, 58, 65536);  /* maxTextureBufferWidth */
    myintel_limit_u32(lim, 63, 31);     /* maxConstantBufferArguments */
    *(uint64_t *)((uint8_t *)lim + 64 * 4) = (1ull << 30); /* maxBufferLength */
}

/* _MTLDevice -dealloc releases these dispatch objects (verified with lldb:
 * `dispatch_release` at +72 of -[_MTLDevice dealloc]). A NULL slot poisons that
 * path, so every inherited slot gets a real object when it is NULL. */
- (void)myintelFillDispatchState {
    Class mtl = objc_getClass("_MTLDevice");
    Class io = objc_getClass("MTLIOAccelDevice");
    struct { Class c; const char *nm; } slots[] = {
        { mtl, "_serialQueue" },
        { mtl, "_pipelineSerializationQueue" },
        { mtl, "_concurrentQueue" },
        { io, "_device_dispatch_queue" },
        { io, "_device_pool_cleanup_queue" },
    };
    for (unsigned i = 0; i < sizeof(slots) / sizeof(slots[0]); i++) {
        if (!slots[i].c)
            continue;
        Ivar iv = class_getInstanceVariable(slots[i].c, slots[i].nm);
        if (!iv)
            continue;
        id __strong *slot =
            (id __strong *)(void *)((uint8_t *)(__bridge void *)self + ivar_getOffset(iv));
        if (*slot != nil)
            continue; /* never release a pre-existing value */
        dispatch_queue_t q = dispatch_queue_create("com.pongpan-bk.myintel.mtldev",
                                                   DISPATCH_QUEUE_SERIAL);
        *slot = (NSObject *)q; /* ARC store: retains for the ivar, releases the (nil) old value */
        if (myintel_mtl_verbose())
            NSLog(@"[MyIntelGPUMTLDevice] filled NULL %s with a real queue", slots[i].nm);
    }

    /* -[MTLIOAccelDevice dealloc] dispatch_sync()s on _device_pool_cleanup_queue
     * and that block does dispatch_resume/_activate/_release on
     * _device_pool_cleanup_source. Filling the queue but not the source turned
     * teardown into dispatch_resume(NULL) -> EXC_BAD_ACCESS (proven with lldb:
     * crash at dispatch_resume+9 from __27-[MTLIOAccelDevice dealloc]_block_invoke).
     * A timer source with no event handler never fires, but it is a valid object
     * for the resume/activate/release sequence Metal performs. */
    if (io) {
        Ivar qv = class_getInstanceVariable(io, "_device_pool_cleanup_queue");
        Ivar sv = class_getInstanceVariable(io, "_device_pool_cleanup_source");
        if (qv && sv) {
            dispatch_queue_t q = *(dispatch_queue_t __strong *)(void *)(
                (uint8_t *)(__bridge void *)self + ivar_getOffset(qv));
            /* Store as raw pointer: Metal's -[MTLIOAccelDevice dealloc] owns the
             * resume/activate/release sequence for this source. An ARC strong store
             * would also release it during ARC ivar teardown; if it is still
             * suspended at that point libdispatch aborts (and a double-release is
             * also fatal). Transfer +1 from dispatch_source_create to the ivar. */
            void **srcSlot = (void **)((uint8_t *)(__bridge void *)self + ivar_getOffset(sv));
            if (q && *srcSlot == NULL) {
                dispatch_source_t s = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
                if (s) {
                    dispatch_source_set_timer(s, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
                    *srcSlot = (__bridge_retained void *)s; /* hand +1 ownership to Metal dealloc */
                    if (myintel_mtl_verbose())
                        NSLog(@"[MyIntelGPUMTLDevice] filled NULL _device_pool_cleanup_source");
                }
            }
        }
    }
}

/* _purgeDevice (MTLIOAccelDevice) calls MTLIOAccelCommandBufferStoragePoolPurge
 * on _commandBufferStoragePool unconditionally (NULL -> crash) then purges
 * _storageCreateParams pools. Our device is [super init]-only so these are
 * NULL. Guard on the pool sentinel; forward only when fully initialized.
 * IMPORTANT: use class_getSuperclass([MyIntelGPUMTLDevice class]) -- NEVER
 * [self class], because at runtime self is MTLIGAccelDevice subclass and that
 * would recurse forever. */
- (void)_purgeDevice {
    Class io = objc_getClass("MTLIOAccelDevice");
    Ivar iv = io ? class_getInstanceVariable(io, "_commandBufferStoragePool") : NULL;
    void *pool = iv ? *(void **)((uint8_t *)(__bridge void *)self + ivar_getOffset(iv)) : NULL;
    if (!io || !iv || !pool) {
        return;
    }
    struct objc_super sup;
    sup.receiver = self;
    sup.super_class = class_getSuperclass([MyIntelGPUMTLDevice class]);
    ((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, _cmd);
}

/* updateResourcePoolPurgeability (MTLIOAccelDevice, v16@0:8) iterates
 * hwResourcePools via _storageCreateParams and may dispatch_suspend a NULL
 * _device_pool_cleanup_source on our [super init]-only device. Same sentinel
 * as _purgeDevice: skip when the IOAccel storage pool was never created. */
