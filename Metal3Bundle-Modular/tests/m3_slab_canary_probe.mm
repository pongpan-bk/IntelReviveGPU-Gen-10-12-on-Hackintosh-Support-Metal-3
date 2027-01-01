// m3_slab_canary_probe.mm — Slab sub-allocation canary + HW offset probe.
// Runs ONLY against the staged bundle passed in argv[1] (never /Library/GPUBundles).
// Proves:
//   1) Multiple GEM buffers share slab handles with distinct 4KB-aligned subOff.
//   2) selector 26 (fillBuffer) on subOff != 0 slices writes ONLY the requested
//      local range and never touches neighbor slices in the same slab.
//   3) Kernel sel 4 (ReadGEM from slab GEM base) sees the same bytes at subOff+off
//      as the CPU mapping -> physical address math agrees with kernel view.
//   4) selector 25 (copyFromTexture:toTexture:) between slab-backed GEM textures
//      with subOff != 0 lands on exact (x,y) rects without touching neighbors.
// Forked child with alarm(90) so a hang can never wedge the caller.

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include <objc/runtime.h>
#include <mach/mach.h>
#include <emmintrin.h>
#include <unistd.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void flush_cpu(const void *p, size_t n) {
    uintptr_t a = (uintptr_t)p & ~(uintptr_t)63;
    uintptr_t end = ((uintptr_t)p + n + 63) & ~(uintptr_t)63;
    for (uintptr_t q = a; q < end; q += 64) _mm_clflush((const void *)q);
    _mm_mfence();
}

static uint64_t read_gem_qword(io_connect_t conn, uint64_t handle, uint64_t off) {
    uint64_t in[2] = { handle, off }, out[1] = { 0 };
    uint32_t cnt = 1;
    if (IOConnectCallScalarMethod(conn, 4 /* ReadGEM */, in, 2, out, &cnt) != KERN_SUCCESS || cnt < 1)
        return ~0ULL;
    return out[0];
}

static uint64_t obj_u64(id obj, const char *selName) {
    SEL s = sel_registerName(selName);
    if (![obj respondsToSelector:s]) return ~0ULL;
    NSMethodSignature *sig = [obj methodSignatureForSelector:s];
    NSInvocation *inv = [NSInvocation invocationWithMethodSignature:sig];
    [inv setSelector:s];
    [inv invokeWithTarget:obj];
    uint64_t v = 0;
    [inv getReturnValue:&v];
    return v;
}

static int run_child(const char *bundlePath) {
    alarm(90);
    @autoreleasepool {
        NSBundle *b = [NSBundle bundleWithPath:@(bundlePath)];
        NSError *err = nil;
        if (!b || ![b loadAndReturnError:&err]) {
            printf("[child] bundle load FAILED: %s\n", err.description.UTF8String);
            return 2;
        }
        NSString *wantImg = [[b executablePath] stringByResolvingSymlinksInPath];
        Class devCls = nil;
        unsigned int ncls = 0;
        Class *clist = objc_copyClassList(&ncls);
        for (unsigned int i = 0; i < ncls; ++i) {
            if (!clist[i] || strcmp(class_getName(clist[i]), "MyIntelGPUMTLDevice") != 0) continue;
            const char *img = class_getImageName(clist[i]);
            if (img && [[@(img) stringByResolvingSymlinksInPath] isEqualToString:wantImg])
                devCls = clist[i];
        }
        if (clist) free(clist);
        if (!devCls) { printf("[child] staged devCls NOT found\n"); return 3; }
        SEL createSel = sel_registerName("createDevice");
        id dev = ((id (*)(id, SEL))method_getImplementation(class_getClassMethod(devCls, createSel)))(devCls, createSel);
        if (!dev) { printf("[child] createDevice -> nil\n"); return 4; }
        printf("[child] dev=%s bundle=%s\n", class_getName(object_getClass(dev)), bundlePath);

        io_connect_t conn = 0;
        {
            SEL s = sel_registerName("gemConnectionForCommands");
            NSMethodSignature *sig = [dev methodSignatureForSelector:s];
            NSInvocation *inv = [NSInvocation invocationWithMethodSignature:sig];
            [inv setSelector:s];
            [inv invokeWithTarget:dev];
            unsigned int c32 = 0;
            [inv getReturnValue:&c32];
            conn = (io_connect_t)c32;
        }
        if (!conn) { printf("[child] no gem connection\n"); return 5; }

        int pass = 0, fail = 0;
        #define CHECK(cond, ...) do { if (cond) { pass++; } else { fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

        // ── Test A: slab-packed buffers + selector 26 fills ──
        const NSUInteger lens[4] = { 8192, 12288, 8192, 16384 };
        id<MTLBuffer> bufs[4];
        uint64_t handles[4], subOffs[4];
        uint8_t *cpus[4];
        for (int i = 0; i < 4; ++i) {
            bufs[i] = [dev newBufferWithLength:lens[i] options:MTLResourceStorageModeShared];
            handles[i] = [(id)bufs[i] respondsToSelector:sel_registerName("gemHandle")] ? obj_u64(bufs[i], "gemHandle") : 0;
            subOffs[i] = obj_u64(bufs[i], "gemSubOff");
            cpus[i] = (uint8_t *)[bufs[i] contents];
            printf("[A] b%d len=%lu handle=0x%llx subOff=0x%llx cpu=%p\n",
                   i, (unsigned long)lens[i], (unsigned long long)handles[i],
                   (unsigned long long)subOffs[i], cpus[i]);
            CHECK(bufs[i] != nil && handles[i] != 0 && cpus[i] != NULL, "b%d GEM-backed", i);
        }
        BOOL shareSlab = NO, hasNonZeroSub = NO;
        for (int i = 0; i < 4; ++i) {
            if (subOffs[i] != 0) hasNonZeroSub = YES;
            for (int j = i + 1; j < 4; ++j) {
                if (handles[i] == handles[j]) {
                    if (subOffs[i] != subOffs[j] &&
                        cpus[j] - cpus[i] == (ptrdiff_t)(subOffs[j] - subOffs[i]))
                        shareSlab = YES;
                    else
                        CHECK(NO, "b%d/b%d share handle but cpu/subOff mismatch", i, j);
                }
            }
        }
        CHECK(shareSlab, "slab pool sub-allocated shared handles");
        CHECK(hasNonZeroSub, "at least one buffer has subOff != 0");

        const uint8_t basePat[4] = { 0x11, 0x22, 0x33, 0x44 };
        for (int i = 0; i < 4; ++i) { memset(cpus[i], basePat[i], lens[i]); flush_cpu(cpus[i], lens[i]); }

        id<MTLCommandQueue> q = [dev newCommandQueue];
        CHECK(q != nil, "newCommandQueue non-nil");
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit fillBuffer:bufs[1] range:NSMakeRange(128, 8192) value:0xAA];   // subOff!=0 slice
        [blit fillBuffer:bufs[3] range:NSMakeRange(0, 4096) value:0x55];     // local 0 on subOff!=0 slice
        [blit fillBuffer:bufs[2] range:NSMakeRange(4096, 1024) value:0x77];  // neighbor of b1
        [blit fillBuffer:bufs[0] range:NSMakeRange(64, 256) value:0x66];     // b0 slice
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "A cb status=%lu err=%s",
              (unsigned long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "none");

        const NSUInteger r1lo = 128, r1hi = 128 + 8192, r3hi = 4096, r2lo = 4096, r2hi = 5120, r0lo = 64, r0hi = 320;
        int mism0 = 0, mism1 = 0, mism2 = 0, mism3 = 0;
        for (NSUInteger k = 0; k < lens[0]; ++k) if (cpus[0][k] != (k >= r0lo && k < r0hi ? 0x66 : basePat[0])) mism0++;
        for (NSUInteger k = 0; k < lens[1]; ++k) if (cpus[1][k] != (k >= r1lo && k < r1hi ? 0xAA : basePat[1])) mism1++;
        for (NSUInteger k = 0; k < lens[2]; ++k) if (cpus[2][k] != (k >= r2lo && k < r2hi ? 0x77 : basePat[2])) mism2++;
        for (NSUInteger k = 0; k < lens[3]; ++k) if (cpus[3][k] != (k < r3hi ? 0x55 : basePat[3])) mism3++;
        CHECK(mism0 == 0, "b0 neighbor canary mismatches=%d (sel26 overwrote neighbor!)", mism0);
        CHECK(mism1 == 0, "b1 fill mismatches=%d", mism1);
        CHECK(mism2 == 0, "b2 fill/canary mismatches=%d", mism2);
        CHECK(mism3 == 0, "b3 fill/canary mismatches=%d", mism3);
        printf("[A] buffer byte mismatches: b0=%d b1=%d b2=%d b3=%d\n", mism0, mism1, mism2, mism3);

        // Kernel sel 4 cross-check from GEM base + subOff + localOffset
        uint64_t kwIn = read_gem_qword(conn, handles[1], subOffs[1] + 128);
        uint64_t kwPre = read_gem_qword(conn, handles[1], subOffs[1] + 120);
        uint64_t kwB0 = read_gem_qword(conn, handles[0], subOffs[0]);
        CHECK(kwIn == 0xAAAAAAAAAAAAAAAAULL, "sel4 b1@subOff+128 = 0x%llx (expected AA..)", (unsigned long long)kwIn);
        CHECK(kwPre == 0x2222222222222222ULL, "sel4 b1@subOff+120 = 0x%llx (expected 22.. neighbor guard)", (unsigned long long)kwPre);
        CHECK(kwB0 == 0x1111111111111111ULL, "sel4 b0@subOff+0 = 0x%llx (expected 11.. untouched)", (unsigned long long)kwB0);

        // ── Test B: selector 25 texture rects on slab-backed textures ──
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:64 height:64 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> t2 = [dev newTextureWithDescriptor:td];
        CHECK(t0 && t1 && t2, "textures created");

        // Source pattern: byte0=x, byte1=y, byte2=(x^y), byte3=0xFF (BGRA byte order irrelevant as unique tag)
        uint8_t srcPix[64 * 64 * 4];
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x) {
                uint8_t *p = &srcPix[(y * 64 + x) * 4];
                p[0] = (uint8_t)x; p[1] = (uint8_t)y; p[2] = (uint8_t)(x ^ y); p[3] = 0xFF;
            }
        [t0 replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:srcPix bytesPerRow:64 * 4];
        uint8_t fillC[64 * 64 * 4], fillD[64 * 64 * 4];
        memset(fillC, 0xC3, sizeof(fillC));
        memset(fillD, 0xD7, sizeof(fillD));
        [t1 replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:fillC bytesPerRow:64 * 4];
        [t2 replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:fillD bytesPerRow:64 * 4];

        id<MTLCommandBuffer> cb2 = [q commandBuffer];
        id<MTLBlitCommandEncoder> bl2 = [cb2 blitCommandEncoder];
        // Both t0,t1,t2 will lazily GEM-allocate from slab pool (subOff != 0 for all
        // since slab bump already advanced past buffers above).
        [bl2 copyFromTexture:t0 sourceSlice:0 sourceLevel:0
                sourceOrigin:MTLOriginMake(5, 7, 0) sourceSize:MTLSizeMake(20, 12, 1)
                   toTexture:t1 destinationSlice:0 destinationLevel:0
            destinationOrigin:MTLOriginMake(11, 13, 0)];
        [bl2 copyFromTexture:t1 sourceSlice:0 sourceLevel:0
                sourceOrigin:MTLOriginMake(11, 13, 0) sourceSize:MTLSizeMake(20, 12, 1)
                   toTexture:t2 destinationSlice:0 destinationLevel:0
            destinationOrigin:MTLOriginMake(3, 4, 0)];
        [bl2 endEncoding];
        [cb2 commit];
        [cb2 waitUntilCompleted];
        CHECK(cb2.status == MTLCommandBufferStatusCompleted, "B cb2 status=%lu err=%s",
              (unsigned long)cb2.status, cb2.error ? cb2.error.localizedDescription.UTF8String : "none");

        uint8_t out1[64 * 64 * 4] = {0}, out2[64 * 64 * 4] = {0}, out0[64 * 64 * 4] = {0};
        [t1 getBytes:out1 bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
        [t2 getBytes:out2 bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
        [t0 getBytes:out0 bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];

        int bad1 = 0, bad2 = 0, bad0 = 0;
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x) {
                const uint8_t *e1 = (x >= 11 && x < 31 && y >= 13 && y < 25)
                    ? &srcPix[((y - 13 + 7) * 64 + (x - 11 + 5)) * 4] : &fillC[(y * 64 + x) * 4];
                const uint8_t *e2 = (x >= 3 && x < 23 && y >= 4 && y < 16)
                    ? &srcPix[((y - 4 + 7) * 64 + (x - 3 + 5)) * 4] : &fillD[(y * 64 + x) * 4];
                if (memcmp(&out1[(y * 64 + x) * 4], e1, 4) != 0) bad1++;
                if (memcmp(&out2[(y * 64 + x) * 4], e2, 4) != 0) bad2++;
                if (memcmp(&out0[(y * 64 + x) * 4], &srcPix[(y * 64 + x) * 4], 4) != 0) bad0++;
            }
        CHECK(bad1 == 0, "t1 rect pixels/canary bad=%d (sel25 subOff rect wrong?)", bad1);
        CHECK(bad2 == 0, "t2 chained rect pixels/canary bad=%d", bad2);
        CHECK(bad0 == 0, "t0 source untouched bad=%d", bad0);
        printf("[B] texture bad pixels: t1=%d t2=%d t0=%d\n", bad1, bad2, bad0);

        // Re-verify neighbor slab buffers after texture BCS traffic
        int afterBufBad = 0;
        for (NSUInteger k = 0; k < lens[2]; ++k)
            if (cpus[2][k] != (k >= r2lo && k < r2hi ? 0x77 : basePat[2])) afterBufBad++;
        CHECK(afterBufBad == 0, "b2 buffer canary after texture BCS bad=%d", afterBufBad);

        printf("RESULT: SLAB CANARY %s (pass=%d fail=%d)\n", fail == 0 ? "PASS" : "FAIL", pass, fail);
        fflush(stdout);
        return fail == 0 ? 0 : 1;
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) { fprintf(stderr, "usage: %s <staged_bundle_path>\n", argv[0]); return 64; }
        pid_t pid = fork();
        if (pid == 0) _exit(run_child(argv[1]));
        int st = 0;
        if (waitpid(pid, &st, 0) < 0) return 65;
        if (WIFEXITED(st)) {
            printf("[parent] child exit=%d\n", WEXITSTATUS(st));
            return WEXITSTATUS(st);
        }
        printf("[parent] child terminated by signal %d\n", WTERMSIG(st));
        return 66;
    }
}
