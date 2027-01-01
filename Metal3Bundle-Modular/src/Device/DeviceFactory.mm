// ============================================================================
// Device/DeviceFactory.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    /* Stage G1: never nil for any MTLResourceOptions. Length 0 rounds up to
     * one page. GEM is tried first (real GPU backing); when the kernel path
     * is unavailable/declined for this client (standard UID, no connection,
     * slot exhaustion) we transparently fall back to page-aligned CPU
     * memory — unified memory on Iris Xe, so `contents` stays writable and
     * MPS/RenderBox never dereference NULL. */
    const NSUInteger len = length ? length : 4096u;
    uint64_t handle = 0, ggtt = 0;
    void *va = NULL;
    /* MYINTEL_G1_CPU_ONLY=1 forces the CPU backing path (the standard-UID
     * fallback) so probes can exercise it on a root-capable machine. */
    static int g1CpuOnly = -1;
    if (g1CpuOnly < 0) g1CpuOnly = getenv("MYINTEL_G1_CPU_ONLY") ? 1 : 0;
    uint64_t subOff = 0;
    if (!g1CpuOnly && [self allocateGemLength:len handle:&handle ggtt:&ggtt cpu:&va subOffset:&subOff] && va) {
        if (myintel_mtl_verbose())
            fprintf(stderr,
                    "[MyIntelGPUMTLDevice] GEM-backed buffer length=%lu handle=0x%llx ggtt=0x%llx subOff=0x%llx\n",
                    (unsigned long)len, handle, ggtt, (unsigned long long)subOff);
        MyIntelGPUMTLBuffer *b = [[MyIntelGPUMTLBuffer alloc] initWithLength:len
                                                                    contents:va
                                                                  gpuAddress:ggtt
                                                                   gemHandle:handle
                                                                      device:self
                                                                     options:options];
        [b setGemSubOff:subOff];
        return b;
    }
    void *cpu = myintel_g1_page_alloc(len);
    if (myintel_mtl_verbose())
        fprintf(stderr,
                "[MyIntelGPUMTLDevice] CPU-backed fallback buffer length=%lu (GEM unavailable)\n",
                (unsigned long)len);
    if (!cpu) {
        /* Buffer init allocates its own page-aligned backing when contents
         * is NULL, so this still cannot return nil or a NULL-contents buf. */
        return [[MyIntelGPUMTLBuffer alloc] initWithLength:len
                                                  contents:NULL
                                                gpuAddress:0
                                                gemHandle:0
                                                   device:self
                                                  options:options];
    }
    return [[MyIntelGPUMTLBuffer alloc] initWithLength:len
                                              contents:cpu
                                            gpuAddress:0
                                            gemHandle:0
                                               device:self
                                              options:options
                                           deallocator:^(void *p, NSUInteger l) {
                                               (void)l;
                                               free(p);
                                           }];
}
- (id<MTLBuffer>)newBufferWithBytes:(const void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options {
    id<MTLBuffer> buf = [self newBufferWithLength:length options:options];
    if (buf && pointer && length && [buf contents]) {
        const NSUInteger n = MIN(length, [buf length]);
        memcpy([buf contents], pointer, n);
        if ([buf isKindOfClass:[MyIntelGPUMTLBuffer class]] &&
            [(MyIntelGPUMTLBuffer *)buf gemHandle] != 0)
            myintel_clflush_range([buf contents], n);
    }
    return buf;
}
- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options deallocator:(void (^)(void *, NSUInteger))deallocator {
    /* Stage G1: wrap the caller's pointer (zero-copy) when one is given and
     * run its deallocator on release; otherwise allocate page-aligned CPU
     * memory. Never nil, never NULL contents. */
    const NSUInteger len = length ? length : 4096u;
    if (pointer && length) {
        return [[MyIntelGPUMTLBuffer alloc] initWithLength:len
                                                  contents:pointer
                                                gpuAddress:0
                                                gemHandle:0
                                                   device:self
                                                  options:options
                                              deallocator:deallocator];
    }
    void *cpu = myintel_g1_page_alloc(len);
    void (^freeAndNotify)(void *, NSUInteger) = ^(void *p, NSUInteger l) {
        free(p);
        if (deallocator) deallocator(pointer, length);
        (void)l;
    };
    return [[MyIntelGPUMTLBuffer alloc] initWithLength:len
                                              contents:cpu
                                            gpuAddress:0
                                            gemHandle:0
                                               device:self
                                              options:options
                                           deallocator:cpu ? freeAndNotify : deallocator];
}
- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)descriptor {
    /* Stage G2: always return a valid non-nil MTLSamplerState (including when
     * descriptor is nil) so Metal/RenderBox/QuartzCore never see nil. */
    return [[MyIntelGPUSamplerState alloc] initWithDevice:self
                                               descriptor:descriptor];
}
- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor {
    (void)descriptor; return nil;
}
- (id<MTLFence>)newFence {
    if (myintel_mtl_verbose())
        fprintf(stderr, "[MyIntelGPUMTLDevice] newFence -> real fence (starts unsignaled)\n");
    return [[MyIntelGPUMTLFence alloc] initWithDevice:self];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor {
    // Non-nil by contract: a nil texture is what drove CoreDisplay/WindowServer
    // into MTLReleaseAssertionFailure -> abort().
    if (!descriptor) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                    width:1
                                                                                   height:1
                                                                                mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        descriptor = d;
    }
    return [[MyIntelGPUMTLTexture alloc] initWithDevice:self
                                            descriptor:descriptor
                                             iosurface:NULL
                                                 plane:0];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor iosurface:(IOSurfaceRef)iosurface plane:(NSUInteger)plane {
    if (!descriptor && !iosurface) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                    width:1
                                                                                   height:1
                                                                                mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        descriptor = d;
    }
    if (iosurface && plane >= (NSUInteger)IOSurfaceGetPlaneCount(iosurface) && IOSurfaceGetPlaneCount(iosurface) > 0) {
        return nil;
    }
    /* 6.1.0: always return an independent texture wrapper per call.
     * Never cache/reuse an MTLTexture object across calls/threads; CA/WS
     * may hold/release transient IOSurface textures concurrently. */
    return [[MyIntelGPUMTLTexture alloc] initWithDevice:self
                                            descriptor:descriptor
                                             iosurface:iosurface
                                                 plane:plane];
}
- (id<MTLLibrary>)newDefaultLibrary {
    CATRACE("newDefaultLibrary\n");
    fprintf(stderr, "[MyIntelGPUMTLDevice] newDefaultLibrary -> mock library\n");
    return [[MyIntelGPUMTLLibrary alloc] initWithDevice:self];
}
- (id<MTLLibrary>)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error {
    CATRACE("newDefaultLibraryWithBundle %s\n", bundle.bundlePath.UTF8String ?: "(nil)");
    if (error) *error = nil;
    return [[MyIntelGPUMTLLibrary alloc] initWithDevice:self];
}
- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options error:(NSError **)error {
    (void)source; (void)options;
    if (myintel_mtl_verbose())
        fprintf(stderr, "[MyIntelGPUMTLDevice] newLibraryWithSource -> mock library\n");
    if (error) *error = nil;
    return [[MyIntelGPUMTLLibrary alloc] initWithDevice:self];
}
- (void)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options completionHandler:(MTLNewLibraryCompletionHandler)completionHandler {
    (void)source; (void)options;
    id<MTLLibrary> lib = [[MyIntelGPUMTLLibrary alloc] initWithDevice:self];
    if (completionHandler) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ completionHandler(lib, nil); });
}
- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)error {
    CATRACE("newLibraryWithURL %s\n", url.path.UTF8String ?: "(nil)");
    if (!url || !url.isFileURL || !url.path.length) {
        if (error) {
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                         code:MTLLibraryErrorUnsupported
                                     userInfo:@{NSLocalizedDescriptionKey: @"invalid metallib file URL"}];
        }
        return nil;
    }
    return [self newLibraryWithFile:url.path error:error];
}
- (id<MTLLibrary>)newLibraryWithFile:(NSString *)filepath error:(NSError **)error {
    CATRACE("newLibraryWithFile %s\n", filepath.UTF8String ?: "(nil)");
    id<MTLLibrary> lib = [self newLibraryWithMTLBContentsOfFile:filepath error:error];
    if (lib)
        return lib;
    /* Apple metallibs are fat Mach-O containers that only carry Apple-GPU
     * slices (measured: QuartzCore/default.metallib = 160 MB, 19 slices, none
     * for Intel Gen12), so the MTLB parser rightly rejects them. Returning nil
     * makes CoreAnimation abort the whole process ("Metal failed to load
     * library" -> abort_with_payload in CA::OGL::new_metal_context). Answer
     * with an empty library instead: callers get mock functions and no-op
     * pipelines instead of a fatal abort. */
    NSLog(@"[MyIntelGPUMTLDevice] metallib not usable (%@) -> empty library",
          filepath.lastPathComponent);
    if (error)
        *error = nil;
    return [[MyIntelGPUMTLLibrary alloc] initWithDevice:self];
}
- (id<MTLLibrary>)newLibraryWithFile:(NSString *)filepath options:(MTLCompileOptions *)options error:(NSError **)error {
    (void)options;
    return [self newLibraryWithFile:filepath error:error];
}
- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error {
    if (!data) {
        if (error) {
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                         code:MTLLibraryErrorUnsupported
                                     userInfo:@{NSLocalizedDescriptionKey: @"metallib data is nil"}];
        }
        return nil;
    }
    id obj = (id)data;
    NSData *nsData = nil;
    Class ddClass = NSClassFromString(@"OS_dispatch_data");
    if (ddClass && [obj isKindOfClass:ddClass]) {
        const void *mapPtr = NULL;
        size_t mapSize = 0;
        dispatch_data_t mapped = dispatch_data_create_map(data, &mapPtr, &mapSize);
        if (mapped && mapPtr && mapSize > 0) {
            nsData = [NSData dataWithBytes:mapPtr length:mapSize];
        }
    } else if ([obj isKindOfClass:[NSData class]]) {
        nsData = (NSData *)obj;
    }
    id<MTLLibrary> lib = [self newLibraryWithMTLBData:nsData error:error];
    if (lib)
        return lib;
    /* Same story as newLibraryWithFile: an unparseable / Apple-GPU-only
     * metallib must not turn into a client abort. */
    NSLog(@"[MyIntelGPUMTLDevice] metallib data not usable (%lu bytes) -> empty library",
          (unsigned long)nsData.length);
    if (error)
        *error = nil;
    return [[MyIntelGPUMTLLibrary alloc] initWithDevice:self];
}
- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)descriptor {
    /* Stage G1: ALWAYS a valid state (nil descriptor included) — returning
     * nil here is what tripped RenderBox's depth_stencil_state
     * precondition and aborted desktop daemons. Also never nil for WebGL
     * standard depth/stencil state requests. */
    id<MTLDepthStencilState> st = [[MyIntelGPUDepthStencilState alloc] initWithDevice:self
                                                                             descriptor:descriptor];
    if (!st)
        st = [[MyIntelGPUDepthStencilState alloc] initWithDevice:self descriptor:nil];
    return st;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function error:(NSError **)error {
    if (!function) {
        if (error) *error = [NSError errorWithDomain:@"MyIntelGPU" code:5 userInfo:@{NSLocalizedDescriptionKey: @"compute pipeline function is nil"}];
        return nil;
    }
    CATRACE("computePipeline fn=%s\n", function.name.UTF8String ?: "(nil)");
    if (myintel_mtl_verbose())
        fprintf(stderr, "[MyIntelGPUMTLDevice] newComputePipelineStateWithFunction -> mock compute pipeline\n");
    if (error) *error = nil;
    return [[MyIntelGPUComputePipelineState alloc] initWithDevice:self function:function];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function options:(MTLPipelineOption)options reflection:(MTLAutoreleasedComputePipelineReflection * __nullable)reflection error:(NSError **)error {
    (void)options;
    if (reflection) *reflection = nil;
    return [self newComputePipelineStateWithFunction:function error:error];
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function completionHandler:(MTLNewComputePipelineStateCompletionHandler)completionHandler {
    if (completionHandler) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id<MTLComputePipelineState> state = [self newComputePipelineStateWithFunction:function error:nil];
            completionHandler(state, nil);
        });
    }
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function options:(MTLPipelineOption)options completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)completionHandler {
    (void)options;
    if (completionHandler) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id<MTLComputePipelineState> state = [self newComputePipelineStateWithFunction:function error:nil];
            completionHandler(state, nil, nil);
        });
    }
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor options:(MTLPipelineOption)options reflection:(MTLAutoreleasedComputePipelineReflection * __nullable)reflection error:(NSError **)error {
    (void)options;
    if (reflection) *reflection = nil;
    if (!descriptor) {
        if (error) *error = [NSError errorWithDomain:@"MyIntelGPU" code:5 userInfo:@{NSLocalizedDescriptionKey: @"compute pipeline descriptor is nil"}];
        return nil;
    }
    id<MTLFunction> fn = descriptor.computeFunction ?: [[MyIntelGPUMTLFunction alloc] initWithName:@"kernel" device:self functionType:MTLFunctionTypeKernel];
    if (error) *error = nil;
    return [[MyIntelGPUComputePipelineState alloc] initWithDevice:self function:fn];
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor options:(MTLPipelineOption)options completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)completionHandler {
    (void)options;
    if (completionHandler) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            NSError *error = nil;
            id<MTLComputePipelineState> state = [self newComputePipelineStateWithDescriptor:descriptor options:options reflection:nil error:&error];
            completionHandler(state, nil, error);
        });
    }
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor error:(NSError **)error {
    if (!descriptor) {
        if (error) *error = [NSError errorWithDomain:@"MyIntelGPU" code:4 userInfo:@{NSLocalizedDescriptionKey: @"render pipeline descriptor is nil"}];
        return nil;
    }
    CATRACE("renderPipeline vfn=%s ffn=%s\n",
            descriptor.vertexFunction.name.UTF8String ?: "(nil)",
            descriptor.fragmentFunction.name.UTF8String ?: "(nil)");
    if (myintel_ca_trace()) {
        MTLVertexDescriptor *vd = descriptor.vertexDescriptor;
        for (NSUInteger i = 0; vd && i < 31; i++) {
            MTLVertexBufferLayoutDescriptor *ly = vd.layouts[i];
            if (ly.stride)
                fprintf(stderr, "[ca-trace] vd layout %lu stride=%lu step=%lu\n", (unsigned long)i,
                        (unsigned long)ly.stride, (unsigned long)ly.stepFunction);
            MTLVertexAttributeDescriptor *at = vd.attributes[i];
            if (at.format)
                fprintf(stderr, "[ca-trace] vd attr %lu fmt=%lu off=%lu buf=%lu\n", (unsigned long)i,
                        (unsigned long)at.format, (unsigned long)at.offset, (unsigned long)at.bufferIndex);
        }
    }
    if (myintel_mtl_verbose())
        fprintf(stderr, "[MyIntelGPUMTLDevice] newRenderPipelineStateWithDescriptor -> mock render pipeline\n");
    if (error) *error = nil; // WindowServer waits on this path; a nil error tells it the pipeline is ready.
    return [[MyIntelGPURenderPipelineState alloc] initWithDevice:self descriptor:descriptor];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options reflection:(MTLAutoreleasedRenderPipelineReflection * __nullable)reflection error:(NSError **)error {
    (void)options;
    if (reflection) *reflection = nil;
    return [self newRenderPipelineStateWithDescriptor:descriptor error:error];
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor completionHandler:(MTLNewRenderPipelineStateCompletionHandler)completionHandler {
    if (completionHandler) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id<MTLRenderPipelineState> state = [self newRenderPipelineStateWithDescriptor:descriptor error:nil];
            completionHandler(state, nil);
        });
    }
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)completionHandler {
    (void)options;
    if (completionHandler) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id<MTLRenderPipelineState> state = [self newRenderPipelineStateWithDescriptor:descriptor error:nil];
            completionHandler(state, nil, nil);
        });
    }
}
MYINTEL_FORWARDING_METHODS()
@end
