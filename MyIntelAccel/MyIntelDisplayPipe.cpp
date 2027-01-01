/*
 * MyIntelDisplayPipe.cpp — modern display machine/pipe + deferred FB hand-off.
 *
 * See MyIntelDisplayPipe.hpp for the presentment model and safety notes.
 * This file is deliberately self-contained: it only uses public IOKit kernel
 * APIs plus the reconstructed family ABI in MyIntelDisplayFamily.hpp.
 */

#include "MyIntelDisplayPipe.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>

#define MDP_LOG(fmt, ...) IOLog("MGPU [DP] " fmt "\n", ##__VA_ARGS__)

/* Apple's base submitTransaction return: "no GPU flip queued; wait for the
 * frame's GPU work then call performTransaction". */
static const uintptr_t kMDPNotHandled = 0xe0014042ULL;
static const uint32_t  kMDPBGRA8888    = 0x42475241u; /* 'BGRA' */

/* Real family object extents (reference-measured); our own fields are placed
 * after a guard so they never overlap Apple ivars even if Tahoe grew them. */
#define MDP_MACHINE_GUARD_BYTES 512
#define MDP_PIPE_GUARD_BYTES    1024

/* ───────────────────────────── Machine ───────────────────────────── */

class MyIntelDisplayMachine : public IOAccelDisplayMachine
{
    OSDeclareDefaultStructors(MyIntelDisplayMachine)
public:
    MY_DP_SLOT_RET init(IOGraphicsAccelerator2 *accel) APPLE_KEXT_OVERRIDE;
    MY_DP_SLOT_RET displayModeWillChange() APPLE_KEXT_OVERRIDE { return 0; }
    MY_DP_SLOT_RET displayModeDidChange() APPLE_KEXT_OVERRIDE { return 0; }
    MY_DP_SLOT_RET found_framebuffer(IOFramebuffer *fb) APPLE_KEXT_OVERRIDE;

    UInt8 _appleGuard[MDP_MACHINE_GUARD_BYTES];
};

OSDefineMetaClassAndStructors(MyIntelDisplayMachine, IOAccelDisplayMachine)

MY_DP_SLOT_RET MyIntelDisplayMachine::init(IOGraphicsAccelerator2 *accel)
{
    MDP_LOG("machine init(accel=%p)", accel);
    MY_DP_SLOT_RET r = IOAccelDisplayMachine::init(accel);
    MDP_LOG("machine base init -> 0x%lx", (unsigned long)r);
    return r;
}

MY_DP_SLOT_RET MyIntelDisplayMachine::found_framebuffer(IOFramebuffer *fb)
{
    const char *cls = fb ? fb->getMetaClass()->getClassName() : "null";
    uint64_t fid = fb ? fb->getRegistryEntryID() : 0;
    unsigned before = getFramebufferCount();
    MDP_LOG("found_framebuffer ENTER fb=%p class=%s id=0x%llx countBefore=%u",
            fb, cls ? cls : "?", (unsigned long long)fid, before);

    MY_DP_SLOT_RET r = IOAccelDisplayMachine::found_framebuffer(fb);

    unsigned after = getFramebufferCount();
    MDP_LOG("found_framebuffer EXIT ret=0x%lx count %u -> %u",
            (unsigned long)r, before, after);
    return r;
}

/* ───────────────────────────── Pipe ───────────────────────────── */

class MyIntelDisplayPipe : public IOAccelDisplayPipe
{
    OSDeclareDefaultStructors(MyIntelDisplayPipe)
public:
    MY_DP_SLOT_RET init(IOGraphicsAccelerator2 *accel,
                        IOAccelDisplayMachine *machine,
                        IOFramebuffer *fb, unsigned int index) APPLE_KEXT_OVERRIDE;
    MY_DP_SLOT_RET initFramebufferResource(unsigned int plane,
                                           IOAccelResource2 *res) APPLE_KEXT_OVERRIDE;
    MY_DP_SLOT_RET destroyFramebufferResource(unsigned int plane,
                                              IOAccelResource2 *res) APPLE_KEXT_OVERRIDE;
    void enableVBLInterrupt() APPLE_KEXT_OVERRIDE;
    void disableVBLInterrupt() APPLE_KEXT_OVERRIDE;
    OSObject *newDisplayPipeTransaction() APPLE_KEXT_OVERRIDE;
    IOReturn validateTransaction(IOAccelDisplayPipeTransaction2 *tx) APPLE_KEXT_OVERRIDE;
    IOReturn performTransaction(IOAccelDisplayPipeTransaction2 *tx) APPLE_KEXT_OVERRIDE;
    bool isTransactionComplete(IOAccelDisplayPipeTransaction2 *tx) APPLE_KEXT_OVERRIDE;
    MY_DP_SLOT_RET submitTransaction(IOAccelDisplayPipeTransaction2 *tx) APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;

    void activate();
    void ensureRegistered(IOAccelDisplayMachine *machine);
    bool ensureMap();
    void vblTick(IOTimerEventSource *sender);

    /* Guard FIRST: real family ivars live here; our fields follow. */
    UInt8 _appleGuard[MDP_PIPE_GUARD_BYTES];

    IOGraphicsAccelerator2  *fAccel;
    IOAccelDisplayMachine   *fMachine;
    IOFramebuffer           *fFB;
    IOLock                  *fLock;
    IOWorkLoop              *fLoop;
    IOTimerEventSource      *fTimer;
    IOMemoryMap             *fFBMap;
    IODeviceMemory          *fFBMem;
    IOAccelResource2        *fFBRes;
    IOMemoryDescriptor      *fSrcMD;
    IOMemoryMap             *fSrcMap;
    uint32_t                 fFBW;
    uint32_t                 fFBH;
    uint32_t                 fFBRow;
    uint64_t                 fFrames;
    uint64_t                 fSkipped;
    bool                     fVBL;
    bool                     fRegistered;
};

OSDefineMetaClassAndStructors(MyIntelDisplayPipe, IOAccelDisplayPipe)

/* Created on the hand-off thread, consumed immediately by the same thread. */
static MyIntelDisplayPipe    *sLastPipe = nullptr;
static MyIntelDisplayMachine *sMachine  = nullptr;

static void mdpVblTrampoline(OSObject *owner, IOTimerEventSource *sender)
{
    MyIntelDisplayPipe *p = OSDynamicCast(MyIntelDisplayPipe, owner);
    if (p) p->vblTick(sender);
}

MY_DP_SLOT_RET MyIntelDisplayPipe::init(IOGraphicsAccelerator2 *accel,
                                       IOAccelDisplayMachine *machine,
                                       IOFramebuffer *fb, unsigned int index)
{
    /* Zero our own fields before the family ctor/init touches the object. */
    fAccel = accel; fMachine = machine; fFB = fb;
    fLock = nullptr; fLoop = nullptr; fTimer = nullptr;
    fFBMap = nullptr; fFBMem = nullptr; fFBRes = nullptr;
    fSrcMD = nullptr; fSrcMap = nullptr;
    fFBW = fFBH = fFBRow = 0;
    fFrames = fSkipped = 0;
    fVBL = false; fRegistered = false;

    MDP_LOG("pipe init accel=%p machine=%p fb=%p idx=%u", accel, machine, fb, index);

    MY_DP_SLOT_RET r = IOAccelDisplayPipe::init(accel, machine, fb, index);
    if (!(r & 0xff)) {
        MDP_LOG("pipe base init FAILED 0x%lx", (unsigned long)r);
        return r;
    }

    fLock = IOLockAlloc();

    /* Independent 60 Hz-ish VBL stand-in (own workloop, never blocks family). */
    fLoop = IOWorkLoop::workLoop();
    if (fLoop) {
        fTimer = IOTimerEventSource::timerEventSource(this, mdpVblTrampoline);
        if (fTimer && fLoop->addEventSource(fTimer) == kIOReturnSuccess) {
            fTimer->setTimeoutUS(16667);
        } else {
            MDP_LOG("pipe: timer setup failed (transactions still complete directly)");
            OSSafeReleaseNULL(fTimer);
        }
    }

    MDP_LOG("pipe init OK (lock=%p loop=%p timer=%p)", fLock, fLoop, fTimer);
    return r;
}

void MyIntelDisplayPipe::vblTick(IOTimerEventSource *sender)
{
    (void)sender;
    signalVBLInterrupt(nullptr);
    if (fTimer) fTimer->setTimeoutUS(16667);
}

void MyIntelDisplayPipe::enableVBLInterrupt()  { fVBL = true; }
void MyIntelDisplayPipe::disableVBLInterrupt() { fVBL = false; }

OSObject *MyIntelDisplayPipe::newDisplayPipeTransaction()
{
    return IOAccelDisplayPipe::newDisplayPipeTransaction();
}

IOReturn MyIntelDisplayPipe::validateTransaction(IOAccelDisplayPipeTransaction2 *tx)
{
    (void)tx;
    return kIOReturnSuccess; /* like Apple's base class */
}

MY_DP_SLOT_RET MyIntelDisplayPipe::submitTransaction(IOAccelDisplayPipeTransaction2 *tx)
{
    (void)tx;
    /* No GPU flip: family waits for GPU completion, then performTransaction. */
    return kMDPNotHandled;
}

bool MyIntelDisplayPipe::isTransactionComplete(IOAccelDisplayPipeTransaction2 *tx)
{
    (void)tx;
    /* performTransaction copies synchronously, so the frame is already present. */
    return true;
}

MY_DP_SLOT_RET MyIntelDisplayPipe::initFramebufferResource(unsigned int plane,
                                                            IOAccelResource2 *res)
{
    fFBRes = res;
    IOFramebuffer *fb = getFramebuffer();
    if (!fb) fb = fFB;
    IOGraphicsAccelerator2 *a = fAccel;

    MDP_LOG("initFramebufferResource plane=%u res=%p fb=%p accel=%p", plane, res, fb, a);

    if (!fb || !a || !res) return 0;

    if (!fFBMem) fFBMem = fb->getApertureRange(kIOFBSystemAperture); /* +1 */
    if (!fFBMem) {
        MDP_LOG("initFramebufferResource: no system aperture");
        return 0;
    }

    OSObject *mem = _ZN16IOAccelSysMemory20withMemoryDescriptorEP22IOGraphicsAccelerator2P16IOAccelResource2P18IOMemoryDescriptor(
        a, res, fFBMem);
    MDP_LOG("initFramebufferResource -> sysmem %p (fbMem len=%llu)",
            mem, (unsigned long long)fFBMem->getLength());
    return (MY_DP_SLOT_RET)mem;
}

MY_DP_SLOT_RET MyIntelDisplayPipe::destroyFramebufferResource(unsigned int plane,
                                                              IOAccelResource2 *res)
{
    MDP_LOG("destroyFramebufferResource plane=%u res=%p", plane, res);
    if (fFBRes == res)
        fFBRes = nullptr;
    return IOAccelDisplayPipe::destroyFramebufferResource(plane, res);
}

bool MyIntelDisplayPipe::ensureMap()
{
    if (fFBMap) return true;
    IOFramebuffer *fb = getFramebuffer();
    if (!fb) fb = fFB;
    if (!fb) return false;

    IODisplayModeID mode = 0;
    IOIndex depth = 0;
    IOPixelInformation pi;
    bzero(&pi, sizeof(pi));
    if (fb->getCurrentDisplayMode(&mode, &depth) != kIOReturnSuccess) return false;
    if (fb->getPixelInformation(mode, depth, kIOFBSystemAperture, &pi) != kIOReturnSuccess)
        return false;

    if (!fFBMem) fFBMem = fb->getApertureRange(kIOFBSystemAperture);
    if (!fFBMem) return false;

    fFBMap = fFBMem->createMappingInTask(kernel_task, 0,
                                         kIOMapAnywhere | kIOMapWriteCombineCache);
    if (!fFBMap) {
        MDP_LOG("ensureMap: createMappingInTask failed");
        return false;
    }
    fFBW = (uint32_t)pi.activeWidth;
    fFBH = (uint32_t)pi.activeHeight;
    fFBRow = (uint32_t)pi.bytesPerRow;
    MDP_LOG("framebuffer mapped %ux%u row=%u apertureLen=%llu",
            fFBW, fFBH, fFBRow, (unsigned long long)fFBMem->getLength());
    return true;
}

void MyIntelDisplayPipe::activate()
{
    bool active = false;
    /* isActive() is a const family accessor; call through the family symbol. */
    active = IOAccelDisplayPipe::isActive();
    MDP_LOG("activate: isActive=%d fFBRes=%p", active ? 1 : 0, fFBRes);
    if (active) return;

    /* The family resource hook marks the pipe active once initFramebufferResource
     * has returned the framebuffer memory.  Early boot is single-threaded on the
     * hand-off thread, so the family accelerator lock is uncontended. */
    if (fFBRes) {
        bool ok = _ZN18IOAccelDisplayPipe25init_framebuffer_resourceEP16IOAccelResource2(this, fFBRes);
        MDP_LOG("activate: init_framebuffer_resource -> %d, isActive now=%d",
                ok ? 1 : 0, IOAccelDisplayPipe::isActive() ? 1 : 0);
    }
}

void MyIntelDisplayPipe::ensureRegistered(IOAccelDisplayMachine *machine)
{
    if (fRegistered) return;
    IORegistryEntry *parent = getParentEntry(gIOServicePlane);
    if (!parent) {
        if (machine) attach(machine);
        /* Put the service in started state before publishing; the family's
         * own start work has already happened in init(). */
        start(machine);
        registerService();
        MDP_LOG("pipe attached+registered (id=0x%llx)",
                (unsigned long long)getRegistryEntryID());
    }
    fRegistered = true;
}

IOReturn MyIntelDisplayPipe::performTransaction(IOAccelDisplayPipeTransaction2 *tx)
{
    IOSurface *surf = tx ? tx->getPlaneIOSurface(0, 0) : nullptr;
    if (!surf) {
        fSkipped++;
        signalTransactionInterrupt(nullptr);
        return kIOReturnSuccess;
    }

    uint32_t fmt = surf->getPixelFormat();
    uint64_t sw = surf->getPlaneWidth(0);
    uint64_t sh = surf->getPlaneHeight(0);
    uint64_t sbpr = surf->getPlaneBytesPerRow(0);
    if (!sbpr || sbpr < sw * 4) sbpr = sw * 4;

    IOMemoryDescriptor *md = surf->getMemoryDescriptor();

    if (fmt != kMDPBGRA8888 || !md) {
        fSkipped++;
        signalTransactionInterrupt(nullptr);
        return kIOReturnSuccess;
    }

    if (fLock) IOLockLock(fLock);
    if (!ensureMap() || !fFBMap || !fFBMem) {
        if (fLock) IOLockUnlock(fLock);
        if (fSkipped < 5 || (fSkipped % 300) == 0)
            MDP_LOG("perform skip: fmt=0x%08x %llux%llu md=%p map=%d",
                    fmt, sw, sh, md, fFBMap != nullptr);
        fSkipped++;
        signalTransactionInterrupt(nullptr);
        return kIOReturnSuccess;
    }

    /* Single-entry source mapping cache (WS cycles a few surfaces). */
    if (fSrcMD != md) {
        if (fSrcMap) { fSrcMap->release(); fSrcMap = nullptr; }
        if (fSrcMD) { fSrcMD->complete(); fSrcMD->release(); fSrcMD = nullptr; }
        md->retain();
        if (md->prepare() == kIOReturnSuccess) {
            fSrcMap = md->createMappingInTask(kernel_task, 0,
                                              kIOMapAnywhere | kIOMapReadOnly);
        }
        fSrcMD = md;
        if (!fSrcMap) MDP_LOG("perform: source map failed");
    }

    uint8_t *src = fSrcMap ? (uint8_t *)fSrcMap->getVirtualAddress() : nullptr;
    uint8_t *dst = (uint8_t *)fFBMap->getVirtualAddress();

    uint64_t fbLen = fFBMem->getLength();
    uint64_t srcLen = md->getLength();
    uint32_t rows = (uint32_t)(sh < fFBH ? sh : fFBH);
    uint32_t rowBytes = (uint32_t)((sw < fFBW ? sw : fFBW) * 4);

    if (src && dst && rows && rowBytes) {
        for (uint32_t y = 0; y < rows; y++) {
            uint64_t dOff = (uint64_t)y * fFBRow;
            uint64_t sOff = (uint64_t)y * sbpr;
            if (dOff + rowBytes > fbLen) break;
            if (sOff + rowBytes > srcLen) break;
            memcpy(dst + dOff, src + sOff, rowBytes);
        }
        fFrames++;
        if (fFrames == 1 || (fFrames % 600) == 0)
            MDP_LOG("perform: %llu frames copied (last %llux%llu bpr=%llu -> fb %ux%u row=%u)",
                    fFrames, sw, sh, sbpr, fFBW, fFBH, fFBRow);
    } else {
        fSkipped++;
    }

    if (fLock) IOLockUnlock(fLock);

    /* Copy is synchronous: tell the family the transaction is complete. */
    signalTransactionInterrupt(nullptr);
    return kIOReturnSuccess;
}

void MyIntelDisplayPipe::free()
{
    if (fTimer) {
        fTimer->cancelTimeout();
        if (fLoop) fLoop->removeEventSource(fTimer);
        OSSafeReleaseNULL(fTimer);
    }
    OSSafeReleaseNULL(fLoop);
    if (fSrcMap) { fSrcMap->release(); fSrcMap = nullptr; }
    if (fSrcMD) { fSrcMD->complete(); fSrcMD->release(); fSrcMD = nullptr; }
    OSSafeReleaseNULL(fFBMap);
    OSSafeReleaseNULL(fFBMem);
    if (fLock) { IOLockFree(fLock); fLock = nullptr; }
    IOAccelDisplayPipe::free();
}

/* ───────────────────────────── Factory ───────────────────────────── */

extern "C" OSObject *MyIntelDisplayMachineCreate(IOGraphicsAccelerator2 *accel)
{
    MyIntelDisplayMachine *m = OSTypeAlloc(MyIntelDisplayMachine);
    if (!m) {
        MDP_LOG("machine OSTypeAlloc failed");
        return nullptr;
    }
    if (!(m->init(accel) & 0xff)) {
        m->release();
        return nullptr;
    }
    sMachine = m;
    return m;
}

extern "C" OSObject *MyIntelDisplayPipeCreate(IOGraphicsAccelerator2 *accel,
                                              IOAccelDisplayMachine *machine,
                                              IOFramebuffer *fb,
                                              unsigned int index)
{
    if (!machine) machine = sMachine;
    MyIntelDisplayPipe *p = OSTypeAlloc(MyIntelDisplayPipe);
    if (!p) {
        MDP_LOG("pipe OSTypeAlloc failed");
        return nullptr;
    }
    if (!(p->init(accel, machine, fb, index) & 0xff)) {
        p->release();
        return nullptr;
    }
    /* Hand-off thread consumes this pointer; wait if previous one not consumed. */
    while (!__sync_bool_compare_and_swap(&sLastPipe, (MyIntelDisplayPipe *)nullptr, p))
        IOSleep(1);
    return p;
}

/* ───────────────────── Capabilities + hand-off ───────────────────── */

extern "C" int MyIntelDisplayPipeEnabled(void)
{
    /* 5.0.471: default OFF. The automatic hand-off path previously touched
     * EFI .Display_boot and caused black-screen boots on this hardware.
     * Enable only for explicit bring-up tests: boot-arg myacceldp=1. */
    int v = 0;
    (void)PE_parse_boot_argn("myacceldp", &v, sizeof(v));
    return v != 0;
}

extern "C" void MyIntelDisplayPipePublishCapabilities(IOService *svc)
{
    if (!svc) return;
    OSDictionary *caps = OSDictionary::withCapacity(2);
    if (!caps) return;
    caps->setObject("DisplayPipeSupported", kOSBooleanTrue);
    caps->setObject("TransactionsSupported", kOSBooleanTrue);
    svc->setProperty("IOAccelDisplayPipeCapabilities", caps);
    caps->release();
}

static void mdpLinkFramebuffer(IOFramebuffer *fb, IOGraphicsAccelerator2 *accel)
{
    if (!fb || !accel) return;
    char path[512];
    int len = (int)sizeof(path);
    path[0] = 0;
    if (accel->getPath(path, &len, gIOServicePlane) && path[0]) {
        OSString *s = OSString::withCString(path);
        if (s) { fb->setProperty("IOAccelTypes", s); s->release(); }
    }
    fb->setProperty("IOAccelIndex", 0ULL, 32);
    fb->setProperty("IOAccelRevision", 2ULL, 32);
}

struct MDPHanded { uint64_t id; };

static void mdpBootThread(void *arg, wait_result_t)
{
    IOGraphicsAccelerator2 *accel = (IOGraphicsAccelerator2 *)arg;

    /* Let boot-time framebuffer/PCI matching and our own accelerator settle.
     * The reference ports warn that found_framebuffer() from inside IOFramebuffer
     * start / IOKit matching can deadlock; a delayed normal kernel thread is safe. */
    IOSleep(3000);

    if (!MyIntelDisplayPipeEnabled()) {
        MDP_LOG("hand-off disabled (default; set myacceldp=1 to arm)");
        return;
    }
    if (!accel) {
        MDP_LOG("hand-off: no accelerator");
        return;
    }

    MDP_LOG("hand-off thread start accel=%p (MyIntelFramebuffer only)", accel);
    MyIntelDisplayPipePublishCapabilities(accel);

    MyIntelDisplayMachine *machine =
        OSDynamicCast(MyIntelDisplayMachine, MyIntelDisplayMachineCreate(accel));
    if (!machine) {
        MDP_LOG("hand-off: machine create failed");
        accel->setProperty("MyIntelDP-Status", "machine-create-failed");
        return;
    }

    /* Best-effort IOService lifecycle + registry visibility. */
    machine->attach(accel);
    machine->IOService::start(accel);
    machine->registerService();

    MDPHanded handed[4];
    unsigned nHanded = 0;
    bool accelEnabled = false;

    /* MyIntelFramebuffer is published deferred (~t+30s). Never touch EFI
     * .Display_boot (0x516) or any non-MyIntel framebuffer. */
    for (int pass = 0; pass < 35; pass++) {
        OSDictionary *match = IOService::serviceMatching("IOFramebuffer");
        OSIterator *it = match ? IOService::getMatchingServices(match) : nullptr;
        if (match) match->release();

        if (it) {
            while (IOService *svc = OSDynamicCast(IOService, it->getNextObject())) {
                IOFramebuffer *fb = OSDynamicCast(IOFramebuffer, svc);
                if (!fb) continue;
                uint64_t fid = fb->getRegistryEntryID();

                bool known = false;
                for (unsigned i = 0; i < nHanded; i++)
                    if (handed[i].id == fid) { known = true; break; }
                if (known || nHanded >= 4) continue;

                const char *cls = fb->getMetaClass()->getClassName();
                const char *name = svc->getName();
                bool isMyIntel = (cls && strcmp(cls, "MyIntelFramebuffer") == 0);
                bool isBootEFI = false;
                if (name) {
                    /* Avoid strstr dependency in kext; manual substring scan. */
                    const char *needle = "Display_boot";
                    for (const char *p = name; *p && !isBootEFI; p++) {
                        const char *n = needle;
                        const char *q = p;
                        while (*n && *q && *n == *q) { n++; q++; }
                        if (*n == '\0') isBootEFI = true;
                    }
                }

                /* Hard rule: never touch EFI boot framebuffer (0x516 path). */
                if (isBootEFI || !isMyIntel) {
                    MDP_LOG("pass %d: skip FB id=0x%llx class=%s name=%s (not MyIntel / boot EFI)",
                            pass, (unsigned long long)fid,
                            cls ? cls : "?", name ? name : "?");
                    continue;
                }

                MDP_LOG("pass %d: handing MyIntel FB id=0x%llx class=%s name=%s",
                        pass, (unsigned long long)fid, cls ? cls : "?", name ? name : "?");

                mdpLinkFramebuffer(fb, accel);
                machine->found_framebuffer(fb);

                MyIntelDisplayPipe *lp = (MyIntelDisplayPipe *)__sync_lock_test_and_set((void **)&sLastPipe, (void *)nullptr);
                if (lp) {
                    lp->ensureRegistered(machine);
                    /* Enable accelerator before init_framebuffer_resource so the
                     * family marks the pipe active for presentment. */
                    if (!accelEnabled) {
                        accel->enableAccelerator();
                        accelEnabled = true;
                        MDP_LOG("enableAccelerator() called before pipe activation");
                    }
                    lp->activate();
                }

                handed[nHanded++].id = fid;
            }
            it->release();
        }

        /* One mode-change nudge after a successful hand-off drives framebuffer
         * resource creation / pipe activation through the family itself. */
        if (nHanded > 0) {
            machine->display_mode_will_change(0);
            machine->display_mode_did_change(0);
            MyIntelDisplayPipe *lp2 = (MyIntelDisplayPipe *)__sync_lock_test_and_set((void **)&sLastPipe, (void *)nullptr);
            if (lp2) {
                if (!accelEnabled) {
                    accel->enableAccelerator();
                    accelEnabled = true;
                    MDP_LOG("enableAccelerator() called before deferred pipe activation");
                }
                lp2->activate();
            }
        }

        unsigned pipeCount = machine->getFramebufferCount();
        char status[96];
        snprintf(status, sizeof(status),
                 "pass=%d fbs=%u pipes=%u accelEn=%d", pass, nHanded, pipeCount, accelEnabled ? 1 : 0);
        accel->setProperty("MyIntelDP-Status", status);

        if (nHanded >= 1 && pipeCount >= 1) break; /* our FB handed, settled */
        IOSleep(2000);
    }

    MDP_LOG("hand-off complete: %u framebuffer(s), machine count=%u",
            nHanded, machine->getFramebufferCount());
    accel->setProperty("MyIntelDP-Status", "hand-off-complete");
}

extern "C" void MyIntelDisplayPipeBoot(IOGraphicsAccelerator2 *accel)
{
    if (!MyIntelDisplayPipeEnabled()) {
        MDP_LOG("boot: display pipe disabled (myacceldp=0)");
        return;
    }
    if (!accel) return;

    thread_t th = THREAD_NULL;
    kern_return_t kr = kernel_thread_start(mdpBootThread, accel, &th);
    if (kr == KERN_SUCCESS) {
        if (th) thread_deallocate(th);
        MDP_LOG("hand-off thread armed");
    } else {
        MDP_LOG("kernel_thread_start failed kr=0x%x", kr);
    }
}
