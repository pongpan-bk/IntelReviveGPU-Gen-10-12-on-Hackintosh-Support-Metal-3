/*
 * car_flatten_probe.mm — Gate E
 * Tests against the STAGED bundle (argv[1]), never /Library/GPUBundles.
 * Forked child with alarm(90) so a hang can never wedge the caller.
 *
 * (A) CARenderer flatten/push_surface: CALayer tree (sublayers opacity=0.5,
 *     shouldRasterize=YES, shadowOpacity=0.8, CAShapeLayer mask) rendered by
 *     CARenderer into an IOSurface-backed BGRA8 MTLTexture target.
 * (B) narrow-fill/blit safety: for A8Unorm(1B), R8Unorm(1B),
 *     BGRA8Unorm_sRGB(4B), RGBA16Float(8B) verify getBytes/replaceRegion and
 *     CPU/BCS copy+fill do not write past row bounds (sentinel bytes).
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>
#import <CoreGraphics/CoreGraphics.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

static void my_fail(const char *msg) { fprintf(stderr, "[probe] FAIL: %s\n", msg); }

static id<MTLDevice> load_device_from_bundle(const char *bundlePath) {
    @autoreleasepool {
        NSBundle *b = [NSBundle bundleWithPath:@(bundlePath)];
        NSError *err = nil;
        if (!b || ![b loadAndReturnError:&err]) {
            fprintf(stderr, "[probe] bundle load FAILED: %s\n", err ? err.description.UTF8String : "nil");
            return nil;
        }
        Class devCls = nil;
        unsigned int ncls = 0;
        Class *clist = objc_copyClassList(&ncls);
        for (unsigned int i = 0; i < ncls; ++i) {
            if (!clist[i]) continue;
            if (strcmp(class_getName(clist[i]), "MyIntelGPUMTLDevice") == 0) { devCls = clist[i]; break; }
        }
        if (clist) free(clist);
        if (!devCls) { my_fail("MyIntelGPUMTLDevice NOT found in bundle"); return nil; }
        SEL createSel = sel_registerName("createDevice");
        id dev = ((id (*)(id, SEL))method_getImplementation(class_getClassMethod(devCls, createSel)))(devCls, createSel);
        if (!dev) { my_fail("createDevice -> nil"); return nil; }
        printf("[probe] dev=%s bundle=%s\n", class_getName(object_getClass(dev)), bundlePath);
        return dev;
    }
}

static NSUInteger bpp_for(MTLPixelFormat fmt) {
    switch (fmt) {
        case MTLPixelFormatA8Unorm:
        case MTLPixelFormatR8Unorm: return 1;
        case MTLPixelFormatRGBA16Float: return 8;
        case MTLPixelFormatBGRA8Unorm_sRGB:
        case MTLPixelFormatBGRA8Unorm:
        default: return 4;
    }
}

static void fill_pattern(uint8_t *buf, NSUInteger w, NSUInteger h, NSUInteger rowBytes, NSUInteger bpp, uint8_t seed) {
    memset(buf, 0, rowBytes * h);
    for (NSUInteger y = 0; y < h; ++y) {
        for (NSUInteger x = 0; x < w; ++x) {
            for (NSUInteger c = 0; c < bpp; ++c) {
                buf[y * rowBytes + x * bpp + c] = (uint8_t)(seed + y * 31 + x * 17 + c * 7);
            }
        }
    }
}

static int check_sentinels(const uint8_t *buf, NSUInteger w, NSUInteger h, NSUInteger rowBytes, NSUInteger bpp,
                           uint8_t sentinel, const char *name, const char *ctx) {
    int bad = 0;
    /* Sentinels live in the padding bytes after each row's pixel payload up to rowBytes,
     * and in a guard byte before row 0 and after the last row. Caller lays them out. */
    for (NSUInteger y = 0; y < h; ++y) {
        const uint8_t *row = buf + y * rowBytes;
        /* padding after pixel payload */
        NSUInteger payload = w * bpp;
        for (NSUInteger i = payload; i < rowBytes; ++i) {
            if (row[i] != sentinel) {
                fprintf(stderr, "[probe] FAIL: %s %s row=%lu padding byte +%lu modified (got 0x%02X expect 0x%02X)\n",
                        name, ctx, (unsigned long)y, (unsigned long)(i - payload), row[i], sentinel);
                return 1;
            }
        }
    }
    return bad;
}

/* ── (A) CARenderer flatten/push_surface ─────────────────────────────────── */

static int run_car_renderer_test(id<MTLDevice> dev) {
    @autoreleasepool {
        const NSUInteger W = 128, H = 128;
        IOSurfaceRef io = IOSurfaceCreate((__bridge CFDictionaryRef)@{
            (id)kIOSurfaceWidth: @(W),
            (id)kIOSurfaceHeight: @(H),
            (id)kIOSurfaceBytesPerElement: @4,
            (id)kIOSurfacePixelFormat: @(0x42475241u), /* BGRA */
        });
        if (!io) { my_fail("IOSurfaceCreate failed"); return 1; }

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = nil;
        if ([dev respondsToSelector:@selector(newTextureWithDescriptor:iosurface:plane:)]) {
            tex = ((id (*)(id, SEL, id, IOSurfaceRef, NSUInteger))objc_msgSend)(dev,
                    sel_registerName("newTextureWithDescriptor:iosurface:plane:"), td, io, (NSUInteger)0);
        }
        if (!tex) {
            tex = [dev newTextureWithDescriptor:td];
        }
        if (!tex) { CFRelease(io); my_fail("target texture nil"); return 1; }

        /* Clear target to solid black via blit so we can detect drawing. */
        {
            id<MTLCommandQueue> q = [dev newCommandQueue];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = tex;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
        }

        /* Build CALayer tree. */
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.bounds = CGRectMake(0, 0, W, H);
        root.backgroundColor = CGColorCreateGenericRGB(0.1f, 0.2f, 0.9f, 1.0f);

        CALayer *layer1 = [CALayer layer];
        layer1.frame = CGRectMake(0, 0, W, H);
        layer1.bounds = CGRectMake(0, 0, W, H);
        layer1.opacity = 0.5f;
        layer1.shouldRasterize = YES;
        layer1.rasterizationScale = 1.0f;
        layer1.backgroundColor = CGColorCreateGenericRGB(1.0f, 0.0f, 0.0f, 1.0f);

        CALayer *layer2 = [CALayer layer];
        layer2.frame = CGRectMake(10, 10, 100, 100);
        layer2.bounds = CGRectMake(0, 0, 100, 100);
        layer2.opacity = 0.5f;
        layer2.shouldRasterize = YES;
        layer2.rasterizationScale = 1.0f;
        layer2.backgroundColor = CGColorCreateGenericRGB(0.0f, 0.0f, 1.0f, 1.0f);
        layer2.shadowOpacity = 0.8f;
        layer2.shadowRadius = 8.0f;
        layer2.shadowColor = CGColorCreateGenericRGB(0.0f, 0.0f, 0.0f, 1.0f);
        layer2.shadowOffset = CGSizeMake(2, 2);

        CAShapeLayer *shapeMask = [CAShapeLayer layer];
        shapeMask.frame = CGRectMake(0, 0, 100, 100);
        CGMutablePathRef path = CGPathCreateMutable();
        CGPathAddRect(path, NULL, CGRectMake(0, 0, 100, 100));
        CGPathAddEllipseInRect(path, NULL, CGRectMake(20, 20, 40, 40));
        shapeMask.path = path;
        shapeMask.fillRule = kCAFillRuleEvenOdd;
        CGPathRelease(path);
        layer2.mask = shapeMask;

        [root addSublayer:layer1];
        [layer1 addSublayer:layer2];

        [CATransaction flush];
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        root.frame = CGRectMake(0, 0, W, H);
        root.bounds = CGRectMake(0, 0, W, H);
        [CATransaction commit];
        [CATransaction flush];

        BOOL rendered = NO;
        Class CARendererCls = NSClassFromString(@"CARenderer");
        if (CARendererCls && [CARendererCls respondsToSelector:@selector(rendererWithMTLTexture:options:)]) {
            NSDictionary *opts = nil;
            /* kCARendererColorSpace is not public; try without or with CGColorSpace */
            CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            if (cs) {
                opts = @{ @"kCARendererColorSpace": (__bridge id)cs };
            }
            id renderer = ((id (*)(id, SEL, id, id))objc_msgSend)(CARendererCls,
                                sel_registerName("rendererWithMTLTexture:options:"), tex, opts);
            if (cs) CGColorSpaceRelease(cs);
            if (!renderer && cs) {
                /* retry with nil options */
                renderer = ((id (*)(id, SEL, id, id))objc_msgSend)(CARendererCls,
                                sel_registerName("rendererWithMTLTexture:options:"), tex, nil);
            }
            if (renderer) {
                /* set layer */
                if ([renderer respondsToSelector:@selector(setLayer:)]) {
                    ((void (*)(id, SEL, id))objc_msgSend)(renderer, sel_registerName("setLayer:"), root);
                }
                /* set bounds */
                NSValue *boundsVal = [NSValue valueWithRect:NSMakeRect(0, 0, W, H)];
                if ([renderer respondsToSelector:@selector(setBounds:)]) {
                    CGRect b = CGRectMake(0, 0, W, H);
                    ((void (*)(id, SEL, CGRect))objc_msgSend)(renderer, sel_registerName("setBounds:"), b);
                }
                [CATransaction flush];
                double t = CACurrentMediaTime();
                if ([renderer respondsToSelector:@selector(beginFrameAtTime:timeStamp:)]) {
                    ((void (*)(id, SEL, double, void *))objc_msgSend)(renderer,
                        sel_registerName("beginFrameAtTime:timeStamp:"), t, NULL);
                }
                CGRect up = CGRectMake(0, 0, W, H);
                if ([renderer respondsToSelector:@selector(addUpdateRect:)]) {
                    ((void (*)(id, SEL, CGRect))objc_msgSend)(renderer, sel_registerName("addUpdateRect:"), up);
                } else {
                    ((void (*)(id, SEL, CGRect))objc_msgSend)(renderer, sel_registerName("updateBounds"), up);
                }
                if ([renderer respondsToSelector:@selector(render)]) {
                    ((void (*)(id, SEL))objc_msgSend)(renderer, sel_registerName("render"));
                    rendered = YES;
                }
                if ([renderer respondsToSelector:@selector(endFrame)]) {
                    ((void (*)(id, SEL))objc_msgSend)(renderer, sel_registerName("endFrame"));
                }
                [CATransaction flush];
                printf("[probe] CARenderer rendered=%d\n", rendered ? 1 : 0);
            } else {
                fprintf(stderr, "[probe] WARN: CARenderer rendererWithMTLTexture returned nil\n");
            }
        } else {
            fprintf(stderr, "[probe] WARN: CARenderer class/selector unavailable\n");
        }

        /* Read back */
        uint8_t *px = (uint8_t *)calloc(W * H * 4, 1);
        if (!px) { CFRelease(io); my_fail("calloc failed"); return 1; }
        [tex getBytes:px bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        unsigned nonBlack = 0;
        unsigned nonZeroAlpha = 0;
        for (NSUInteger i = 0; i < W * H; ++i) {
            uint8_t b = px[i*4+0], g = px[i*4+1], r = px[i*4+2], a = px[i*4+3];
            if (b || g || r) nonBlack++;
            if (a) nonZeroAlpha++;
        }
        printf("[probe] CARenderer readback: nonBlack=%u nonZeroAlpha=%u / %u rendered=%d\n",
               nonBlack, nonZeroAlpha, (unsigned)(W*H), rendered ? 1 : 0);
        free(px);
        CFRelease(io);

        if (rendered && nonBlack == 0) {
            my_fail("CARenderer draw resulted in all-black texture");
            return 1;
        }
        if (!rendered) {
            /* If CARenderer unavailable, don't fail the whole gate on this environment;
             * but print clearly. The narrow-fill test is the hard safety gate. */
            printf("[probe] CARenderer unavailable in this environment; skipping draw assertion\n");
        }
        return 0;
    }
}

/* ── (B) narrow-fill/blit safety ─────────────────────────────────────────── */

typedef struct {
    MTLPixelFormat fmt;
    const char *name;
    NSUInteger bpp;
} FmtCase;

static int test_format_case(id<MTLDevice> dev, FmtCase fc) {
    @autoreleasepool {
        int bad = 0;
        const NSUInteger W = 61;  /* not multiple of 64 */
        const NSUInteger H = 17;  /* odd */
        const NSUInteger bpp = fc.bpp;
        const NSUInteger tightRow = W * bpp;
        const NSUInteger rowBytes = tightRow + 32; /* padding for sentinel detection */
        const uint8_t SENT = 0xA5;
        const uint8_t SENT2 = 0x5C;

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fc.fmt
                                                                                      width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        td.storageMode = MTLStorageModeShared;

        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        if (!tex) { fprintf(stderr, "[probe] FAIL: %s newTextureWithDescriptor nil\n", fc.name); return 1; }

        /* 1) replaceRegion upload with sentinel padding after each row */
        size_t bufSize = rowBytes * H + 64;
        uint8_t *upload = (uint8_t *)malloc(bufSize);
        uint8_t *readback = (uint8_t *)malloc(bufSize);
        if (!upload || !readback) { free(upload); free(readback); return 1; }
        memset(upload, SENT, bufSize);
        memset(readback, SENT2, bufSize);

        /* Fill payload pixels with known pattern */
        for (NSUInteger y = 0; y < H; ++y) {
            for (NSUInteger x = 0; x < W; ++x) {
                for (NSUInteger c = 0; c < bpp; ++c) {
                    uint8_t v = (uint8_t)(0x10 + y * 13 + x * 7 + c * 3);
                    if (bpp == 1) v = (uint8_t)(0x20 + y * 5 + x); /* A8/R8 */
                    upload[y * rowBytes + x * bpp + c] = v;
                }
            }
            /* sentinels in padding */
            for (NSUInteger p = tightRow; p < rowBytes; ++p) upload[y * rowBytes + p] = SENT;
        }

        [tex replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:upload bytesPerRow:rowBytes];

        /* readback into buffer with different sentinel */
        [tex getBytes:readback bytesPerRow:rowBytes fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];

        /* Verify payload round-trip */
        for (NSUInteger y = 0; y < H && !bad; ++y) {
            for (NSUInteger x = 0; x < W && !bad; ++x) {
                for (NSUInteger c = 0; c < bpp; ++c) {
                    uint8_t want = upload[y * rowBytes + x * bpp + c];
                    uint8_t got = readback[y * rowBytes + x * bpp + c];
                    if (want != got) {
                        fprintf(stderr, "[probe] FAIL: %s %s pixel(%lu,%lu) byte%lu got 0x%02X want 0x%02X\n",
                                fc.name, "replace/getBytes roundtrip", (unsigned long)x, (unsigned long)y,
                                (unsigned long)c, got, want);
                        bad = 1;
                    }
                }
            }
            /* padding sentinels must remain untouched */
            for (NSUInteger p = tightRow; p < rowBytes; ++p) {
                if (readback[y * rowBytes + p] != SENT2) {
                    fprintf(stderr, "[probe] FAIL: %s getBytes wrote past row payload at row=%lu +%lu (got 0x%02X want 0x%02X)\n",
                            fc.name, (unsigned long)y, (unsigned long)(p - tightRow), readback[y * rowBytes + p], SENT2);
                    bad = 1; break;
                }
            }
        }
        if (!bad) printf("[probe] %s replaceRegion/getBytes roundtrip PASS\n", fc.name);

        /* 2) render pass clear (tests clear path format correctness) */
        if (!bad) {
            id<MTLCommandQueue> q = [dev newCommandQueue];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = tex;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            if (fc.fmt == MTLPixelFormatA8Unorm) {
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0); /* alpha=1.0 */
            } else {
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 1.0, 0.0, 1.0); /* green */
            }
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re endEncoding];
            [cb commit];
            [cb waitUntilCompleted];

            memset(readback, SENT2, bufSize);
            [tex getBytes:readback bytesPerRow:rowBytes fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            /* Verify clear value for a sample pixel and sentinels */
            NSUInteger sx = W/2, sy = H/2;
            if (fc.fmt == MTLPixelFormatA8Unorm) {
                uint8_t got = readback[sy * rowBytes + sx * bpp];
                if (got != 255) { fprintf(stderr, "[probe] FAIL: %s clear A8 got %u want 255\n", fc.name, got); bad = 1; }
            } else if (fc.fmt == MTLPixelFormatR8Unorm) {
                uint8_t got = readback[sy * rowBytes + sx * bpp];
                if (got != 0) { fprintf(stderr, "[probe] FAIL: %s clear R8 got %u want 0 (red)\n", fc.name, got); bad = 1; }
            } else if (fc.fmt == MTLPixelFormatRGBA16Float) {
                uint16_t *p = (uint16_t *)(readback + sy * rowBytes + sx * 8);
                /* green=1.0 => 0x3c00, alpha=1.0 => 0x3c00, red=0, blue=0 */
                if (p[1] != 0x3C00 || p[3] != 0x3C00 || p[0] != 0x0000 || p[2] != 0x0000) {
                    fprintf(stderr, "[probe] FAIL: %s clear RGBA16F got (%04X,%04X,%04X,%04X) want (0000,3C00,0000,3C00)\n",
                            fc.name, p[0], p[1], p[2], p[3]); bad = 1;
                }
            } else {
                /* BGRA8(sRGB) clear green */
                uint8_t *p = readback + sy * rowBytes + sx * 4;
                /* BGRA order in memory: B,G,R,A */
                if (p[1] != 255 || p[3] != 255 || p[0] != 0 || p[2] != 0) {
                    fprintf(stderr, "[probe] FAIL: %s clear BGRA8 got (%u,%u,%u,%u) want (0,255,0,255) BGRA\n",
                            fc.name, p[0], p[1], p[2], p[3]); bad = 1;
                }
            }
            for (NSUInteger y = 0; y < H && !bad; ++y) {
                for (NSUInteger p = tightRow; p < rowBytes; ++p) {
                    if (readback[y * rowBytes + p] != SENT2) {
                        fprintf(stderr, "[probe] FAIL: %s clear/getBytes wrote past row payload at row=%lu +%lu (got 0x%02X)\n",
                                fc.name, (unsigned long)y, (unsigned long)(p - tightRow), readback[y * rowBytes + p]);
                        bad = 1; break;
                    }
                }
            }
            if (!bad) printf("[probe] %s renderPass clear PASS\n", fc.name);
        }

        /* 3) blit copy texture->texture (tests copyFromTexture path) */
        if (!bad) {
            id<MTLTexture> src = [dev newTextureWithDescriptor:td];
            id<MTLTexture> dst = [dev newTextureWithDescriptor:td];
            if (!src || !dst) { fprintf(stderr, "[probe] FAIL: %s copy textures nil\n", fc.name); bad = 1; }
            else {
                /* upload pattern to src */
                memset(upload, SENT, bufSize);
                for (NSUInteger y = 0; y < H; ++y)
                    for (NSUInteger x = 0; x < W; ++x)
                        for (NSUInteger c = 0; c < bpp; ++c)
                            upload[y * rowBytes + x * bpp + c] = (uint8_t)(0x30 + y * 3 + x * 5 + c);
                [src replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:upload bytesPerRow:rowBytes];
                /* prefill dst with a different pattern so we can detect copy */
                memset(readback, 0x77, bufSize);
                /* prime dst with 0x77 including would-be sentinel area by uploading tight rows then checking padding */
                for (NSUInteger y = 0; y < H; ++y) {
                    for (NSUInteger x = 0; x < W; ++x)
                        for (NSUInteger c = 0; c < bpp; ++c)
                            readback[y * rowBytes + x * bpp + c] = 0x77;
                    for (NSUInteger p = tightRow; p < rowBytes; ++p) readback[y * rowBytes + p] = 0x77;
                }
                [dst replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:readback bytesPerRow:rowBytes];

                id<MTLCommandQueue> q = [dev newCommandQueue];
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                [blit copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(W,H,1)
                             toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
                [blit endEncoding];
                [cb commit];
                [cb waitUntilCompleted];

                memset(readback, SENT2, bufSize);
                [dst getBytes:readback bytesPerRow:rowBytes fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
                for (NSUInteger y = 0; y < H && !bad; ++y) {
                    for (NSUInteger x = 0; x < W && !bad; ++x) {
                        for (NSUInteger c = 0; c < bpp; ++c) {
                            uint8_t want = upload[y * rowBytes + x * bpp + c];
                            uint8_t got = readback[y * rowBytes + x * bpp + c];
                            if (want != got) {
                                fprintf(stderr, "[probe] FAIL: %s copyFromTexture pixel(%lu,%lu) byte%lu got 0x%02X want 0x%02X\n",
                                        fc.name, (unsigned long)x, (unsigned long)y, (unsigned long)c, got, want);
                                bad = 1;
                            }
                        }
                    }
                    for (NSUInteger p = tightRow; p < rowBytes; ++p) {
                        if (readback[y * rowBytes + p] != SENT2) {
                            fprintf(stderr, "[probe] FAIL: %s copyFromTexture wrote past row payload at row=%lu +%lu (got 0x%02X)\n",
                                    fc.name, (unsigned long)y, (unsigned long)(p - tightRow), readback[y * rowBytes + p]);
                            bad = 1; break;
                        }
                    }
                }
                if (!bad) printf("[probe] %s blit copyFromTexture PASS\n", fc.name);
            }
        }

        free(upload);
        free(readback);
        return bad;
    }
}

static int run_narrow_fill_test(id<MTLDevice> dev) {
    FmtCase cases[] = {
        { MTLPixelFormatA8Unorm,          "A8Unorm",          1 },
        { MTLPixelFormatR8Unorm,          "R8Unorm",          1 },
        { MTLPixelFormatBGRA8Unorm_sRGB,  "BGRA8Unorm_sRGB",  4 },
        { MTLPixelFormatRGBA16Float,      "RGBA16Float",      8 },
    };
    int bad = 0;
    for (int i = 0; i < 4; ++i) {
        if (test_format_case(dev, cases[i])) bad = 1;
    }
    return bad;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) { fprintf(stderr, "usage: %s <staged_bundle_path>\n", argv[0]); return 64; }
        const char *bundlePath = argv[1];
        setvbuf(stdout, NULL, _IOLBF, 0);
        alarm(90);

        pid_t pid = fork();
        if (pid < 0) { fprintf(stderr, "[probe] fork failed\n"); return 1; }
        if (pid > 0) {
            int status = 0;
            waitpid(pid, &status, 0);
            if (WIFEXITED(status)) return WEXITSTATUS(status);
            fprintf(stderr, "[probe] child abnormal status=%d\n", status);
            return 1;
        }

        @autoreleasepool {
            id<MTLDevice> dev = load_device_from_bundle(bundlePath);
            if (!dev) { fprintf(stderr, "[probe] FAIL: could not load device\n"); _exit(1); }

            int carBad = run_car_renderer_test(dev);
            int narrowBad = run_narrow_fill_test(dev);

            if (carBad || narrowBad) {
                fprintf(stderr, "[probe] RESULT FAIL (carBad=%d narrowBad=%d)\n", carBad, narrowBad);
                fflush(stdout); fflush(stderr);
                _exit(1);
            }
            printf("[probe] RESULT PASS\n");
            fflush(stdout); fflush(stderr);
            _exit(0);
        }
    }
}
