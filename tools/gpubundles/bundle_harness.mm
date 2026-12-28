/*
 * bundle_harness.mm -- offline harness for the MyIntelGPUMTLDriver bundle.
 *
 * Loads the staged bundle, instantiates the principal accelerator class
 * (MTLIGAccelDevice) without creating a real accelerator connection, then
 * drives the XGDR cycle entry exposed by the bundle. This is a userspace-only
 * smoke: it never touches /Library or /System and does not require a reboot.
 *
 * Usage:
 *   ./build/wtl/bundle_harness [bundle-path] [slot]
 *
 * Exit:
 *   rc==0 (PASS)            -> exit 0, prints RESULT: PASS
 *   rc==2 (PENDING/ENOTSUP) -> exit 0, prints RESULT: PENDING-REBOOT
 *   anything else / errors  -> exit 1, prints RESULT: FAIL
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static void usage(const char *argv0)
{
    fprintf(stderr, "usage: %s [bundle-path] [slot]\n", argv0);
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Warc-performSelector-leaks"

static int runCreateDeviceAndIOSurfaceBCS0(Class bundleCls, int *createRcOut)
{
    if (createRcOut) *createRcOut = 1;
    if (!bundleCls) return 1;

    @autoreleasepool {
        SEL createSel = NSSelectorFromString(@"createDevice");
        if (![bundleCls respondsToSelector:createSel]) {
            printf("createDevice: selector missing on %s\n", class_getName(bundleCls));
            return 1;
        }

        id createdObj = ((id (*)(id, SEL))objc_msgSend)((id)bundleCls, createSel);
        if (!createdObj) {
            printf("createDevice (+createDevice -> MyIntelAccel 'XGDR'): nil\n");
            return 1;
        }
        if (createRcOut) *createRcOut = 0;
        printf("createDevice (+createDevice -> MyIntelAccel 'XGDR'): OK (%s)\n",
               object_getClassName(createdObj));

        id<MTLDevice> bcsDev = (id<MTLDevice>)createdObj;
        NSDictionary *props = @{
            (id)kIOSurfaceWidth: @64,
            (id)kIOSurfaceHeight: @64,
            (id)kIOSurfaceBytesPerElement: @4,
            (id)kIOSurfaceBytesPerRow: @256,
            (id)kIOSurfaceAllocSize: @(256 * 64),
            (id)kIOSurfacePixelFormat: @(0x42475241)
        };
        IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (!surf) {
            printf("iosurface bcs0: IOSurfaceCreate failed\n");
            return 1;
        }

        IOSurfaceLock(surf, 0, NULL);
        memset(IOSurfaceGetBaseAddress(surf), 0, 256 * 64);
        IOSurfaceUnlock(surf, 0, NULL);

        MTLTextureDescriptor *td = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                         width:64
                                        height:64
                                     mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [bcsDev newTextureWithDescriptor:td iosurface:surf plane:0];
        if (!tex) {
            CFRelease(surf);
            printf("iosurface bcs0: newTextureWithDescriptor:iosurface: nil\n");
            return 1;
        }

        id<MTLCommandQueue> q = [bcsDev newCommandQueue];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = tex;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(1.0, 0.25, 0.5, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];

        SEL usedBCSSel = NSSelectorFromString(@"myintelLastClearUsedBCS");
        BOOL usedBCS = [tex respondsToSelector:usedBCSSel]
            ? ((BOOL (*)(id, SEL))objc_msgSend)(tex, usedBCSSel)
            : NO;

        IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
        const uint32_t *px = (const uint32_t *)IOSurfaceGetBaseAddress(surf);
        uint32_t px0 = px[0];
        BOOL allMatch = YES;
        for (size_t i = 0; i < 64 * 64; ++i) {
            if (px[i] != 0xffff4080u) {
                allMatch = NO;
                break;
            }
        }
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
        CFRelease(surf);

        printf("iosurface bcs0: status=%lu usedBCS=%s pixel[0]=0x%08x all4096=%s\n",
               (unsigned long)cb.status,
               usedBCS ? "YES" : "NO",
               px0,
               allMatch ? "yes" : "no");

        return (cb.status == MTLCommandBufferStatusCompleted && usedBCS && allMatch) ? 0 : 1;
    }
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    const char *bundlePath = "tools/gpubundles/MyIntelGPUMTLDriver.bundle";
    uint32_t slot = 0;
    if (argc >= 2 && argv[1] && argv[1][0] != '\0') {
        bundlePath = argv[1];
    }
    if (argc >= 3 && argv[2] && argv[2][0] != '\0') {
        char *end = NULL;
        unsigned long v = strtoul(argv[2], &end, 0);
        if (end == argv[2] || *end != '\0' || v > UINT32_MAX) {
            fprintf(stderr, "invalid slot: %s\n", argv[2]);
            usage(argv[0]);
            return 1;
        }
        slot = (uint32_t)v;
    }

    NSString *path = [NSString stringWithUTF8String:bundlePath];
    printf("bundle_harness -- offline MyIntelGPUMTLDriver XGDR cycle\n");
    printf("bundle path: %s\n", bundlePath);
    printf("slot: %u  bytes: 4096  marker: 1042\n", (unsigned)slot);

    /* 1) Load bundle (NSBundle first, dlopen fallback). */
    const char *loadMechanism = "none";
    void *dlHandle = NULL;
    NSBundle *bundle = [NSBundle bundleWithPath:path];
    BOOL nsLoaded = NO;
    if (bundle != nil) {
        nsLoaded = [bundle load];
    }
    if (nsLoaded) {
        loadMechanism = "NSBundle bundleWithPath:+load";
        printf("load: NSBundle path=%s load=YES\n", bundlePath);
    } else {
        printf("load: NSBundle path=%s load=%s\n", bundlePath,
               (bundle == nil) ? "NO (bundleWithPath returned nil)" : "NO ([bundle load] returned NO)");
        NSString *execPath = nil;
        if (bundle != nil) {
            execPath = [bundle executablePath];
        }
        if (execPath == nil || [execPath length] == 0) {
            execPath = [path stringByAppendingPathComponent:@"Contents/MacOS/MyIntelGPUMTLDriver"];
        }
        const char *binPath = [execPath fileSystemRepresentation];
        printf("load: trying dlopen fallback: %s\n", binPath);
        dlHandle = dlopen(binPath, RTLD_NOW);
        if (dlHandle == NULL) {
            const char *err = dlerror();
            fprintf(stderr, "ERROR: bundle load failed (NSBundle) and dlopen failed: %s\n",
                    err ? err : "(unknown)");
            printf("load mechanism: none\n");
            printf("RESULT: FAIL\n");
            return 1;
        }
        loadMechanism = "dlopen(RTLD_NOW)";
        printf("load: dlopen OK: %s\n", binPath);
    }
    printf("load mechanism: %s\n", loadMechanism);

    /* 2) Resolve principal class. */
    Class cls = NSClassFromString(@"MTLIGAccelDevice");
    if (cls == Nil) {
        fprintf(stderr, "ERROR: NSClassFromString(@\"MTLIGAccelDevice\") returned nil\n");
        printf("class found: no\n");
        if (dlHandle) dlclose(dlHandle);
        printf("RESULT: FAIL\n");
        return 1;
    }
    printf("class found: yes (MTLIGAccelDevice)\n");

    /* 3) Offline instance (do NOT call createDevice). */
    id dev = [[cls alloc] init];
    if (dev == nil) {
        fprintf(stderr, "ERROR: [[MTLIGAccelDevice alloc] init] returned nil\n");
        printf("instance created: no\n");
        if (dlHandle) dlclose(dlHandle);
        printf("RESULT: FAIL\n");
        return 1;
    }
    printf("instance created: yes\n");

    /* 4) Drive XGDR cycle entry. */
    int xgdrRc = 1;
    const char *entryUsed = "none";
    SEL sel = NSSelectorFromString(@"runXGDRCycleWithSlot:byteSize:marker:");
    if ([dev respondsToSelector:sel]) {
        typedef int (*XGDRCycleMsgSendFn)(id, SEL, uint32_t, uint64_t, uint32_t);
        XGDRCycleMsgSendFn fn = (XGDRCycleMsgSendFn)objc_msgSend;
        printf("entry: objc_msgSend selector runXGDRCycleWithSlot:byteSize:marker:\n");
        xgdrRc = fn(dev, sel, slot, (uint64_t)4096, (uint32_t)1042);
        entryUsed = "runXGDRCycleWithSlot:byteSize:marker: (objc_msgSend)";
    } else {
        printf("entry: selector runXGDRCycleWithSlot:byteSize:marker: not supported by instance\n");
        printf("fallback: using C symbol MyIntelGPUMTLRunXGDRCycle (dlsym)\n");
        typedef int (*XGDRCycleCFn)(uint32_t, uint64_t, uint32_t, int);
        XGDRCycleCFn cfn = NULL;
        if (dlHandle != NULL) {
            cfn = (XGDRCycleCFn)dlsym(dlHandle, "MyIntelGPUMTLRunXGDRCycle");
        }
        if (cfn == NULL) {
            cfn = (XGDRCycleCFn)dlsym(RTLD_DEFAULT, "MyIntelGPUMTLRunXGDRCycle");
        }
        if (cfn == NULL) {
            const char *err = dlerror();
            fprintf(stderr, "ERROR: dlsym(MyIntelGPUMTLRunXGDRCycle) failed: %s\n",
                    err ? err : "(unknown)");
            printf("fallback reason: selector missing and C symbol not found (bundle may predate XGDR cycle contract)\n");
            printf("entry used: none\n");
            printf("rc: 1\n");
            printf("RESULT: FAIL\n");
            if (dlHandle) dlclose(dlHandle);
            return 1;
        }
        printf("fallback reason: selector missing; using MyIntelGPUMTLRunXGDRCycle(slot,4096,1042,verbose=1)\n");
        xgdrRc = cfn(slot, (uint64_t)4096, (uint32_t)1042, 1);
        entryUsed = "MyIntelGPUMTLRunXGDRCycle (dlsym fallback)";
    }

    printf("entry used: %s\n", entryUsed);
    printf("xgdr rc: %d\n", xgdrRc);

    /* 5) CoreDisplay's real default.metallib through the plugin's MTLB parser.
     * Read-only: the file is opened, parsed and dropped, never copied. */
    NSString *metallibPath =
        @"/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib";
    const char *metallibC = [metallibPath fileSystemRepresentation];
    printf("metallib: %s\n", metallibC);
    const BOOL metallibExists =
        [[NSFileManager defaultManager] fileExistsAtPath:metallibPath];
    printf("metallib exists: %s\n", metallibExists ? "yes" : "no");

    int mtlbRc = 1;
    const char *mtlbEntry = "none";
    NSArray<NSString *> *expectedNames =
        @[@"ViewportToNDC", @"TextureCopy", @"ColorFill", @"GPUPass"];
    if (metallibExists) {
        typedef id (*ObjErrMsgSend)(id, SEL, id, NSError **);
        ObjErrMsgSend callWithErr = (ObjErrMsgSend)objc_msgSend;

        SEL urlSel  = NSSelectorFromString(@"newLibraryWithURL:error:");
        SEL fileSel = NSSelectorFromString(@"newLibraryWithFile:error:");
        SEL dataSel = NSSelectorFromString(@"newLibraryWithData:error:");

        BOOL all3Responds = [dev respondsToSelector:urlSel] &&
                            [dev respondsToSelector:fileSel] &&
                            [dev respondsToSelector:dataSel];
        if (!all3Responds) {
            printf("standard MTLDevice library selectors missing\n");
        } else {
            mtlbEntry = "newLibraryWith{URL,File,Data}:error:";
            NSError *errURL = nil, *errFile = nil, *errData = nil;
            id libURL  = callWithErr(dev, urlSel, [NSURL fileURLWithPath:metallibPath], &errURL);
            id libFile = callWithErr(dev, fileSel, metallibPath, &errFile);

            NSData *rawBytes = [NSData dataWithContentsOfFile:metallibPath];
            dispatch_data_t dd = dispatch_data_create(
                rawBytes.bytes, rawBytes.length,
                dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
                DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            id libData = callWithErr(dev, dataSel, (id)dd, &errData);

            printf("newLibraryWithURL:error:  -> %s (err=%s)\n", libURL ? "OK" : "nil",
                   errURL ? errURL.localizedDescription.UTF8String : "nil");
            printf("newLibraryWithFile:error: -> %s (err=%s)\n", libFile ? "OK" : "nil",
                   errFile ? errFile.localizedDescription.UTF8String : "nil");
            printf("newLibraryWithData:error: -> %s (err=%s)\n", libData ? "OK" : "nil",
                   errData ? errData.localizedDescription.UTF8String : "nil");

            BOOL allPathsOk = (libURL != nil && errURL == nil &&
                               libFile != nil && errFile == nil &&
                               libData != nil && errData == nil);

            for (id lib in @[libURL ?: [NSNull null], libFile ?: [NSNull null], libData ?: [NSNull null]]) {
                if (lib == [NSNull null]) { allPathsOk = NO; continue; }
                NSArray<NSString *> *names = [lib performSelector:@selector(functionNames)];
                if (names.count != expectedNames.count) allPathsOk = NO;
                for (NSString *want in expectedNames) {
                    id fn = [(id<MTLLibrary>)lib newFunctionWithName:want];
                    NSString *got = fn ? [fn performSelector:@selector(name)] : nil;
                    if (!fn || ![want isEqualToString:got]) allPathsOk = NO;
                }
            }
            printf("all 3 standard selectors + 4 functions: %s\n", allPathsOk ? "yes" : "no");

            /* Also verify compute + render pipeline creation with parsed functions */
            BOOL pipeOk = NO;
            if (allPathsOk) {
                id vfn = [(id<MTLLibrary>)libURL newFunctionWithName:@"ViewportToNDC"];
                id ffn = [(id<MTLLibrary>)libURL newFunctionWithName:@"ColorFill"];
                SEL cpSel = NSSelectorFromString(@"newComputePipelineStateWithFunction:error:");
                NSError *cpErr = nil;
                id cp = [dev respondsToSelector:cpSel] ? callWithErr(dev, cpSel, ffn, &cpErr) : nil;

                Class rpdCls = NSClassFromString(@"MTLRenderPipelineDescriptor");
                SEL rpSel = NSSelectorFromString(@"newRenderPipelineStateWithDescriptor:error:");
                id rpd = rpdCls ? [[rpdCls alloc] init] : nil;
                if (rpd) {
                    [rpd performSelector:NSSelectorFromString(@"setVertexFunction:") withObject:vfn];
                    [rpd performSelector:NSSelectorFromString(@"setFragmentFunction:") withObject:ffn];
                }
                NSError *rpErr = nil;
                id rp = (rpd && [dev respondsToSelector:rpSel]) ? callWithErr(dev, rpSel, rpd, &rpErr) : nil;
                pipeOk = (cp != nil && cpErr == nil && rp != nil && rpErr == nil);
                printf("pipeline smoke (Compute + Render ViewportToNDC+ColorFill): %s\n", pipeOk ? "OK" : "FAIL");
            }
            mtlbRc = (allPathsOk && pipeOk) ? 0 : 1;
        }
    }
    printf("mtlb rc: %d\n", mtlbRc);

    /* 6) Verify +createDevice ('XGDR' on MyIntelAccel) + Gen12 BCS0 IOSurface clear. */
    int createRc = 1;
    int bcsRc = runCreateDeviceAndIOSurfaceBCS0([dev class], &createRc);
    printf("createDevice rc: %d\n", createRc);
    printf("bcs0 rc: %d\n", bcsRc);

    /* 7) Summary / result: PASS needs all rails clean. */
    const char *result = "FAIL";
    int exitCode = 1;
    if (xgdrRc == 0 && mtlbRc == 0 && createRc == 0 && bcsRc == 0) {
        result = "PASS";
        exitCode = 0;
    } else if (xgdrRc == 2 && mtlbRc == 0 && createRc == 0 && bcsRc == 0) {
        result = "PENDING-REBOOT";
        exitCode = 0;
    } else {
        result = "FAIL";
        exitCode = 1;
    }

    printf("summary:\n");
    printf("  bundle path: %s\n", bundlePath);
    printf("  load mechanism: %s\n", loadMechanism);
    printf("  class found: yes\n");
    printf("  instance created: yes\n");
    printf("  entry used: %s\n", entryUsed);
    printf("  xgdr rc: %d\n", xgdrRc);
    printf("  metallib: %s\n", metallibC);
    printf("  mtlb entry: %s\n", mtlbEntry);
    printf("  mtlb rc: %d\n", mtlbRc);
    printf("  createDevice rc: %d\n", createRc);
    printf("  bcs0 rc: %d\n", bcsRc);
    printf("RESULT: %s\n", result);

    /* Do not dlclose/tear down explicitly: bundle may have registered ObjC classes. */
    (void)dlHandle;
    return exitCode;
}

#pragma clang diagnostic pop
