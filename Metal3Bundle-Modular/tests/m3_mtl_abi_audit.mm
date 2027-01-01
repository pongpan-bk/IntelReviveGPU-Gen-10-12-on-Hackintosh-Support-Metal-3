/*
 * m3_mtl_abi_audit.mm -- offline ABI audit of the MyIntelGPU Metal plugin.
 *
 * Loads the plugin bundle the same way bundle_harness does (no gate arming, no
 * WindowServer, no kernel calls) and, for every class it vends, compares the
 * class against the Metal protocols it claims to conform to:
 *
 *   - required instance methods that are NOT implemented  -> doesNotRecognizeSelector
 *     at call time unless the class forwards.
 *   - whether the class installs its own -forwardInvocation: /
 *     -methodSignatureForSelector: pair (then a missing method degrades to a
 *     no-op instead of crashing).
 *
 * Inherited protocols are walked recursively (MTLBuffer -> MTLResource, ...),
 * so a selector required by a parent protocol is caught too.
 *
 * Read-only: it never opens the accelerator, never creates a device.
 *
 * usage: m3_mtl_abi_audit [bundle-path]   (default /Library/GPUBundles/MyIntelGPUMTLDriver.bundle)
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>

#include <string.h>
#include <stdlib.h>

static const char *kDefaultBundlePath = "/Library/GPUBundles/MyIntelGPUMTLDriver.bundle";

static Class AuditClassInBundleImage(NSBundle *bundle, const char *clsName) {
    NSString *wantPath = [[bundle executablePath] stringByResolvingSymlinksInPath];
    unsigned int count = 0;
    Class *list = objc_copyClassList(&count);
    Class found = Nil;
    for (unsigned int i = 0; i < count; i++) {
        Class c = list[i];
        if (!c || strcmp(class_getName(c), clsName) != 0) continue;
        const char *img = class_getImageName(c);
        if (!img) continue;
        NSString *imgPath = [[NSString stringWithUTF8String:img] stringByResolvingSymlinksInPath];
        if ([imgPath isEqualToString:wantPath]) { found = c; break; }
    }
    if (list) free(list);
    return found;
}

static BOOL classForwards(Class cls) {
    // Only count OUR forwardInvocation:, not NSObject's.
    Method fwd = class_getInstanceMethod(cls, @selector(forwardInvocation:));
    Method sig = class_getInstanceMethod(cls, @selector(methodSignatureForSelector:));
    if (!fwd || !sig)
        return NO;
    return method_getImplementation(fwd) != method_getImplementation(
               class_getInstanceMethod([NSObject class], @selector(forwardInvocation:))) &&
           method_getImplementation(sig) != method_getImplementation(
               class_getInstanceMethod([NSObject class], @selector(methodSignatureForSelector:)));
}

/* One protocol level. Returns the number of fatal (unimplemented, unforwarded)
 * required methods. */
static unsigned auditOne(Class cls, Protocol *p, BOOL forwards, BOOL *hardFail) {
    unsigned reqCnt = 0, optCnt = 0;
    struct objc_method_description *req = protocol_copyMethodDescriptionList(p, YES, YES, &reqCnt);
    struct objc_method_description *opt = protocol_copyMethodDescriptionList(p, NO, YES, &optCnt);

    unsigned missing = 0, fatal = 0;
    NSMutableString *names = [NSMutableString string];

    for (unsigned i = 0; i < reqCnt; i++) {
        SEL s = req[i].name;
        if ([cls instancesRespondToSelector:s])
            continue;
        missing++;
        if (!forwards)
            fatal++;
        if (names.length < 1400)
            [names appendFormat:@" -%s", sel_getName(s)];
    }

    printf("%-32s <%-26s> required=%3u optional=%3u missing=%3u forwarding=%s %s\n",
           class_getName(cls), protocol_getName(p), reqCnt, optCnt, missing, forwards ? "YES" : "no",
           fatal ? "FAIL" : (missing ? "no-op via forwarding" : "PASS"));
    if (missing)
        printf("      missing:%s%s\n", names.UTF8String,
               (names.length >= 1400) ? " ..." : "");

    if (fatal && hardFail)
        *hardFail = YES;
    free(req);
    free(opt);
    return fatal;
}

/* Depth-first walk over the protocol and everything it inherits. */
static unsigned auditProto(Class cls, Protocol *p, BOOL forwards, BOOL *hardFail,
                           NSMutableSet<NSString *> *seen) {
    NSString *key = [NSString stringWithFormat:@"%s/%s", class_getName(cls), protocol_getName(p)];
    if ([seen containsObject:key])
        return 0;
    [seen addObject:key];

    unsigned fatal = auditOne(cls, p, forwards, hardFail);

    unsigned inhCnt = 0;
    Protocol *__unsafe_unretained *inh = protocol_copyProtocolList(p, &inhCnt);
    if (inh) {
        for (unsigned i = 0; i < inhCnt; i++)
            fatal += auditProto(cls, inh[i], forwards, hardFail, seen);
        free(inh);
    }
    return fatal;
}

static unsigned auditClass(Class cls, const char *protoName, BOOL *hardFail) {
    Protocol *p = objc_getProtocol(protoName);
    if (!p) {
        printf("%-32s <%-26s> protocol not found\n", class_getName(cls), protoName);
        return 0;
    }
    NSMutableSet<NSString *> *seen = [NSMutableSet set];
    return auditProto(cls, p, classForwards(cls), hardFail, seen);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *path = (argc > 1 && argv[1] && argv[1][0]) ? argv[1] : kDefaultBundlePath;
        NSBundle *b = [NSBundle bundleWithPath:@(path)];
        if (!b) {
            printf("bundle not found: %s\n", path);
            return 2;
        }
        NSError *err = nil;
        if (![b loadAndReturnError:&err]) {
            printf("bundle load failed: %s\n", err.description.UTF8String);
            return 2;
        }
        printf("bundle: %s\n  id=%s\n  exe=%s\n\n", path, b.bundleIdentifier.UTF8String,
               b.executablePath.UTF8String);

        struct { const char *cls; const char *proto; } map[] = {
            /* device */
            { "MyIntelGPUMTLDevice",               "MTLDevice" },
            { "MyIntelGPUMTLDevice",               "MTLDeviceSPI" },
            /* command flow */
            { "MyIntelGPUMTLCommandQueue",         "MTLCommandQueue" },
            { "MyIntelGPUMTLCommandBuffer",        "MTLCommandBuffer" },
            { "MyIntelGPUMTLRenderCommandEncoder", "MTLRenderCommandEncoder" },
            { "MyIntelGPUMTLBlitCommandEncoder",   "MTLBlitCommandEncoder" },
            { "MyIntelGPUMTLComputeCommandEncoder", "MTLComputeCommandEncoder" },
            /* resources and objects handed back to Metal clients */
            { "MyIntelGPUMTLBuffer",               "MTLBuffer" },
            { "MyIntelGPUMTLBuffer",               "MTLBufferSPI" },
            { "MyIntelGPUMTLTexture",              "MTLTexture" },
            { "MyIntelGPUMTLTexture",              "MTLTextureSPI" },
            { "MyIntelGPUMTLCommandQueue",         "MTLCommandQueueSPI" },
            { "MyIntelGPUMTLCommandBuffer",        "MTLCommandBufferSPI" },
            { "MyIntelGPUMTLSharedEvent",          "MTLSharedEvent" },
            { "MyIntelGPUMTLEvent",                "MTLEvent" },
            { "MyIntelGPUMTLLibrary",              "MTLLibrary" },
            { "MyIntelGPUMTLFunction",             "MTLFunction" },
            { "MyIntelGPURenderPipelineState",     "MTLRenderPipelineState" },
            { "MyIntelGPUComputePipelineState",    "MTLComputePipelineState" },
            { "MyIntelGPUMTLFence",                "MTLFence" },
            { "MyIntelGPUSamplerState",            "MTLSamplerState" },
            { "MyIntelGPUDepthStencilState",       "MTLDepthStencilState" },
        };

        unsigned totalFatal = 0;
        for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
            Class cls = AuditClassInBundleImage(b, map[i].cls);
            if (!cls) {
                printf("%-32s <%-26s> CLASS NOT FOUND (device returns nil)\n", map[i].cls, map[i].proto);
                continue;
            }
            if (i == 0)
                printf("auditing image: %s\n", class_getImageName(cls));
            BOOL hardFail = NO;
            totalFatal += auditClass(cls, map[i].proto, &hardFail);
        }

        /* MTLIGAccelDevice is Apple's class that our plugin decorates: check it too. */
        Class accel = AuditClassInBundleImage(b, "MTLIGAccelDevice");
        if (accel) {
            BOOL f = NO;
            totalFatal += auditClass(accel, "MTLDevice", &f);
        } else {
            printf("%-32s <%-26s> CLASS NOT FOUND\n", "MTLIGAccelDevice", "MTLDevice");
        }

        printf("\nRESULT: %u required method(s) with no implementation and no forwarding -> %s\n",
               totalFatal, totalFatal ? "FAIL" : "PASS");
        return totalFatal ? 1 : 0;
    }
}
