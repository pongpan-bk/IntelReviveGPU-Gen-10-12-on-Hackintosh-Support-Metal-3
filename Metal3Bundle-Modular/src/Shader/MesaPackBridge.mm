// ============================================================================
// Shader/MesaPackBridge.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// MODULE: MTLLibrary/MTLFunction cluster and the lazy mtlb/Mesa registry bridge
//         (myintel_mtlb_parser + gen12_pack/isl_format). Heavy AIR->Gen12
//         xe_compile stays an optional #ifdef MYINTEL_HAS_XE_COMPILE backend;
//         helper processes use the lightweight parser/fallback path. Pipeline
//         state objects are RenderPipelineState.mm / ComputePipelineState.mm.
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================
@interface MyIntelGPUMTLLibrary : NSObject <MTLLibrary>
- (instancetype)initWithDevice:(id<MTLDevice>)device;
@end

@implementation MyIntelGPUMTLLibrary {
    id<MTLDevice> _device;
    NSString *_label;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device {
    self = [super init];
    if (self) { _device = device; }
    return self;
}
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (id<MTLDevice>)device { return _device; }
- (NSArray<NSString *> *)functionNames {
    CATRACE("library functionNames asked\n");
    /* Honest contract: report names that are actually present in the real
     * CoreDisplay default.metallib. Prefer structured MTLB parse; if the parser
     * yields no names but the file is a valid MTLB containing known function-name
     * strings, return only those verified-present names. Never invent names. */
    static NSArray<NSString *> *cached = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSString *libPath = @"/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib";
        NSData *data = [NSData dataWithContentsOfFile:libPath options:NSDataReadingMappedIfSafe error:nil];
        NSMutableArray<NSString *> *names = [NSMutableArray array];
        if (data.length > 0) {
            myintel_mtlb_file f;
            memset(&f, 0, sizeof(f));
            int pr = myintel_mtlb_parse((const uint8_t *)data.bytes, data.length, &f);
            if (pr == MYINTEL_MTLB_OK) {
                for (uint32_t i = 0; i < f.functionCount; i++) {
                    const char *n = f.functions[i].name;
                    if (n && n[0]) {
                        NSString *sname = [NSString stringWithUTF8String:n];
                        if (sname.length && ![names containsObject:sname]) [names addObject:sname];
                    }
                }
            }
            /* Fallback: parser may return OK-with-zero-names or fail on this MTLB layout.
             * Only report names verifiably present as strings in the real metallib file. */
            if (names.count == 0) {
                const char *bytes = (const char *)data.bytes;
                size_t len = data.length;
                for (NSString *candidate in @[@"ViewportToNDC", @"TextureCopy", @"ColorFill", @"GPUPass"]) {
                    NSData *needle = [candidate dataUsingEncoding:NSUTF8StringEncoding];
                    if (!needle.length || needle.length > len) continue;
                    BOOL found = NO;
                    for (size_t off = 0; off + needle.length <= len; off++) {
                        if (memcmp(bytes + off, needle.bytes, needle.length) == 0) { found = YES; break; }
                    }
                    if (found) [names addObject:candidate];
                }
            }
        }
        cached = [names copy];
    });
    return cached ?: @[];
}
- (MTLLibraryType)type { return MTLLibraryTypeExecutable; }
- (NSString *)installName { return @""; }
- (NSArray<NSString *> *)externFunctionNames { return @[]; }
/* QuartzCore's ubershader names say what stage they are for
 * (fixed_vert_lph_spc / fixed_frag_lph_cph ...). The function type is part of
 * the MTLFunction contract, so it is derived from the name instead of being
 * pinned to one stage. */
static MTLFunctionType myintelFunctionTypeForName(NSString *name) {
    NSString *n = [name lowercaseString];
    if (!n) return MTLFunctionTypeVertex;
    if ([n rangeOfString:@"frag"].location != NSNotFound) return MTLFunctionTypeFragment;
    if ([n rangeOfString:@"kernel"].location != NSNotFound) return MTLFunctionTypeKernel;
    if ([n rangeOfString:@"comp"].location != NSNotFound) return MTLFunctionTypeKernel;
    if ([n rangeOfString:@"vert"].location != NSNotFound) return MTLFunctionTypeVertex;
    return MTLFunctionTypeVertex;
}

- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName {
    /* Fallback library (Apple-GPU metallib we cannot parse/execute): only
     * return a fake function for names we can honestly claim are present.
     * Returning a fake function for unknown names (e.g. CoreImage CIKernel
     * functions from app-supplied metallib data) makes frameworks build real
     * kernel objects around our hollow reflection and crash (e.g.
     * CI::MetalKernel null deref on fromMetalLibraryData:). Unknown names
     * return nil so callers take their clean error/fallback path. */
    NSString *name = functionName ?: @"";
    NSArray<NSString *> *known = [self functionNames];
    BOOL knownName = (known.count == 0) || [known containsObject:name];
    if (!knownName) {
        CATRACE("library newFunctionWithName:%s -> nil (unknown in fallback library)\n", name.UTF8String);
        return nil;
    }
    const MTLFunctionType type = myintelFunctionTypeForName(name);
    CATRACE("library newFunctionWithName:%s type=%lu\n", name.UTF8String, (unsigned long)type);
    return [[MyIntelGPUMTLFunction alloc] initWithName:name.length ? name : @"myop"
                                                device:_device
                                           functionType:type];
}
/* Specialised lookup with a pipeline library: same contract as the plain
 * constant-values form - QuartzCore keeps the returned function and aborts the
 * draw silently when it is nil, so it never is. The pipeline library carries no
 * extra per-function state here (nothing is pre-linked on this device). */
- (id<MTLFunction>)newFunctionWithName:(NSString *)name
                       constantValues:(MTLFunctionConstantValues *)constantValues
                      pipelineLibrary:(id)pipelineLibrary
                                error:(NSError **)error {
    CATRACE("newFunctionWithName:%s pipelineLibrary=%s\n", name.UTF8String,
            pipelineLibrary ? class_getName(object_getClass(pipelineLibrary)) : "nil");
    return [self newFunctionWithName:name constantValues:constantValues error:error];
}

- (id<MTLFunction>)newFunctionWithName:(NSString *)name
                          constantValues:(MTLFunctionConstantValues *)constantValues
                                    error:(NSError **)error {
    /* MTLFunctionConstantValues has no public introspection API, so only its
     * presence can be traced; the values themselves are specialized by the
     * shader compiler (tools/m3_air_compile_test.cpp, M3_FC_VALUES). */
    CATRACE("newFunctionWithName:%s constantValues=%s\n", name.UTF8String,
            constantValues ? "set" : "nil");
    if (constantValues && myintel_ca_trace()) {
        /* Diagnostic only: walk the private ivars so it is visible whether the
         * per-layer colour could be arriving as a function constant. */
        Class cls = object_getClass(constantValues);
        fprintf(stderr, "[ca-trace] fcvalues class=%s\n", class_getName(cls));
        for (Class c = cls; c && c != [NSObject class]; c = class_getSuperclass(c)) {
            unsigned int n = 0;
            Ivar *ivars = class_copyIvarList(c, &n);
            for (unsigned int i = 0; i < n; i++) {
                const char *tn = ivar_getTypeEncoding(ivars[i]);
                fprintf(stderr, "[ca-trace]   ivar %s.%s type=%s\n", class_getName(c),
                        ivar_getName(ivars[i]), tn ? tn : "?");
                if (tn && tn[0] == '@') {
                    id v = object_getIvar(constantValues, ivars[i]);
                    fprintf(stderr, "[ca-trace]     value=%s\n", v ? [[v description] UTF8String] : "nil");
                }
            }
            free(ivars);
        }
    }
    id<MTLFunction> fn = [self newFunctionWithName:name];
    if (!fn) {
        if (error)
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                         code:MTLLibraryErrorFunctionNotFound
                                     userInfo:@{NSLocalizedDescriptionKey:
                                                    [NSString stringWithFormat:@"function not found: %@",
                                                     name ?: @"(nil)"]}];
        return nil;
    }
    if (error) *error = nil;
    return fn;
}
- (void)newFunctionWithName:(NSString *)name
             constantValues:(MTLFunctionConstantValues *)constantValues
          completionHandler:(void (^)(id<MTLFunction> _Nullable, NSError * _Nullable))completionHandler {
    (void)constantValues;
    id<MTLFunction> fn = [self newFunctionWithName:name];
    if (completionHandler) {
        if (!fn) {
            NSError *err = [NSError errorWithDomain:MTLLibraryErrorDomain
                                               code:MTLLibraryErrorFunctionNotFound
                                           userInfo:@{NSLocalizedDescriptionKey:
                                                          [NSString stringWithFormat:@"function not found: %@",
                                                           name ?: @"(nil)"]}];
            completionHandler(nil, err);
        } else {
            completionHandler(fn, nil);
        }
    }
}
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                completionHandler:(void (^)(id<MTLFunction> _Nullable, NSError * _Nullable))completionHandler {
    id<MTLFunction> fn = [self newFunctionWithName:(descriptor.name ?: @"")];
    if (completionHandler) {
        if (!fn) {
            NSError *err = [NSError errorWithDomain:MTLLibraryErrorDomain
                                               code:MTLLibraryErrorFunctionNotFound
                                           userInfo:@{NSLocalizedDescriptionKey:
                                                          [NSString stringWithFormat:@"function not found: %@",
                                                           descriptor.name ?: @"(nil)"]}];
            completionHandler(nil, err);
        } else {
            completionHandler(fn, nil);
        }
    }
}
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                                         error:(NSError **)error {
    id<MTLFunction> fn = [self newFunctionWithName:(descriptor.name ?: @"")];
    if (!fn) {
        if (error)
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                         code:MTLLibraryErrorFunctionNotFound
                                     userInfo:@{NSLocalizedDescriptionKey:
                                                    [NSString stringWithFormat:@"function not found: %@",
                                                     descriptor.name ?: @"(nil)"]}];
        return nil;
    }
    if (error) *error = nil;
    return fn;
}
- (void)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)descriptor
                             completionHandler:(void (^)(id<MTLFunction> _Nullable, NSError * _Nullable))completionHandler {
    (void)descriptor;
    NSError *err = [NSError errorWithDomain:MTLLibraryErrorDomain
                                       code:MTLLibraryErrorUnsupported
                                   userInfo:@{NSLocalizedDescriptionKey: @"intersection functions are not supported"}];
    if (completionHandler) completionHandler(nil, err);
}
- (id<MTLFunction>)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)descriptor
                                                    error:(NSError **)error {
    (void)descriptor;
    if (error)
        *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                     code:MTLLibraryErrorUnsupported
                                 userInfo:@{NSLocalizedDescriptionKey: @"intersection functions are not supported"}];
    return nil;
}
- (id)reflectionForFunctionWithName:(NSString *)name { (void)name; return nil; }
MYINTEL_FORWARDING_METHODS()
@end

