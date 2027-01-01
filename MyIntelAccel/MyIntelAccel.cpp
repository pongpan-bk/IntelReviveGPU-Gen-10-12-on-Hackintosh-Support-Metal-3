/*
 * MyIntelAccel -- companion DRM/accelerator gate for MyIntelGPU.
 *
 * Phase C1 items 7-10:
 *   7. A separate companion kext (third bundle) so MyIntelGPU.kext keeps its
 *      220,000 B budget untouched.
 *   8. A real PE_parse_boot_argn("myaccel") gate plus the 'XGDR' user client.
 *   9. Selector 0 = 3 scalars in (minor, cmd, userArg) -> 1 scalar out (errno),
 *      bridged to MyIntelGPU for GEM map/unmap and completion-fence arm/wait.
 *  10. Built and deployed next to MyIntelGPU/MyIntelAGDC by the All-in-One
 *      script (see MyIntelAccel/Makefile and .github/workflows/build.yml).
 *
 * Parent class decision -- DELIBERATE: MyIntelAccel derives from IOService,
 * NOT from IOAccelerator / IOGraphicsAccelerator2.
 *   - Eight earlier experiments proved that publishing an IOAccelerator-family
 *     node during bring-up makes SkyLight/CoreDisplay walk the GPU display-pipe
 *     path and crash-loop WindowServer (SIGSEGV on a NULL surface blit).
 *   - The family classes also assume Apple-initialized internal state
 *     (memory, command queue, shared memory, fences). A stub cannot satisfy
 *     that ABI, and forwarding unknown WindowServer client types into
 *     IOGraphicsAccelerator2::newUserClient would touch uninitialized state.
 *   - A plain IOService is not enumerated as a GPU, so it cannot trigger the
 *     compositor path. It can still receive IOServiceOpen() calls, which is
 *     exactly the observation surface this phase needs.
 *
 * Client policy (newUserClient):
 *   type == 'XGDR' (0x58474452)  -> MyIntelAccelXgdrClient
 *   anything else               -> record in IORegistry "AccelClientTrace"
 *                                  and return kIOReturnUnsupported directly.
 *                                  super::newUserClient is NEVER called.
 *
 * Selector 0 ABI ('XGDR'):
 *   in  scalars: [0]=minor (slot 0..7), [1]=cmd, [2]=userArg
 *   out scalars: [0]=errno (0 only on real success; ENOTSUP=45 otherwise)
 *
 *   cmd 0x40 GEM map    : userArg = byte size -> allocates GEM + MapGTT on a
 *                         private MyIntelGPUClient and stores it in slot.
 *   cmd 0x41 GEM unmap  : releases the slot's provider client (its stop()
 *                         destroys the GEM buffers and flushes the GGTT).
 *   cmd 0x42 fence arm  : snapshots MyIntelGPU's BCS0 completion counter.
 *   cmd 0x43 fence wait : userArg = timeout ms; waits for the counter to move
 *                         past the snapshot (ETIMEDOUT=60 on expiry).
 *   cmd 0x44 GEM submit : forwards the slot's buffer to SubmitRing (sel 3).
 *   cmd 0x45 wsmark set : userArg = frame marker (low 32 bits); stores it as
 *                         this client's completion marker (monotonic: a
 *                         smaller value is rejected EINVAL). This is the
 *                         userspace completion signal a future GPUBundles
 *                         plugin raises when its command buffer retires;
 *                         the marker name follows the WindowServer-side
 *                         convention of one marker per presented frame.
 *   cmd 0x46 wsmark get : out[1] = current marker (needs scalarOutputCount
 *                         >= 2; older callers requesting 1 output are
 *                         unaffected). errno in out[0] as usual.
 *   cmd 0x47 wsmark wait: userArg packs target frame in bits [31:0] and
 *                         timeout ms in bits [63:32]; waits until the
 *                         stored marker >= target (ETIMEDOUT=60 on expiry,
 *                         timeout clamped like fence wait).
 *
 * GPUBundles note (WTLIntelGfx/XeGfx architecture): on macOS 15+ a Metal
 * plugin does NOT need /System/Library/Extensions (sealed) -- the
 * accelerator personality names it as
 * MetalPluginName = ../../../Library/GPUBundles/NVMTLDriver there. This
 * kext deliberately publishes NO MetalPluginName and no IOAccelerator
 * node yet (withhold pattern): WindowServer must not discover a plugin
 * until the /Library/GPUBundles plugin can actually receive
 * CoreDisplay's default.metallib AIR bitcode. Until then XGDR above is
 * the whole data path.
 *
 * The provider bridge goes through public IOService/IOUserClient virtual
 * methods only -- MyIntelAccel.kext does not link against MyIntelGPU symbols,
 * so MyIntelGPU.kext is not rebuilt or resized by this feature.
 *
 * Boot args:
 *   myaccel=0  emergency off from the OpenCore picker (loader returns false).
 *   myaccel=2  stub-only: the XGDR client exists but every cmd returns ENOTSUP.
 *   default 1  bridge enabled, deferred until MyIntelGPU is ready and quiet.
 */

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/graphics/IOAccelerator.h>
#include "MyIntelDisplayFamily.hpp"
#include "MyIntelDisplayPipe.hpp"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <mach/kmod.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>

#define ACCELLOG(fmt, ...) IOLog("MGPU [ACCEL] " fmt "\n", ##__VA_ARGS__)

#define MYACCEL_BUNDLE_ID "com.pongpan-bk.MyIntelAccel"

/* 'XGDR' -- the only client type this accelerator gate accepts. */
#define kMyAccelClientTypeXGDR 0x58474452u
#define kMyAccelClientTypeMetal 5u

/* Selector 0 commands (Phase C1 item 9). */
#define kMyAccelCmdGemMap     0x40u
#define kMyAccelCmdGemUnmap   0x41u
#define kMyAccelCmdFenceArm   0x42u
#define kMyAccelCmdFenceWait  0x43u
#define kMyAccelCmdGemSubmit  0x44u
#define kMyAccelCmdWsMarkSet  0x45u
#define kMyAccelCmdWsMarkGet  0x46u
#define kMyAccelCmdWsMarkWait 0x47u
#define kMyAccelCmdMtlArm     0x48u

/* errno values returned in scalarOutput[0]. */
#define kMyAccelErrnoOK        0u
#define kMyAccelErrnoNoEnt     2u
#define kMyAccelErrnoEIO       5u
#define kMyAccelErrnoNoMem     12u
#define kMyAccelErrnoBusy      16u
#define kMyAccelErrnoInval     22u
#define kMyAccelErrnoNotSup    45u
#define kMyAccelErrnoTimedOut  60u

enum {
    kAccelMaxSlots    = 8,
    kAccelGemMinBytes = 4096u,
    kAccelGemMaxBytes = 32u << 20,     /* one slot                     */
    kAccelGemTotalMax = 128u << 20,    /* all slots of one client      */
    kAccelFenceMaxMs  = 5000u          /* clamp a blocking fence wait  */
};

/* ── _kmod_info ───────────────────────────────────────────────────────────
 * libkmod.a (MacKernelSDK) provides the __start/__stop wrapper that refers
 * to this symbol.  Do not declare _start/_stop here (duplicate symbol).
 * ────────────────────────────────────────────────────────────────────── */
extern "C" {
static kern_return_t myaccel_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
static kern_return_t myaccel_stop(kmod_info_t *, void *)  { return KERN_SUCCESS; }

#ifndef MYACCEL_VERSION
#define MYACCEL_VERSION "5.0.463"
#endif

kmod_info_t kmod_info = {
    0,                                /* next            */
    1,                                /* info_version    = KMOD_INFO_VERSION */
    static_cast<uint32_t>(-1),        /* id              */
    MYACCEL_BUNDLE_ID,                /* name            = CFBundleIdentifier */
    MYACCEL_VERSION,                  /* version         = CFBundleVersion   */
    -1,                               /* reference_count */
    0,                                /* reference_list  */
    0,                                /* address         */
    0,                                /* size            */
    0,                                /* hdr_size        */
    myaccel_start,                    /* start           */
    myaccel_stop                      /* stop            */
};
} /* extern "C" */

/* ── Trace ───────────────────────────────────────────────────────────────
 * kind 0 = newUserClient type (ret is an IOReturn)
 * kind 1 = XGDR selector      (ret is an errno)
 * Coalesced by (kind, code, ret) so a retry storm cannot hide earlier types.
 * ────────────────────────────────────────────────────────────────────── */
#pragma pack(push, 1)
struct MyAccelTraceEntry {
    uint32_t kind;
    uint32_t code;
    int32_t  pid;
    uint32_t ret;
    uint32_t count;
};
#pragma pack(pop)
static_assert(sizeof(MyAccelTraceEntry) == 20, "accel trace entry size");

enum { kAccelTraceMax = 16 };

static SInt64 gAccelRejects     = 0;
static SInt64 gAccelXgdrClients = 0;
static SInt64 gAccelXgdrCalls   = 0;

/* 0 = off (loader never starts), 1 = bridge, 2 = stub-only */
static int gAccelMode = 1;

class MyIntelAccelXgdrClient;

/* ── MyIntelAccel -- plain IOService node (see the header comment) ─────── */
class MyIntelAccel : public IOService {
    OSDeclareDefaultStructors(MyIntelAccel)

public:
    virtual bool     init(OSDictionary *dictionary = nullptr) APPLE_KEXT_OVERRIDE;
    virtual bool     start(IOService *provider) APPLE_KEXT_OVERRIDE;
    virtual void     stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    virtual void     free() APPLE_KEXT_OVERRIDE;
    virtual IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                   OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;

    void traceClient(uint32_t kind, uint32_t code, int pid, uint32_t ret);
    void noteXgdr(uint32_t selector, int pid, uint32_t errnoResult);

private:
    IOLock           *fTraceLock;
    unsigned          fTraceCount;
    MyAccelTraceEntry fTrace[kAccelTraceMax];
};
OSDefineMetaClassAndStructors(MyIntelAccel, IOService)

static int gAccelMtlMode = 0;
static MyIntelAccel *myAccelGetInstance(void);
static uint32_t myAccelMtlControl(uint64_t userArg, uint64_t *outValue);

bool MyIntelAccel::init(OSDictionary *dictionary)
{
    if (!IOService::init(dictionary)) return false;
    fTraceLock  = IOLockAlloc();
    fTraceCount = 0;
    for (unsigned i = 0; i < kAccelTraceMax; i++) {
        fTrace[i].kind = fTrace[i].code = fTrace[i].ret = fTrace[i].count = 0;
        fTrace[i].pid = -1;
    }
    return fTraceLock != nullptr;
}

bool MyIntelAccel::start(IOService *provider)
{
    if (!provider) return false;

    const OSMetaClass *mc = provider->getMetaClass();
    const char *providerClass = mc ? mc->getClassName() : "?";

    /* The parent must be the GPU service.  Anything else (notably an
     * IOAccelerator-family object we did not initialize) is refused. */
    if (!provider->metaCast("MyIntelGPU")) {
        ACCELLOG("provider class=%s is not MyIntelGPU -- refusing to start", providerClass);
        return false;
    }
    if (!IOService::start(provider)) {
        ACCELLOG("IOService::start failed on %s", providerClass);
        return false;
    }

    setProperty("AccelBundleID",      MYACCEL_BUNDLE_ID);
    setProperty("AccelParentClass",   providerClass);
    setProperty("AccelBaseClass",     "IOService");
    setProperty("AccelFamilyABI",     false);
    setProperty("AccelMode",          (unsigned long long)gAccelMode, 32);
    setProperty("AccelMtlMode",       (unsigned long long)gAccelMtlMode, 32);
    setProperty("AccelXgdrType",      (unsigned long long)kMyAccelClientTypeXGDR, 32);
    setProperty("AccelXgdrClients",   (unsigned long long)0, 64);
    setProperty("AccelXgdrCalls",     (unsigned long long)0, 64);
    setProperty("AccelXgdrLastPid",   (unsigned long long)0, 32);
    setProperty("AccelXgdrLastCmd",   (unsigned long long)0, 32);
    setProperty("AccelXgdrLastErrno", (unsigned long long)0, 32);
    setProperty("AccelClientRejects", (unsigned long long)0, 64);

    ACCELLOG("start on %s (parent class=%s, base IOService, no family ABI, mode=%d)",
             provider->getName(), providerClass, gAccelMode);
    return true;
}

void MyIntelAccel::stop(IOService *provider)
{
    ACCELLOG("stop");
    IOService::stop(provider);
}

void MyIntelAccel::free()
{
    if (fTraceLock) { IOLockFree(fTraceLock); fTraceLock = nullptr; }
    IOService::free();
}

void MyIntelAccel::traceClient(uint32_t kind, uint32_t code, int pid, uint32_t ret)
{
    if (!fTraceLock) return;

    IOLockLock(fTraceLock);
    unsigned i = 0;
    for (; i < fTraceCount; i++) {
        if (fTrace[i].kind == kind && fTrace[i].code == code && fTrace[i].ret == ret) {
            fTrace[i].count++;
            fTrace[i].pid = pid;
            break;
        }
    }
    if (i == fTraceCount) {
        if (fTraceCount < kAccelTraceMax) {
            fTraceCount++;
        } else {
            for (unsigned j = 1; j < kAccelTraceMax; j++) fTrace[j - 1] = fTrace[j];
        }
        MyAccelTraceEntry *e = &fTrace[fTraceCount - 1];
        e->kind  = kind;
        e->code  = code;
        e->pid   = pid;
        e->ret   = ret;
        e->count = 1;
    }
    OSData *d = OSData::withBytes(fTrace, fTraceCount * sizeof(MyAccelTraceEntry));
    IOLockUnlock(fTraceLock);

    if (d) { setProperty("AccelClientTrace", d); d->release(); }
}

void MyIntelAccel::noteXgdr(uint32_t selector, int pid, uint32_t errnoResult)
{
    OSAddAtomic64(1, &gAccelXgdrCalls);
    traceClient(1, selector, pid, errnoResult);
    setProperty("AccelXgdrCalls",     (unsigned long long)gAccelXgdrCalls, 64);
    setProperty("AccelXgdrLastPid",   (unsigned long long)(pid < 0 ? 0 : pid), 32);
    setProperty("AccelXgdrLastCmd",   (unsigned long long)selector, 32);
    setProperty("AccelXgdrLastErrno", (unsigned long long)errnoResult, 32);
}

static void myAccelTypeChars(UInt32 type, char out[5])
{
    for (int i = 0; i < 4; i++) {
        uint8_t c = (uint8_t)(type >> ((3 - i) * 8));
        out[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
    }
    out[4] = 0;
}

/* ── MyIntelAccelXgdrClient -- 'XGDR' selector 0 ─────────────────────────── */
class MyIntelAccelXgdrClient : public IOUserClient {
    OSDeclareDefaultStructors(MyIntelAccelXgdrClient)

public:
    struct GemSlot {
        IOUserClient *client;
        uint64_t      handle;
        uint64_t      ggtt;
        uint32_t      bytes;
        bool          active;
    };
    struct FenceSlot {
        bool     armed;
        uint64_t snapshot;
    };

    virtual bool     start(IOService *provider) APPLE_KEXT_OVERRIDE;
    virtual bool     initWithTask(task_t owningTask, void *securityToken,
                                  UInt32 type, OSDictionary *properties) APPLE_KEXT_OVERRIDE;
    virtual void     stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                                    IOExternalMethodDispatch *dispatch,
                                    OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
    virtual IOReturn clientClose() APPLE_KEXT_OVERRIDE;
    virtual void     free() APPLE_KEXT_OVERRIDE;

private:
    IOUserClient *openProviderClient();
    IOReturn      refreshCompleted(uint64_t *completed);
    uint32_t      ioctlGemMap(uint32_t slot, uint64_t bytes);
    uint32_t      ioctlGemUnmap(uint32_t slot);
    uint32_t      ioctlGemSubmit(uint32_t slot);
    uint32_t      ioctlFenceArm(uint32_t slot);
    uint32_t      ioctlFenceWait(uint32_t slot, uint64_t timeoutMs);
    uint32_t      ioctlWsMarkSet(uint32_t marker);
    uint32_t      ioctlWsMarkWait(uint32_t target, uint64_t timeoutMs);
    uint32_t      dispatchIoctl(uint32_t minor, uint32_t cmd, uint64_t userArg,
                                uint64_t *outValue);
    void          releaseBridge();

    MyIntelAccel  *fAccel;
    int            fPid;
    UInt32         fType;
    UInt32         fCalls;
    int            fMode;
    uint64_t       fGemBytes;
    uint64_t       fWsMark;
    GemSlot        fGem[kAccelMaxSlots];
    FenceSlot      fFence[kAccelMaxSlots];
    IOUserClient  *fTelemetryClient;
};
OSDefineMetaClassAndStructors(MyIntelAccelXgdrClient, IOUserClient)

static void myAccelArgs(IOExternalMethodArguments *a,
                        uint64_t *in, uint32_t inCount,
                        uint64_t *out, uint32_t outCount)
{
    uint8_t *p = (uint8_t *)a;
    for (unsigned i = 0; i < sizeof(*a); i++) p[i] = 0;
    a->version           = kIOExternalMethodArgumentsCurrentVersion;
    a->scalarInput       = in;
    a->scalarInputCount  = inCount;
    a->scalarOutput      = out;
    a->scalarOutputCount = outCount;
}

bool MyIntelAccelXgdrClient::start(IOService *provider)
{
    if (!IOUserClient::start(provider)) return false;
    fAccel = OSDynamicCast(MyIntelAccel, provider);
    if (!fAccel) fAccel = myAccelGetInstance();
    return true;
}

bool MyIntelAccelXgdrClient::initWithTask(task_t owningTask, void *securityToken,
                                      UInt32 type, OSDictionary *properties)
{
    if (!IOUserClient::initWithTask(owningTask, securityToken, type, properties)) {
        ACCELLOG("client initWithTask: super failed");
        return false;
    }
    fAccel           = nullptr;
    /* proc_selfpid() is declared in kpi.bsd's sys/proc.h; the caller of
     * IOServiceOpen() runs in the client process context. */
    fPid             = proc_selfpid();
    fType            = type;
    fCalls           = 0;
    fMode            = gAccelMode;
    fGemBytes        = 0;
    fWsMark          = 0;
    fTelemetryClient = nullptr;
    for (unsigned i = 0; i < kAccelMaxSlots; i++) {
        fGem[i].client = nullptr;
        fGem[i].handle = fGem[i].ggtt = 0;
        fGem[i].bytes  = 0;
        fGem[i].active = false;
        fFence[i].armed    = false;
        fFence[i].snapshot = 0;
    }
    ACCELLOG("XGDR client init pid=%d type=0x%08x mode=%d", fPid, (unsigned)fType, fMode);
    return true;
}

IOUserClient *MyIntelAccelXgdrClient::openProviderClient()
{
    IOService *gpu = fAccel ? fAccel->getProvider() : nullptr;
    if (!gpu) return nullptr;

    IOUserClient *uc = nullptr;
    const IOReturn kr = gpu->newUserClient(kernel_task, nullptr, 0x100, nullptr, &uc);
    if (kr != kIOReturnSuccess || !uc) {
        ACCELLOG("provider newUserClient failed kr=0x%x uc=%p", (unsigned)kr, uc);
        return nullptr;
    }
    return uc;
}

IOReturn MyIntelAccelXgdrClient::refreshCompleted(uint64_t *completed)
{
    if (!completed) return kIOReturnBadArgument;
    if (!fTelemetryClient) {
        fTelemetryClient = openProviderClient();
        if (!fTelemetryClient) return kIOReturnNotReady;
    }

    uint64_t out[7] = {0, 0, 0, 0, 0, 0, 0};
    IOExternalMethodArguments a;
    myAccelArgs(&a, nullptr, 0, out, 7);
    const IOReturn kr = fTelemetryClient->externalMethod(28, &a, nullptr, nullptr, nullptr);
    if (kr == kIOReturnSuccess) *completed = out[1]; /* BCS0 completed */
    return kr;
}

uint32_t MyIntelAccelXgdrClient::ioctlGemMap(uint32_t slot, uint64_t bytes)
{
    if (slot >= kAccelMaxSlots) return kMyAccelErrnoInval;
    if (fGem[slot].active)      return kMyAccelErrnoBusy;
    if (bytes < kAccelGemMinBytes || bytes > kAccelGemMaxBytes) return kMyAccelErrnoInval;
    bytes = (bytes + 4095ull) & ~4095ull;
    if (fGemBytes + bytes > kAccelGemTotalMax) return kMyAccelErrnoNoMem;

    IOUserClient *uc = openProviderClient();
    if (!uc) return kMyAccelErrnoNotSup;

    uint64_t in[1]  = {bytes};
    uint64_t out[1] = {0};
    IOExternalMethodArguments a;
    myAccelArgs(&a, in, 1, out, 1);
    IOReturn kr = uc->externalMethod(0, &a, nullptr, nullptr, nullptr); /* AllocGEM */
    if (kr != kIOReturnSuccess || out[0] == 0) {
        ACCELLOG("GEM alloc failed kr=0x%x handle=0x%llx", (unsigned)kr,
                 (unsigned long long)out[0]);
        uc->terminate(kIOServiceRequired);
        uc->release();
        return (kr == kIOReturnNoMemory || kr == kIOReturnNoSpace)
                   ? kMyAccelErrnoNoMem : kMyAccelErrnoEIO;
    }
    const uint64_t handle = out[0];

    in[0]  = handle;
    out[0] = 0;
    myAccelArgs(&a, in, 1, out, 1);
    kr = uc->externalMethod(1, &a, nullptr, nullptr, nullptr); /* MapGTT */
    if (kr != kIOReturnSuccess || out[0] == 0) {
        ACCELLOG("GEM MapGTT failed kr=0x%x handle=0x%llx", (unsigned)kr,
                 (unsigned long long)handle);
        uc->terminate(kIOServiceRequired);
        uc->release();
        return kMyAccelErrnoEIO;
    }

    fGem[slot].client = uc;
    fGem[slot].handle = handle;
    fGem[slot].ggtt   = out[0];
    fGem[slot].bytes  = (uint32_t)bytes;
    fGem[slot].active = true;
    fGemBytes        += bytes;
    ACCELLOG("GEM map slot=%u bytes=%u handle=0x%llx ggtt=0x%llx",
             slot, (unsigned)bytes, (unsigned long long)handle,
             (unsigned long long)out[0]);
    return kMyAccelErrnoOK;
}

uint32_t MyIntelAccelXgdrClient::ioctlGemUnmap(uint32_t slot)
{
    if (slot >= kAccelMaxSlots) return kMyAccelErrnoInval;
    if (!fGem[slot].active)     return kMyAccelErrnoNoEnt;

    IOUserClient *uc = fGem[slot].client;
    const uint32_t bytes = fGem[slot].bytes;
    fGemBytes -= bytes;
    fGem[slot].client = nullptr;
    fGem[slot].handle = fGem[slot].ggtt = 0;
    fGem[slot].bytes  = 0;
    fGem[slot].active = false;

    /* The provider client's stop() destroys the GEM buffers and flushes the
     * GGTT.  Terminate asynchronously: this ioctl runs on the caller's thread
     * and must not wait on IOKit's termination lock. */
    if (uc) { uc->terminate(kIOServiceRequired); uc->release(); }
    ACCELLOG("GEM unmap slot=%u bytes=%u", slot, (unsigned)bytes);
    return kMyAccelErrnoOK;
}

/* 0x44 GEM submit: forward the mapped buffer to the provider's SubmitRing
 * (selector 3). This is the first real data-path command on the XGDR bridge:
 * a userspace program can map, submit and (via the provider's read selector)
 * observe GPU-written memory without any Apple-private accelerator ABI. */
uint32_t MyIntelAccelXgdrClient::ioctlGemSubmit(uint32_t slot)
{
    if (slot >= kAccelMaxSlots) return kMyAccelErrnoInval;
    if (!fGem[slot].active || !fGem[slot].client) return kMyAccelErrnoNoEnt;

    uint64_t in[1]  = { fGem[slot].handle };
    uint64_t out[1] = { 0 };
    IOExternalMethodArguments a;
    myAccelArgs(&a, in, 1, out, 1);
    IOReturn kr = fGem[slot].client->externalMethod(3, &a, nullptr, nullptr, nullptr); /* SubmitRing */
    if (kr != kIOReturnSuccess) {
        ACCELLOG("GEM SubmitRing failed kr=0x%x slot=%u", (unsigned)kr, slot);
        return kMyAccelErrnoEIO;
    }
    ACCELLOG("GEM SubmitRing slot=%u handle=0x%llx", slot,
             (unsigned long long)fGem[slot].handle);
    return kMyAccelErrnoOK;
}

uint32_t MyIntelAccelXgdrClient::ioctlFenceArm(uint32_t slot)
{
    if (slot >= kAccelMaxSlots) return kMyAccelErrnoInval;
    uint64_t completed = 0;
    if (refreshCompleted(&completed) != kIOReturnSuccess) return kMyAccelErrnoNotSup;
    fFence[slot].armed    = true;
    fFence[slot].snapshot = completed;
    ACCELLOG("fence arm slot=%u at %llu", slot, (unsigned long long)completed);
    return kMyAccelErrnoOK;
}

uint32_t MyIntelAccelXgdrClient::ioctlFenceWait(uint32_t slot, uint64_t timeoutMs)
{
    if (slot >= kAccelMaxSlots)      return kMyAccelErrnoInval;
    if (!fFence[slot].armed)         return kMyAccelErrnoNoEnt;
    if (timeoutMs > kAccelFenceMaxMs) timeoutMs = kAccelFenceMaxMs;

    const uint64_t target = fFence[slot].snapshot;
    uint64_t spent = 0;
    for (;;) {
        uint64_t completed = 0;
        if (refreshCompleted(&completed) == kIOReturnSuccess && completed > target) {
            fFence[slot].armed = false;
            return kMyAccelErrnoOK;
        }
        if (spent >= timeoutMs) break;
        uint64_t slice = 10;
        if (slice > timeoutMs - spent) slice = timeoutMs - spent;
        IOSleep((unsigned)slice);
        spent += slice;
    }
    return kMyAccelErrnoTimedOut;
}

/* wsmark: per-client monotonic completion marker (frame sequence). The
 * future /Library/GPUBundles plugin raises it from userspace when its
 * command buffer retires; wsmark wait is the completion poll a presenter
 * performs instead of a fence snapshot against a ring it does not own. */
uint32_t MyIntelAccelXgdrClient::ioctlWsMarkSet(uint32_t marker)
{
    if ((uint64_t)marker < fWsMark) return kMyAccelErrnoInval;
    fWsMark = marker;
    ACCELLOG("wsmark set %u", (unsigned)marker);
    return kMyAccelErrnoOK;
}

uint32_t MyIntelAccelXgdrClient::ioctlWsMarkWait(uint32_t target, uint64_t timeoutMs)
{
    if (timeoutMs > kAccelFenceMaxMs) timeoutMs = kAccelFenceMaxMs;
    uint64_t spent = 0;
    for (;;) {
        if (fWsMark >= (uint64_t)target) return kMyAccelErrnoOK;
        if (spent >= timeoutMs) break;
        uint64_t slice = 10;
        if (slice > timeoutMs - spent) slice = timeoutMs - spent;
        IOSleep((unsigned)slice);
        spent += slice;
    }
    return kMyAccelErrnoTimedOut;
}

uint32_t MyIntelAccelXgdrClient::dispatchIoctl(uint32_t minor, uint32_t cmd, uint64_t userArg,
                                               uint64_t *outValue)
{
    /* Stub-only mode: the client exists to observe ABI traffic, nothing runs. */
    if (fMode == 2) return kMyAccelErrnoNotSup;

    switch (cmd) {
    case kMyAccelCmdGemMap:    return ioctlGemMap(minor, userArg);
    case kMyAccelCmdGemUnmap:  return ioctlGemUnmap(minor);
    case kMyAccelCmdFenceArm:  return ioctlFenceArm(minor);
    case kMyAccelCmdFenceWait: return ioctlFenceWait(minor, userArg);
    case kMyAccelCmdGemSubmit: return ioctlGemSubmit(minor);
    case kMyAccelCmdWsMarkSet: return ioctlWsMarkSet((uint32_t)userArg);
    case kMyAccelCmdWsMarkGet:
        if (outValue) *outValue = fWsMark;
        return kMyAccelErrnoOK;
    case kMyAccelCmdWsMarkWait:
        return ioctlWsMarkWait((uint32_t)userArg, userArg >> 32);
    case kMyAccelCmdMtlArm:
        return myAccelMtlControl(userArg, outValue);
    default:                  return kMyAccelErrnoNotSup;
    }
}

void MyIntelAccelXgdrClient::releaseBridge()
{
    for (unsigned i = 0; i < kAccelMaxSlots; i++) {
        if (fGem[i].client) {
            fGem[i].client->terminate(kIOServiceRequired);
            fGem[i].client->release();
        }
        fGem[i].client = nullptr;
        fGem[i].handle = fGem[i].ggtt = 0;
        fGem[i].bytes  = 0;
        fGem[i].active = false;
        fFence[i].armed    = false;
        fFence[i].snapshot = 0;
    }
    if (fTelemetryClient) {
        fTelemetryClient->terminate(kIOServiceRequired);
        fTelemetryClient->release();
        fTelemetryClient = nullptr;
    }
    fGemBytes = 0;
    fWsMark   = 0;
}

IOReturn MyIntelAccelXgdrClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                                            IOExternalMethodDispatch *dispatch,
                                            OSObject *target, void *reference)
{
    (void)dispatch;
    (void)target;
    (void)reference;

    if (!arguments) return kIOReturnBadArgument;
    fCalls++;

    /* Selector 9 (M2C handshake): set API name. Accept the structure input but
     * never store it; log a bounded preview for diagnostics only. */
    if (selector == 9) {
        if (!arguments->structureInput || arguments->structureInputSize == 0) {
            if (fAccel) fAccel->noteXgdr(selector, fPid, kMyAccelErrnoInval);
            return kIOReturnBadArgument;
        }
        char nameBuf[33];
        uint32_t n = arguments->structureInputSize;
        if (n > 32) n = 32;
        /* Copy bounded bytes then NUL-terminate; never read past structureInputSize. */
        const uint8_t *src = (const uint8_t *)arguments->structureInput;
        for (uint32_t i = 0; i < n; i++) {
            uint8_t c = src[i];
            nameBuf[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
        }
        nameBuf[n] = '\0';
        ACCELLOG("XGDR sel9 pid=%d len=%u name='%.32s'", fPid,
                 (unsigned)arguments->structureInputSize, nameBuf);
        if (arguments->scalarOutput && arguments->scalarOutputCount >= 1)
            arguments->scalarOutput[0] = 0;
        if (fAccel) fAccel->noteXgdr(selector, fPid, 0);
        return kIOReturnSuccess;
    }

    /* Selector 2 (M2C handshake): device caps. Zero-fill a bounded output and
     * place a fixed, non-pointer ASCII name at offset 0x48. */
    if (selector == 2) {
        if (!arguments->structureOutput || arguments->structureOutputSize < (0x48u + 24u)) {
            if (fAccel) fAccel->noteXgdr(selector, fPid, kMyAccelErrnoInval);
            return kIOReturnBadArgument;
        }
        uint32_t cap = (uint32_t)arguments->structureOutputSize;
        if (cap > 600u) cap = 600u;
        bzero(arguments->structureOutput, cap);

        static const char kDevName[] = "MyIntelGPUMTLDevice";
        /* structureOutputSize already >= 0x48 + 24 and cap is clamped to that
         * range, so the name (19 chars + NUL) fits within bounds. */
        char *dst = (char *)arguments->structureOutput + 0x48;
        uint32_t maxName = cap - 0x48u;
        uint32_t i = 0;
        while (kDevName[i] != '\0' && (i + 1u) < maxName) {
            dst[i] = kDevName[i];
            i++;
        }
        dst[i] = '\0';

        if (arguments->scalarOutput && arguments->scalarOutputCount >= 1)
            arguments->scalarOutput[0] = 0;
        if (fAccel) fAccel->noteXgdr(selector, fPid, 0);
        ACCELLOG("XGDR sel2 pid=%d caps=%u -> ok", fPid, (unsigned)cap);
        return kIOReturnSuccess;
    }

    if (selector != 0) {
        if (arguments->scalarOutput && arguments->scalarOutputCount >= 1)
            arguments->scalarOutput[0] = kMyAccelErrnoNotSup;
        if (fAccel) fAccel->noteXgdr(selector, fPid, kMyAccelErrnoNotSup);
        return kIOReturnSuccess;
    }

    if (arguments->scalarInputCount != 3 || !arguments->scalarInput ||
        arguments->scalarOutputCount < 1 || !arguments->scalarOutput) {
        if (arguments->scalarOutput && arguments->scalarOutputCount >= 1)
            arguments->scalarOutput[0] = kMyAccelErrnoInval;
        return kIOReturnBadArgument;
    }

    const uint32_t minor   = (uint32_t)arguments->scalarInput[0];
    const uint32_t cmd     = (uint32_t)arguments->scalarInput[1];
    const uint64_t userArg = arguments->scalarInput[2];

    uint64_t outValue = 0;
    const uint32_t errnoResult = dispatchIoctl(minor, cmd, userArg, &outValue);
    arguments->scalarOutput[0] = errnoResult;
    if (arguments->scalarOutputCount >= 2) arguments->scalarOutput[1] = outValue;
    if (fAccel) fAccel->noteXgdr(cmd, fPid, errnoResult);

    if (fCalls <= 16) {
        ACCELLOG("XGDR sel0 pid=%d minor=%u cmd=0x%x arg=0x%llx -> errno=%u",
                 fPid, minor, cmd, (unsigned long long)userArg, errnoResult);
    }
    /* ioctl convention: the transport call succeeds and errno carries the
     * result.  errno is never 0 unless the command really succeeded. */
    return kIOReturnSuccess;
}

IOReturn MyIntelAccelXgdrClient::clientClose()
{
    terminate();
    return kIOReturnSuccess;
}

void MyIntelAccelXgdrClient::stop(IOService *provider)
{
    releaseBridge();
    IOUserClient::stop(provider);
}

void MyIntelAccelXgdrClient::free()
{
    releaseBridge();
    IOUserClient::free();
}

/* Defined after the client class (it allocates a complete MyIntelAccelXgdrClient). */
IOReturn MyIntelAccel::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                     OSDictionary *properties, IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    (void)owningTask;

    const int pid = proc_selfpid();

    if (type == kMyAccelClientTypeXGDR) {
        MyIntelAccelXgdrClient *client = OSTypeAlloc(MyIntelAccelXgdrClient);
        if (!client) return kIOReturnNoMemory;
        if (!client->initWithTask(owningTask, securityID, type, properties)) {
            client->release();
            return kIOReturnError;
        }
        if (!client->attach(this)) {
            client->release();
            return kIOReturnError;
        }
        if (!client->start(this)) {
            client->detach(this);
            client->release();
            return kIOReturnError;
        }
        *handler = client;

        OSAddAtomic64(1, &gAccelXgdrClients);
        traceClient(0, type, pid, (uint32_t)kIOReturnSuccess);
        setProperty("AccelXgdrClients", (unsigned long long)gAccelXgdrClients, 64);
        setProperty("AccelXgdrLastPid", (unsigned long long)(pid < 0 ? 0 : pid), 32);
        ACCELLOG("XGDR client pid=%d accepted (mode=%d)", pid, gAccelMode);
        return kIOReturnSuccess;
    }

    /* Everything else is refused here.  In particular this method never
     * calls an accelerator-family newUserClient, because MyIntelAccel does
     * not inherit from IOAccelerator / IOGraphicsAccelerator2. */
    char chars[5];
    myAccelTypeChars(type, chars);
    traceClient(0, type, pid, (uint32_t)kIOReturnUnsupported);
    OSAddAtomic64(1, &gAccelRejects);
    setProperty("AccelClientRejects", (unsigned long long)gAccelRejects, 64);
    setProperty("AccelLastClientType", (unsigned long long)type, 32);
    ACCELLOG("reject client type=0x%08x ('%s') pid=%d -> unsupported",
             (unsigned)type, chars, pid);
    return kIOReturnUnsupported;
}

/* ── Loader: waits for MyIntelGPU to be ready and quiet ──────────────────
 * Runs from IOResources so it can start before the GPU kext.  It never
 * touches the GPU's internals -- it only reads public properties.
 * ────────────────────────────────────────────────────────────────────── */
enum {
    kAccelPollMs      = 50,    /* poll period (fast publish before WS scan) */
    kAccelStablePolls = 3,     /* 3 * 50 ms = 150 ms quiet window           */
    kAccelMaxPolls    = 1200   /* 60 s safety timeout (scaled)              */
};

static thread_call_t  gAccelCall   = nullptr;
static SInt32         gAccelBusy   = 0;
static int            gAccelWant   = 0;
static unsigned       gAccelPolls  = 0;
static unsigned       gAccelStable = 0;
static uint64_t       gAccelSig    = 0;
static MyIntelAccel  *gAccel       = nullptr;

static uint64_t myAccelPropValue(IOService *svc, const char *key)
{
    uint64_t v = 0;
    OSObject *o = svc->copyProperty(key);
    if (OSNumber *n = OSDynamicCast(OSNumber, o)) {
        v = n->unsigned64BitValue();
    } else if (OSBoolean *b = OSDynamicCast(OSBoolean, o)) {
        v = b->getValue() ? 1 : 2;
    } else if (OSString *s = OSDynamicCast(OSString, o)) {
        const char *c = s->getCStringNoCopy();
        while (c && *c) v = v * 131 + (uint8_t)*c++;
    } else if (OSData *d = OSDynamicCast(OSData, o)) {
        const uint8_t *p = (const uint8_t *)d->getBytesNoCopy();
        for (unsigned i = 0; p && i < d->getLength() && i < 64; i++) v = v * 131 + p[i];
    } else {
        v = 3; /* absent */
    }
    OSSafeReleaseNULL(o);
    return v;
}

/* Stable fingerprint of everything MyIntelGPU publishes during bring-up.
 * RCS-Status + VRAM,totalMB are verified present on this THIN_BRIDGE boot;
 * IOFBTimingWords is included because it is published by
 * probeFirmwareDisplay() and changes if the firmware probe re-runs. */
static uint64_t myAccelSignature(IOService *gpu)
{
    static const char *keys[] = {
        "RCS-Status", "RCS-GGTT", "RCS-MMIO",
        "BCS0RingInitialized", "BCS0RingStatus",
        "VCS0RingInitialized", "VCS2RingInitialized",
        "VECS0RingInitialized",
        "VRAM,totalMB", "BootFBEnabledPlanes", "FwDisplayProbe", "IOFBTimingWords",
        "GuCReady", "RPS-Status"
    };

    uint64_t h = 1469598103934665603ull;
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        h ^= myAccelPropValue(gpu, keys[i]);
        h *= 1099511628211ull;
        h ^= (uint64_t)i;
        h *= 1099511628211ull;
    }
    h ^= (uint64_t)gpu->getBusyState();
    h *= 1099511628211ull;
    h ^= gpu->isInactive() ? 2 : 1;
    h *= 1099511628211ull;
    return h;
}

static void myAccelArm(void)
{
    if (!gAccelCall) return;
    uint64_t delay = 0, fire = 0;
    nanoseconds_to_absolutetime((uint64_t)kAccelPollMs * 1000000ull, &delay);
    clock_get_uptime(&fire);
    fire += delay;
    thread_call_enter_delayed(gAccelCall, fire);
}

#define kMyAccelGPUBundlePath "../../../Library/GPUBundles/MyIntelGPUMTLDriver"
#define kMyAccelGPUPluginClass "MTLIGAccelDevice"

/*
 * MyIntelAccelMTL is the IOAccelerator node WindowServer/GPUWrangler discovers.
 *
 * 5.0.470: it now derives from the real family base IOGraphicsAccelerator2 so
 * the IOAccelDisplayMachine / IOAccelDisplayPipe classes can be owned by this
 * node (the family display ABI is hard-wired to an IOGraphicsAccelerator2
 * pointer).  GPU command submission still uses the private 'XGDR'/type-5
 * user-client bridge below -- the family GL/CL/context/resource stack is not
 * used -- so the 17 pure-virtual family factories are safe minimal stubs.
 * The heavy IOGraphicsAccelerator2::start is deliberately NOT called: the
 * working IOService/IOAccelerator start path is retained, and the display
 * machine/pipe are brought up manually from a deferred normal thread
 * (MyIntelDisplayPipeBoot), matching the proven IrisXe hand-off sequence.
 */
class MyIntelAccelMTL : public IOGraphicsAccelerator2 {
    OSDeclareDefaultStructors(MyIntelAccelMTL)

public:
    virtual bool     start(IOService *provider) APPLE_KEXT_OVERRIDE;
    virtual void     stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    virtual IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                   OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
    virtual OSObject *copyProperty(const OSSymbol *aKey) const APPLE_KEXT_OVERRIDE;
    virtual bool     serializeProperties(OSSerialize *s) const APPLE_KEXT_OVERRIDE;
    void             setPluginArmed(bool armed);
    bool             isPluginArmed(void) const;

    /* Slots 270/271 are NOT exported by IOAcceleratorFamily2 (per the
     * reconstructed ABI), so they must be defined in this kext. */
    virtual uint64_t tmpTotalVRAM() APPLE_KEXT_OVERRIDE { return 0; }
    virtual uint64_t totalTextureMemory() APPLE_KEXT_OVERRIDE { return 0; }

    /* ---- IOGraphicsAccelerator2 required pure-virtual surface (17) ---- */
    virtual MY_DP_SLOT_RET getStampMemory(unsigned int *idx) APPLE_KEXT_OVERRIDE
    { if (idx) *idx = 0; return 0; }
    virtual MY_DP_SLOT_RET newEventMachine() APPLE_KEXT_OVERRIDE { return 0; }
    virtual MY_DP_SLOT_RET createUserGPUTask() APPLE_KEXT_OVERRIDE { return 0; }
    virtual void populateAccelConfig(IOAccelConfig *cfg) APPLE_KEXT_OVERRIDE
    {
        /* Same minimal capability block the reference ports hand the family;
         * the display-only path reads only a few of these fields. */
        if (!cfg) return;
        UInt8 *c = reinterpret_cast<UInt8 *>(cfg);
        *(const char **)(c + 0x00) = "Intel Gen12 Iris Xe (MyIntel thin bridge)";
        *(UInt32 *)(c + 0x08) = 0x480000u;
        *(UInt64 *)(c + 0x0c) = 7;
        *(UInt64 *)(c + 0x14) = 0x2000000000ULL;
        *(UInt64 *)(c + 0x20) = 0x40000000ULL;
        *(UInt64 *)(c + 0x28) = 0x100000000008ULL;
        *(UInt32 *)(c + 0x30) = 0x40004000u;
        *(UInt8  *)(c + 0x47) = 1;
        *(UInt32 *)(c + 0x5c) = 4;
        *(UInt32 *)(c + 0x64) = 2;
        *(UInt64 *)(c + 0x68) = 0x10000000aULL;
    }
    virtual bool configureDevice(IOPCIDevice *pci) APPLE_KEXT_OVERRIDE
    { (void)pci; return true; } /* MyIntelGPU.kext owns PCI/BAR/bus-master */
    virtual void teardownDevice(IOPCIDevice *pci) APPLE_KEXT_OVERRIDE { (void)pci; }
    virtual MY_DP_SLOT_RET createKernelGPUTask() APPLE_KEXT_OVERRIDE { return 0; }
    virtual MY_DP_SLOT_RET newDisplayMachine() APPLE_KEXT_OVERRIDE
    { return (MY_DP_SLOT_RET)MyIntelDisplayMachineCreate(this); }
    virtual MY_DP_SLOT_RET newGLContext() APPLE_KEXT_OVERRIDE { return 0; }
    virtual MY_DP_SLOT_RET newCLContext() APPLE_KEXT_OVERRIDE { return 0; }
    virtual MY_DP_SLOT_RET newSurface() APPLE_KEXT_OVERRIDE { return 0; }
    virtual MY_DP_SLOT_RET new2DContext() APPLE_KEXT_OVERRIDE { return 0; }
    virtual MY_DP_SLOT_RET newVideoContext() APPLE_KEXT_OVERRIDE { return 0; }
    virtual MY_DP_SLOT_RET newSysMemory() APPLE_KEXT_OVERRIDE { return 0; }
    virtual MY_DP_SLOT_RET newVidMemory() APPLE_KEXT_OVERRIDE { return 0; }
    virtual MY_DP_SLOT_RET newResource() APPLE_KEXT_OVERRIDE { return 0; }
    virtual MY_DP_SLOT_RET newMemoryMap() APPLE_KEXT_OVERRIDE { return 0; }

    /* Display pipe factory (slot 291): family found_framebuffer() calls this. */
    virtual OSObject *createDisplayPipe(IOFramebuffer *fb,
                                        unsigned int index) APPLE_KEXT_OVERRIDE
    { return MyIntelDisplayPipeCreate(this, nullptr, fb, index); }
    virtual OSObject *newDisplayPipe() APPLE_KEXT_OVERRIDE { return nullptr; }

private:
    OSDictionary *makePerformanceStatistics(void) const;
    UInt8     fAppleTailGuard[512]; /* absorb any Tahoe family ivar growth */
    IOAccelID fAccelID;
    bool      fAccelIDValid;
};
OSDefineMetaClassAndStructors(MyIntelAccelMTL, IOGraphicsAccelerator2)

static MyIntelAccelMTL *gAccelMtl = nullptr;

static MyIntelAccel *myAccelGetInstance(void)
{
    return gAccel;
}

void MyIntelAccelMTL::setPluginArmed(bool armed)
{
    if (armed) {
        setProperty("MetalPluginClassName", kMyAccelGPUPluginClass);
        setProperty("MetalPluginName", kMyAccelGPUBundlePath);
        setProperty("AccelMtlArmed", true);
        ACCELLOG("MTL node armed: MetalPluginName=%s", kMyAccelGPUBundlePath);
    } else {
        removeProperty("MetalPluginName");
        setProperty("AccelMtlArmed", false);
        ACCELLOG("MTL node withheld: MetalPluginName removed");
    }
}

bool MyIntelAccelMTL::isPluginArmed(void) const
{
    return getProperty("MetalPluginName") != nullptr;
}

bool MyIntelAccelMTL::start(IOService *provider)
{
    if (!provider || !provider->metaCast("MyIntelGPU")) {
        ACCELLOG("MTL node refused non-MyIntelGPU provider");
        return false;
    }
    if (!IOAccelerator::start(provider)) {
        ACCELLOG("IOAccelerator::start failed");
        return false;
    }

    fAccelID = 0;
    fAccelIDValid = (IOAccelerator::createAccelID(0, &fAccelID) == kIOReturnSuccess);

    setProperty("model", "Intel Iris Xe Graphics (Raptor Lake-U)");
    const uint32_t vid = 0x8086u, did = 0xA7ACu;
    OSData *vd = OSData::withBytes(&vid, sizeof(vid));
    if (vd) { setProperty("vendor-id", vd); vd->release(); }
    OSData *dd = OSData::withBytes(&did, sizeof(did));
    if (dd) { setProperty("device-id", dd); dd->release(); }

    /* Stats.app GPU.framework InfoReader reads IOPCIPrimaryMatch/IOPCIMatch
     * (string) from the IOAccelerator node and uses them to resolve the PCI
     * GPU identity; missing these causes it to treat PerformanceStatistics as
     * unavailable and show 0% even when the dict is populated and changing.
     * Format matches macOS PCI primary-match convention: 0x<DEVID><VENDID>. */
    setProperty("IOPCIPrimaryMatch", "0xA7AC8086");
    setProperty("IOPCIMatch", "0xA7AC8086");
    setProperty("IOClass", "MyIntelAccelMTL");
    setProperty("IOAcceleratorClassName", "MyIntelAccelMTL");
    setProperty("IOPrimaryMatchingProperty", "IOPCIPrimaryMatch");

    setProperty("IOMatchCategory", "IOAccelerator");
    /* 5.0.471: keep IOGLBundleName OFF by default to match le-pre-462
     * (no GL renderer bundle claim from this node unless explicitly needed). */
    // setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
    setProperty("IOAccelRevision", 2ULL, 32);
    setProperty("IOAccelIndex", 0ULL, 32);
    setProperty("MetalPluginClassName", kMyAccelGPUPluginClass);
    setProperty("AccelMtlBootMode", (unsigned long long)gAccelMtlMode, 32);

    /* Mode 1 withholds MetalPluginName at boot so WindowServer comes up cleanly;
     * Mode 2 publishes MetalPluginName immediately. */
    setPluginArmed(gAccelMtlMode >= 2);

    /* 5.0.470: tell WindowServer/CoreDisplay this accelerator owns modern
     * display pipes.  Published before registerService() so the very first
     * GPUWrangler/IOPresentment scan sees it. */
    MyIntelDisplayPipePublishCapabilities(this);

    /* Deferred, thread-based framebuffer -> display-machine hand-off (never
     * done inline in start/IOKit matching: the reference ports froze there). */
    MyIntelDisplayPipeBoot(this);

    ACCELLOG("MTL node started (accelID=%s%u, bootMode=%d, armed=%d, dp=%d)",
             fAccelIDValid ? "" : "invalid/", (unsigned)fAccelID,
             gAccelMtlMode, gAccelMtlMode >= 2 ? 1 : 0,
             MyIntelDisplayPipeEnabled());
    return true;
}

void MyIntelAccelMTL::stop(IOService *provider)
{
    if (fAccelIDValid) {
        IOAccelerator::releaseAccelID(0, fAccelID);
        fAccelIDValid = false;
    }
    IOAccelerator::stop(provider);
}

IOReturn MyIntelAccelMTL::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                        OSDictionary *properties, IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;

    /* Accept 'XGDR' and type-5 Metal M2C handshake only; never forward unknown
     * compositor types to IOAccelerator::newUserClient. */
    if (type == kMyAccelClientTypeXGDR || type == kMyAccelClientTypeMetal) {
        MyIntelAccelXgdrClient *client = OSTypeAlloc(MyIntelAccelXgdrClient);
        if (!client) return kIOReturnNoMemory;
        if (!client->initWithTask(owningTask, securityID, type, properties)) {
            client->release();
            return kIOReturnError;
        }
        if (!client->attach(this)) {
            client->release();
            return kIOReturnError;
        }
        if (!client->start(this)) {
            client->detach(this);
            client->release();
            return kIOReturnError;
        }
        *handler = client;
        return kIOReturnSuccess;
    }
    return kIOReturnUnsupported;
}

OSDictionary *MyIntelAccelMTL::makePerformanceStatistics(void) const {
    /* Delegate to MyIntelGPU (provider) which has ring/GEM access. */
    IOService *prov = const_cast<MyIntelAccelMTL *>(this)->getProvider();
    if (prov) {
        const OSSymbol *key = OSSymbol::withCStringNoCopy("PerformanceStatistics");
        if (key) {
            OSObject *o = prov->copyProperty(key);
            key->release();
            OSDictionary *d = OSDynamicCast(OSDictionary, o);
            if (d)
                return d; /* refcount 1 from copyProperty */
            OSSafeReleaseNULL(o);
        }
    }
    /* Fallback: minimal dict so Stats.app sees non-n/a values. */
    OSDictionary *dict = OSDictionary::withCapacity(9);
    if (!dict)
        return nullptr;
    auto addU32 = [&](const char *k, uint32_t v) {
        OSNumber *n = OSNumber::withNumber((uint64_t)v, 32);
        if (n) { dict->setObject(k, n); n->release(); }
    };
    auto addU64 = [&](const char *k, uint64_t v) {
        OSNumber *n = OSNumber::withNumber(v, 64);
        if (n) { dict->setObject(k, n); n->release(); }
    };
    addU32("Device Utilization %", 0);
    addU32("GPU Activity(%)", 0);
    addU32("Renderer Utilization %", 0);
    addU32("Tiler Utilization %", 0);
    addU32("Blitter Utilization %", 0);
    addU64("In use system memory", 0);
    addU64("Alloc system memory", 0);
    addU64("vramUsedBytes", 0);
    addU64("vramFreeBytes", 0);
    return dict;
}

OSObject *MyIntelAccelMTL::copyProperty(const OSSymbol *aKey) const {
    if (aKey && aKey->isEqualTo("PerformanceStatistics")) {
        if (OSDictionary *d = makePerformanceStatistics())
            return d;
    }
    return IOAccelerator::copyProperty(aKey);
}

bool MyIntelAccelMTL::serializeProperties(OSSerialize *s) const {
    if (OSDictionary *d = makePerformanceStatistics()) {
        const_cast<MyIntelAccelMTL *>(this)->setProperty("PerformanceStatistics", d);
        d->release();
    }
    return IOAccelerator::serializeProperties(s);
}

static uint32_t myAccelMtlControl(uint64_t userArg, uint64_t *outValue)
{
    if (userArg == 2ull) {
        uint64_t state = 0;
        if (gAccelMtl) state = gAccelMtl->isPluginArmed() ? 2ull : 1ull;
        if (outValue) *outValue = state;
        return kMyAccelErrnoOK;
    }
    if (!gAccelMtl) return kMyAccelErrnoNoEnt;
    if (userArg == 0ull) {
        gAccelMtl->setPluginArmed(false);
        if (outValue) *outValue = 1ull;
        return kMyAccelErrnoOK;
    }
    if (userArg == 1ull) {
        gAccelMtl->setPluginArmed(true);
        if (outValue) *outValue = 2ull;
        return kMyAccelErrnoOK;
    }
    return kMyAccelErrnoInval;
}

static bool myAccelCreate(IOService *gpu)
{
    MyIntelAccel *a = OSTypeAlloc(MyIntelAccel);
    if (!a) { ACCELLOG("alloc failed"); return false; }
    if (!a->init(nullptr)) { ACCELLOG("init failed"); a->release(); return false; }
    if (!a->attach(gpu)) { ACCELLOG("attach failed"); a->release(); return false; }
    if (!a->start(gpu)) { ACCELLOG("start failed"); a->detach(gpu); a->release(); return false; }

    gAccel = a;
    a->registerService();

    if (gAccelMtlMode > 0 && !gAccelMtl) {
        MyIntelAccelMTL *m = OSTypeAlloc(MyIntelAccelMTL);
        if (m) {
            if (m->init(nullptr) && m->attach(gpu)) {
                if (m->start(gpu)) {
                    gAccelMtl = m;
                    m->registerService();
                } else {
                    m->detach(gpu);
                    m->release();
                }
            } else {
                m->release();
            }
        }
    }

    const OSMetaClass *mc = gpu->getMetaClass();
    ACCELLOG("registered under %s (parent class=%s, mtlMode=%d) after %u polls",
             gpu->getName(), mc ? mc->getClassName() : "?", gAccelMtlMode, gAccelPolls);
    return true;
}

static void myAccelPoll(thread_call_param_t, thread_call_param_t)
{
    OSIncrementAtomic(&gAccelBusy);

    if (gAccelWant) {
        gAccelPolls++;

        IOService *gpu = nullptr;
        OSDictionary *m = IOService::serviceMatching("MyIntelGPU");
        if (m) { gpu = IOService::copyMatchingService(m); m->release(); }

        /* copyMatchingService only returns published services, so being found
         * already means MyIntelGPU ran registerService(). */
        const bool ready = gpu && !gpu->isInactive() &&
                           gpu->getProperty("RCS-Status") != nullptr &&
                           gpu->getProperty("VRAM,totalMB") != nullptr;

        if (ready) {
            uint64_t sig = myAccelSignature(gpu);
            if (sig == gAccelSig) {
                gAccelStable++;
            } else {
                gAccelSig    = sig;
                gAccelStable = 0;
            }
            ACCELLOG("defer poll %u: gpu ready, quiet %u/%u",
                     gAccelPolls, gAccelStable, (unsigned)kAccelStablePolls);
            if (gAccelStable >= kAccelStablePolls && !gAccel) {
                if (myAccelCreate(gpu)) gAccelWant = 0;
            }
        } else {
            gAccelSig    = 0;
            gAccelStable = 0;
            if (gAccelPolls == 1 || (gAccelPolls % 25) == 0) {
                ACCELLOG("defer poll %u: waiting for MyIntelGPU", gAccelPolls);
            }
        }
        if (gpu) gpu->release();

        if (gAccelPolls >= kAccelMaxPolls && gAccelWant) {
            ACCELLOG("defer timeout after %u polls -- giving up", gAccelPolls);
            gAccelWant = 0;
        }
        if (gAccelWant) myAccelArm();
    }

    OSDecrementAtomic(&gAccelBusy);
}

class MyIntelAccelLoader : public IOService {
    OSDeclareDefaultStructors(MyIntelAccelLoader)

public:
    virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(MyIntelAccelLoader, IOService)

bool MyIntelAccelLoader::start(IOService *provider)
{
    int arg = 1;
    if (PE_parse_boot_argn("myaccel", &arg, sizeof arg)) {
        if (arg == 0) {
            ACCELLOG("disabled via myaccel=0 -- not starting");
            return false;
        }
        gAccelMode = (arg == 2) ? 2 : 1;
    }
    /* Default 2 = armed at boot: Metal is offered from power-on, so an app that
     * compiles its own shaders gets the Intel iGPU without a manual switch.
     * The screen owners (WindowServer/SecurityAgent) are shielded inside the
     * plugin itself, so arming early cannot black the display.
     * An explicit boot-arg still wins: 0 = off, 1 = withheld until
     * `xgdr_mtl_ctl on`, 2 = armed. */
    int mtlArg = 2;
    (void)PE_parse_boot_argn("myaccel_mtl", &mtlArg, sizeof mtlArg);
    gAccelMtlMode = (mtlArg <= 0) ? 0 : (mtlArg >= 2 ? 2 : 1);
    if (!IOService::start(provider)) return false;

    gAccelCall = thread_call_allocate(myAccelPoll, nullptr);
    if (!gAccelCall) {
        ACCELLOG("thread_call_allocate failed -- accel not armed");
        IOService::stop(provider);
        return false;
    }

    gAccelWant = 1;
    myAccelArm();
    ACCELLOG("loaded mode=%d (%s) -- deferring registerService until MyIntelGPU is ready and quiet (%d ms poll)",
             gAccelMode, gAccelMode == 2 ? "stub-only" : "bridge", kAccelPollMs);
    return true;
}

void MyIntelAccelLoader::stop(IOService *provider)
{
    gAccelWant = 0;
    if (gAccelCall) {
        thread_call_cancel(gAccelCall);
        int spins = 0;
        while (gAccelBusy && spins++ < 200) IOSleep(10);
        if (!gAccelBusy) { thread_call_free(gAccelCall); gAccelCall = nullptr; }
    }
    if (gAccelMtl) {
        MyIntelAccelMTL *m = gAccelMtl;
        gAccelMtl = nullptr;
        m->terminate(kIOServiceRequired | kIOServiceSynchronous);
        m->release();
    }
    if (gAccel) {
        MyIntelAccel *a = gAccel;
        gAccel = nullptr;
        a->terminate(kIOServiceRequired | kIOServiceSynchronous);
        a->release();
    }
    IOService::stop(provider);
}
