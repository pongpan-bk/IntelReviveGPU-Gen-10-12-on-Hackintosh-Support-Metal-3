#import <Cocoa/Cocoa.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#include <objc/message.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdio.h>

@interface MyMetalHostView : NSView
@end
@implementation MyMetalHostView
- (CALayer *)makeBackingLayer { return [CAMetalLayer layer]; }
- (BOOL)wantsUpdateLayer { return YES; }
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        BOOL benchMode = (argc > 1 && strcmp(argv[1], "--bench") == 0);
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        [NSApp finishLaunching];

        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        printf("Default Metal Device: %s (%s)\n",
               dev ? dev.name.UTF8String : "nil",
               dev ? object_getClassName(dev) : "-");
        if (!dev) return 2;

        NSWindow *win = [[NSWindow alloc] initWithContentRect:NSMakeRect(180, 420, 420, 300)
                                                    styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable)
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
        win.releasedWhenClosed = NO;
        win.level = NSFloatingWindowLevel;
        win.title = benchMode ? @"MyIntelGPU Gen12 BCS0 — 90-Frame Rainbow + Blit"
                              : @"MyIntelGPU Gen12 BCS0 — Live CAMetalLayer";

        MyMetalHostView *view = [[MyMetalHostView alloc] initWithFrame:NSMakeRect(0, 0, 420, 300)];
        view.wantsLayer = YES;
        CAMetalLayer *metalLayer = (CAMetalLayer *)view.layer;
        metalLayer.device = dev;
        metalLayer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        metalLayer.framebufferOnly = NO;
        metalLayer.contentsScale = 1.0;
        metalLayer.drawableSize = CGSizeMake(320, 240);
        win.contentView = view;

        [win makeKeyAndOrderFront:nil];
        [win orderFrontRegardless];
        [NSApp activateIgnoringOtherApps:YES];
        [CATransaction flush];
        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.2]];

        id<MTLCommandQueue> q = [dev newCommandQueue];
        SEL sClear = NSSelectorFromString(@"myintelLastClearUsedBCS");
        SEL sCopy  = NSSelectorFromString(@"myintelLastCopyUsedBCS");

        if (!benchMode) {
            struct FrameSpec { MTLClearColor c; uint32_t bgra; const char *name; } frames[3] = {
                { MTLClearColorMake(0.0, 0.5, 1.0, 1.0), 0xff0080ffu, "Electric Blue" },
                { MTLClearColorMake(0.0, 0.75, 0.5, 1.0), 0xff00bf80u, "Emerald Green" },
                { MTLClearColorMake(1.0, 0.25, 0.5, 1.0), 0xffff4080u, "Sunset Coral" }
            };
            int allOk = 1;
            for (int f = 0; f < 3; ++f) {
                @autoreleasepool {
                    id<CAMetalDrawable> drawable = [metalLayer nextDrawable];
                    id<MTLTexture> tex = drawable.texture;
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = tex;
                    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpd.colorAttachments[0].clearColor = frames[f].c;
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc endEncoding];
                    [cb presentDrawable:drawable];
                    [cb commit];
                    [cb waitUntilCompleted];
                    [CATransaction flush];
                    [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.5]];

                    BOOL usedBCS = [tex respondsToSelector:sClear] ? ((BOOL (*)(id, SEL))objc_msgSend)(tex, sClear) : NO;
                    IOSurfaceRef surf = tex.iosurface;
                    uint32_t pxFirst = 0, pxLast = 0;
                    if (surf) {
                        IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
                        size_t bpr = IOSurfaceGetBytesPerRow(surf);
                        const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
                        pxFirst = *(const uint32_t *)base;
                        pxLast = *(const uint32_t *)(base + 239 * bpr + 319 * 4);
                        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
                    }
                    if (cb.status != MTLCommandBufferStatusCompleted || !usedBCS ||
                        pxFirst != frames[f].bgra || pxLast != frames[f].bgra) allOk = 0;
                }
            }
            [win orderOut:nil];
            [win close];
            return allOk ? 0 : 1;
        }

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:320
                                                                                     height:72
                                                                                  mipmapped:NO];
        id<MTLTexture> sprite = [dev newTextureWithDescriptor:td];
        uint32_t *whiteBuf = (uint32_t *)malloc(320 * 72 * 4);
        for (int i = 0; i < 320 * 72; ++i) whiteBuf[i] = 0xffffffffu;
        [sprite replaceRegion:MTLRegionMake2D(0, 0, 320, 72) mipmapLevel:0 withBytes:whiteBuf bytesPerRow:320 * 4];
        free(whiteBuf);

        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        uint64_t t0 = mach_absolute_time();
        BOOL clearAll = YES, copyAll = YES;
        int okFrames = 0, badStatus = 0, badClearPx = 0, badSpritePx = 0;
        uint32_t firstCenter = 0, lastCenter = 0, lastCorner = 0;
        double waitSecTotal = 0.0;

        /* Isolation knobs for the BCS gate: BENCH_FRAMES=N, BENCH_NO_CLEAR=1,
         * BENCH_NO_COPY=1. Defaults are the full gate. */
        const char *envFrames = getenv("BENCH_FRAMES");
        const int totalFrames = envFrames ? atoi(envFrames) : 90;
        const BOOL doClear = getenv("BENCH_NO_CLEAR") == NULL;
        const BOOL doCopy  = getenv("BENCH_NO_COPY") == NULL;
        printf("bench config: frames=%d clear=%s copy=%s\n",
               totalFrames, doClear ? "YES" : "NO", doCopy ? "YES" : "NO");
        for (int f = 0; f < totalFrames; ++f) {
            @autoreleasepool {
                double phase = (double)f * 0.09;
                double r = 0.5 + 0.5 * sin(phase);
                double g = 0.5 + 0.5 * sin(phase + 2.094);
                double b = 0.5 + 0.5 * sin(phase + 4.188);

                id<CAMetalDrawable> drawable = [metalLayer nextDrawable];
                id<MTLTexture> tex = drawable.texture;
                id<MTLCommandBuffer> cb = [q commandBuffer];

                if (doClear) {
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = tex;
                    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(r, g, b, 1.0);
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc endEncoding];
                }

                int ox = 112 + (int)(60.0 * cos(phase * 1.3));
                int oy = 84  + (int)(45.0 * sin(phase * 1.3));
                if (doCopy) {
                    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                    [blit copyFromTexture:sprite
                              sourceSlice:0
                              sourceLevel:0
                             sourceOrigin:MTLOriginMake(0, 0, 0)
                               sourceSize:MTLSizeMake(96, 72, 1)
                                toTexture:tex
                         destinationSlice:0
                         destinationLevel:0
                        destinationOrigin:MTLOriginMake((NSUInteger)ox, (NSUInteger)oy, 0)];
                    [blit endEncoding];
                }

                uint64_t w0 = mach_absolute_time();
                [cb presentDrawable:drawable];
                [cb commit];
                [cb waitUntilCompleted];
                uint64_t w1 = mach_absolute_time();
                waitSecTotal += ((double)(w1 - w0) * (double)tb.numer / (double)tb.denom) / 1e9;

                /* Diagnostic knob (bench only): wait before sampling the surface.
                 * If the bad frames disappear with a settle delay, the driver's
                 * waitUntilCompleted returned before the GPU finished writing. */
                const char *settleEnv = getenv("MYINTEL_BENCH_SETTLE_MS");
                if (settleEnv) {
                    int settleMs = atoi(settleEnv);
                    if (settleMs > 0) usleep((useconds_t)settleMs * 1000u);
                }

                /* Sample while the command buffer still owns the drawable (after
                 * completion, before the transaction flush): reading later races
                 * the drawable recycle and reports zeros that mean nothing. */
                BOOL frameClear = [tex respondsToSelector:sClear] ? ((BOOL (*)(id, SEL))objc_msgSend)(tex, sClear) : NO;
                BOOL frameCopy  = [tex respondsToSelector:sCopy]  ? ((BOOL (*)(id, SEL))objc_msgSend)(tex, sCopy)  : NO;
                const double ch[3] = { r, g, b };
                uint8_t c8[3];
                for (int k = 0; k < 3; k++)
                    c8[k] = (uint8_t)(ch[k] <= 0.0 ? 0.0 : (ch[k] >= 1.0 ? 255.0 : ch[k] * 255.0 + 0.5));
                const uint32_t expectCorner = 0xff000000u | ((uint32_t)c8[0] << 16) | ((uint32_t)c8[1] << 8) | c8[2];
                uint32_t cornerPx = 0, centerPx = 0;
                BOOL haveSurf = NO;
                IOSurfaceRef surf = tex.iosurface;
                if (surf) {
                    IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
                    size_t bpr = IOSurfaceGetBytesPerRow(surf);
                    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
                    cornerPx = *(const uint32_t *)(base + 5 * bpr + 5 * 4);
                    centerPx = *(const uint32_t *)(base + (oy + 36) * bpr + (ox + 48) * 4);
                    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
                    haveSurf = YES;
                }
                if (!haveSurf) centerPx = 0xDEADBEEFu;   // "no IOSurface" must never read as black
                if (f == 0) firstCenter = centerPx;
                lastCenter = centerPx;
                lastCorner = cornerPx;
                clearAll = clearAll && frameClear;
                copyAll  = copyAll  && frameCopy;

                BOOL statusOk = (cb.status == MTLCommandBufferStatusCompleted);
                BOOL cornerOk = haveSurf && (cornerPx == expectCorner);
                BOOL spriteOk = haveSurf && (centerPx == 0xffffffffu);
                if (!statusOk) badStatus++;
                if (!cornerOk) badClearPx++;
                if (!spriteOk) badSpritePx++;
                if (!statusOk || !cornerOk || !spriteOk)
                    fprintf(stderr,
                            "[bench] f=%d status=%d(%d) clear=%d copy=%d corner=%08x exp=%08x sprite=%d center=%08x\n",
                            f, statusOk, (int)cb.status, frameClear, frameCopy, cornerPx, expectCorner, spriteOk,
                            centerPx);
                if (statusOk && frameClear && frameCopy && cornerOk && spriteOk) okFrames++;

                [CATransaction flush];
                [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.008]];
            }
        }
        uint64_t t1 = mach_absolute_time();
        double elapsedSec = ((double)(t1 - t0) * (double)tb.numer / (double)tb.denom) / 1e9;
        double fps = (double)totalFrames / elapsedSec;
        printf("BENCHMARK %d/%d FRAMES: elapsed=%.2fs avgFPS=%.1f avgWaitMs=%.1f "
               "clearUsedBCS=%s copyUsedBCS=%s cornerPx=0x%08x firstSpritePx=0x%08x lastSpritePx=0x%08x "
               "badStatus=%d badClearPx=%d badSpritePx=%d\n",
               okFrames, totalFrames, elapsedSec, fps, waitSecTotal * 1000.0 / totalFrames,
               clearAll ? "YES" : "NO", copyAll ? "YES" : "NO",
               lastCorner, firstCenter, lastCenter, badStatus, badClearPx, badSpritePx);

        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.4]];
        [win orderOut:nil];
        [win close];
        return okFrames == totalFrames ? 0 : 1;
    }
}
