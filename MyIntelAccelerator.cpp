#include "MyIntelAccelerator.hpp"
#include "MyIntelGPU.hpp"
#include "MyIntelRing.hpp"
#include "myintel_debuglog.h"

#include <IOKit/IOLib.h>
#include <kern/task.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <string.h>

#define AccelDebug(fmt, ...) \
    MYINTEL_DEBUGLOG("MyIntelAccelerator", fmt, ##__VA_ARGS__)

#define AccelBootLog(fmt, ...) \
    do { \
        IOLog("MA:%d " fmt "\n", __LINE__, ##__VA_ARGS__); \
    } while (0)

#define super IOAccelerator

OSDefineMetaClassAndStructors(MyIntelAccelerator, IOAccelerator)

static uint64_t sGlobalTraceIDBase = 0x0000000000010000ULL;
static uint64_t sNextCommandQueueID = 1ULL;
/* Starts above the IOSurface id range so the two id namespaces never alias. */
static uint32_t sNextAutoSurfaceID = 0x80000000U;

static void surfaceReleaseMemDesc(MyIntelAccelerator::SurfaceEntry *ent) {
    if (!ent)
        return;
    if (ent->extMap) {
        ent->extMap->release();
        ent->extMap = NULL;
    }
    if (ent->extMD) {
        ent->extMD->complete(kIODirectionInOut);
        ent->extMD->release();
        ent->extMD = NULL;
    }
    ent->extAddr = NULL;
    ent->extBytes = 0;
    ent->pitch = 0;
    ent->userVA = 0;
    ent->userTask = 0;
    ent->shapeOpts = 0;
    ent->fmtMode = 0;
    if (!ent->memDesc)
        return;
    ent->memDesc->complete(kIODirectionInOut);
    ent->memDesc->release();
    ent->memDesc = NULL;
}

static const char kMyICLMTLPlugin[]       = "AppleIntelICLGraphicsMTLDriver";
static const char kMyCustomMTLPlugin[]    = "MyIntelGPUMTLDriver";
static const char kMyMTLDeviceClass[]     = "MTLIGAccelDevice";
static const char kMyICLRawCounterClass[] = "IGGPURawCounterSourceGroup";
static const char kMyICLGLBundle[]        = "AppleIntelICLGraphicsGLDriver";
static const char kMyICLVDABundle[]       = "AppleIntelICLGraphicsVADriver";
static const char kMyICLVAMEBundle[]      = "AppleIntelICLLPGraphicsVAME";

static const char kMyAccel2DPlugInType[] = "ACCF0000-0000-0000-0000-000a2789904e";
static const char kMyAccel2DPlugInName[] = "IOAccelerator2D.plugin";

static bool myIntelSurfEnabled(void) {
    static int sSurf = -1;
    if (sSurf >= 0) return sSurf != 0;
    unsigned int flag = 0;
    if (PE_parse_boot_argn("-myigpu_nomtl", &flag, sizeof(flag))) {
        sSurf = 0;
        return false;
    }
    if (PE_parse_boot_argn("myigpu_surf", &flag, sizeof(flag)) && flag != 0) {
        sSurf = 1;
        return true;
    }
    /* 5.0.430 revert: 5.0.429 made explicit myigpu_mtl=1/2 imply surf=true,
     * which published Metal keys and WindowServer crashed at boot+61s
     * (SIGSEGV NULL in CA::OGL::SW::scanline via layer_blit). Publishing
     * before the IOSurface/surface stack answers the Metal plugin correctly
     * is proven broken three times in this project — surf stays explicit
     * (myigpu_surf=1) and mtl alone must never enable it. */
    sSurf = 0;
    return false;
}

static int myIntelMTLMode(void) {
    static int sMode = -1;
    if (sMode >= 0) {
        return sMode;
    }
    unsigned int flag = 0;
    if (PE_parse_boot_argn("-myigpu_nomtl", &flag, sizeof(flag)) ||
        (PE_parse_boot_argn("myigpu_nomtl", &flag, sizeof(flag)) && flag != 0)) {
        sMode = 0;
        return sMode;
    }
    unsigned int mtl = 0;
    if (PE_parse_boot_argn("myigpu_mtl", &mtl, sizeof(mtl))) {
        sMode = (mtl == 1 || mtl == 2) ? (int)mtl : 0;
        return sMode;
    }
    if (PE_parse_boot_argn("-myigpu_mtl", &flag, sizeof(flag))) {
        sMode = 1;
        return sMode;
    }
    sMode = 0;
    return sMode;
}

/* CPU-opt kill switches (default OFF = new narrow flush paths active):
 * -myigpu_fullflush / myigpu_fullflush=1 -> old full-surface clflush behavior
 * -myigpu_noreuse   / myigpu_noreuse=1   -> old SetShape release+alloc+bzero */
static bool myIntelFullFlush(void) {
    static int sFull = -1;
    if (sFull >= 0)
        return sFull != 0;
    unsigned int flag = 0;
    sFull = (PE_parse_boot_argn("-myigpu_fullflush", &flag, sizeof(flag)) ||
             (PE_parse_boot_argn("myigpu_fullflush", &flag, sizeof(flag)) && flag != 0))
                ? 1
                : 0;
    return sFull != 0;
}

static bool myIntelNoReuse(void) {
    static int sNoReuse = -1;
    if (sNoReuse >= 0)
        return sNoReuse != 0;
    unsigned int flag = 0;
    sNoReuse = (PE_parse_boot_argn("-myigpu_noreuse", &flag, sizeof(flag)) ||
                (PE_parse_boot_argn("myigpu_noreuse", &flag, sizeof(flag)) && flag != 0))
                   ? 1
                   : 0;
    return sNoReuse != 0;
}

#pragma mark - MyIntelAccelerator

MyIntelAccelerator *MyIntelAccelerator::withGPU(MyIntelGPU *gpu, IOOptionBits attachMode) {
    if (!gpu) {
        return NULL;
    }
    MyIntelAccelerator *accel = new MyIntelAccelerator;
    if (!accel) {
        return NULL;
    }
    if (!accel->init(NULL)) {
        accel->release();
        return NULL;
    }
    accel->fGPU = gpu;
    accel->fAttachMode = attachMode;
    accel->fAccelID = 0;
    accel->fAccelIDValid = false;
    accel->fSurfEvict = 0;
    accel->fExecWork = 0;
    accel->fUtilLastDev = 0;
    accel->fUtilLastRen = 0;
    accel->fUtilLastTime = 0;
    accel->fUtilInit = false;
    bzero(accel->fSurfaces, sizeof(accel->fSurfaces));
    accel->fSurfaceLock = IOLockAlloc();
    if (!accel->fSurfaceLock) {
        accel->release();
        return NULL;
    }
    return accel;
}

bool MyIntelAccelerator::start(IOService *provider) {
    if (!super::start(provider)) {
        AccelDebug("super::start failed");
        return false;
    }

    IOReturn ar = IOAccelerator::createAccelID(0, &fAccelID);
    if (ar == kIOReturnSuccess) {
        fAccelIDValid = true;
        AccelDebug("createAccelID OK -> id=%d", (int)fAccelID);
    } else {
        fAccelIDValid = false;
        AccelDebug("createAccelID FAILED 0x%X (continuing)", (unsigned int)ar);
    }

    if (!publishProperties()) {
        AccelDebug("publishProperties failed (continuing)");
    }

    registerService();
    AccelDebug("started (attachMode=%u accelID=%s%d mtlMode=%d surfGate=%u)",
               (unsigned int)fAttachMode,
               fAccelIDValid ? "" : "invalid/",
               (int)fAccelID,
               myIntelMTLMode(),
               (unsigned)myIntelSurfEnabled());
    return true;
}

void MyIntelAccelerator::stop(IOService *provider) {
    surfaceReleaseAll();
    if (fAccelIDValid) {
        IOReturn ar = IOAccelerator::releaseAccelID(0, fAccelID);
        AccelDebug("releaseAccelID id=%d -> 0x%X", (int)fAccelID, (unsigned int)ar);
        fAccelIDValid = false;
    }
    fGPU = NULL;
    super::stop(provider);
}

void MyIntelAccelerator::free() {
    if (fSurfaceLock) {
        IOLockFree(fSurfaceLock);
        fSurfaceLock = NULL;
    }
    super::free();
}

IOReturn MyIntelAccelerator::newUserClient(task_t resettingTask, void *securityID, UInt32 type,
                                           OSDictionary *properties, IOUserClient **handler) {
    if (!handler) {
        return kIOReturnBadArgument;
    }
    *handler = NULL;

    AccelDebug("newUserClient type=0x%X", (unsigned int)type);

    bool allowSurface = (type <= 5 && myIntelSurfEnabled());
    if (type == kMyIntelAccelInfoClientType || type == kMyIntelAccelMetalClientType ||
        type == kMyIntelAccelSharedClientType || type == kMyIntelAccelCommandQueueClientType ||
        type == kMyIntelAccelCommandQueueAltClientType || allowSurface) {

        MyIntelAccelClient *client = OSTypeAlloc(MyIntelAccelClient);
        if (!client) {
            return kIOReturnNoMemory;
        }
        if (!client->initWithTask(resettingTask, securityID, type, properties)) {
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
        if (type == kMyIntelAccelMetalClientType || type == kMyIntelAccelSharedClientType ||
            type == kMyIntelAccelCommandQueueClientType || type == kMyIntelAccelCommandQueueAltClientType) {
            AccelBootLog("NEWCLIENT MTL type=0x%X", (unsigned int)type);
        }
        AccelDebug("newUserClient: client type=0x%X created successfully (task %p)", (unsigned int)type, resettingTask);
        return kIOReturnSuccess;
    }

    IOLog("MA nuc ton=%X surf=%u\n",
          (unsigned int)type, (unsigned)myIntelSurfEnabled());
    return kIOReturnUnsupported;
}

static bool addNumber(OSDictionary *dict, const char *key, uint64_t value) {
    OSNumber *number = OSNumber::withNumber((unsigned long long)value, 32);
    if (!number) {
        return false;
    }
    const bool ok = dict->setObject(key, number);
    number->release();
    return ok;
}

static bool addNumberArray(OSDictionary *dict, const char *key, const uint32_t *values, uint32_t count) {
    OSArray *array = OSArray::withCapacity(count);
    if (!array) {
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        OSNumber *number = OSNumber::withNumber((unsigned long long)values[i], 32);
        if (!number || !array->setObject(number)) {
            if (number) {
                number->release();
            }
            array->release();
            return false;
        }
        number->release();
    }
    const bool ok = dict->setObject(key, array);
    array->release();
    return ok;
}

static bool addProfileDict(OSDictionary *parent, const char *key, const char *levelKey, uint32_t level) {
    OSDictionary *profile = OSDictionary::withCapacity(1);
    if (!profile || !addNumber(profile, levelKey, level)) {
        if (profile) {
            profile->release();
        }
        return false;
    }
    const bool ok = parent->setObject(key, profile);
    profile->release();
    return ok;
}

/* 5.0.423r: live PerformanceStatistics dictionary for Stats.app.
 * Fresh dictionary per call — refcount 1, caller-owned; addNumber()
 * releases each OSNumber right after insertion. Per-call wake-free
 * register reads (no timer/cache — size gate; Stats polls ~1/s).
 *
 * No-wake rule: NEVER force-wake the GT here. Clock is read only when
 * FORCEWAKE_ACK_GT shows GT already awake (asleep/invalid 0xFFFFFFFF →
 * clock 0, RPSTAT sentinel filtered). Utilisation counts rings
 * (RCS/BCS/VCS0/VCS2) whose EXECLIST_STATUS has ELEMENT_ACTIVE, each
 * read guarded by != 0xFFFFFFFF (asleep domain readback is invalid) —
 * FORCEWAKE_ACK_VDBOX is NOT a busy signal (stuck at 1 while idle).
 * Instantaneous active-port fraction, not a time average. Clock
 * decodes GEN12_RPSTAT1 CAGF like MyIntelGPU::rpsSetRequestMhz.
 * 5.0.424: utilization is computed from RAM work-counter deltas
 * (ring submitCount + exec work) over the poll interval — idle is
 * exactly 0%. In-use memory counts PRESENT GGTT pages (see
 * gemBufferUsedPages) plus external surface bytes. */
OSDictionary *MyIntelAccelerator::makePerformanceStatistics(void) const {
    uint32_t mhz = 0;
    uint64_t inUse = 0;
    uint64_t dev = fExecWork, ren = fExecWork;
    if (fGPU) {
        /* In use: PRESENT GGTT pages in the 256MB identity window
         * (framebuffer + rings + GEM + surface backings) x 4096, plus
         * external surface bytes that live in user memory (not GGTT). */
        if (fGPU->getGsm())
            inUse = (uint64_t)gemBufferUsedPages(fGPU->getGsm(), fGPU->getGttTotal()) * GEM_PAGE_SIZE;
        MyIntelRing *rr = fGPU->getRingRCS(), *rb = fGPU->getRingBCS();
        MyIntelRing *v0 = fGPU->getVCSRing(), *v2 = fGPU->getVCS2Ring();
        if (rr) { dev += rr->submitCount; ren += rr->submitCount; }
        if (rb) { dev += rb->submitCount; ren += rb->submitCount; }
        if (v0) dev += v0->submitCount;
        if (v2) dev += v2->submitCount;
        const uint32_t ack = fGPU->readReg32(FORCEWAKE_ACK_GT);
        if (ack != 0xFFFFFFFFU && (ack & 1U)) {
            const uint32_t rpstat = fGPU->readReg32(GEN12_RPSTAT1);
            if (rpstat != 0xFFFFFFFFU)
                mhz = ((((rpstat & GEN12_CAGF_MASK) >> GEN12_CAGF_SHIFT) * 50U) + 1U) / 3U;
        }
    }
    for (int i = 0; i < kMaxSurfaces; i++) {
        if (fSurfaces[i].extAddr && !fSurfaces[i].backing)
            inUse += fSurfaces[i].extBytes;
    }
    /* Utilization from work-counter deltas over the poll interval
     * (5.0.424): idle = 0% exactly; 100% at 600 submits/s (all engines,
     * incl. VDBOX) for Device, 300/s (RCS+BCS+exec) for Renderer.
     * Replaces the raw EXECLIST_STATUS sampling that pinned idle at
     * 75-100% (ports read ACTIVE while idle on this silicon). */
    uint32_t utilDev = 0, utilRen = 0;
    const uint64_t now = mach_absolute_time();
    if (fUtilInit && now > fUtilLastTime) {
        uint64_t nowNs = 0, lastNs = 0;
        absolutetime_to_nanoseconds(now, &nowNs);
        absolutetime_to_nanoseconds(fUtilLastTime, &lastNs);
        uint64_t dtNs = nowNs > lastNs ? nowNs - lastNs : 0;
        if (dtNs > 0) {
            const uint64_t dDev = dev >= fUtilLastDev ? dev - fUtilLastDev : 0;
            const uint64_t dRen = ren >= fUtilLastRen ? ren - fUtilLastRen : 0;
            uint64_t u = dDev * 100000000000ULL / (600ULL * dtNs);
            utilDev = u > 100 ? 100 : (uint32_t)u;
            u = dRen * 100000000000ULL / (300ULL * dtNs);
            utilRen = u > 100 ? 100 : (uint32_t)u;
        }
    }
    fUtilLastDev = dev;
    fUtilLastRen = ren;
    fUtilLastTime = now;
    fUtilInit = true;
    const uint64_t gemMax = (uint64_t)GEM_MAX_BUFFER_SIZE;
    const uint64_t vramFree = (gemMax > inUse) ? (gemMax - inUse) : 0;
    OSDictionary *dict = OSDictionary::withCapacity(10);
    if (!dict)
        return NULL;
    addNumber(dict, "Device Utilization %", utilDev);
    addNumber(dict, "GPU Activity(%)", utilDev);
    addNumber(dict, "Renderer Utilization %", utilRen);
    addNumber(dict, "Tiler Utilization %", 0);
    addNumber(dict, "Blitter Utilization %", (utilDev < utilRen) ? utilDev : utilRen);
    addNumber(dict, "In use system memory", inUse);
    addNumber(dict, "Alloc system memory", gemMax);
    addNumber(dict, "vramUsedBytes", inUse);
    addNumber(dict, "vramFreeBytes", vramFree);
    addNumber(dict, "Core Clock(MHz)", mhz);
    return dict;
}

/* copyProperty (not getProperty): base copyProperty retain()s whatever
 * getProperty returns (XNU IORegistryEntry.cpp), so a fresh dict handed
 * out via getProperty would leak +1 on every poll. Return our own
 * refcount-1 dictionary directly for this key instead. */
OSObject *MyIntelAccelerator::copyProperty(const OSSymbol *aKey) const {
    if (aKey && aKey->isEqualTo("PerformanceStatistics")) {
        if (OSDictionary *d = makePerformanceStatistics())
            return d;
    }
    return super::copyProperty(aKey);
}

/* Stats/ioreg read via IORegistryEntryCreateCFProperties, which drives
 * serializeProperties — refresh the table entry with live values first
 * (setProperty retains; release ours), then serialize as usual. */
bool MyIntelAccelerator::serializeProperties(OSSerialize *s) const {
    if (OSDictionary *d = makePerformanceStatistics()) {
        const_cast<MyIntelAccelerator *>(this)->setProperty("PerformanceStatistics", d);
        d->release();
    }
    return super::serializeProperties(s);
}

bool MyIntelAccelerator::publishProperties(void) {
    /* 5.0.424: real chip name + PCI ids on THIS node. Stats.app
     * (GPU.framework InfoReader) reads model/vendor-id/device-id
     * from the IOAccelerator entry's own properties (binary-proved:
     * "device-id or vendor-id not found" / "GPU model not found"
     * paths); previously model claimed Gen11 ICL and vendor/device
     * were missing here (only on the grandparent IOPCIDevice). */
    setProperty("model", "Intel Iris Xe Graphics (Raptor Lake-U)");
    {
        const uint32_t vid = 0x8086, did = 0xA7AC; /* LE, as on IOPCIDevice */
        OSData *d = OSData::withBytes(&vid, sizeof(vid));
        if (d) { setProperty("vendor-id", d); d->release(); }
        d = OSData::withBytes(&did, sizeof(did));
        if (d) { setProperty("device-id", d); d->release(); }
    }
    setProperty("IOMatchCategory", "IOAccelerator");
    setProperty("CFBundleIdentifier", "com.pongpan-bk.MyIntelGPU");
    setProperty("IOUserClientClass", "MyIntelAccelClient");
    setProperty("IOAccelRevision", 2ULL, 32);

    /* Owner spec (2026-12-15): the display side and the accelerator must agree on
     * IOAccelIndex, and the agreed value is 0 (the display port index), not the
     * accelerator's own registry-side accelID (was 4096). IOAccelFindAccelerator()
     * matches on this trio, so a mismatched index silently fails the pairing. */
    setProperty("IOAccelIndex", 0ULL, 32);

    OSDictionary *cfPlugInTypes = OSDictionary::withCapacity(1);
    if (cfPlugInTypes) {
        OSString *plugin2D = OSString::withCString(kMyAccel2DPlugInName);
        if (plugin2D) {
            cfPlugInTypes->setObject(kMyAccel2DPlugInType, plugin2D);
            plugin2D->release();
        }
        setProperty("IOCFPlugInTypes", cfPlugInTypes);
        cfPlugInTypes->release();
    }

    OSDictionary *displayPipeCaps = OSDictionary::withCapacity(2);
    if (displayPipeCaps) {
        displayPipeCaps->setObject("DisplayPipeSupported", kOSBooleanTrue);
        displayPipeCaps->setObject("TransactionsSupported", kOSBooleanTrue);
        setProperty("IOAccelDisplayPipeCapabilities", displayPipeCaps);
        displayPipeCaps->release();
    }

    setProperty("IOGLBundleName", kMyICLGLBundle);
    setProperty("IODVDBundleName", kMyICLVDABundle);
    setProperty("IOVABundleName", kMyICLVAMEBundle);
    setProperty("IOVARendererID", 17301632ULL, 32);
    setProperty("IOGVACodec", "Gen11");
    setProperty("IOGVABGRAEnc", "Gen11");
    setProperty("IOGVAScaler", "Gen11");
    setProperty("IOGVAXDecode", "2");
    setProperty("IOGVAHEVCDecode", "2");
    setProperty("IOGVAHEVCEncode", "2");

    OSDictionary *h264Caps = OSDictionary::withCapacity(2);
    if (h264Caps && addNumber(h264Caps, "VTQualityRating", 50) && addNumber(h264Caps, "VTRating", 400)) {
        setProperty("IOGVAH264EncodeCapabilities", h264Caps);
    }
    if (h264Caps) {
        h264Caps->release();
    }

    OSDictionary *hevcdDecodeCaps = OSDictionary::withCapacity(2);
    if (hevcdDecodeCaps) {
        OSDictionary *profiles = OSDictionary::withCapacity(3);
        const uint32_t decodeProfiles[] = {1, 2, 3};
        if (profiles && addProfileDict(profiles, "1", "VTMaxDecodeLevel", 186) &&
            addProfileDict(profiles, "2", "VTMaxDecodeLevel", 186) &&
            addProfileDict(profiles, "3", "VTMaxDecodeLevel", 186) &&
            addNumberArray(hevcdDecodeCaps, "VTSupportedProfileArray", decodeProfiles, 3)) {
            hevcdDecodeCaps->setObject("VTPerProfileDetails", profiles);
            setProperty("IOGVAHEVCDecodeCapabilities", hevcdDecodeCaps);
        }
        if (profiles) {
            profiles->release();
        }
        hevcdDecodeCaps->release();
    }

    OSDictionary *hevcdEncodeCaps = OSDictionary::withCapacity(4);
    if (hevcdEncodeCaps) {
        OSDictionary *profiles = OSDictionary::withCapacity(2);
        const uint32_t encodeProfiles[] = {1, 2};
        if (profiles && addProfileDict(profiles, "1", "VTMaxEncodeLevel", 183) &&
            addProfileDict(profiles, "2", "VTMaxEncodeLevel", 183) &&
            addNumber(hevcdEncodeCaps, "VTQualityRating", 80) && addNumber(hevcdEncodeCaps, "VTRating", 100) &&
            addNumberArray(hevcdEncodeCaps, "VTSupportedProfileArray", encodeProfiles, 2)) {
            hevcdEncodeCaps->setObject("VTPerProfileDetails", profiles);
            setProperty("IOGVAHEVCEncodeCapabilities", hevcdEncodeCaps);
        }
        if (profiles) {
            profiles->release();
        }
        hevcdEncodeCaps->release();
    }

    setProperty("IntelMediaCapable", kOSBooleanTrue);
    setProperty("VDBOXCount", 2ULL, 32);
    setProperty("VDBOXEnumeratedCount", 2ULL, 32);
    setProperty("VEBOXCount", 0ULL, 32);
    setProperty("VEBOXEnumeratedCount", 0ULL, 32);

    const int mtlMode = myIntelMTLMode();
    const bool surfGate = myIntelSurfEnabled();
    /* Owner spec (2026-12-15): an explicit myigpu_mtl=1/2 is an owner decision and
     * must publish the Metal keys even when the surface gate is closed. History:
     * publishing before the surface stack is ready crashed WindowServer 3x, so the
     * escape hatch stays -myigpu_nomtl (or removing myigpu_mtl=1). */
    if (mtlMode == 1) {
        setProperty("MetalPluginName", kMyICLMTLPlugin);
        setProperty("MetalPluginClassName", kMyMTLDeviceClass);
        setProperty("IOMTLBundleName", kMyICLMTLPlugin);
        setProperty("GPURawCounterBundleName", kMyICLMTLPlugin);
        setProperty("GPURawCounterPluginClassName", kMyICLRawCounterClass);
        AccelBootLog("METAL KEYS PUB mode=1 (%s %s)%s", kMyICLMTLPlugin, kMyMTLDeviceClass,
                     surfGate ? "" : " surf-gate-bypassed");
    } else if (mtlMode == 2) {
        setProperty("MetalPluginName", kMyCustomMTLPlugin);
        setProperty("MetalPluginClassName", kMyMTLDeviceClass);
        setProperty("IOMTLBundleName", kMyCustomMTLPlugin);
        AccelBootLog("METAL KEYS PUB mode=2 (%s %s)%s", kMyCustomMTLPlugin, kMyMTLDeviceClass,
                     surfGate ? "" : " surf-gate-bypassed");
    } else {
        AccelBootLog("METAL KEYS SUPPRESSED");
    }

    OSDictionary *perfStats = OSDictionary::withCapacity(1);
    if (perfStats) {
        setProperty("PerformanceStatistics", perfStats);
        perfStats->release();
    }

    return true;
}

/* =========================================================================
 *  MyIntelAccelClient
 * ========================================================================= */

OSDefineMetaClassAndStructors(MyIntelAccelClient, IOUserClient)

bool MyIntelAccelClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type,
                                      OSDictionary *properties) {
    if (!IOUserClient::initWithTask(owningTask, securityToken, type, properties)) {
        AccelDebug("AccelClient initWithTask: super failed");
        return false;
    }
    fAccel = NULL;
    fClientType = type;
    fClientTask = owningTask;
    fNotifyPort = MACH_PORT_NULL;
    bzero(fAsyncRef, sizeof(fAsyncRef));
    fHasAsyncRef = false;
    fQueueID = 0;
    fSubmitLogged = 0;
    fShmemDumpLogged = 0;
    fSharedClient = NULL;
    fDirtyRingMD = NULL;
    fDirtyRingMap = NULL;
    fDirtyRingKernMap = NULL;
    fDirtyRingUserVA = 0;
    fMemType0MD = NULL;
    fSurfaceID = 0;
    fColorMode = 0;
    fShapeW = fShapeH = 0;
    fResLock = IOLockAlloc();
    if (!fResLock) {
        return false;
    }
    fResTable = NULL;
    fResCap = 0;
    fNextResID = 1;
    fNextGpuVA = 0x0000000100100000ULL;
    return true;
}

bool MyIntelAccelClient::start(IOService *provider) {
    fAccel = OSDynamicCast(MyIntelAccelerator, provider);
    if (!fAccel) {
        AccelDebug("AccelClient start: provider is not MyIntelAccelerator");
        return false;
    }
    return IOUserClient::start(provider);
}

void MyIntelAccelClient::releaseAllSharedResources(void) {
    if (fResLock) {
        IOLockLock(fResLock);
    }
    if (fResTable) {
    for (uint32_t i = 0; i < fResCap; i++) {
        if (fResTable[i].inUse) {
            if (fResTable[i].userMap) {
                fResTable[i].userMap->release();
                fResTable[i].userMap = NULL;
            }
            if (fResTable[i].md) {
                fResTable[i].md->complete();
                fResTable[i].md->release();
                fResTable[i].md = NULL;
            }
            fResTable[i].inUse = false;
            fResTable[i].isShmem = false;
            fResTable[i].resID = 0;
            fResTable[i].iosurfaceID = 0;
        }
    }
    }
    if (fResLock) {
        IOLockUnlock(fResLock);
    }
}

IOReturn MyIntelAccelClient::clientClose(void) {
    if (fAccel && fSurfaceID) {
        fAccel->surfaceReleaseByID(fSurfaceID);
    }
    releaseAllSharedResources();
    if (fDirtyRingKernMap) {
        fDirtyRingKernMap->release();
        fDirtyRingKernMap = NULL;
    }
    if (fDirtyRingMap) {
        fDirtyRingMap->release();
        fDirtyRingMap = NULL;
    }
    if (fDirtyRingMD) {
        fDirtyRingMD->complete();
        fDirtyRingMD->release();
        fDirtyRingMD = NULL;
    }
    if (fMemType0MD) {
        fMemType0MD->complete();
        OSSafeReleaseNULL(fMemType0MD);
    }
    fDirtyRingUserVA = 0;
    fNotifyPort = MACH_PORT_NULL;
    fHasAsyncRef = false;
    bzero(fAsyncRef, sizeof(fAsyncRef));
    AccelDebug("AccelClient clientClose — surface %u cleaned up", fSurfaceID);
    terminate();
    return kIOReturnSuccess;
}

void MyIntelAccelClient::free(void) {
    MyIntelAccelClient *shared = NULL;
    if (fResLock) {
        IOLockLock(fResLock);
    }
    shared = fSharedClient;
    fSharedClient = NULL;
    if (fResLock) {
        IOLockUnlock(fResLock);
    }
    if (shared) {
        shared->release();
    }
    releaseAllSharedResources();
    if (fDirtyRingKernMap) {
        fDirtyRingKernMap->release();
        fDirtyRingKernMap = NULL;
    }
    if (fDirtyRingMap) {
        fDirtyRingMap->release();
        fDirtyRingMap = NULL;
    }
    if (fDirtyRingMD) {
        fDirtyRingMD->complete();
        fDirtyRingMD->release();
        fDirtyRingMD = NULL;
    }
    if (fMemType0MD) {
        fMemType0MD->complete();
        OSSafeReleaseNULL(fMemType0MD);
    }
    if (fResTable) {
        IODelete(fResTable, AccelResourceSlot, fResCap);
        fResTable = NULL;
        fResCap = 0;
    }
    if (fResLock) {
        IOLockFree(fResLock);
        fResLock = NULL;
    }
    IOUserClient::free();
}

IOReturn MyIntelAccelClient::registerNotificationPort(mach_port_t port, UInt32 type, UInt32 refCon) {
    (void)type;
    (void)refCon;
    fNotifyPort = port;
    AccelBootLog("NOTIFY PORT reg t=0x%X port=%p", (unsigned int)fClientType, (void *)(uintptr_t)port);
    return kIOReturnSuccess;
}

/* Prepared is not enough: a descriptor can resolve to zero physical pages.
 * Handing that to a client with kIOReturnSuccess produces WindowServer's
 * "VM - Returned success with no page" and a QuartzCore push_surface abort. */
static bool myIntelMemoryHasPages(IOMemoryDescriptor *md) {
    if (!md || md->getLength() == 0)
        return false;
    IOByteCount segLen = 0;
    const addr64_t pa = md->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    return pa != 0 && segLen != 0;
}

IOReturn MyIntelAccelClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                 IOMemoryDescriptor **memory) {
    if (!options || !memory)
        return kIOReturnBadArgument;
    *memory = NULL;
    if (type == MYINTEL_MB_MEMORY_TYPE_SURFACE || type == MYINTEL_MB_MEMORY_TYPE_COPY) {
        MyIntelGPU *gpu = fAccel ? fAccel->getGPU() : NULL;
        if (!gpu)
            return kIOReturnNotReady;
        IOMemoryDescriptor *md = gpu->createMilestoneBDescriptor(type);
        if (!md)
            return kIOReturnNotReady;
        if (!myIntelMemoryHasPages(md)) {
            AccelBootLog("clientMemoryForType t=0x%X milestone no pages", (unsigned)type);
            md->complete();
            md->release();
            return kIOReturnVMError;
        }
        *options = 0;
        *memory = md;
        return kIOReturnSuccess;
    }
    if (!fAccel || !fSurfaceID) {
        /* IOConnectMapMemory(type=0): WindowServer / MTLIGAccelDevice maps this
         * right after newUserClient(0x5/0x6), before any SetShape, and used to
         * get NotReady and fall back to CompositorSW (boot log 22:07:53
         * "clientMemoryForType type=0 no backing").
         *
         * Evidence from the live binaries (2026-12-15):
         * - libigdmd.dylib (AppleIntelICLGraphicsMTLDriver) imports no
         *   IOConnectMapMemory/clientMemoryForType symbol at all; the mapping
         *   is done by the IOAcceleratorFamily2 client library and handed back
         *   as memory, so only the kernel side of the contract is visible.
         * - xnu IOUserClient.cpp:4738 (is_io_connect_map_memory64) maps the
         *   descriptor returned here into the caller's task; :2035 the default
         *   impl is kIOReturnUnsupported, so an override is required.
         * - SDK IOAccelSurfaceConnect.h:61-64: eIOAccelSurfaceMemoryTypes has
         *   no named member for type 0 — the value only exists as an integer.
         *
         * Backing size/cache mode are NOT provable from the available headers:
         * nobody in the SDK names them. We return one real page of kernel/user
         * shared memory (same construction as createDeviceShmem/dirty ring,
         * which both proved live against this client), zero-filled, and log
         * the call so the page can be resized from observed traffic. A real
         * mapping that is too small degrades gracefully; a fake pointer would
         * panic. Options 0 = read+write allowed (xnu maps with kIOMapAnywhere
         * | user options; writable memories need the writable entitlement,
         * which WindowServer holds). */
        if (type == 0 &&
            (fClientType == kMyIntelAccelMetalClientType || fClientType == kMyIntelAccelSharedClientType)) {
            if (!fMemType0MD) {
                /* 64 KB (16 pages), not one page: the client library reads a
                 * status table / stamp larger than the first page, and a 4 KB
                 * mapping would SIGBUS it. */
                fMemType0MD = IOBufferMemoryDescriptor::withOptions(
                    kIODirectionInOut | kIOMemoryKernelUserShared, 16 * PAGE_SIZE, PAGE_SIZE);
                if (fMemType0MD) {
                    if (fMemType0MD->prepare() != kIOReturnSuccess) {
                        fMemType0MD->release();
                        fMemType0MD = NULL;
                    } else {
                        void *bytes = fMemType0MD->getBytesNoCopy();
                        if (bytes)
                            bzero(bytes, 16 * PAGE_SIZE);
                    }
                }
            }
            if (fMemType0MD) {
                AccelBootLog("clientMemoryForType type=0 serve page clientType=%u", (unsigned)fClientType);
                fMemType0MD->retain();
                *options = 0;
                *memory = fMemType0MD;
                return kIOReturnSuccess;
            }
        }
        if (type == 0) {
            AccelBootLog("clientMemoryForType type=0 no backing NotReady");
        }
        return kIOReturnNotReady;
    }

    MyIntelAccelerator::SurfaceEntry *ent = fAccel->surfaceFindOrCreate(fSurfaceID);
    if (!ent)
        return kIOReturnNotReady;

    if (ent->memDesc) {
        if (!myIntelMemoryHasPages(ent->memDesc)) {
            AccelBootLog("clientMemoryForType t=0x%X sid=%u shaped no pages", (unsigned)type,
                         (unsigned)fSurfaceID);
            return kIOReturnVMError;
        }
    } else {
        if (!ent->backing || !ent->backing->cpuAddr || !ent->backing->size)
            return kIOReturnNotReady;
        ent->memDesc = IOMemoryDescriptor::withAddressRange((mach_vm_address_t)ent->backing->cpuAddr,
                                                            (mach_vm_size_t)ent->backing->size,
                                                            kIODirectionInOut, kernel_task);
        if (!ent->memDesc)
            return kIOReturnNoMemory;
        if (ent->memDesc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            ent->memDesc->release();
            ent->memDesc = NULL;
            return kIOReturnVMError;
        }
        if (!myIntelMemoryHasPages(ent->memDesc)) {
            AccelBootLog("clientMemoryForType t=0x%X sid=%u backing no pages", (unsigned)type,
                         (unsigned)fSurfaceID);
            ent->memDesc->complete();
            ent->memDesc->release();
            ent->memDesc = NULL;
            return kIOReturnVMError;
        }
    }

    ent->memDesc->retain();
    *memory = ent->memDesc;
    *options = 0;
    return kIOReturnSuccess;
}

static const char gMyAccelName[] = "IOAccelSharedGetConnect";

static inline void putLe32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static inline void putLe64(uint8_t *p, uint64_t v) {
    putLe32(p, (uint32_t)(v & 0xffffffffULL));
    putLe32(p + 4, (uint32_t)(v >> 32));
}

IOReturn MyIntelAccelClient::connectClient(IOUserClient *client) {
    MyIntelAccelClient *peer = OSDynamicCast(MyIntelAccelClient, client);
    if (!peer || peer == this) {
        return kIOReturnSuccess;
    }

    const bool selfShared = (fClientType == kMyIntelAccelSharedClientType);
    const bool selfQueue = (fClientType == kMyIntelAccelCommandQueueClientType ||
                            fClientType == kMyIntelAccelCommandQueueAltClientType);
    const bool peerShared = (peer->fClientType == kMyIntelAccelSharedClientType);
    const bool peerQueue = (peer->fClientType == kMyIntelAccelCommandQueueClientType ||
                            peer->fClientType == kMyIntelAccelCommandQueueAltClientType);

    MyIntelAccelClient *shared = NULL;
    MyIntelAccelClient *queue = NULL;
    if (selfShared && peerQueue) {
        shared = this;
        queue = peer;
    } else if (selfQueue && peerShared) {
        shared = peer;
        queue = this;
    }
    if (!shared || !queue) {
        return kIOReturnSuccess;
    }

    MyIntelAccelClient *old = NULL;
    if (queue->fResLock) {
        IOLockLock(queue->fResLock);
    }
    old = queue->fSharedClient;
    if (old != shared) {
        shared->retain();
        queue->fSharedClient = shared;
    }
    if (queue->fResLock) {
        IOLockUnlock(queue->fResLock);
    }
    if (old && old != shared) {
        old->release();
    }

    AccelDebug("CONNECT selfType=%u peerType=%u shared=%p qid=%llu", (unsigned int)fClientType,
                 (unsigned int)peer->fClientType, (void *)shared, (unsigned long long)queue->fQueueID);
    return kIOReturnSuccess;
}

IOBufferMemoryDescriptor *MyIntelAccelClient::lookupShmem(uint32_t resID) {
    if (resID == 0 || !fResLock || !fResTable) {
        return NULL;
    }
    IOBufferMemoryDescriptor *md = NULL;
    IOLockLock(fResLock);
    for (uint32_t i = 0; i < fResCap; i++) {
        if (fResTable[i].inUse && fResTable[i].isShmem && fResTable[i].resID == resID) {
            md = fResTable[i].md;
            if (md) {
                md->retain();
            }
            break;
        }
    }
    IOLockUnlock(fResLock);
    return md;
}

IOReturn MyIntelAccelClient::fillHwCapsInfo(uint8_t *out, size_t size) {
    if (!out || size < 648)
        return kIOReturnBadArgument;

    const uint32_t kEuCount = 64;
    const uint32_t kSubSlices = 8;
    const uint32_t kEuPerSubSlice = 8;
    const uint32_t kTimestampHz = 19200000;

    if (!kEuCount || !kSubSlices || !kEuPerSubSlice || !kTimestampHz ||
        (kEuCount % kEuPerSubSlice) != 0)
        return kIOReturnInternalError;

    bzero(out, 648);
    putLe32(out + 0x00, 0x00000001);
    /* 5.0.434: real device identity (was fabricated ICL 0x8A528086). Packed
     * vendor|device LE word: bytes 86 80 AC A7 = 8086:A7AC Raptor Lake-U,
     * matching the PCI device this kext binds. Probe-verified: hwInfo reads
     * this word back verbatim into fDeviceID. */
    putLe32(out + 0x08, 0xA7AC8086u);
    putLe32(out + 0x14, kEuCount);
    putLe32(out + 0x30, kSubSlices);
    putLe32(out + 0x3c, kEuPerSubSlice);
    putLe32(out + 0x48, kEuPerSubSlice);
    putLe32(out + 0x50, kSubSlices);
    putLe32(out + 0x7c, kTimestampHz);
    return kIOReturnSuccess;
}

IOReturn MyIntelAccelClient::fillMemoryInfo(uint8_t *out, size_t size) {
    if (!out || size < 16)
        return kIOReturnBadArgument;

    bzero(out, 16);
    putLe64(out + 0x00, 0x0000000100000000ULL);
    putLe64(out + 0x08, 0x0000000100010000ULL);
    return kIOReturnSuccess;
}

/* Shared client (type 6), selector 0: IOAccelResourceCreate */
IOReturn MyIntelAccelClient::createSharedResource(IOExternalMethodArguments *arguments) {
    if (!arguments || !arguments->structureOutput || arguments->structureOutputSize < 0x58 || !fClientTask) {
        return kIOReturnBadArgument;
    }

    const uint8_t *in = (const uint8_t *)arguments->structureInput;
    const size_t inSize = arguments->structureInputSize;
    const uint32_t inTypeFlags = (in && inSize >= 4) ? *(const uint32_t *)(in + 0x00) : 0;
    const uint32_t resType = (inTypeFlags & 0x0FU);
    const bool isBuffer = (resType == 0);
    /* NoCopy applies to buffers only: IOSurface-backed textures (flags 0x82) carry an
     * IOSurfaceID at +0x40, not a client pointer, so they must allocate real memory. */
    const bool isNoCopy = isBuffer && ((inTypeFlags & 0x80U) != 0);
    const uint32_t inIOSurfaceID =
        (!isBuffer && in && inSize >= 0x48 && (inTypeFlags & 0x80U)) ? *(const uint32_t *)(in + 0x40) : 0;

    uint64_t reqBytes = 0;
    /* NOTE: For textures (resType != 0, e.g. 0xEC8-byte MTLIGAccelTexture descriptor),
     * offset +0x58 holds non-size metadata! Only read +0x58/+0x50 for buffers (resType == 0)
     * or standard small 0x60..0x100 IOAccelNewResourceArgs. */
    if (isBuffer && in && inSize >= 0x60) {
        reqBytes = *(const uint64_t *)(in + 0x58);
        if (reqBytes == 0) {
            reqBytes = *(const uint64_t *)(in + 0x50);
        }
    }
    if (reqBytes == 0 && isBuffer && in && inSize >= 0x20) {
        reqBytes = *(const uint64_t *)(in + 0x18);
        if (reqBytes == 0) {
            reqBytes = *(const uint64_t *)(in + 0x10);
        }
    }
    if (reqBytes == 0 && !isBuffer && in && inSize >= 0x10) {
        const uint32_t tw = *(const uint16_t *)(in + 0x08);
        const uint32_t th = *(const uint16_t *)(in + 0x0A);
        const uint32_t td = (inSize >= 0x10 && *(const uint16_t *)(in + 0x0C) > 0)
                                ? *(const uint16_t *)(in + 0x0C)
                                : 1U;
        if (tw > 0 && th > 0 && tw <= 16384 && th <= 16384 && td <= 2048) {
            const uint64_t pitch = ((uint64_t)tw * 8ULL + 255ULL) & ~255ULL;
            reqBytes = pitch * (uint64_t)th * (uint64_t)td;
            if (reqBytes < 65536ULL) {
                reqBytes = 65536ULL;
            }
        }
    }
    if (reqBytes == 0 && !isBuffer) {
        reqBytes = 262144ULL;
    }

    const uint64_t clientPtr = (isNoCopy && in && inSize >= 0x48) ? *(const uint64_t *)(in + 0x40) : 0;
    const uint64_t pinnedGpuVA = (isBuffer && in && inSize >= 0x38) ? *(const uint64_t *)(in + 0x30) : 0;

    uint64_t allocDataBytes = (isNoCopy && clientPtr != 0) ? 0 : ((reqBytes > 0) ? reqBytes : PAGE_SIZE);
    if (allocDataBytes > (128ULL * 1024ULL * 1024ULL)) {
        allocDataBytes = 128ULL * 1024ULL * 1024ULL;
    }
    allocDataBytes = (allocDataBytes + (PAGE_SIZE - 1)) & ~(uint64_t)(PAGE_SIZE - 1);

    const vm_size_t totalMapBytes = (vm_size_t)(PAGE_SIZE + allocDataBytes);
    IOBufferMemoryDescriptor *md =
        IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryKernelUserShared, totalMapBytes, PAGE_SIZE);
    if (!md) {
        return kIOReturnNoMemory;
    }
    if (md->prepare() != kIOReturnSuccess) {
        md->release();
        return kIOReturnNoMemory;
    }
    if (md->getLength() < totalMapBytes || !myIntelMemoryHasPages(md)) {
        md->complete();
        md->release();
        return kIOReturnNoMemory;
    }

    void *kernBytes = md->getBytesNoCopy();
    if (kernBytes) {
        bzero(kernBytes, totalMapBytes);
    }

    IOMemoryMap *userMap = md->createMappingInTask(fClientTask, 0, kIOMapAnywhere);
    if (!userMap) {
        md->complete();
        md->release();
        return kIOReturnNoMemory;
    }

    IOLockLock(fResLock);

    int32_t freeIdx = -1;
    for (uint32_t i = 0; i < fResCap; i++) {
        if (!fResTable[i].inUse) {
            freeIdx = (int32_t)i;
            break;
        }
    }

    if (freeIdx < 0) {
        const uint32_t newCap = (fResCap == 0) ? 128U : (fResCap * 2U);
        if (newCap > 16384U) {
            IOLockUnlock(fResLock);
            userMap->release();
            md->complete();
            md->release();
            return kIOReturnNoResources;
        }
        AccelResourceSlot *newTab = IONew(AccelResourceSlot, newCap);
        if (!newTab) {
            IOLockUnlock(fResLock);
            userMap->release();
            md->complete();
            md->release();
            return kIOReturnNoMemory;
        }
        bzero(newTab, sizeof(AccelResourceSlot) * newCap);
        if (fResTable && fResCap > 0) {
            memcpy(newTab, fResTable, sizeof(AccelResourceSlot) * fResCap);
            IODelete(fResTable, AccelResourceSlot, fResCap);
        }
        freeIdx = (int32_t)fResCap;
        fResTable = newTab;
        fResCap = newCap;
    }

    const uint32_t resID = fNextResID++;
    if (fNextResID == 0) {
        fNextResID = 1;
    }

    const uint64_t gpuStep = ((reqBytes > allocDataBytes ? reqBytes : allocDataBytes) + (PAGE_SIZE - 1)) &
                             ~(uint64_t)(PAGE_SIZE - 1);
    const uint64_t gpuVA = (pinnedGpuVA != 0) ? pinnedGpuVA : fNextGpuVA;
    if (pinnedGpuVA == 0) {
        fNextGpuVA += (gpuStep > 0 ? gpuStep : PAGE_SIZE) + PAGE_SIZE;
    }

    const uint64_t trueDataBytes = (reqBytes > 0) ? reqBytes : allocDataBytes;

    fResTable[freeIdx].resID = resID;
    fResTable[freeIdx].iosurfaceID = inIOSurfaceID;
    fResTable[freeIdx].inUse = true;
    fResTable[freeIdx].isShmem = false;
    fResTable[freeIdx].md = md;
    fResTable[freeIdx].userMap = userMap;
    fResTable[freeIdx].gpuVA = gpuVA;
    fResTable[freeIdx].dataBytes = trueDataBytes;

    IOLockUnlock(fResLock);

    const mach_vm_address_t baseUserVA = userMap->getVirtualAddress();
    const uint64_t clientSharedUserVA = (uint64_t)baseUserVA;
    const uint64_t privSharedUserVA = (uint64_t)baseUserVA + 0x400ULL;
    const uint64_t dataUserVA = (isNoCopy && clientPtr != 0) ? clientPtr : ((uint64_t)baseUserVA + PAGE_SIZE);

    if (kernBytes) {
        uint8_t *meta = (uint8_t *)kernBytes;
        /* NOTE: MTLIOAccelResource init checks *(uint32_t *)(clientShared + 0x104):
         * +0x100 = resourceID; +0x104 = kernel status/mode (0 = normal; 0x82 = remote/fail).
         * Keep +0x104 as 0 so NoCopy buffers (inTypeFlags == 0x82) never fail initialization! */
        putLe32(meta + 0x100, resID);
        putLe32(meta + 0x104, 0);
    }

    uint8_t *out = (uint8_t *)arguments->structureOutput;
    bzero(out, arguments->structureOutputSize);
    putLe64(out + 0x00, gpuVA);
    putLe64(out + 0x08, dataUserVA);
    putLe64(out + 0x10, clientSharedUserVA);
    putLe64(out + 0x18, privSharedUserVA);
    putLe32(out + 0x20, 0);
    putLe64(out + 0x28, trueDataBytes);
    putLe64(out + 0x30, 0x0000000000020000ULL + (uint64_t)resID);
    putLe64(out + 0x38, (uint64_t)resID);
    putLe64(out + 0x40, trueDataBytes);
    putLe64(out + 0x48, 0);
    putLe64(out + 0x50, trueDataBytes);

    if (resID <= 8) {
        AccelDebug("RESOURCE CREATE id=%u flags=0x%X req=%llu dataVA=0x%llX gpuVA=0x%llX outSz=%lu",
                     resID, inTypeFlags, (unsigned long long)trueDataBytes,
                     (unsigned long long)dataUserVA, (unsigned long long)gpuVA,
                     (unsigned long)arguments->structureOutputSize);
    }

    return kIOReturnSuccess;
}

IOReturn MyIntelAccelClient::registerSurfaceMemory(IOExternalMethodArguments *arguments) {
    if (!arguments || !arguments->structureInput ||
        arguments->structureInputSize < sizeof(MyIntelSurfaceMemoryReg) || !fAccel || !fClientTask) {
        return kIOReturnBadArgument;
    }
    const MyIntelSurfaceMemoryReg *in = (const MyIntelSurfaceMemoryReg *)arguments->structureInput;
    if (!in->surfaceID || !in->userAddr || !in->size) {
        return kIOReturnBadArgument;
    }
    IOMemoryDescriptor *md =
        IOMemoryDescriptor::withAddressRange(in->userAddr, in->size, kIODirectionInOut, fClientTask);
    if (!md) {
        return kIOReturnNoMemory;
    }
    if (md->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        md->release();
        return kIOReturnVMError;
    }
    IOMemoryMap *map = md->map();
    if (!map) {
        md->complete(kIODirectionInOut);
        md->release();
        return kIOReturnNoMemory;
    }
    if (!fAccel->surfaceAttachExternal(in->surfaceID, map, md, in->size)) {
        map->release();
        md->complete(kIODirectionInOut);
        md->release();
        return kIOReturnError;
    }
    if (in->reserved) {
        MyIntelAccelerator::SurfaceEntry *se = fAccel->surfaceLookup(in->surfaceID);
        if (se) {
            se->w = in->reserved & 0xFFFFu;
            se->h = in->reserved >> 16;
        }
    }
    AccelDebug("MyIntelAccelClient: [regsurf] sid=%u userVA=0x%llX size=%llu kernVA=%p\n", in->surfaceID,
          (unsigned long long)in->userAddr, (unsigned long long)in->size, (void *)map->getVirtualAddress());
    return kIOReturnSuccess;
}

/* Surface selectors 6/9/17. Scalar ABI: [0]=index [1]=options [2]=backingVA
 * [3]=rowBytes [4]=backingLength. backingVA==0 asks for a shared buffer that is
 * handed back through clientMemoryForType(0); non-zero pins the caller's range. */
IOReturn MyIntelAccelClient::surfaceSetShapeBackingAndLength(IOExternalMethodArguments *arguments) {
    if (!fAccel || !arguments)
        return kIOReturnBadArgument;

    const uint32_t scCount = arguments->scalarInputCount;
    const uint64_t backingVA = (scCount >= 3 && arguments->scalarInput) ? arguments->scalarInput[2] : 0;
    uint32_t rowBytes = (scCount >= 4 && arguments->scalarInput) ? (uint32_t)arguments->scalarInput[3] : 0;
    uint64_t backingLen = (scCount >= 5 && arguments->scalarInput) ? arguments->scalarInput[4] : 0;

    uint32_t width = 0, height = 0;
    if (arguments->structureInput &&
        arguments->structureInputSize >= sizeof(uint32_t) + sizeof(IOAccelBounds)) {
        const IOAccelDeviceRegion *rgn = (const IOAccelDeviceRegion *)arguments->structureInput;
        if (rgn->bounds.w > 0 && rgn->bounds.h > 0) {
            width = (uint32_t)rgn->bounds.w;
            height = (uint32_t)rgn->bounds.h;
        }
    }
    if (width == 0)
        width = 1920u;
    if (height == 0)
        height = 1080u;
    if (width > 8192u || height > 8192u)
        return kIOReturnBadArgument;

    if (rowBytes < width * 4u)
        rowBytes = (width * 4u + 63u) & ~63u;

    uint64_t neededBytes = (uint64_t)rowBytes * height;
    neededBytes = (neededBytes + PAGE_SIZE - 1ULL) & ~(uint64_t)(PAGE_SIZE - 1ULL);
    if (backingLen == 0 || backingLen < neededBytes)
        backingLen = neededBytes;
    if (backingLen > (256ULL << 20))
        return kIOReturnNoMemory;

    if (fSurfaceID == 0)
        fSurfaceID = __atomic_fetch_add(&sNextAutoSurfaceID, 1u, __ATOMIC_SEQ_CST);

    MyIntelAccelerator::SurfaceEntry *ent = fAccel->surfaceFindOrCreate(fSurfaceID);
    if (!ent)
        return kIOReturnNoMemory;

    /* Exact-match reuse: identical sid+dims+pitch+options+format+mode keeps the
     * existing descriptor/GEM mapping (no release, no alloc, no full bzero).
     * Any size/pitch/VA/mode change falls through to the original path. */
    const uint64_t wantVA = backingVA;
    const uintptr_t wantTask = backingVA ? (uintptr_t)fClientTask : 0;
    const uint32_t wantOpts = (scCount >= 2 && arguments->scalarInput) ? (uint32_t)arguments->scalarInput[1] : 0;
    bool reuse = false;
    if (!myIntelNoReuse() && ent->memDesc && ent->w == width && ent->h == height && ent->pitch == rowBytes &&
        ent->bytes >= backingLen && ent->extBytes >= backingLen && ent->shapeOpts == wantOpts &&
        ent->colorMode == ent->fmtMode) {
        reuse = wantVA ? (ent->userVA == wantVA && ent->userTask == wantTask && ent->extBytes == backingLen)
                       : (ent->userVA == 0);
    }
    if (!reuse) {
    surfaceReleaseMemDesc(ent);
    if (ent->backing && fAccel->getGPU()) {
        MyIntelGPU *gpu = fAccel->getGPU();
        gemBufferDestroy(ent->backing, gpu->getGsm(), &MyIntelGPU::ggttInvalidateTrampoline, gpu);
        ent->backing = NULL;
    }
    ent->bytes = 0;

    if (backingVA != 0 && fClientTask != NULL) {
        IOMemoryDescriptor *umd = IOMemoryDescriptor::withAddressRange(
            (mach_vm_address_t)backingVA, (mach_vm_size_t)backingLen, kIODirectionInOut, fClientTask);
        if (!umd)
            return kIOReturnVMError;
        if (umd->prepare(kIODirectionInOut) != kIOReturnSuccess || !myIntelMemoryHasPages(umd)) {
            umd->release();
            return kIOReturnVMError;
        }
        /* WC first (5.0.428): IOSurface ext backing is streaming write/read copy
         * traffic; UC reads/writes are the slowest cache mode. Aperture BAR2 is
         * already WC (MyIntelGPU.cpp kIOMapWriteCombined) — match it here.
         * Fallbacks preserve success on SDKs without the WC constant. */
        IOMemoryMap *umap = NULL;
#if defined(kIOMapWriteCombineCache)
        umap = umd->map(kIOMapAnywhere | kIOMapWriteCombineCache);
#elif defined(kIOMapWriteCombined)
        umap = umd->map(kIOMapAnywhere | kIOMapWriteCombined);
#endif
        if (!umap)
            umap = umd->map(kIOMapInhibitCache);
        if (!umap) {
            AccelBootLog("surf17 sid=%u user backing map failed", (unsigned)fSurfaceID);
            umd->complete(kIODirectionInOut);
            umd->release();
            return kIOReturnVMError;
        }
        ent->extMap = umap;
        ent->extAddr = (uint8_t *)umap->getVirtualAddress();
        ent->extBytes = backingLen;
        ent->memDesc = umd;
    } else {
        IOBufferMemoryDescriptor *bmd = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, kIOMemoryKernelUserShared | kIODirectionInOut | kIOMemoryPageable, (vm_size_t)backingLen,
            PAGE_SIZE);
        if (!bmd)
            return kIOReturnNoMemory;
        void *kb = bmd->getBytesNoCopy();
        if (bmd->prepare(kIODirectionInOut) != kIOReturnSuccess || !kb || !myIntelMemoryHasPages(bmd)) {
            bmd->release();
            return kIOReturnVMError;
        }
        bzero(kb, (size_t)backingLen);
        ent->extAddr = (uint8_t *)kb;
        ent->extBytes = backingLen;
        ent->memDesc = bmd;
    }

    if (!reuse) {
        ent->pitch = rowBytes;
        ent->userVA = wantVA;
        ent->userTask = wantTask;
        ent->shapeOpts = wantOpts;
        ent->fmtMode = ent->colorMode;
    }
    }
    ent->w = width;
    ent->h = height;
    ent->bytes = backingLen;
    fShapeW = width;
    fShapeH = height;

    if (arguments->structureOutput && arguments->structureOutputSize > 0) {
        bzero(arguments->structureOutput, arguments->structureOutputSize);
        if (arguments->structureOutputSize >= 0x20) {
            uint8_t *out = (uint8_t *)arguments->structureOutput;
            putLe32(out + 0x10, rowBytes);
            putLe32(out + 0x14, width);
            putLe32(out + 0x18, height);
            putLe32(out + 0x1C, ((uint32_t)'A') | ((uint32_t)'R' << 8) | ((uint32_t)'G' << 16) |
                                    ((uint32_t)'B' << 24));
        }
    }

    AccelDebug("MyIntelAccelClient: [surf17] sid=%u %ux%u pitch=%u bytes=0x%llX extVA=0x%llX OK\n", fSurfaceID, width,
          height, rowBytes, (unsigned long long)backingLen, (unsigned long long)backingVA);
    return kIOReturnSuccess;
}

IOReturn MyIntelAccelClient::deleteSharedResource(IOExternalMethodArguments *arguments) {
    if (!arguments) {
        return kIOReturnBadArgument;
    }

    uint32_t targetID = 0;
    if (arguments->scalarInput && arguments->scalarInputCount >= 1) {
        targetID = (uint32_t)arguments->scalarInput[0];
    } else if (arguments->structureInput && arguments->structureInputSize >= 4) {
        targetID = *(const uint32_t *)arguments->structureInput;
    }
    if (targetID == 0) {
        return kIOReturnSuccess;
    }

    IOMemoryMap *mapToFree = NULL;
    IOBufferMemoryDescriptor *mdToFree = NULL;

    IOLockLock(fResLock);
    for (uint32_t i = 0; i < fResCap; i++) {
        if (fResTable[i].inUse && !fResTable[i].isShmem && fResTable[i].resID == targetID) {
            mapToFree = fResTable[i].userMap;
            mdToFree = fResTable[i].md;
            fResTable[i].userMap = NULL;
            fResTable[i].md = NULL;
            fResTable[i].inUse = false;
            fResTable[i].resID = 0;
            fResTable[i].iosurfaceID = 0;
            break;
        }
    }
    IOLockUnlock(fResLock);

    if (mapToFree) {
        mapToFree->release();
    }
    if (mdToFree) {
        mdToFree->complete();
        mdToFree->release();
    }
    return kIOReturnSuccess;
}

/* Shared client (type 6), selector 7: IOAccelSharedCreateDeviceShmem
 * scalarInput[0] = initialSize -> structureOutput (16B): { uint64_t userVA; uint32_t size; uint32_t shmemID; } */
IOReturn MyIntelAccelClient::createDeviceShmem(IOExternalMethodArguments *arguments) {
    if (!arguments || !arguments->structureOutput || arguments->structureOutputSize < 16 || !fClientTask) {
        return kIOReturnBadArgument;
    }

    uint64_t reqBytes = (arguments->scalarInput && arguments->scalarInputCount >= 1) ? arguments->scalarInput[0] : 0;
    if (reqBytes == 0) {
        reqBytes = 65536ULL;
    }
    if (reqBytes > (16ULL * 1024ULL * 1024ULL)) {
        reqBytes = 16ULL * 1024ULL * 1024ULL;
    }
    const vm_size_t allocBytes = (vm_size_t)((reqBytes + (PAGE_SIZE - 1)) & ~(uint64_t)(PAGE_SIZE - 1));

    IOBufferMemoryDescriptor *md =
        IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryKernelUserShared, allocBytes, PAGE_SIZE);
    if (!md) {
        return kIOReturnNoMemory;
    }
    if (md->prepare() != kIOReturnSuccess) {
        md->release();
        return kIOReturnNoMemory;
    }

    void *kernBytes = md->getBytesNoCopy();
    if (kernBytes) {
        bzero(kernBytes, allocBytes);
    }

    IOMemoryMap *userMap = md->createMappingInTask(fClientTask, 0, kIOMapAnywhere);
    if (!userMap) {
        md->complete();
        md->release();
        return kIOReturnNoMemory;
    }

    IOLockLock(fResLock);
    int32_t freeIdx = -1;
    for (uint32_t i = 0; i < fResCap; i++) {
        if (!fResTable[i].inUse) {
            freeIdx = (int32_t)i;
            break;
        }
    }
    if (freeIdx < 0) {
        const uint32_t newCap = (fResCap == 0) ? 128U : (fResCap * 2U);
        if (newCap > 16384U) {
            IOLockUnlock(fResLock);
            userMap->release();
            md->complete();
            md->release();
            return kIOReturnNoResources;
        }
        AccelResourceSlot *newTab = IONew(AccelResourceSlot, newCap);
        if (!newTab) {
            IOLockUnlock(fResLock);
            userMap->release();
            md->complete();
            md->release();
            return kIOReturnNoMemory;
        }
        bzero(newTab, sizeof(AccelResourceSlot) * newCap);
        if (fResTable && fResCap > 0) {
            memcpy(newTab, fResTable, sizeof(AccelResourceSlot) * fResCap);
            IODelete(fResTable, AccelResourceSlot, fResCap);
        }
        freeIdx = (int32_t)fResCap;
        fResTable = newTab;
        fResCap = newCap;
    }

    const uint32_t shmemID = fNextResID++;
    if (fNextResID == 0) {
        fNextResID = 1;
    }

    fResTable[freeIdx].resID = shmemID;
    fResTable[freeIdx].inUse = true;
    fResTable[freeIdx].isShmem = true;
    fResTable[freeIdx].md = md;
    fResTable[freeIdx].userMap = userMap;
    fResTable[freeIdx].gpuVA = 0;
    fResTable[freeIdx].dataBytes = (uint64_t)allocBytes;
    IOLockUnlock(fResLock);

    const uint64_t userVA = (uint64_t)userMap->getVirtualAddress();
    uint8_t *out = (uint8_t *)arguments->structureOutput;
    bzero(out, arguments->structureOutputSize);
    putLe64(out + 0x00, userVA);
    putLe32(out + 0x08, (uint32_t)allocBytes);
    putLe32(out + 0x0c, shmemID);
    arguments->structureOutputSize = 16;

    if (shmemID <= 16) {
        AccelDebug("SHMEM CREATE id=%u size=%u userVA=0x%llX",
                     shmemID, (unsigned int)allocBytes, (unsigned long long)userVA);
    }

    return kIOReturnSuccess;
}

/* Shared client (type 6), selector 8: IOAccelSharedDestroyDeviceShmem */
IOReturn MyIntelAccelClient::destroyDeviceShmem(IOExternalMethodArguments *arguments) {
    if (!arguments) {
        return kIOReturnBadArgument;
    }

    uint32_t targetID = 0;
    if (arguments->scalarInput && arguments->scalarInputCount >= 1) {
        targetID = (uint32_t)arguments->scalarInput[0];
    } else if (arguments->structureInput && arguments->structureInputSize >= 4) {
        targetID = *(const uint32_t *)arguments->structureInput;
    }
    if (targetID == 0) {
        return kIOReturnSuccess;
    }

    IOMemoryMap *mapToFree = NULL;
    IOBufferMemoryDescriptor *mdToFree = NULL;

    IOLockLock(fResLock);
    for (uint32_t i = 0; i < fResCap; i++) {
        if (fResTable[i].inUse && fResTable[i].isShmem && fResTable[i].resID == targetID) {
            mapToFree = fResTable[i].userMap;
            mdToFree = fResTable[i].md;
            fResTable[i].userMap = NULL;
            fResTable[i].md = NULL;
            fResTable[i].inUse = false;
            fResTable[i].isShmem = false;
            fResTable[i].resID = 0;
            fResTable[i].iosurfaceID = 0;
            break;
        }
    }
    IOLockUnlock(fResLock);

    if (mapToFree) {
        mapToFree->release();
    }
    if (mdToFree) {
        mdToFree->complete();
        mdToFree->release();
    }
    return kIOReturnSuccess;
}

/* CommandQueue client (type 8/9), selector 0: IOConnectCallAsyncScalarMethod */
IOReturn MyIntelAccelClient::registerQueueNotification(IOExternalMethodArguments *arguments) {
    if (!arguments) {
        return kIOReturnBadArgument;
    }
    if (arguments->asyncWakePort != MACH_PORT_NULL && arguments->asyncReference &&
        arguments->asyncReferenceCount >= kIOAsyncCalloutCount) {
        bzero(fAsyncRef, sizeof(fAsyncRef));
        const uint32_t copyCnt = (arguments->asyncReferenceCount <= kOSAsyncRef64Count)
                                     ? arguments->asyncReferenceCount
                                     : (uint32_t)kOSAsyncRef64Count;
        memcpy(fAsyncRef, arguments->asyncReference, copyCnt * sizeof(io_user_reference_t));
        setAsyncReference64(fAsyncRef,
                            arguments->asyncWakePort,
                            (mach_vm_address_t)arguments->asyncReference[kIOAsyncCalloutFuncIndex],
                            arguments->asyncReference[kIOAsyncCalloutRefconIndex]);
        fAsyncRef[kIOAsyncReservedIndex] |= 1ULL;
        fHasAsyncRef = true;
        AccelDebug("QUEUE ASYNC registered type=%u wakePort=%p ref0=0x%llX cb=0x%llX refcon=0x%llX",
                     (unsigned int)fClientType,
                     (void *)(uintptr_t)arguments->asyncWakePort,
                     (unsigned long long)fAsyncRef[kIOAsyncReservedIndex],
                     (unsigned long long)arguments->asyncReference[kIOAsyncCalloutFuncIndex],
                     (unsigned long long)arguments->asyncReference[kIOAsyncCalloutRefconIndex]);
    }
    return kIOReturnSuccess;
}

/* CommandQueue client (type 8/9), selector 1: IOAccelCommandQueueSubmitCommandBuffers
 * Header: 8B { uint32_t flags; int32_t count; }
 * Entry (24B each): { uint32_t kernShmemID; uint32_t segShmemID; uint64_t schedBlock; uint64_t compBlock; } */
IOReturn MyIntelAccelClient::submitCommandBuffers(IOExternalMethodArguments *arguments) {
    if (!arguments || !arguments->structureInput || arguments->structureInputSize < 8) {
        return kIOReturnBadArgument;
    }

    const uint8_t *in = (const uint8_t *)arguments->structureInput;
    const size_t inSize = arguments->structureInputSize;
    const int32_t count = *(const int32_t *)(in + 0x04);
    if (count <= 0) {
        return kIOReturnSuccess;
    }

    const size_t needed = 8ULL + (size_t)count * 24ULL;
    if (inSize < needed) {
        return kIOReturnBadArgument;
    }

    MyIntelGPU *gpu = fAccel ? fAccel->getGPU() : NULL;
    MyIntelRing *rcs = gpu ? gpu->getRingRCS() : NULL;
    MyIntelRingCallbacks *cb = gpu ? gpu->getRingCallbacks() : NULL;

    for (int32_t i = 0; i < count; i++) {
        const uint8_t *entry = in + 8 + ((size_t)i * 24ULL);
        const uint32_t kernShmemID = *(const uint32_t *)(entry + 0x00);
        const uint32_t segShmemID = *(const uint32_t *)(entry + 0x04);
        const uint64_t schedBlock = *(const uint64_t *)(entry + 0x08);
        const uint64_t compBlock = *(const uint64_t *)(entry + 0x10);
        const uint64_t tsStart = mach_absolute_time();

        MyIntelAccelClient *sharedClient = NULL;
        if (fResLock) {
            IOLockLock(fResLock);
            sharedClient = fSharedClient;
            if (sharedClient) {
                sharedClient->retain();
            }
            IOLockUnlock(fResLock);
        }

        IOBufferMemoryDescriptor *kernMD = NULL;
        IOBufferMemoryDescriptor *segMD = NULL;
        if (sharedClient) {
            kernMD = sharedClient->lookupShmem(kernShmemID);
            segMD = sharedClient->lookupShmem(segShmemID);
        }
        if (!kernMD && kernShmemID != 0) {
            kernMD = lookupShmem(kernShmemID);
        }
        if (!segMD && segShmemID != 0) {
            segMD = lookupShmem(segShmemID);
        }

        bool ringSubmitted = false;
        if (gpu && rcs && cb && ringIsInitialized(rcs) && (kernMD != NULL || segMD != NULL)) {
            if (ringEmitFlushDW(rcs, true, false)) {
                ringEmitNOOP(rcs);
                ringEmitUserInterrupt(rcs);
                gpu->rpsNotifyEngineActivity();
                ringSubmit(rcs, cb);
                ringSubmitted = true;
            }
        }

        if (sharedClient && kernMD && segMD) {
            executeShmemCommands(sharedClient, kernMD, segMD);
        }

        const uint64_t tsEnd = mach_absolute_time();

        if (fSubmitLogged < 4) {
            fSubmitLogged++;
            AccelDebug("QUEUE SUBMIT qid=%llu count=%d kernShmem=%u segShmem=%u shared=%u ringSubmitted=%u hasAsync=%u",
                         (unsigned long long)fQueueID, (int)count, kernShmemID, segShmemID,
                         (unsigned int)(sharedClient != NULL), (unsigned int)ringSubmitted,
                         (unsigned int)fHasAsyncRef);
        }

        if ((kernMD || segMD) && fShmemDumpLogged < 4) {
            IOBufferMemoryDescriptor *hdrMD = kernMD ? kernMD : segMD;
            uint8_t hdr[16];
            bzero(hdr, sizeof(hdr));
            if (hdrMD->readBytes(0, hdr, sizeof(hdr)) == sizeof(hdr)) {
                fShmemDumpLogged++;
                AccelDebug("QUEUE SHMEM hdr %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
                             hdr[0], hdr[1], hdr[2], hdr[3], hdr[4], hdr[5], hdr[6], hdr[7],
                             hdr[8], hdr[9], hdr[10], hdr[11], hdr[12], hdr[13], hdr[14], hdr[15]);
            }
        }

        if (fHasAsyncRef) {
            if (schedBlock != 0) {
                io_user_reference_t cbArgs[7];
                bzero(cbArgs, sizeof(cbArgs));
                cbArgs[0] = schedBlock;
                cbArgs[2] = tsStart;
                cbArgs[4] = (tsEnd > tsStart) ? tsEnd : (tsStart + 1000ULL);
                cbArgs[6] = 0;
                sendAsyncResult64(fAsyncRef, kIOReturnSuccess, cbArgs, 7);
            }
            if (compBlock != 0) {
                io_user_reference_t cbArgs[7];
                bzero(cbArgs, sizeof(cbArgs));
                cbArgs[0] = compBlock;
                cbArgs[2] = tsStart;
                cbArgs[4] = (tsEnd > tsStart) ? tsEnd : (tsStart + 1000ULL);
                cbArgs[6] = 0;
                sendAsyncResult64(fAsyncRef, kIOReturnSuccess, cbArgs, 7);
            }
        }

        if (segMD) {
            segMD->release();
        }
        if (kernMD) {
            kernMD->release();
        }
        if (sharedClient) {
            sharedClient->flushDirtyRing();
            sharedClient->release();
        }
    }

    return kIOReturnSuccess;
}

IOReturn MyIntelAccelClient::setupDirtyRing(IOExternalMethodArguments *arguments) {
    if (!arguments || !arguments->structureOutput || arguments->structureOutputSize < 24)
        return kIOReturnBadArgument;

    if (!fDirtyRingMD) {
        fDirtyRingMD =
            IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryKernelUserShared, 4096, PAGE_SIZE);
        if (!fDirtyRingMD)
            return kIOReturnNoMemory;
        if (fDirtyRingMD->prepare() != kIOReturnSuccess) {
            fDirtyRingMD->release();
            fDirtyRingMD = NULL;
            return kIOReturnNoMemory;
        }
        fDirtyRingMap = fDirtyRingMD->createMappingInTask(fClientTask, 0, kIOMapAnywhere);
        if (!fDirtyRingMap) {
            fDirtyRingMD->complete();
            fDirtyRingMD->release();
            fDirtyRingMD = NULL;
            return kIOReturnNoMemory;
        }
        fDirtyRingUserVA = fDirtyRingMap->getVirtualAddress();

        fDirtyRingKernMap = fDirtyRingMD->map();
        if (fDirtyRingKernMap) {
            void *kernVA = (void *)fDirtyRingKernMap->getVirtualAddress();
            bzero(kernVA, 4096);
            *(uint32_t *)((uint8_t *)kernVA + 4) = 64;
        }
        AccelDebug("MyIntelAccelerator::[dirtyRing] allocated userVA=0x%llx cap=64 type=%u\n",
              (unsigned long long)fDirtyRingUserVA, (unsigned)fClientType);
    }

    uint64_t *out = (uint64_t *)arguments->structureOutput;
    /* IOAccelShared consumes these as: out[0] = consumer index (kernel side),
     * out[1] = producer index (userspace writes), out[2] = 16-byte entry ring.
     * Capacity is read from out[0]+4 (see IOAccelSharedSetupDirtyRing). */
    out[0] = (uint64_t)fDirtyRingUserVA + 0x00;
    out[1] = (uint64_t)fDirtyRingUserVA + 0x08;
    out[2] = (uint64_t)fDirtyRingUserVA + 0x40;
    arguments->structureOutputSize = 24;
    return kIOReturnSuccess;
}

/* Selector 11 (flush) and queue submit: the kernel side consumed the ring, so
 * advance the consumer to the producer. Without this the 64-entry ring fills
 * (capacity - (producer - consumer) == 0) and Apple's writer spins. */
void MyIntelAccelClient::flushDirtyRing(void) {
    if (!fDirtyRingKernMap)
        return;
    volatile uint32_t *p = (volatile uint32_t *)fDirtyRingKernMap->getVirtualAddress();
    if (!p)
        return;
    __sync_synchronize();
    p[0] = p[2]; /* +0x00 consumer = +0x08 producer */
    __sync_synchronize();
}

IOBufferMemoryDescriptor *MyIntelAccelClient::findResourceByID(uint32_t resID, uint64_t *outBytes,
                                                              uint32_t *outIOSurfaceID) {
    if (resID == 0 || !fResLock || !fResTable)
        return NULL;
    IOBufferMemoryDescriptor *md = NULL;
    IOLockLock(fResLock);
    for (uint32_t i = 0; i < fResCap; i++) {
        if (fResTable[i].inUse && !fResTable[i].isShmem && fResTable[i].resID == resID) {
            md = fResTable[i].md;
            if (md)
                md->retain();
            if (outBytes)
                *outBytes = fResTable[i].dataBytes;
            if (outIOSurfaceID)
                *outIOSurfaceID = fResTable[i].iosurfaceID;
            break;
        }
    }
    IOLockUnlock(fResLock);
    return md;
}

/*
 * Execute the blit commands Apple's Metal driver queued in the shmem pages.
 * Measured layout: kernShmem = record list (hdrSize at +0x4, each record
 * {u32 opcode, u32 size, ...}); opcode 0x00030003 = blit copy with srcOffset at
 * record+0x28, size at +0x2c, dstOffset at +0x38. segShmem holds 0x58-byte
 * resource records (+0x28 = resID; slot 2 = src, slot 3 = dst). Resource
 * mappings are PAGE_SIZE shared header followed by the real data.
 */
/* Integer-only IEEE-754 binary32 -> 8-bit UNORM (no float/SSE in kernel). */
static inline uint8_t f32ToUnorm8(uint32_t b) {
    if (b >> 31)
        return 0;
    int exp = (int)((b >> 23) & 0xFF) - 127;
    uint32_t man = (b & 0x7FFFFFu) | 0x800000u;
    if (exp >= 0)
        return 255;
    if (exp < -8)
        return 0;
    uint32_t sh = (uint32_t)(23 - exp);
    uint64_t v = ((uint64_t)man * 255u + (1ull << (sh - 1))) >> sh;
    return (uint8_t)(v > 255 ? 255 : v);
}

/* Integer-only IEEE-754 binary32 -> unsigned integer (truncating). */
static inline uint32_t f32ToUint(uint32_t b) {
    if (b >> 31)
        return 0;
    int exp = (int)((b >> 23) & 0xFF) - 127;
    if (exp < 0)
        return 0;
    uint32_t man = (b & 0x7FFFFFu) | 0x800000u;
    if (exp > 23)
        return 0xFFFFFFFFu;
    return man >> (23 - exp);
}

/* ============================== [exec3d] ==============================
 * Execute the draw pass Apple's ICL Metal driver encodes in the batch
 * buffer (seg slot 0). Measured layout (tools/apple_icl_full_reloc_dump.m):
 *   seg slot n = sBase + n*0x58, resID at +0x28
 *     slot0 batch (0x21000, commands at +PAGE_SIZE)
 *     slot1 instruction heap (0x181000, Gen11 EU ISA at +PAGE_SIZE)
 *     slot2 surface state heap, slot3 dynamic state heap
 *     slot5 clear data, slot6 target IOSurface resource
 * All arithmetic is integer-only (no float/double/SSE in the kernel).
 */
#define EX3D_MAX_GRF 128
#define EX3D_GRF_DW 8
#define EX3D_MAX_INST 1024
#define EX3D_MAX_URB 256
#define EX3D_MAX_VUE 64
#define EX3D_MAX_VTX 16

struct Ex3dThread {
    uint32_t grf[EX3D_MAX_GRF][EX3D_GRF_DW];
    uint32_t a0[16];
    uint32_t urb[EX3D_MAX_URB];
    uint32_t vue[EX3D_MAX_VUE][EX3D_GRF_DW];
    uint32_t urbDw;
    bool eot;
    bool halt;
};

struct Ex3dInst {
    uint32_t op;
    uint32_t dstNr, dstSub, dstFile, dstHwType, dstHs;
    uint32_t s0Nr, s0Sub, s0File, s0Neg, s0Abs, s0HwType, s0AddrMode, s0Hs, s0Vs, s0Wd;
    uint32_t s1Nr, s1Sub, s1File, s1Neg, s1Abs, s1HwType, s1Hs, s1Vs, s1Wd;
    uint32_t s0IaSub, dstIaSub, dstAddrMode;
    int32_t s0AddrImm, dstAddrImm;
    uint32_t imm, execSize, sat, mathFn, cmpt;
};

/* ---- integer-only IEEE-754 binary32 ---- */
static inline uint32_t f32Sat(uint32_t v) {
    if (v & 0x80000000u)
        return 0;
    if (v >= 0x3F800000u)
        return 0x3F800000u;
    return v;
}

static inline uint32_t f32AddCore(uint32_t a, uint32_t b, uint32_t negB) {
    uint32_t sb = ((b >> 31) ^ (negB & 1u)) & 1u;
    uint32_t ea = (a >> 23) & 0xFFu, eb = (b >> 23) & 0xFFu;
    uint32_t ma = a & 0x7FFFFFu, mb = b & 0x7FFFFFu;
    if (ea == 0xFFu)
        return a | (ma ? 0x400000u : 0u);
    if (eb == 0xFFu)
        return (sb << 31) | (b & 0x7FFFFFFFu) | (mb ? 0x400000u : 0u);
    if (!ea && !ma)
        return (sb << 31) | (b & 0x7FFFFFFFu);
    if (!eb && !mb)
        return a;
    if (!ea)
        ea = 1; /* flush denormals */
    if (!eb)
        eb = 1;
    uint32_t sa = a >> 31;
    if (ea < eb) { /* a keeps the larger exponent */
        uint32_t t = a; a = b; b = t;
        t = ea; ea = eb; eb = t;
        t = ma; ma = mb; mb = t;
        t = sa; sa = sb; sb = t;
    }
    ma |= 0x800000u;
    mb |= 0x800000u;
    uint32_t shift = ea - eb;
    uint64_t big = (uint64_t)ma << 4; /* msb at bit 27 */
    uint64_t small;
    if (shift > 31) {
        small = 1;
    } else {
        small = ((uint64_t)mb << 4) >> shift;
        if (shift && (((uint64_t)mb << 4) & (((uint64_t)1 << shift) - 1u)))
            small |= 1; /* sticky */
    }
    int64_t v = (int64_t)big;
    if (sa)
        v = -v;
    if (sb)
        v -= (int64_t)small;
    else
        v += (int64_t)small;
    int32_t exp = (int32_t)ea;
    if (v == 0)
        return 0;
    uint32_t sign = v < 0;
    uint64_t mag = (uint64_t)(v < 0 ? -v : v);
    /* handle bit 28 BEFORE the normalize loop: mag can be exactly 2^28
     * (e.g. 1.0+1.0), where the loop would shift left to 0 and never exit */
    if (mag & ((uint64_t)1 << 28)) {
        mag >>= 1;
        exp++;
    }
    while (!(mag & ((uint64_t)1 << 27))) {
        mag <<= 1;
        exp--;
    }
    if (exp >= 255)
        return (sign << 31) | 0x7F800000u;
    if (exp <= 0)
        return sign << 31;
    uint32_t man = (uint32_t)(mag >> 4) & 0x7FFFFFu;
    uint32_t rnd = (uint32_t)(mag >> 3) & 1u;
    uint32_t sty = (uint32_t)(mag & 7u) != 0;
    if (rnd && (sty || (man & 1u))) {
        man++;
        if (man == 0x800000u) {
            man = 0;
            exp++;
        }
    }
    if (exp >= 255)
        return (sign << 31) | 0x7F800000u;
    return (sign << 31) | ((uint32_t)exp << 23) | man;
}

static inline uint32_t f32Add(uint32_t a, uint32_t b) { return f32AddCore(a, b, 0); }
static inline uint32_t f32Sub(uint32_t a, uint32_t b) { return f32AddCore(a, b, 1); }

static inline uint32_t f32Mul(uint32_t a, uint32_t b) {
    uint32_t sa = a >> 31, sb = b >> 31;
    uint32_t ea = (a >> 23) & 0xFFu, eb = (b >> 23) & 0xFFu;
    uint32_t ma = a & 0x7FFFFFu, mb = b & 0x7FFFFFu;
    uint32_t sign = (sa ^ sb) << 31;
    if (ea == 0xFFu || eb == 0xFFu)
        return sign | 0x7F800000u | ((ma | mb) ? 0x400000u : 0u);
    if (!ea || !eb)
        return sign;
    uint64_t m = (uint64_t)(ma | 0x800000u) * (uint64_t)(mb | 0x800000u);
    int32_t exp = (int32_t)ea + (int32_t)eb - 126; /* -126: normalize loop shifts when msb is bit 46 */
    while (!(m & ((uint64_t)1 << 47))) {
        m <<= 1;
        exp--;
    }
    uint32_t man = (uint32_t)(m >> 24) & 0x7FFFFFu;
    uint32_t rnd = (uint32_t)((m >> 23) & 1u);
    uint32_t sty = (uint32_t)(m & 0x7FFFFFu) != 0;
    if (rnd && (sty || (man & 1u))) {
        man++;
        if (man == 0x800000u) {
            man = 0;
            exp++;
        }
    }
    if (exp <= 0)
        return sign;
    if (exp >= 255)
        return sign | 0x7F800000u;
    return sign | ((uint32_t)exp << 23) | man;
}

/* 1/x by seeded Newton iteration (2 rounds) using the integer f32 ops. */
static inline uint32_t f32Rcp(uint32_t x) {
    uint32_t e = (x >> 23) & 0xFFu;
    if (!(x & 0x7FFFFFFFu))
        return (x & 0x80000000u) | 0x7F800000u;
    if (e == 0xFFu)
        return 0x7FC00000u;
    uint32_t r = 0x7EF311C3u - x;
    const uint32_t two = 0x40000000u;
    r = f32Mul(r, f32Sub(two, f32Mul(x, r)));
    r = f32Mul(r, f32Sub(two, f32Mul(x, r)));
    return r;
}

static inline int32_t f32ToFixed16(uint32_t b) {
    uint32_t sign = b >> 31;
    uint32_t e = (b >> 23) & 0xFFu;
    uint32_t man = b & 0x7FFFFFu;
    if (e == 0xFFu)
        return sign ? (int32_t)0x80000000 : (int32_t)0x7FFFFFFF;
    if (!e)
        return 0;
    man |= 0x800000u;
    int32_t exp = (int32_t)e - 127;
    int32_t shift = exp - 7; /* value = man*2^(exp-23); *2^16 => man*2^(exp-7) */
    uint32_t v;
    if (shift >= 0) {
        if (shift > 8)
            v = 0x7FFFFFFFu;
        else
            v = man << shift;
    } else {
        if (-shift > 24)
            v = 0;
        else
            v = man >> (-shift);
    }
    if (v > 0x7FFFFFFFu)
        v = 0x7FFFFFFFu;
    return sign ? -(int32_t)v : (int32_t)v;
}

static inline uint8_t fixedToUnorm8(int32_t v) {
    if (v <= 0)
        return 0;
    if (v >= 65536)
        return 255;
    return (uint8_t)(((uint32_t)v * 255u + 32768u) >> 16);
}

/* ---- Gen11 EU instruction decode (128-bit) ----
 * Field layout cross-checked against the reference ISA (Gen11 = "4+" column):
 * opcode 6:0 | dst 60:53 sub 52:48 | src0 76:69 sub 68:64 | src1 108:101 sub 100:96
 * reg files: dst 33:32, src0 38:37, src1 43:42 (0=ARF 1=GRF 2=IMM) */
/* Gen8-11 align1 field positions come from Mesa brw_inst.h (gfx8/gfx11
 * columns): dst_reg_nr 47:40, src0_reg_nr 55:48, src1_reg_nr 63:56 (all in
 * dword 1); dst_subreg 52:48, src0_subreg 68:64, src1_subreg 100:96 (byte
 * units); dst_reg_file 36:35, src0_reg_file 42:41, src1_reg_file 90:89
 * (0=ARF 1=GRF 3=IMM); dst/s0/s1 hw_type 40:37 / 46:43 / 94:91;
 * src0_address_mode 79; sfid 27:24; mlen 124:121; eot 127.
 * gfx11 hw types (brw_reg_type.c gfx11_hw_type): UD=0 D=1 UW=2 W=3 UB=4 B=5
 * UQ=6 Q=7 HF=8 F=9 DF=10 NF=11. */
static void ex3dDecode(const uint32_t *dw, Ex3dInst *in) {
    in->op = dw[0] & 0x7Fu;
    in->sat = (dw[0] >> 31) & 1u;
    in->cmpt = (dw[0] >> 29) & 1u;
    in->execSize = 1u << ((dw[0] >> 21) & 7u);
    in->mathFn = (dw[0] >> 24) & 0xFu;
    in->dstFile = (dw[1] >> 3) & 3u;
    in->dstHwType = (dw[1] >> 5) & 0xFu;
    /* Gen8-11 align1 (Mesa brw_inst.h, column 8+):
     * dst_da_reg_nr 60:53, src0_da_reg_nr 76:69, src1_da_reg_nr 108:101. */
    in->dstNr = (dw[1] >> 21) & 0xFFu;
    in->dstSub = (dw[1] >> 16) & 0x1Fu;
    in->dstHs = (dw[1] >> 29) & 3u;
    in->s0File = (dw[1] >> 9) & 3u;
    in->s0HwType = (dw[1] >> 11) & 0xFu;
    in->s0Nr = (dw[2] >> 5) & 0xFFu;
    in->s1Nr = (dw[3] >> 5) & 0xFFu;
    in->s1File = (dw[2] >> 25) & 3u;
    in->s1HwType = (dw[2] >> 27) & 0xFu;
    in->s0Sub = dw[2] & 0x1Fu;
    in->s0Hs = (dw[2] >> 16) & 3u;
    in->s0Vs = (dw[2] >> 21) & 0xFu;
    in->s0Wd = (dw[2] >> 18) & 7u;
    in->s0AddrMode = (dw[2] >> 15) & 1u;
    in->s0Neg = (dw[2] >> 14) & 1u;
    in->s0Abs = (dw[2] >> 13) & 1u;
    in->s1Sub = dw[3] & 0x1Fu;    /* Gen8-11 src1 region: hstride 113:112, width 116:114, vstride 120:117 */
    in->s1Hs = (dw[3] >> 16) & 3u;
    in->s1Wd = (dw[3] >> 18) & 7u;
    in->s1Vs = (dw[3] >> 21) & 0xFu;
    in->s1Neg = (dw[3] >> 14) & 1u;
    in->s1Abs = (dw[3] >> 13) & 1u;
    in->imm = dw[3];
    /* Indirect (a0) operands. ia_subreg selects one of the 16 a0 words and
     * addr_imm is a signed 10-bit offset split across bit 47 (MSB) and the
     * operand's low field: src0 72:64, dst 56:48. */
    in->s0IaSub = (dw[2] >> 5) & 0xFu;
    in->dstIaSub = (dw[1] >> 25) & 0xFu;
    in->dstAddrMode = (dw[1] >> 31) & 1u;
    const uint32_t s0ImmRaw = (dw[2] & 0x1FFu) | (((dw[1] >> 15) & 1u) << 9);
    const uint32_t dstImmRaw = ((dw[1] >> 16) & 0x1FFu) | (((dw[1] >> 15) & 1u) << 9);
    in->s0AddrImm = (int32_t)(s0ImmRaw << 22) >> 22;
    in->dstAddrImm = (int32_t)(dstImmRaw << 22) >> 22;
}

static inline uint32_t ex3dTypeBytes(uint32_t hw) {
    if (hw == 2u || hw == 3u || hw == 8u) /* UW W HF */
        return 2u;
    if (hw == 4u || hw == 5u) /* UB B */
        return 1u;
    return 4u;
}

static inline bool ex3dFloatType(uint32_t hw) { return hw == 8u || hw == 9u || hw == 10u || hw == 11u; }

/* hstride/vstride/width are element strides (Gen8 encoding) */
static inline uint32_t ex3dLaneElem(uint32_t lane, uint32_t hsEnc, uint32_t vsEnc, uint32_t wdEnc) {
    const uint32_t hs = (hsEnc == 3u) ? 4u : hsEnc;
    const uint32_t vs = (vsEnc == 0u) ? 0u : (1u << (vsEnc - 1u));
    const uint32_t width = 1u << wdEnc;
    return (lane / width) * vs + (lane % width) * hs;
}

static inline uint32_t ex3dLoad(const uint8_t *raw, uint32_t pos, uint32_t hw) {
    const uint32_t eb = ex3dTypeBytes(hw);
    if (pos + eb > EX3D_MAX_GRF * 32u)
        return 0;
    uint32_t v = 0;
    for (uint32_t k = 0; k < eb; k++)
        v |= (uint32_t)raw[pos + k] << (8u * k);
    if (eb == 2u && hw == 3u)
        return (uint32_t)(int32_t)(int16_t)v;
    if (eb == 1u && hw == 5u)
        return (uint32_t)(int32_t)(int8_t)v;
    return v;
}

static inline void ex3dStore(uint8_t *raw, uint32_t pos, uint32_t hw, uint32_t v) {
    const uint32_t eb = ex3dTypeBytes(hw);
    if (pos + eb > EX3D_MAX_GRF * 32u)
        return;
    for (uint32_t k = 0; k < eb; k++)
        raw[pos + k] = (uint8_t)(v >> (8u * k));
}

/* ARF a0 is a 16-word (16-bit) address register file starting at nr 0x10 */
static inline uint32_t ex3dA0Read(const Ex3dThread *t, uint32_t nr, uint32_t sub) {
    const uint32_t idx = (nr - 0x10u) + (sub >> 1);
    return idx < 16u ? t->a0[idx] : 0u;
}

static inline void ex3dA0Write(Ex3dThread *t, uint32_t nr, uint32_t sub, uint32_t v) {
    const uint32_t idx = (nr - 0x10u) + (sub >> 1);
    if (idx < 16u)
        t->a0[idx] = (uint16_t)(v & 0xFFFFu);
}

static inline uint32_t ex3dImmElem(uint32_t imm, uint32_t hw, uint32_t lane) {
    const uint32_t eb = ex3dTypeBytes(hw);
    if (eb == 2u) {
        const uint32_t v = (imm >> ((lane & 1u) * 16u)) & 0xFFFFu;
        return (hw == 3u) ? (uint32_t)(int32_t)(int16_t)v : v;
    }
    if (eb == 1u) {
        const uint32_t v = (imm >> ((lane & 3u) * 8u)) & 0xFFu;
        return (hw == 5u) ? (uint32_t)(int32_t)(int8_t)v : v;
    }
    return imm;
}

static uint32_t ex3dReadSrc(Ex3dThread *t, const Ex3dInst *in, int which, uint32_t lane, bool isFloatOp) {
    const uint32_t file = which ? in->s1File : in->s0File;
    const uint32_t hw = which ? in->s1HwType : in->s0HwType;
    const uint32_t hsEnc = which ? in->s1Hs : in->s0Hs;
    const uint32_t vsEnc = which ? in->s1Vs : in->s0Vs;
    const uint32_t wdEnc = which ? in->s1Wd : in->s0Wd;
    const bool neg = (which ? in->s1Neg : in->s0Neg) != 0u;
    const bool absf = (which ? in->s1Abs : in->s0Abs) != 0u;
    const uint32_t eb = ex3dTypeBytes(hw);
    const uint32_t elemOff = ex3dLaneElem(lane, hsEnc, vsEnc, wdEnc);
    uint32_t v;

    if (file == 3u) {
        /* Gfx11 immediate encodings (brw_reg_type.c gfx11_hw_type):
         * 0xB :VF 4x8-bit restricted float, 0x4 :UV, 0x5 :V. */
        if (hw == 11u) {
            const uint32_t vf = (in->imm >> ((lane & 3u) * 8u)) & 0xFFu;
            if ((vf & 0x7Fu) == 0u)
                v = (uint32_t)(vf & 0x80u) << 24;
            else
                v = ((uint32_t)(vf >> 7) << 31) | (((uint32_t)((vf >> 4) & 7u) + 124u) << 23) |
                    ((uint32_t)(vf & 0xFu) << 19);
        } else if (hw == 4u) {
            v = (in->imm >> ((lane & 7u) * 4u)) & 0xFu;
        } else if (hw == 5u) {
            const uint32_t nib = (in->imm >> ((lane & 7u) * 4u)) & 0xFu;
            v = (uint32_t)((int32_t)(nib << 28) >> 28);
        } else {
            v = ex3dImmElem(in->imm, hw, lane);
        }
    } else if (!which && in->s0AddrMode) {
        /* a0[k] is a 16-bit byte offset from r0.0 (bits 15:5 RegNum, 4:0
         * SubRegNum -> offset == RegNum*32 + SubRegNum, no extra base). */
        const uint32_t hs = (hsEnc == 3u) ? 4u : hsEnc;
        const uint32_t width = 1u << wdEnc;
        int32_t bytePos;
        if (vsEnc == 0xFu) {
            const uint32_t row = lane / width;
            const uint32_t col = lane % width;
            const int32_t base = (int16_t)t->a0[(in->s0IaSub + row) & 0xFu];
            bytePos = base + in->s0AddrImm + (int32_t)(col * hs * eb);
        } else {
            const uint32_t vs = (vsEnc == 0u) ? 0u : (1u << (vsEnc - 1u));
            const int32_t base = (int16_t)t->a0[in->s0IaSub & 0xFu];
            bytePos = base + in->s0AddrImm +
                      (int32_t)(((lane / width) * vs + (lane % width) * hs) * eb);
        }
        v = ex3dLoad((const uint8_t *)&t->grf[0][0], (uint32_t)bytePos, hw);
    } else if (file == 0u) {
        v = ex3dA0Read(t, in->s0Nr, in->s0Sub + elemOff * eb);
    } else {
        const uint32_t nr = which ? in->s1Nr : in->s0Nr;
        const uint32_t sub = which ? in->s1Sub : in->s0Sub;
        v = ex3dLoad((const uint8_t *)&t->grf[0][0], nr * 32u + sub + elemOff * eb, hw);
    }

    if (isFloatOp || ex3dFloatType(hw)) {
        if (absf)
            v &= 0x7FFFFFFFu;
        if (neg)
            v ^= 0x80000000u;
    } else {
        if (absf && (int32_t)v < 0)
            v = (uint32_t)(-(int32_t)v);
        if (neg)
            v = (uint32_t)(-(int32_t)v);
    }
    return v;
}

static void ex3dWriteDst(Ex3dThread *t, const Ex3dInst *in, uint32_t lane, uint32_t v) {
    const uint32_t eb = ex3dTypeBytes(in->dstHwType);
    uint32_t hs = (in->dstHs == 3u) ? 4u : in->dstHs;
    if (hs == 0u)
        hs = 1u;
    /* Destination region is implied: width = exec size, vstride = 0, so channel c
     * lands at c * hstride. Using the full source-region formula here collapses
     * every channel onto element 0 whenever the encoded width is 1. */
    const uint32_t elemOff = lane * hs;
    if (in->dstAddrMode) {
        const int32_t pos = (int16_t)t->a0[in->dstIaSub & 0xFu] + in->dstAddrImm + (int32_t)(elemOff * eb);
        ex3dStore((uint8_t *)&t->grf[0][0], (uint32_t)pos, in->dstHwType, v);
        return;
    }
    if (in->dstFile == 0u) {
        if (in->dstNr >= 0x10u)
            ex3dA0Write(t, in->dstNr, in->dstSub + elemOff * eb, v);
        return;
    }
    if (in->dstFile != 1u || in->dstNr >= EX3D_MAX_GRF)
        return;
    ex3dStore((uint8_t *)&t->grf[0][0], in->dstNr * 32u + in->dstSub + elemOff * eb, in->dstHwType, v);
}

static bool ex3dRunVS(const uint8_t *inst, uint64_t instLen, uint32_t ksp, uint32_t vid, Ex3dThread *t) {
    /* Gen11 SIMD8 VS thread payload: r0 = header, r1 = URB handle, r2 = SGVS VertexID */
    t->grf[1][0] = 1u;
    for (uint32_t c = 0; c < EX3D_GRF_DW; c++)
        t->grf[2][c] = vid;

    uint32_t ip = ksp;
    uint32_t trace = 0;
    for (uint32_t n = 0; n < EX3D_MAX_INST && !t->halt; n++) {
        if ((uint64_t)ip + 8u > instLen) {
            IOLog("3d VS oor %X %llX\n", ip, (unsigned long long)instLen);
            return false;
        }
        const uint32_t *dw = (const uint32_t *)(inst + ip);
        Ex3dInst in;
        ex3dDecode(dw, &in);
        const uint32_t len = in.cmpt ? 8u : 16u;
        if ((uint64_t)ip + len > instLen)
            return false;
        if (trace < 12u) {
            trace++;
            AccelDebug("[exec3d] ip=0x%X op=0x%X es=%u dst=%u.%u/%u s0=%u.%u/%u s1=%u.%u/%u imm=%08x\n", ip, in.op,
                  in.execSize, in.dstNr, in.dstSub, in.dstFile, in.s0Nr, in.s0Sub, in.s0File, in.s1Nr, in.s1Sub,
                  in.s1File, in.imm);
        }
        if (in.cmpt || in.op == 0x7Eu || in.op == 0x00u) {
            ip += len;
            continue;
        }

        const bool isFloat = ex3dFloatType(in.dstHwType);
        const uint32_t lanes = in.execSize > 16u ? 16u : in.execSize;
        switch (in.op) {
        case 0x01: /* mov */
            for (uint32_t c = 0; c < lanes; c++) {
                uint32_t v = ex3dReadSrc(t, &in, 0, c, isFloat);
                if (in.sat && isFloat)
                    v = f32Sat(v);
                ex3dWriteDst(t, &in, c, v);
            }
            break;
        case 0x02: /* sel */
            for (uint32_t c = 0; c < lanes; c++) {
                const uint32_t cond = ex3dReadSrc(t, &in, 2, c, false);
                const uint32_t a = ex3dReadSrc(t, &in, 0, c, isFloat);
                ex3dWriteDst(t, &in, c, (cond & 0x80000000u) ? a : 0u);
            }
            break;
        case 0x04: /* not */
            for (uint32_t c = 0; c < lanes; c++)
                ex3dWriteDst(t, &in, c, ~ex3dReadSrc(t, &in, 0, c, false));
            break;
        case 0x05: /* and */
            for (uint32_t c = 0; c < lanes; c++)
                ex3dWriteDst(t, &in, c, ex3dReadSrc(t, &in, 0, c, false) & ex3dReadSrc(t, &in, 1, c, false));
            break;
        case 0x06: /* or */
            for (uint32_t c = 0; c < lanes; c++)
                ex3dWriteDst(t, &in, c, ex3dReadSrc(t, &in, 0, c, false) | ex3dReadSrc(t, &in, 1, c, false));
            break;
        case 0x07: /* xor */
            for (uint32_t c = 0; c < lanes; c++)
                ex3dWriteDst(t, &in, c, ex3dReadSrc(t, &in, 0, c, false) ^ ex3dReadSrc(t, &in, 1, c, false));
            break;
        case 0x08: /* shr */
            for (uint32_t c = 0; c < lanes; c++)
                ex3dWriteDst(t, &in, c, ex3dReadSrc(t, &in, 0, c, false) >> (ex3dReadSrc(t, &in, 1, c, false) & 31u));
            break;
        case 0x09: /* shl */
            for (uint32_t c = 0; c < lanes; c++)
                ex3dWriteDst(t, &in, c, ex3dReadSrc(t, &in, 0, c, false) << (ex3dReadSrc(t, &in, 1, c, false) & 31u));
            break;
        case 0x0C: /* asr */
            for (uint32_t c = 0; c < lanes; c++)
                ex3dWriteDst(t, &in, c, (uint32_t)((int32_t)ex3dReadSrc(t, &in, 0, c, false) >>
                                                  (ex3dReadSrc(t, &in, 1, c, false) & 31u)));
            break;
        case 0x40: /* add */
            for (uint32_t c = 0; c < lanes; c++) {
                const uint32_t a = ex3dReadSrc(t, &in, 0, c, isFloat);
                const uint32_t b = ex3dReadSrc(t, &in, 1, c, isFloat);
                uint32_t r = isFloat ? f32Add(a, b) : (a + b);
                if (in.sat && isFloat)
                    r = f32Sat(r);
                ex3dWriteDst(t, &in, c, r);
            }
            break;
        case 0x41: /* mul */
            for (uint32_t c = 0; c < lanes; c++) {
                const uint32_t a = ex3dReadSrc(t, &in, 0, c, isFloat);
                const uint32_t b = ex3dReadSrc(t, &in, 1, c, isFloat);
                uint32_t r = isFloat ? f32Mul(a, b) : (a * b);
                if (in.sat && isFloat)
                    r = f32Sat(r);
                ex3dWriteDst(t, &in, c, r);
            }
            break;
        case 0x5B: /* mad: dst = src0*src1 + dst */
            for (uint32_t c = 0; c < lanes; c++) {
                const uint32_t a = ex3dReadSrc(t, &in, 0, c, isFloat);
                const uint32_t b = ex3dReadSrc(t, &in, 1, c, isFloat);
                const uint32_t acc = ex3dLoad((const uint8_t *)&t->grf[0][0], in.dstNr * 32u + in.dstSub,
                                             in.dstHwType);
                uint32_t r = isFloat ? f32Add(f32Mul(a, b), acc) : (a * b + acc);
                if (in.sat && isFloat)
                    r = f32Sat(r);
                ex3dWriteDst(t, &in, c, r);
            }
            break;
        case 0x38: /* math */
            for (uint32_t c = 0; c < lanes; c++) {
                const uint32_t a = ex3dReadSrc(t, &in, 0, c, true);
                uint32_t r;
                if (in.mathFn == 0x1u)
                    r = f32Rcp(a);
                else {
                    IOLog("3d math %X ip=%X\n", in.mathFn, ip);
                    return false;
                }
                if (in.sat)
                    r = f32Sat(r);
                ex3dWriteDst(t, &in, c, r);
            }
            break;
        case 0x31: /* send */
        case 0x32: /* sendc */
        case 0x33: /* sends */
        case 0x34: { /* sendsc */
            const uint32_t sfid = (dw[0] >> 24) & 0xFu;
            const uint32_t desc = dw[3] & 0x7FFFFFFFu;
            const uint32_t exMlen = dw[2] & 0xFu;     /* ex_desc bits 9:6 */
            const uint32_t s1 = (dw[1] >> 12) & 0xFFu; /* send_src1_reg_nr 51:44 */
            if (sfid == 6u && (desc & 0xFu) == 7u) {   /* URB_SIMD8_WRITE */
                const uint32_t hdrGrfs = 1u + ((desc >> 15) & 1u) + ((desc >> 17) & 1u);
                uint32_t cmask = 0xFFu;
                if ((desc >> 15) & 1u) {
                    cmask = (t->grf[(in.s0Nr + hdrGrfs - 1u) % EX3D_MAX_GRF][0] >> 16) & 0xFFu;
                    if (!cmask)
                        cmask = 0xFFu; /* sim payload leaves the mask GRF zero */
                }
                const uint32_t goff = (desc >> 4) & 0x7FFu; /* 128-bit OWords per vertex */
                for (uint32_t ch = 0; ch < exMlen; ch++) {
                    if (((cmask >> ch) & 1u) == 0u)
                        continue;
                    const uint32_t r = (s1 + ch) % EX3D_MAX_GRF;
                    const uint32_t v = goff * 4u + ch;
                    if (v < EX3D_MAX_VUE)
                        for (uint32_t c = 0; c < EX3D_GRF_DW; c++)
                            t->vue[v][c] = t->grf[r][c];
                }
            } else {
                IOLog("3d send %u %x %u %X\n", sfid, desc,
                      desc & 0xFu, ip);
            }
            if (dw[3] & 0x80000000u) { /* EOT */
                t->eot = true;
                t->halt = true;
            }
            break;
        }
        default:
            IOLog("3d bad %X ip=%X %x %x %x %x\n", in.op, ip, dw[0], dw[1],
                  dw[2], dw[3]);
            return false;
        }
        ip += len;
    }
    return t->eot;
}

/* VUE payload is SIMD8 SoA: each component occupies one whole GRF (8 dwords);
 * lane 0 is dword 0 of that GRF. */
static inline uint32_t ex3dUrbComp(const Ex3dThread *t, uint32_t comp) {
    return comp < EX3D_MAX_VUE ? t->vue[comp][0] : 0u;
}

/* Fixed-point edge function (16.16 in, 32.32 out). */
static inline int64_t ex3dEdge(int32_t ax, int32_t ay, int32_t bx, int32_t by, int32_t px, int32_t py) {
    return ((int64_t)(px - ax) * (by - ay)) - ((int64_t)(py - ay) * (bx - ax));
}

static uint32_t ex3dRaster(uint32_t w, uint32_t h, uint8_t *dst, uint64_t dstBytes, const int32_t vx[3],
                          const int32_t vy[3], const uint32_t col[3], int32_t *dirty) {
    if (dirty) {
        dirty[0] = dirty[1] = dirty[2] = dirty[3] = 0;
    }
    const int64_t area = ex3dEdge(vx[0], vy[0], vx[1], vy[1], vx[2], vy[2]);
    if (area == 0)
        return 0;
    int32_t minX = vx[0] < vx[1] ? (vx[0] < vx[2] ? vx[0] : vx[2]) : (vx[1] < vx[2] ? vx[1] : vx[2]);
    int32_t maxX = vx[0] > vx[1] ? (vx[0] > vx[2] ? vx[0] : vx[2]) : (vx[1] > vx[2] ? vx[1] : vx[2]);
    int32_t minY = vy[0] < vy[1] ? (vy[0] < vy[2] ? vy[0] : vy[2]) : (vy[1] < vy[2] ? vy[1] : vy[2]);
    int32_t maxY = vy[0] > vy[1] ? (vy[0] > vy[2] ? vy[0] : vy[2]) : (vy[1] > vy[2] ? vy[1] : vy[2]);
    int32_t x0 = minX >> 16, x1 = (maxX >> 16) + 1;
    int32_t y0 = minY >> 16, y1 = (maxY >> 16) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int32_t)w) x1 = (int32_t)w;
    if (y1 > (int32_t)h) y1 = (int32_t)h;
    /* Dirty bbox = clamped loop bounds actually walked (written pixels are a
     * subset, so flushing this box per-row covers every written pixel). */
    if (dirty && x1 > x0 && y1 > y0) {
        dirty[0] = x0;
        dirty[1] = y0;
        dirty[2] = x1;
        dirty[3] = y1;
    }
    const int64_t areaSh = area >> 16;
    if (!areaSh)
        return 0;
    uint32_t pixels = 0;
    for (int32_t y = y0; y < y1; y++) {
        for (int32_t x = x0; x < x1; x++) {
            const int32_t px = (x << 16) + 0x8000, py = (y << 16) + 0x8000;
            const int64_t w0 = ex3dEdge(vx[1], vy[1], vx[2], vy[2], px, py);
            const int64_t w1 = ex3dEdge(vx[2], vy[2], vx[0], vy[0], px, py);
            const int64_t w2 = ex3dEdge(vx[0], vy[0], vx[1], vy[1], px, py);
            const bool inside = area > 0 ? (w0 >= 0 && w1 >= 0 && w2 >= 0) : (w0 <= 0 && w1 <= 0 && w2 <= 0);
            if (!inside)
                continue;
            const int32_t b0 = (int32_t)(w0 / areaSh);
            const int32_t b1 = (int32_t)(w1 / areaSh);
            const int32_t b2 = 65536 - b0 - b1;
            uint32_t out[4];
            for (int c = 0; c < 4; c++) {
                const int64_t v = (int64_t)b0 * ((col[0] >> (c * 8)) & 0xFF) +
                                  (int64_t)b1 * ((col[1] >> (c * 8)) & 0xFF) +
                                  (int64_t)b2 * ((col[2] >> (c * 8)) & 0xFF);
                out[c] = (uint32_t)((v + 32768) >> 16);
                if (out[c] > 255)
                    out[c] = 255;
            }
            const uint64_t o = ((uint64_t)y * w + (uint64_t)x) * 4u;
            if (o + 4 > dstBytes)
                continue;
            dst[o + 0] = (uint8_t)out[0];
            dst[o + 1] = (uint8_t)out[1];
            dst[o + 2] = (uint8_t)out[2];
            dst[o + 3] = (uint8_t)out[3];
            pixels++;
        }
    }
    return pixels;
}

void MyIntelAccelClient::execute3dDraw(MyIntelAccelClient *shared, IOBufferMemoryDescriptor *segMD) {
    if (!shared || !segMD || !fAccel)
        return;
    MyIntelGPU *gpu = fAccel->getGPU();
    IOMemoryMap *sMap = segMD->map();
    if (!sMap)
        return;
    const uint8_t *sBase = (const uint8_t *)sMap->getVirtualAddress();
    const uint64_t sLen = sMap->getLength();
    if (!sBase) {
        sMap->release();
        return;
    }
    uint32_t slotRes[7] = {0};
    for (uint32_t n = 0; n < 7; n++) {
        if (sLen >= (uint64_t)n * 0x58u + 0x2Cu)
            slotRes[n] = *(const uint32_t *)(sBase + n * 0x58u + 0x28u);
    }
    sMap->release();
    AccelDebug("[exec3d] slots batch=%u instr=%u surf=%u dyn=%u slot4=%u clrData=%u clrDst=%u\n", slotRes[0],
          slotRes[1], slotRes[2], slotRes[3], slotRes[4], slotRes[5], slotRes[6]);
    if (!slotRes[0] || !slotRes[1] || !slotRes[6])
        return;

    IOBufferMemoryDescriptor *batchMD = shared->findResourceByID(slotRes[0], NULL, NULL);
    IOBufferMemoryDescriptor *instrMD = shared->findResourceByID(slotRes[1], NULL, NULL);
    IOBufferMemoryDescriptor *surfMD = shared->findResourceByID(slotRes[2], NULL, NULL);
    uint32_t targetSid = 0;
    IOBufferMemoryDescriptor *targetMD = shared->findResourceByID(slotRes[6], NULL, &targetSid);
    if (!batchMD || !instrMD) {
        if (batchMD)
            batchMD->release();
        if (instrMD)
            instrMD->release();
        if (surfMD)
            surfMD->release();
        if (targetMD)
            targetMD->release();
        return;
    }
    MyIntelAccelerator::SurfaceEntry *se = targetSid ? fAccel->surfaceLookup(targetSid) : NULL;
    uint8_t *dst = NULL;
    uint64_t dstBytes = 0;
    IOMemoryMap *tMap = NULL;
    if (se) {
        if (se->extAddr && se->extBytes) {
            dst = se->extAddr;
            dstBytes = se->extBytes;
        } else if (se->backing && se->backing->cpuAddr) {
            dst = (uint8_t *)se->backing->cpuAddr;
            dstBytes = se->bytes;
        }
    }
    if (!dst && targetMD) {
        /* 5.0.433: Metal submitted a plain shared-resource render target
         * (iosurfaceID==0 in slotRes[6]) instead of an IOSurface-backed
         * surface. The old code only logged "sid=0 md=... skipped" and drew
         * nothing, leaving the target untouched. Map the descriptor and
         * rasterize into its pixel area (header page first, same layout
         * batch/instr use below); flush paths further down already cover
         * dst/dstBytes, and tMap is released at done:. */
        tMap = targetMD->map();
        if (tMap && tMap->getVirtualAddress()) {
            const uint64_t tLen = tMap->getLength();
            const uint64_t hdr = (tLen > PAGE_SIZE) ? PAGE_SIZE : 0;
            dst = (uint8_t *)tMap->getVirtualAddress() + hdr;
            dstBytes = tLen - hdr;
        }
    }
    if (!dst || !dstBytes) {
        IOLog("3d nosurf %u %p\n", targetSid, targetMD);
        if (tMap)
            tMap->release();
        batchMD->release();
        instrMD->release();
        if (surfMD)
            surfMD->release();
        if (targetMD)
            targetMD->release();
        return;
    }

    uint32_t targetW = se ? se->w : 0, targetH = se ? se->h : 0;
    if ((!targetW || !targetH) && surfMD) {
        IOMemoryMap *ssMap = surfMD->map();
        if (ssMap) {
            const uint64_t ssLen = ssMap->getLength();
            const uint8_t *ssBase = (const uint8_t *)ssMap->getVirtualAddress();
            if (ssBase && ssLen >= 12) {
                const uint32_t dw2 = *(const uint32_t *)(ssBase + ((ssLen >= PAGE_SIZE + 12) ? PAGE_SIZE + 8 : 8));
                const uint32_t w2 = (dw2 & 0x3FFFu) + 1u;
                const uint32_t h2 = ((dw2 >> 16) & 0x3FFFu) + 1u;
                if ((uint64_t)w2 * h2 * 4u <= dstBytes) {
                    targetW = w2;
                    targetH = h2;
                }
            }
            ssMap->release();
        }
    }
    if ((!targetW || !targetH) && se && se->bytes == 16384) {
        targetW = 64;
        targetH = 64;
    }
    if ((!targetW || !targetH) && dstBytes >= 16384) {
        /* md-mapped target with no shape info anywhere: same 64x64 stub
         * heuristic as the 16 KB surface case above. */
        targetW = 64;
        targetH = 64;
    }
    /* 5.0.433 safety gate: the declared image must fit the mapped target
     * (header offset already excluded from dstBytes) before a single pixel
     * is written. ex3dRaster's per-pixel guard is the second line of
     * defense; this is the first — an undersized md is skipped whole
     * instead of being partially drawn or, worse, overrun into a panic. */
    if (!targetW || !targetH || (uint64_t)targetW * (uint64_t)targetH * 4u > dstBytes) {
        IOLog("3d big %ux%u %llu>%llu\n", targetW, targetH,
              (unsigned long long)((uint64_t)targetW * (uint64_t)targetH * 4u),
              (unsigned long long)dstBytes);
        if (tMap)
            tMap->release();
        batchMD->release();
        instrMD->release();
        if (surfMD)
            surfMD->release();
        if (targetMD)
            targetMD->release();
        return;
    }
    IOMemoryMap *bMap = batchMD->map();
    IOMemoryMap *iMap = instrMD->map();
    if (!bMap || !iMap || bMap->getLength() <= PAGE_SIZE || iMap->getLength() <= PAGE_SIZE) {
        IOLog("3d map fail\n");
        goto done;
    }
    {
        const uint32_t *dw = (const uint32_t *)((const uint8_t *)bMap->getVirtualAddress() + PAGE_SIZE);
        const uint64_t dwCount = (bMap->getLength() - PAGE_SIZE) / 4u;
        const uint8_t *inst = (const uint8_t *)iMap->getVirtualAddress() + PAGE_SIZE;
        const uint64_t instLen = iMap->getLength() - PAGE_SIZE;
        uint32_t vsKsp = 0, psKsp = 0, topology = 0xFFFFFFFFu;
        uint32_t primVtx = 0, primStart = 0, primInst = 0, primStartInst = 0;
        uint32_t draws = 0;
        int32_t dirtyUnion[4] = {0, 0, 0, 0};
        bool dirtyAny = false;
        size_t i = 0;
        while (i + 1 < dwCount) {
            const uint32_t d = dw[i];
            if (!d) {
                i++;
                continue;
            }
            const uint32_t cls = d >> 29;
            size_t len;
            if (cls == 0) {
                const uint32_t op = (d >> 23) & 0x7Fu;
                len = (op < 0x10u && op != 0x0Bu) ? 1u : ((d & 0xFFu) + 2u);
                if (op == 0x26u)
                    len = (d & 0x3Fu) + 2u;
            } else if (cls == 3) {
                const uint32_t op16 = (d >> 16) & 0xFFFFu;
                const bool single = (op16 == 0x6104u || op16 == 0x6904u || op16 == 0x780Bu);
                len = single ? 1u : ((d & 0xFFu) + 2u);
            } else {
                len = (d & 0xFFu) + 2u;
            }
            if (!len || i + len > dwCount)
                break;
            if (cls == 3) {
                const uint32_t op16 = (d >> 16) & 0xFFFFu;
                if (op16 == 0x7810u && len >= 3)
                    vsKsp = dw[i + 1] | ((uint32_t)(((uint64_t)(dw[i + 2] & 0xFFFFu)) << 32));
                else if (op16 == 0x7820u && len >= 3)
                    psKsp = dw[i + 1] | ((uint32_t)(((uint64_t)(dw[i + 2] & 0xFFFFu)) << 32));
                else if (op16 == 0x784Bu && len >= 2)
                    topology = dw[i + 1];
                else if (op16 == 0x7B00u && len >= 7) {
                    primVtx = dw[i + 2];
                    primStart = dw[i + 3];
                    primInst = dw[i + 4];
                    primStartInst = dw[i + 5];
                    const bool isRect = (topology == 0x0Fu);
                    if (!isRect && primVtx >= 3 && vsKsp && draws < 2) {
                        draws++;
                        AccelDebug("[exec3d] draw#%u topo=0x%X vtx=%u start=%u inst=%u startInst=%u vsKsp=0x%X psKsp=0x%X\n",
                              draws, topology, primVtx, primStart, primInst, primStartInst, vsKsp, psKsp);
                        int32_t vx[3] = {0}, vy[3] = {0};
                        uint32_t vc[3] = {0};
                        bool ok = true;
                        Ex3dThread *t = (Ex3dThread *)IOMalloc(sizeof(Ex3dThread));
                        if (!t)
                            ok = false;
                        for (uint32_t v = 0; v < 3 && ok; v++) {
                            bzero(t, sizeof(*t));
                            if (!ex3dRunVS(inst, instLen, vsKsp, primStart + v, t)) {
                                IOLog("3d VSfail %u %u %u\n", v, t->eot, t->urbDw);
                                ok = false;
                                break;
                            }
                            IOLog("3d vue%u:", v);
                            for (uint32_t k = 0; k < 12; k++)
                                IOLog(" %x\n", k, t->vue[k][0]);
                            /* SIMD8 SoA VUE: one GRF per component, lane 0 = dword 0.
                             * order: header 0-3, pos.xyzw 4-7, col.rgba 8-11 */
                            const uint32_t xf = ex3dUrbComp(t, 4), yf = ex3dUrbComp(t, 5),
                                           wf = ex3dUrbComp(t, 7);
                            const int32_t wq = f32ToFixed16(wf);
                            if (!wq) {
                                IOLog("3d v%u w0=%x\n", v, wf);
                                ok = false;
                                break;
                            }
                            const int32_t x16 = (int32_t)(((int64_t)f32ToFixed16(xf) << 16) / wq);
                            const int32_t y16 = (int32_t)(((int64_t)f32ToFixed16(yf) << 16) / wq);
                            vx[v] = (int32_t)(((int64_t)(x16 + 65536) * (int64_t)targetW) >> 1);
                            vy[v] = (int32_t)(((int64_t)(65536 - y16) * (int64_t)targetH) >> 1);
                            const uint32_t r = f32ToUnorm8(ex3dUrbComp(t, 8));
                            const uint32_t g = f32ToUnorm8(ex3dUrbComp(t, 9));
                            const uint32_t b = f32ToUnorm8(ex3dUrbComp(t, 10));
                            const uint32_t al = f32ToUnorm8(ex3dUrbComp(t, 11));
                            vc[v] = (al << 24) | (r << 16) | (g << 8) | b;
                            IOLog("3d v%u %d,%d %d,%d %x\n", v, x16, y16,
                                  vx[v], vy[v], vc[v]);
                        }
                        if (t) {
                            IOFree(t, sizeof(Ex3dThread));
                        }
                        if (ok) {
                            int32_t dirty[4] = {0, 0, 0, 0};
                            const uint32_t px = ex3dRaster(targetW, targetH, dst, dstBytes, vx, vy, vc, dirty);
                            if (!myIntelFullFlush() && px && dirty[2] > dirty[0] && dirty[3] > dirty[1]) {
                                if (!dirtyAny) {
                                    dirtyUnion[0] = dirty[0];
                                    dirtyUnion[1] = dirty[1];
                                    dirtyUnion[2] = dirty[2];
                                    dirtyUnion[3] = dirty[3];
                                    dirtyAny = true;
                                } else {
                                    if (dirty[0] < dirtyUnion[0]) dirtyUnion[0] = dirty[0];
                                    if (dirty[1] < dirtyUnion[1]) dirtyUnion[1] = dirty[1];
                                    if (dirty[2] > dirtyUnion[2]) dirtyUnion[2] = dirty[2];
                                    if (dirty[3] > dirtyUnion[3]) dirtyUnion[3] = dirty[3];
                                }
                            }
                            if (myIntelFullFlush()) {
                                if (gpu)
                                    gpu->clflushRange(dst, (uint32_t)dstBytes);
                                __sync_synchronize();
                            }
                            IOLog("3d rast %u %ux%u %u\n", px, targetW, targetH, targetSid);
                        }
                    }
                }
            }
            i += len;
        }
        if (!myIntelFullFlush() && dirtyAny && gpu) {
            for (int32_t y = dirtyUnion[1]; y < dirtyUnion[3]; y++) {
                const uint64_t rowOff = ((uint64_t)y * targetW + (uint64_t)dirtyUnion[0]) * 4u;
                if (rowOff >= dstBytes)
                    break;
                uint64_t rowLen = (uint64_t)(dirtyUnion[2] - dirtyUnion[0]) * 4u;
                const uint64_t room = dstBytes - rowOff;
                if (rowLen > room)
                    rowLen = room;
                gpu->clflushRange(dst + rowOff, (size_t)rowLen);
            }
            __sync_synchronize();
        }
        IOLog("3d end %u\n", draws);
    }
done:
    if (iMap)
        iMap->release();
    if (bMap)
        bMap->release();
    if (tMap)
        tMap->release();
    batchMD->release();
    instrMD->release();
    if (surfMD)
        surfMD->release();
    if (targetMD)
        targetMD->release();
}

void MyIntelAccelClient::executeShmemCommands(MyIntelAccelClient *shared, IOBufferMemoryDescriptor *kernMD,
                                              IOBufferMemoryDescriptor *segMD) {
    if (!shared || !kernMD || !segMD)
        return;
    if (fAccel)
        fAccel->noteExecWork(); /* 5.0.424: Stats renderer-work counter */

    IOMemoryMap *kMap = kernMD->map();
    IOMemoryMap *sMap = segMD->map();
    if (!kMap || !sMap) {
        if (kMap)
            kMap->release();
        if (sMap)
            sMap->release();
        return;
    }

    const uint8_t *kBase = (const uint8_t *)kMap->getVirtualAddress();
    const uint8_t *sBase = (const uint8_t *)sMap->getVirtualAddress();
    const uint64_t kLen = kMap->getLength();
    const uint64_t sLen = sMap->getLength();
    if (!kBase || !sBase) {
        kMap->release();
        sMap->release();
        return;
    }

    const uint32_t srcResID = (sLen >= 0xdc) ? *(const uint32_t *)(sBase + 0xd8) : 0;
    const uint32_t dstResID = (sLen >= 0x134) ? *(const uint32_t *)(sBase + 0x130) : 0;
    const uint32_t clrDstResID = (sLen >= 0x23c) ? *(const uint32_t *)(sBase + 0x238) : 0;
    const uint32_t clrDataResID = (sLen >= 0x1e4) ? *(const uint32_t *)(sBase + 0x1e0) : 0;
    MyIntelGPU *gpu = fAccel ? fAccel->getGPU() : NULL;

    uint32_t off = (kLen >= 8) ? *(const uint32_t *)(kBase + 4) : 0;
    bool hasPending3dDraw = false;
    while (off >= 8 && (uint64_t)off + 8 <= kLen) {
        const uint32_t recOpcode = *(const uint32_t *)(kBase + off);
        const uint32_t recSize = *(const uint32_t *)(kBase + off + 4);
        if (recOpcode == 0 || recSize < 8 || (uint64_t)off + recSize > kLen)
            break;

        if (recOpcode == 0x00030003u && (uint64_t)off + 0x90 <= kLen) {
            const uint32_t srcOffset = *(const uint32_t *)(kBase + off + 0x28);
            const uint32_t srcPitchDw = *(const uint32_t *)(kBase + off + 0x2c);
            const uint32_t dstOffset = *(const uint32_t *)(kBase + off + 0x38);
            const uint32_t dstPitchDw = *(const uint32_t *)(kBase + off + 0x3c);
            const uint32_t width = *(const uint32_t *)(kBase + off + 0x68);
            const uint32_t height = *(const uint32_t *)(kBase + off + 0x6c);

            uint64_t srcBytes = 0, dstBytes = 0;
            uint32_t srcIOSID = 0, dstIOSID = 0;
            IOBufferMemoryDescriptor *srcMD = shared->findResourceByID(srcResID, &srcBytes, &srcIOSID);
            IOBufferMemoryDescriptor *dstMD = shared->findResourceByID(dstResID, &dstBytes, &dstIOSID);

            bool handled = false;
            if (fAccel && (srcIOSID || dstIOSID)) {
                uint8_t *sb = NULL, *db = NULL;
                uint64_t slim = 0, dlim = 0;
                IOMemoryMap *sm = NULL, *dm = NULL;
                MyIntelGEMBuffer *srcGEM = NULL, *dstGEM = NULL;

                if (srcIOSID) {
                    MyIntelAccelerator::SurfaceEntry *se = fAccel->surfaceLookup(srcIOSID);
                    if (se && se->extAddr && se->extBytes) {
                        sb = se->extAddr;
                        slim = se->extBytes;
                        if (se->backing)
                            srcGEM = se->backing; /* 5.0.429: ext branch hid GEM */
                    } else if (se && se->backing && se->backing->cpuAddr && se->bytes) {
                        sb = (uint8_t *)se->backing->cpuAddr;
                        slim = se->bytes;
                        srcGEM = se->backing;
                    }
                } else if (srcMD) {
                    sm = srcMD->map();
                    if (sm && sm->getLength() > PAGE_SIZE) {
                        sb = (uint8_t *)sm->getVirtualAddress() + PAGE_SIZE;
                        slim = sm->getLength() - PAGE_SIZE;
                    }
                }
                if (dstIOSID) {
                    MyIntelAccelerator::SurfaceEntry *de = fAccel->surfaceLookup(dstIOSID);
                    if (de && de->extAddr && de->extBytes) {
                        db = de->extAddr;
                        dlim = de->extBytes;
                        if (de->backing)
                            dstGEM = de->backing; /* 5.0.429: ext branch hid GEM */
                    } else if (de && de->backing && de->backing->cpuAddr && de->bytes) {
                        db = (uint8_t *)de->backing->cpuAddr;
                        dlim = de->bytes;
                        dstGEM = de->backing;
                    }
                } else if (dstMD) {
                    dm = dstMD->map();
                    if (dm && dm->getLength() > PAGE_SIZE) {
                        db = (uint8_t *)dm->getVirtualAddress() + PAGE_SIZE;
                        dlim = dm->getLength() - PAGE_SIZE;
                    }
                }

                /* 5.0.429: bind surf17-only surfaces (extAddr, no GEM yet) into
                 * GGTT on demand so the BCS HW path can be taken. Same alloc
                 * shape as case 7 surface backing creation. */
                if (gpu && srcIOSID && !srcGEM) {
                    MyIntelAccelerator::SurfaceEntry *se = fAccel->surfaceLookup(srcIOSID);
                    if (se && !se->backing && se->bytes && se->bytes <= 0x40000000ULL) {
                        se->backing = (MyIntelGEMBuffer *)gemBufferCreate(se->bytes, 0, gpu->getGsm(),
                                                                            gpu->getGttTotal(),
                                                                            (void *)gpu->getApertureVA(),
                                                                            gpu->getApertureSize(),
                                                                            &MyIntelGPU::ggttInvalidateTrampoline, gpu);
                        if (se->backing)
                            srcGEM = se->backing;
                    }
                }
                if (gpu && dstIOSID && !dstGEM) {
                    MyIntelAccelerator::SurfaceEntry *de = fAccel->surfaceLookup(dstIOSID);
                    if (de && !de->backing && de->bytes && de->bytes <= 0x40000000ULL) {
                        de->backing = (MyIntelGEMBuffer *)gemBufferCreate(de->bytes, 0, gpu->getGsm(),
                                                                            gpu->getGttTotal(),
                                                                            (void *)gpu->getApertureVA(),
                                                                            gpu->getApertureSize(),
                                                                            &MyIntelGPU::ggttInvalidateTrampoline, gpu);
                        if (de->backing)
                            dstGEM = de->backing;
                    }
                }

                const uint32_t srcX = srcIOSID ? *(const uint32_t *)(kBase + off + 0x58) : 0;
                const uint32_t srcY = srcIOSID ? *(const uint32_t *)(kBase + off + 0x5c) : 0;
                const uint32_t dstX = dstIOSID ? *(const uint32_t *)(kBase + off + 0x60) : 0;
                const uint32_t dstY = dstIOSID ? *(const uint32_t *)(kBase + off + 0x64) : 0;
                const uint32_t sp = srcPitchDw * 4u;
                const uint32_t dp = dstPitchDw * 4u;

                bool done = (sb && db && width && height && sp && dp && width <= 0x4000 && height <= 0x4000);
                uint32_t rows = 0;
                /* HW blit first (5.0.428, fixed 5.0.429): when both sides are
                 * GEM-backed with GGTT offsets, equal pitch, and record base
                 * offsets are 0 (dirty-rect x/y come from record fields),
                 * drive submitBcsRectCopy (emits XY_FAST_COPY_BLT) instead of a
                 * CPU row memcpy. Safe: bounds validated (dlim/slim) and GEMs
                 * are GGTT-mapped. Any failure falls through to CPU copy. */
                bool hwDone = false;
                if (done && gpu && srcGEM && dstGEM && sp == dp && srcOffset == 0 && dstOffset == 0) {
                    kern_return_t kr = gpu->submitBcsRectCopy(srcGEM, dstGEM, srcX, srcY, dstX, dstY, width, height,
                                                              sp, NULL, NULL, true);
                    if (kr == kIOReturnSuccess) {
                        hwDone = true;
                        rows = height;
                        IOLog("2d bcs %u %u %ux%u p=%u\n", srcResID, dstResID, width,
                              height, sp);
                    }
                }
                if (done && !hwDone) {
                    /* CPU fallback: HW not used (no GGTT-backed GEM pair / unequal pitch /
                     * nonzero base offset / submit failed). Bounds clamped by slim/dlim. */
                    const uint64_t n = (uint64_t)width * 4u;
                    for (uint32_t y = 0; y < height; y++) {
                        uint64_t so = (uint64_t)srcOffset + (uint64_t)(srcY + y) * sp + (uint64_t)srcX * 4u;
                        uint64_t dof = (uint64_t)dstOffset + (uint64_t)(dstY + y) * dp + (uint64_t)dstX * 4u;
                        if (so + n > slim || dof + n > dlim)
                            break;
                        memcpy(db + dof, sb + so, (size_t)n);
                        rows++;
                    }
                }
                handled = rows > 0;
                if (handled && !hwDone) {
                    /* CPU->CPU copy needs no src flush; flush dst once only when it
                     * is GEM backing the GPU may read next. (Was: per-row flush of
                     * both sides — 2*height clflushRange calls per copy.) */
                    if (gpu && dstGEM && db && dp) {
                        uint64_t fo = dstOffset + (uint64_t)dstY * (uint64_t)dp + (uint64_t)dstX * 4u;
                        if (fo < dlim) {
                            uint64_t fl = (uint64_t)dp * rows;
                            if (fo + fl > dlim)
                                fl = dlim - fo;
                            gpu->clflushRange(db + fo, (uint32_t)fl);
                        }
                    }
                    __sync_synchronize();
                    AccelDebug("MyIntelAccelClient: [exec2d] src=%u(ios %u) dst=%u(ios %u) %ux%u rows=%u s(0x%X,0x%X) p%u d(0x%X,0x%X) p%u\n",
                          srcResID, srcIOSID, dstResID, dstIOSID, width, height, rows, srcOffset, srcX, sp, dstOffset, dstX, dp);
                } else if (!handled && fAccel && (srcIOSID || dstIOSID)) {
                    IOLog("2d rej %X %u(%u) %u(%u) %ux%u %u %u %llu/%llu\n",
                          off, srcResID, srcIOSID, dstResID, dstIOSID, width, height, sp, dp, slim, dlim);
                }
                if (sm)
                    sm->release();
                if (dm)
                    dm->release();
            }
            if (!handled) {
                const uint32_t copySize = srcPitchDw;
                if (copySize != 0 && copySize <= 0x100000u) {
                    bool hwLinear = false;
                    /* HW blit first: linear 1-row copy is representable as a rect only
                     * when offsets are 0 and size is 4-byte aligned. Requires both
                     * GEMs with GGTT offsets. Otherwise fall back to CPU memcpy. */
                    if (gpu && fAccel && srcIOSID && dstIOSID && srcOffset == 0 && dstOffset == 0 &&
                        (copySize % 4u) == 0u) {
                        MyIntelAccelerator::SurfaceEntry *se = fAccel->surfaceLookup(srcIOSID);
                        MyIntelAccelerator::SurfaceEntry *de = fAccel->surfaceLookup(dstIOSID);
                        MyIntelGEMBuffer *sG = (se && se->backing) ? se->backing : NULL;
                        MyIntelGEMBuffer *dG = (de && de->backing) ? de->backing : NULL;
                        if (sG && dG && sG->ggttOffset && dG->ggttOffset) {
                            kern_return_t kr = gpu->submitBcsRectCopy(sG, dG, 0, 0, 0, 0, copySize / 4u, 1, copySize,
                                                                      NULL, NULL, true);
                            if (kr == kIOReturnSuccess) {
                                hwLinear = true;
                                AccelDebug("MyIntelAccelClient: [exec] blit HW src=%u dst=%u size=0x%X\n",
                                           srcResID, dstResID, copySize);
                            }
                        }
                    }
                    if (!hwLinear) {
                        IOMemoryMap *sm = srcMD ? srcMD->map() : NULL;
                        IOMemoryMap *dm = dstMD ? dstMD->map() : NULL;
                        const uint64_t needS = (uint64_t)PAGE_SIZE + srcOffset + copySize;
                        const uint64_t needD = (uint64_t)PAGE_SIZE + dstOffset + copySize;
                        if (sm && dm && sm->getLength() >= needS && dm->getLength() >= needD) {
                            uint8_t *sData = (uint8_t *)sm->getVirtualAddress() + PAGE_SIZE + srcOffset;
                            uint8_t *dData = (uint8_t *)dm->getVirtualAddress() + PAGE_SIZE + dstOffset;
                            if (gpu) {
                                gpu->clflushRange(sData, copySize);
                            } else {
                                for (uint32_t k = 0; k < copySize; k += 64)
                                    __builtin_ia32_clflush(sData + k);
                            }
                            /* CPU fallback: HW not provably safe (no GGTT GEM pair, nonzero
                             * linear offset, or submit failed). Bounds checked by needS/needD. */
                            memcpy(dData, sData, copySize);
                            if (gpu) {
                                gpu->clflushRange(dData, copySize);
                            } else {
                                for (uint32_t k = 0; k < copySize; k += 64)
                                    __builtin_ia32_clflush(dData + k);
                            }
                            __sync_synchronize();
                            AccelDebug("MyIntelAccelClient: [exec] blit src=%u+0x%X dst=%u+0x%X size=0x%X COPIED\n", srcResID,
                                  srcOffset, dstResID, dstOffset, copySize);
                        } else {
                            IOLog("blit rej %u(%llu)+%X %u(%llu)+%X %X\n",
                                  srcResID, srcBytes, srcOffset, dstResID, dstBytes, dstOffset, copySize);
                        }
                        if (sm)
                            sm->release();
                        if (dm)
                            dm->release();
                    }
                }
            }
            if (srcMD)
                srcMD->release();
            if (dstMD)
                dstMD->release();
        } else if (recOpcode == 0x00010005u && clrDstResID && clrDataResID && gpu && fAccel) {
            uint32_t clrIOSID = 0;
            IOBufferMemoryDescriptor *cmdMD = shared->findResourceByID(clrDstResID, NULL, &clrIOSID);
            IOBufferMemoryDescriptor *dataMD = shared->findResourceByID(clrDataResID, NULL, NULL);
            if (clrIOSID && dataMD) {
                MyIntelAccelerator::SurfaceEntry *se = fAccel->surfaceLookup(clrIOSID);
                IOMemoryMap *dm = dataMD->map();
                if (se && dm && dm->getLength() >= 0x1020 && (se->backing || (se->extAddr && se->extBytes))) {
                    const uint32_t *v = (const uint32_t *)((const uint8_t *)dm->getVirtualAddress() + 0x1000);
                    uint32_t vw = f32ToUint(v[0]), vh = f32ToUint(v[1]);
                    const uint32_t r = f32ToUnorm8(v[4]), g = f32ToUnorm8(v[5]);
                    const uint32_t b = f32ToUnorm8(v[6]), a = f32ToUnorm8(v[7]);
                    if (vw == 0)
                        vw = se->w;
                    if (vh == 0)
                        vh = se->h;
                    if (se->w == 0 || se->h == 0) {
                        se->w = vw;
                        se->h = vh;
                    }
                    const uint32_t pitch = se->w ? se->w * 4u
                                                 : ((vw && vh) ? vw * 4u : (se->h ? (uint32_t)(se->bytes / se->h) : 0));
                    const uint32_t color = (a << 24) | (r << 16) | (g << 8) | b;
                    if (se->backing && pitch && vw && vh && (uint64_t)pitch * vh <= se->bytes) {
                        uint32_t slot = 0, seq = 0;
                        kern_return_t kr = gpu->submitBcsColorFill(se->backing, 0, pitch * vh, color, &slot, &seq, true);
                        AccelDebug("MyIntelAccelClient: [fastclear] sid=%u %ux%u pitch=%u color=%08X kr=0x%X slot=%u seq=%u\n",
                              clrIOSID, vw, vh, pitch, color, kr, slot, seq);
                    } else if (!se->backing && pitch && vw) {
                        uint32_t rows = (uint32_t)(se->extBytes / pitch);
                        if (rows > vh)
                            rows = vh;
                        for (uint32_t y = 0; y < rows; y++) {
                            uint32_t *row = (uint32_t *)(se->extAddr + (uint64_t)y * pitch);
                            for (uint32_t x = 0; x < vw; x++)
                                row[x] = color;
                        }
                        if (rows) {
                            gpu->clflushRange(se->extAddr, pitch * rows);
                            __sync_synchronize();
                            AccelDebug("MyIntelAccelClient: [fastclear-cpu] sid=%u %ux%u rows=%u pitch=%u color=%08X\n",
                                  clrIOSID, vw, vh, rows, pitch, color);
                        }
                    }
                }
                if (dm)
                    dm->release();
            }
            if (cmdMD)
                cmdMD->release();
            if (dataMD)
                dataMD->release();
        } else if (recOpcode == 0x00010004u && (uint64_t)off + 0x30 <= kLen) {
            hasPending3dDraw = (*(const uint32_t *)(kBase + off + 0x2c) == 0x00010000u);
        }
        off += recSize;
    }
    if (hasPending3dDraw && shared != nullptr && segMD != nullptr) {
        execute3dDraw(shared, segMD);
    }
    kMap->release();
    sMap->release();
}

IOReturn MyIntelAccelClient::submitMilestoneB(IOExternalMethodArguments *arguments) {
    if (!arguments || !arguments->structureInput ||
        arguments->structureInputSize < sizeof(MyIntelMilestoneBSubmit) || !arguments->structureOutput ||
        arguments->structureOutputSize < sizeof(MyIntelMilestoneBResult)) {
        return kIOReturnBadArgument;
    }

    const MyIntelMilestoneBSubmit *in = (const MyIntelMilestoneBSubmit *)arguments->structureInput;
    if (in->magic != MYINTEL_MB_MAGIC || in->version != MYINTEL_MB_VERSION) {
        return kIOReturnBadArgument;
    }

    MyIntelGPU *gpu = fAccel ? fAccel->getGPU() : NULL;
    if (!gpu) {
        return kIOReturnNotReady;
    }

    MyIntelMilestoneBParams params;
    bzero(&params, sizeof(params));
    params.width = in->width;
    params.height = in->height;
    params.color0 = in->color0;
    params.color1 = in->color1;
    params.pattern = in->pattern;
    params.flags = in->flags;
    params.fenceMagic = in->fenceMagic;
    params.timeoutMs = in->timeoutMs;

    MyIntelMilestoneBResult result;
    bzero(&result, sizeof(result));
    IOReturn kr = gpu->submitRcsFill(params, &result);
    if (kr != kIOReturnSuccess) {
        return kr;
    }

    memcpy(arguments->structureOutput, &result, sizeof(result));
    arguments->structureOutputSize = sizeof(result);
    return kIOReturnSuccess;
}

IOReturn MyIntelAccelClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                                            IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) {
    (void)dispatch;
    (void)target;
    (void)reference;

    if (!arguments) {
        return kIOReturnBadArgument;
    }

    AccelDebug("externalMethod type=0x%X selector=%u", (unsigned int)fClientType, (unsigned int)selector);

    /* 1. Diagnostic client (type 0x100) */
    if (fClientType == kMyIntelAccelInfoClientType) {
        if (selector == kMyIntelAccelSelectorGetInfo) {
            return sGetInfo(this, arguments->scalarInput, arguments->scalarInputCount, arguments->scalarOutput,
                            arguments->scalarOutputCount);
        }
        if (selector == kMyIntelAccelSelectorMilestoneA) {
            if (!arguments->scalarInput || arguments->scalarInputCount < 2 || !arguments->scalarOutput ||
                arguments->scalarOutputCount < 1) {
                return kIOReturnBadArgument;
            }
            MyIntelGPU *gpu = fAccel ? fAccel->getGPU() : NULL;
            if (!gpu) {
                return kIOReturnNotReady;
            }
            const uint32_t magic = (uint32_t)arguments->scalarInput[0];
            const uint32_t timeoutMs = (uint32_t)arguments->scalarInput[1];
            uint32_t observed = 0;
            IOReturn kr = gpu->submitRcsFenceStore(magic, timeoutMs, &observed);
            arguments->scalarOutput[0] = observed;
            if (arguments->scalarOutputCount > 1) {
                arguments->scalarOutput[1] = 0;
            }
            return kr;
        }
        if (selector == kMyIntelAccelSelectorMilestoneB) {
            return submitMilestoneB(arguments);
        }
        IOLog("MAC %X %u unsup\n",
              (unsigned int)fClientType, (unsigned int)selector);
        return kIOReturnUnsupported;
    }

    /* 2. Metal device (5), shared (6) and CommandQueue (8/9) clients */
    const bool isMetalFamily =
        (fClientType == kMyIntelAccelMetalClientType || fClientType == kMyIntelAccelSharedClientType ||
         fClientType == kMyIntelAccelCommandQueueClientType ||
         fClientType == kMyIntelAccelCommandQueueAltClientType);

    /* 5.0.433: in a Metal boot (myigpu_mtl=1) WindowServer drives IOSurface
     * connect (sel 7 SetIDMode, sel 17 SetShapeBackingAndLength) over the
     * type-5 Metal client. Those used to fall into the metal dummy-success
     * tail below, so no surface was ever bound/shaped and CompositorSW
     * aborted in push_surface (crash B0F17AD0). Route 7/17 to the real
     * surface switch whenever surface mode is on by either gate. */
    const bool routeSurfaceSel = myIntelSurfEnabled() || myIntelMTLMode() != 0;
    const bool surfaceSelOnMetal = routeSurfaceSel && fClientType == kMyIntelAccelMetalClientType &&
                                   (selector == 7 || selector == 17);

    if (isMetalFamily && !surfaceSelOnMetal) {
        /* Shared client (type 6): resource & device-shmem lifecycle */
        if (fClientType == kMyIntelAccelSharedClientType) {
            if (selector == 0 && arguments->structureOutput && arguments->structureOutputSize >= 0x58) {
                return createSharedResource(arguments);
            }
            if (selector == 1 && arguments->structureOutputSize == 0 && arguments->scalarOutputCount == 0) {
                return deleteSharedResource(arguments);
            }
            if (selector == 4) {
                if (arguments->scalarOutput && arguments->scalarOutputCount > 0) {
                    arguments->scalarOutput[0] = 0;
                }
                if (arguments->structureOutput && arguments->structureOutputSize > 0) {
                    bzero(arguments->structureOutput, arguments->structureOutputSize);
                }
                return kIOReturnSuccess;
            }
            if (selector == 6 && arguments->structureOutput && arguments->structureOutputSize >= 0x30) {
                uint8_t *out = (uint8_t *)arguments->structureOutput;
                bzero(out, arguments->structureOutputSize);
                const uint32_t targetID =
                    (arguments->scalarInput && arguments->scalarInputCount >= 1) ? (uint32_t)arguments->scalarInput[0] : 0;
                uint64_t foundGpuVA = 0;
                uint64_t foundBytes = 0;
                if (targetID != 0 && fResLock) {
                    IOLockLock(fResLock);
                    for (uint32_t i = 0; i < fResCap; i++) {
                        if (fResTable[i].inUse && !fResTable[i].isShmem && fResTable[i].resID == targetID) {
                            foundGpuVA = fResTable[i].gpuVA;
                            foundBytes = fResTable[i].dataBytes;
                            break;
                        }
                    }
                    IOLockUnlock(fResLock);
                }
                putLe64(out + 0x00, foundGpuVA);
                putLe64(out + 0x08, foundBytes);
                putLe64(out + 0x10, foundBytes);
                return kIOReturnSuccess;
            }
            if (selector == 7 && arguments->structureOutput && arguments->structureOutputSize >= 16) {
                return createDeviceShmem(arguments);
            }
            if (selector == 8 && arguments->structureOutputSize == 0 && arguments->scalarOutputCount == 0) {
                return destroyDeviceShmem(arguments);
            }
            if (selector == 11) {
                flushDirtyRing();
                return kIOReturnSuccess;
            }
            if (selector == kMyIntelAccelSelectorRegisterSurfaceMemory) {
                return registerSurfaceMemory(arguments);
            }
        }

        /* CommandQueue client (type 8 / 9): async completion & command buffer submission */
        if (fClientType == kMyIntelAccelCommandQueueClientType ||
            fClientType == kMyIntelAccelCommandQueueAltClientType) {
            if (selector == 0) {
                return registerQueueNotification(arguments);
            }
            if (selector == 1) {
                return submitCommandBuffers(arguments);
            }
            if (selector == 2 || selector == 3 || selector == 4) {
                return kIOReturnSuccess;
            }
            if (selector == 5 && arguments->structureOutput && arguments->structureOutputSize >= 8) {
                if (fQueueID == 0) {
                    fQueueID = __atomic_fetch_add(&sNextCommandQueueID, 1ULL, __ATOMIC_SEQ_CST);
                }
                putLe64((uint8_t *)arguments->structureOutput, fQueueID);
                arguments->structureOutputSize = 8;
                return kIOReturnSuccess;
            }
        }

        /* Metal device client (type 5): CONFIG64, global trace IDs, peer info */
        if (fClientType == kMyIntelAccelMetalClientType) {
            if (selector == 1 && arguments->structureInput &&
                arguments->structureInputSize >= sizeof(MyIntelMilestoneBSubmit) && arguments->structureOutput &&
                arguments->structureOutputSize >= sizeof(MyIntelMilestoneBResult)) {
                const MyIntelMilestoneBSubmit *mb = (const MyIntelMilestoneBSubmit *)arguments->structureInput;
                if (mb->magic == MYINTEL_MB_MAGIC)
                    return submitMilestoneB(arguments);
            }
            if (selector == 0 && arguments->structureOutput && arguments->structureOutputSize >= 64) {
                uint8_t *cfg = (uint8_t *)arguments->structureOutput;
                bzero(cfg, arguments->structureOutputSize);
                const uint32_t accelID = fAccel ? (uint32_t)fAccel->getAccelID() : 1U;
                const uint64_t kSharedMemBytes = 0x0000000060000000ULL; /* 1.5 GB */
                const uint64_t kMaxResBytes    = 0x0000000040000000ULL; /* 1.0 GB */
                putLe32(cfg + 0x00, 0x00001000U);
                putLe32(cfg + 0x04, 0x00000001U);
                putLe64(cfg + 0x08, kSharedMemBytes);
                putLe64(cfg + 0x10, kSharedMemBytes);
                putLe32(cfg + 0x18, accelID);
                putLe64(cfg + 0x20, kSharedMemBytes);
                putLe64(cfg + 0x28, kMaxResBytes);
                arguments->structureOutputSize = 64;
                return kIOReturnSuccess;
            }
            if (selector == 7 && arguments->structureOutput && arguments->structureOutputSize >= 24) {
                uint8_t *out = (uint8_t *)arguments->structureOutput;
                bzero(out, arguments->structureOutputSize);
                const uint64_t accelID = fAccel ? (uint64_t)(uint32_t)fAccel->getAccelID() : 1ULL;
                putLe64(out + 0x00, 0x0000000000001000ULL + accelID);
                putLe64(out + 0x08, 0ULL);
                putLe32(out + 0x10, 4U);
                arguments->structureOutputSize = 24;
                return kIOReturnSuccess;
            }
            if (selector == 8 && arguments->structureOutput && arguments->structureOutputSize >= 16) {
                const uint64_t gidMin = __atomic_fetch_add(&sGlobalTraceIDBase, 0x10000ULL, __ATOMIC_SEQ_CST);
                const uint64_t gidMax = gidMin + 0x10000ULL;
                uint8_t *out = (uint8_t *)arguments->structureOutput;
                putLe64(out + 0x00, gidMin);
                putLe64(out + 0x08, gidMax);
                arguments->structureOutputSize = 16;
                return kIOReturnSuccess;
            }
            if (selector == 11 && arguments->structureOutput && arguments->structureOutputSize >= 128) {
                bzero(arguments->structureOutput, arguments->structureOutputSize);
                return kIOReturnSuccess;
            }
            if (selector == 12 && arguments->structureOutput && arguments->structureOutputSize >= 24) {
                bzero(arguments->structureOutput, arguments->structureOutputSize);
                arguments->structureOutputSize = 24;
                return kIOReturnSuccess;
            }
        }

        if ((fClientType == kMyIntelAccelMetalClientType || fClientType == kMyIntelAccelSharedClientType) &&
            selector == 10 && arguments->structureOutput && arguments->structureOutputSize >= 24) {
            return setupDirtyRing(arguments);
        }

        switch (selector) {
        case 9: {
            return kIOReturnSuccess;
        }
        case 2: {
            if (fClientType == kMyIntelAccelMetalClientType) {
                if (!arguments->structureOutput || arguments->structureOutputSize < 600) {
                    return kIOReturnBadArgument;
                }
                uint8_t *caps = (uint8_t *)arguments->structureOutput;
                bzero(caps, arguments->structureOutputSize);
                putLe32(caps + 0x08, 0x00000200U);
                putLe32(caps + 0x0c, 0x00000200U);
                putLe32(caps + 0x40, 0x00000080U);
                strlcpy((char *)(caps + 0x48), gMyAccelName, 64);
                return kIOReturnSuccess;
            }
            break;
        }
        case 24: {
            if (!arguments->structureOutput || arguments->structureOutputSize < 648) {
                return kIOReturnBadArgument;
            }
            const IOReturn ret = fillHwCapsInfo((uint8_t *)arguments->structureOutput,
                                                arguments->structureOutputSize);
            if (ret != kIOReturnSuccess)
                return ret;
            arguments->structureOutputSize = 648;
            return kIOReturnSuccess;
        }
        case 0x101: {
            if (fClientType != kMyIntelAccelSharedClientType &&
                fClientType != kMyIntelAccelCommandQueueClientType &&
                fClientType != kMyIntelAccelCommandQueueAltClientType)
                return kIOReturnUnsupported;
            if (!arguments->structureOutput || arguments->structureOutputSize < 16) {
                return kIOReturnBadArgument;
            }
            const IOReturn ret = fillMemoryInfo((uint8_t *)arguments->structureOutput,
                                                 arguments->structureOutputSize);
            if (ret != kIOReturnSuccess)
                return ret;
            arguments->structureOutputSize = 16;
            return kIOReturnSuccess;
        }
        default:
            break;
        }

        /* Log first occurrence of each unhandled selector per client type */
        static uint64_t sSeenMask[10];
        if (fClientType < 10 && selector < 64) {
            const uint64_t bit = (1ULL << selector);
            if ((sSeenMask[fClientType] & bit) == 0) {
                sSeenMask[fClientType] |= bit;
                AccelBootLog("M2C UNHANDLED t=%u sel=%u in=%u out=%u stIn=%lu stOut=%lu",
                             (unsigned int)fClientType, (unsigned int)selector,
                             (unsigned int)arguments->scalarInputCount,
                             (unsigned int)arguments->scalarOutputCount,
                             (unsigned long)arguments->structureInputSize,
                             (unsigned long)arguments->structureOutputSize);
            }
        }
        if (arguments->structureOutput && arguments->structureOutputSize > 0) {
            bzero(arguments->structureOutput, arguments->structureOutputSize);
        }
        if (arguments->scalarOutput && arguments->scalarOutputCount > 0) {
            bzero(arguments->scalarOutput, arguments->scalarOutputCount * sizeof(uint64_t));
        }
        return kIOReturnSuccess;
    }

    switch (selector) {
    case 0: {
        if (arguments->scalarOutput && arguments->scalarOutputCount > 0)
            arguments->scalarOutput[0] = kIOAccelSurfaceLockInDontCare;
        return kIOReturnSuccess;
    }
    case 1:
        return kIOReturnSuccess;
    case 2: {
        if (arguments->scalarOutput && arguments->scalarOutputCount > 0)
            arguments->scalarOutput[0] = kIOAccelSurfaceStateIdleBit;
        return kIOReturnSuccess;
    }
    case 3: {
        if (arguments->scalarOutput && arguments->scalarOutputCount > 0)
            arguments->scalarOutput[0] = kIOAccelSurfaceLockInDontCare;
        return kIOReturnSuccess;
    }
    case 4:
        return kIOReturnSuccess;
    case 5: {
        if (!arguments->structureOutput || arguments->structureOutputSize == 0)
            return kIOReturnBadArgument;
        MyIntelAccelerator::SurfaceEntry *entry = fAccel ? fAccel->surfaceFindOrCreate(fSurfaceID) : NULL;
        if (!entry || !entry->backing || !entry->backing->cpuAddr)
            return kIOReturnNotReady;
        uint32_t copyN = arguments->structureOutputSize;
        if (copyN > entry->bytes)
            copyN = (uint32_t)entry->bytes;
        memcpy(arguments->structureOutput, entry->backing->cpuAddr, copyN);
        return kIOReturnSuccess;
    }
    case 6: {
        return surfaceSetShapeBackingAndLength(arguments);
    }
    case 7: {
        /* 5.0.433: accept 1-scalar SetIDMode too (mode omitted) — rejecting
         * it returned BadArgument, left fSurfaceID==0, and made sel17
         * auto-alias a different ID than the one IOSurface was created with. */
        if (arguments->scalarInputCount < 1 || !arguments->scalarInput)
            return kIOReturnBadArgument;
        fSurfaceID = (uint32_t)arguments->scalarInput[0];
        if (arguments->scalarInputCount >= 2)
            fColorMode = (uint32_t)arguments->scalarInput[1];
        return kIOReturnSuccess;
    }
    case 8:
        return kIOReturnSuccess;
    case 9: {
        if (arguments->structureInput && arguments->structureInputSize >= sizeof(IOAccelDeviceRegion))
            return surfaceSetShapeBackingAndLength(arguments);
        if (arguments->scalarInputCount >= 2) {
            uint32_t w = (uint32_t)arguments->scalarInput[0];
            uint32_t h = (uint32_t)arguments->scalarInput[1];
            if (w && h && w <= 8192 && h <= 4320) {
                fShapeW = w;
                fShapeH = h;
            }
        }
        if (fSurfaceID && fShapeW && fShapeH && fAccel && fAccel->getGPU()) {
            MyIntelGPU *gpu = fAccel->getGPU();
            auto *ent = fAccel->surfaceFindOrCreate(fSurfaceID);
            uint32_t need = fShapeW * fShapeH * 4;
            if (ent && (!ent->backing || ent->bytes != need)) {
                if (ent->backing) {
                    surfaceReleaseMemDesc(ent);
                    gemBufferDestroy(ent->backing, gpu->getGsm(), &MyIntelGPU::ggttInvalidateTrampoline, gpu);
                    ent->backing = NULL;
                    ent->bytes = 0;
                }
                ent->backing = (MyIntelGEMBuffer *)gemBufferCreate(need, 0, gpu->getGsm(), gpu->getGttTotal(),
                                                                   (void *)gpu->getApertureVA(), gpu->getApertureSize(),
                                                                   &MyIntelGPU::ggttInvalidateTrampoline, gpu);
                if (ent->backing) {
                    ent->w = fShapeW;
                    ent->h = fShapeH;
                    ent->bytes = need;
                    IOLog("surf %u %ux%u %X\n", fSurfaceID, fShapeW, fShapeH,
                          ent->backing->ggttOffset);
                }
            }
        }
        return kIOReturnSuccess;
    }
    case 17: {
        return surfaceSetShapeBackingAndLength(arguments);
    }
    case 10: {
        MyIntelGPU *gpu = fAccel ? fAccel->getGPU() : NULL;
        MyIntelRing *rcs = gpu ? gpu->getRingRCS() : NULL;
        MyIntelRing *bcs = gpu ? gpu->getRingBCS() : NULL;
        MyIntelRingCallbacks *cb = gpu ? gpu->getRingCallbacks() : NULL;
        MyIntelGEMBuffer *bridge = gpu ? gpu->getBridgeBuf() : NULL;
        if (!bridge && gpu && gpu->ensureAccelBridgeBuffer()) {
            bridge = gpu->getBridgeBuf();
        }
        MyIntelAccelerator::SurfaceEntry *ent = fAccel ? fAccel->surfaceFindOrCreate(fSurfaceID) : NULL;

        if (bridge && ent && ent->backing && ent->backing->cpuAddr && cb && ent->backing->ggttOffset) {
            uint32_t w = ent->w ? ent->w : fShapeW;
            uint32_t h = ent->h ? ent->h : fShapeH;
            if (w && h && w <= 8192 && h <= 4320) {
                const uint32_t srcStride = w * 4U;
                const uint32_t dstStride = srcStride;
                if (bcs && ringIsInitialized(bcs) &&
                    ringEmitSurfacePresent(bcs, bridge->ggttOffset, dstStride, ent->backing->ggttOffset, srcStride,
                                           (uint16_t)w, (uint16_t)h)) {
                    ringEmitFlushDW(bcs, true, false);
                    gpu->rpsNotifyEngineActivity();
                    ringSubmit(bcs, cb);
                    return kIOReturnSuccess;
                }
                if (rcs && ringIsInitialized(rcs)) {
                    if (ringEmitSurfacePresent(rcs, bridge->ggttOffset, dstStride, ent->backing->ggttOffset, srcStride,
                                               (uint16_t)w, (uint16_t)h)) {
                        ringEmitFlushDW(rcs, true, false);
                        gpu->rpsNotifyEngineActivity();
                        ringSubmit(rcs, cb);
                        return kIOReturnSuccess;
                    }
                }
                if (ent->backing->cpuAddr && bridge->cpuAddr) {
                    /* CPU fallback: BCS/RCS ringEmitSurfacePresent failed above.
                     * HW path was attempted first (both GGTT-backed GEMs). Bytes
                     * clamped to min(bridge->size, ent->bytes). */
                    uint32_t bytes = w * h * 4;
                    if (bytes > bridge->size)
                        bytes = bridge->size;
                    if (bytes > ent->bytes)
                        bytes = (uint32_t)ent->bytes;
                    memcpy(bridge->cpuAddr, ent->backing->cpuAddr, bytes);
                }
                return kIOReturnSuccess;
            }
        }

        if (rcs && ringIsInitialized(rcs)) {
            if (!ringEmitFlushDW(rcs, true, true))
                return kIOReturnError;
            ringEmitNOOP(rcs);
            ringEmitUserInterrupt(rcs);
            ringSubmit(rcs, cb);
            return kIOReturnSuccess;
        }
        if (!bcs || !cb || !ringIsInitialized(bcs))
            return kIOReturnNotReady;
        if (!ringEmitFlushDW(bcs, true, true))
            return kIOReturnError;
        ringEmitNOOP(bcs);
        ringEmitUserInterrupt(bcs);
        ringSubmit(bcs, cb);
        return kIOReturnSuccess;
    }
    case 11:
    case 12:
    case 13:
    case 14:
    case 15:
    case 16:
        return kIOReturnSuccess;
    default:
        IOLog("MAC surf %X %u\n",
              (unsigned int)fClientType, (unsigned int)selector);
        return kIOReturnUnsupported;
    }
}

IOReturn MyIntelAccelClient::sGetInfo(MyIntelAccelClient *client, const uint64_t *input, uint32_t inputCount,
                                      uint64_t *output, uint32_t outputCount) {
    (void)input;
    (void)inputCount;

    if (!client || !client->fAccel) {
        return kIOReturnNotReady;
    }
    if (!output) {
        return kIOReturnBadArgument;
    }
    if (outputCount < sizeof(MyIntelAccelInfo) / sizeof(uint64_t)) {
        return kIOReturnOverrun;
    }

    MyIntelAccelInfo info = {};
    info.accelID = (uint32_t)client->fAccel->getAccelID();

    MyIntelGPU *gpu = client->fAccel->getGPU();
    if (gpu) {
        info.vramPoolMB = (uint32_t)(gpu->getVramPoolSize() / (1024ULL * 1024));
        info.gttTotalPages = gpu->getGttTotal();
        uint32_t eng = 0;
        if (gpu->getRingRCS() && ringIsInitialized(gpu->getRingRCS()))
            eng |= 1U;
        if (gpu->getRingBCS() && ringIsInitialized(gpu->getRingBCS()))
            eng |= 2U;
        info.engines = eng;
    }

    memcpy(output, &info, sizeof(info));
    return kIOReturnSuccess;
}

MyIntelAccelerator::SurfaceEntry *MyIntelAccelerator::surfaceFindOrCreate(uint32_t sid) {
    if (fSurfaceLock)
        IOLockLock(fSurfaceLock);

    for (int i = 0; i < kMaxSurfaces; i++) {
        if (fSurfaces[i].sid == sid && (fSurfaces[i].backing || fSurfaces[i].extAddr || fSurfaces[i].memDesc)) {
            if (fSurfaceLock)
                IOLockUnlock(fSurfaceLock);
            return &fSurfaces[i];
        }
    }

    for (int i = 0; i < kMaxSurfaces; i++) {
        if (fSurfaces[i].backing == NULL && fSurfaces[i].extAddr == NULL && fSurfaces[i].memDesc == NULL) {
            fSurfaces[i].sid = sid;
            fSurfaces[i].colorMode = 0;
            fSurfaces[i].w = fSurfaces[i].h = 0;
            fSurfaces[i].memDesc = NULL;
            fSurfaces[i].bytes = 0;
            fSurfaces[i].extMD = NULL;
            fSurfaces[i].extMap = NULL;
            fSurfaces[i].extAddr = NULL;
            fSurfaces[i].extBytes = 0;
            fSurfaces[i].pitch = 0;
            fSurfaces[i].userVA = 0;
            fSurfaces[i].userTask = 0;
            fSurfaces[i].shapeOpts = 0;
            fSurfaces[i].fmtMode = 0;
            if (fSurfaceLock)
                IOLockUnlock(fSurfaceLock);
            return &fSurfaces[i];
        }
    }

    SurfaceEntry *e = &fSurfaces[fSurfEvict % kMaxSurfaces];
    fSurfEvict++;
    surfaceReleaseMemDesc(e);
    if (e->backing && fGPU) {
        gemBufferDestroy(e->backing, (uint32_t *)fGPU->getGsm(), &MyIntelGPU::ggttInvalidateTrampoline, fGPU);
        e->backing = NULL;
    }
    e->sid = sid;
    e->colorMode = 0;
    e->w = e->h = 0;
    e->memDesc = NULL;
    e->bytes = 0;
    if (fSurfaceLock)
        IOLockUnlock(fSurfaceLock);
    return e;
}

MyIntelAccelerator::SurfaceEntry *MyIntelAccelerator::surfaceLookup(uint32_t sid) {
    if (!sid || !fSurfaceLock)
        return NULL;
    SurfaceEntry *found = NULL;
    IOLockLock(fSurfaceLock);
    for (int i = 0; i < kMaxSurfaces; i++) {
        if (fSurfaces[i].sid == sid && (fSurfaces[i].backing || fSurfaces[i].extAddr || fSurfaces[i].memDesc)) {
            found = &fSurfaces[i];
            break;
        }
    }
    IOLockUnlock(fSurfaceLock);
    return found;
}

bool MyIntelAccelerator::surfaceAttachExternal(uint32_t sid, IOMemoryMap *map, IOMemoryDescriptor *md,
                                               uint64_t bytes) {
    if (!sid || !map || !md || !bytes)
        return false;
    SurfaceEntry *e = surfaceFindOrCreate(sid);
    if (!e)
        return false;
    if (fSurfaceLock)
        IOLockLock(fSurfaceLock);
    if (e->extMap)
        e->extMap->release();
    if (e->extMD) {
        e->extMD->complete(kIODirectionInOut);
        e->extMD->release();
    }
    e->extMap = map;
    e->extMD = md;
    e->extAddr = (uint8_t *)map->getVirtualAddress();
    e->extBytes = bytes;
    if (fSurfaceLock)
        IOLockUnlock(fSurfaceLock);
    return true;
}

void MyIntelAccelerator::surfaceReleaseByID(uint32_t sid) {
    if (!fGPU || !sid)
        return;

    if (fSurfaceLock)
        IOLockLock(fSurfaceLock);
    uint32_t *gsm = (uint32_t *)fGPU->getGsm();
    for (int i = 0; i < kMaxSurfaces; i++) {
        if (fSurfaces[i].sid == sid && (fSurfaces[i].backing || fSurfaces[i].memDesc || fSurfaces[i].extAddr)) {
            surfaceReleaseMemDesc(&fSurfaces[i]);
            if (fSurfaces[i].backing)
                gemBufferDestroy(fSurfaces[i].backing, gsm, &MyIntelGPU::ggttInvalidateTrampoline, fGPU);
            fSurfaces[i].backing = NULL;
            fSurfaces[i].sid = 0;
            fSurfaces[i].bytes = 0;
            break;
        }
    }
    if (fSurfaceLock)
        IOLockUnlock(fSurfaceLock);
}

void MyIntelAccelerator::surfaceReleaseAll(void) {
    if (!fGPU)
        return;

    if (fSurfaceLock)
        IOLockLock(fSurfaceLock);
    uint32_t *gsm = (uint32_t *)fGPU->getGsm();
    for (int i = 0; i < kMaxSurfaces; i++) {
        if (fSurfaces[i].backing || fSurfaces[i].memDesc || fSurfaces[i].extAddr) {
            surfaceReleaseMemDesc(&fSurfaces[i]);
            if (fSurfaces[i].backing)
                gemBufferDestroy(fSurfaces[i].backing, gsm, &MyIntelGPU::ggttInvalidateTrampoline, fGPU);
            fSurfaces[i].backing = NULL;
            fSurfaces[i].sid = 0;
            fSurfaces[i].bytes = 0;
        }
    }
    if (fSurfaceLock)
        IOLockUnlock(fSurfaceLock);
}

void MyIntelAccelerator::blitSurfaceToFramebuffer(mach_vm_address_t src_user_addr, uint32_t width, uint32_t height,
                                                  uint32_t stride) {
    if (!fGPU || !src_user_addr || !width || !height)
        return;

    MyIntelGEMBuffer *bridge = fGPU->getBridgeBuf();
    if (!bridge && fGPU->ensureAccelBridgeBuffer()) {
        bridge = fGPU->getBridgeBuf();
    }
    if (!bridge || !bridge->cpuAddr || !bridge->size)
        return;

    const uint32_t srcStride = stride ? stride : (width * 4U);
    const uint32_t dstStride = width * 4U;
    const uint32_t maxRows = bridge->size / dstStride;
    uint32_t rows = (height < maxRows) ? height : maxRows;
    if (!rows)
        return;

    IOMemoryDescriptor *srcDesc = IOMemoryDescriptor::withAddressRange(
        src_user_addr, (IOByteCount)(height * srcStride), kIODirectionOut, current_task());
    if (!srcDesc)
        return;
    if (srcDesc->prepare() != kIOReturnSuccess) {
        srcDesc->release();
        return;
    }

    uint8_t *dst = (uint8_t *)bridge->cpuAddr;
    uint32_t copied = 0;
    for (uint32_t y = 0; y < rows; y++) {
        const IOByteCount got =
            srcDesc->readBytes((IOByteCount)y * srcStride, dst + (size_t)y * dstStride, dstStride);
        if (got != dstStride) {
            break;
        }
        copied++;
    }

    srcDesc->complete();
    srcDesc->release();

    if (copied < height) {
        AccelBootLog("blitSurface: %u/%u rows w=%u stride=%u bridge=%u", copied, height, width,
                     srcStride, bridge->size);
    }
}
