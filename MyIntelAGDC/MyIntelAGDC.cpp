/*
 * MyIntelAGDC — AppleGraphicsDeviceControl companion kext
 * Adapts WTLIntelGfx XeGfxAGDC pattern for Intel 0x8086:0xA7AC (Raptor Lake-P/U)
 * Build: 5.0.445, THIN_BRIDGE=1
 *
 * Architecture (from XeGfxAGDC nvrm-agdc.cpp):
 *   NVDAGDCLoader (IOService on IOResources) is the IOKit personality that
 *   starts on boot.  It then arms a thread_call that instantiates
 *   MyIntelAGDC (AppleGraphicsDeviceControl subclass) and attaches it to
 *   the first IOPCIDevice whose vendor-id == 0x8086 that owns an
 *   IONDRVFramebuffer.  WindowServer finds the AGDC service through
 *   IOPresentment, pairs it with the display pipe, and starts sending
 *   vendor_doDeviceAttribute calls.
 *
 * Commands handled (5.0.444 additions marked [NEW]):
 *   0x0001 — NVAGDCVendorInfo  (vendor = "Intel", vendorID = 0x8086, class 2)
 *   0x0980 — NVAGDCGPUCapability  (slot table filled from IOFramebuffer scan)
 *   0x2001 — WindowServer client-set acknowledge
 *   0x0921 — NVAGDCLinkConfig (K5): timing info per display head [NEW]
 *   0x0711 — NVAGDCFBExtCap (K5): plane-scaler capability per framebuffer [NEW]
 *
 * Properties published (5.0.444 additions):
 *   AGDCRegistered, AGDCSlotCount, AGDCLastCmd, AGDCMode, AGDCCmds, AGDCUnsupported,
 *   AGDCUnsupportedCmd0, AGDCUnsupportedCmd1  [NEW — ring of last 2 unknown cmds],
 *   AGDCK5Cmds, AGDCK5Refused  [NEW — K5 telemetry]
 *
 * Default ON; boot-arg myagdc=0 disables (loader returns false from start).
 * boot-arg myagdck5=0 disables K5 handling (default on).
 */

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <mach/kmod.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>

/* ── K5 (NVAGDCLinkConfig / NVAGDCFBExtCap) inline header ───────────────
 * Adapted from WTLIntelGfx XeGfxAGDC nvrm-agdc-k5.h (BSD-2-Clause portion).
 * Behaviour reference only — no source copy.  All struct layouts and
 * arithmetic are derived from Apple's AGDC binary and Intel display spec.
 * ──────────────────────────────────────────────────────────────────────── */
#define MYAGDC_CMD_LINKCONFIG  0x921u
#define MYAGDC_CMD_FBCAPEX     0x711u
#define MYAGDC_CAP_PLANESCALER 0x10u

/* Timing words packed by MyIntelFramebuffer into IOFBTimingWords property
 * (NVK5_TIMING_TAG layout, 13 uint32_t, same tag 0x4b350001). */
#define MYAGDC_TIMING_TAG   0x4b350001u
#define MYAGDC_TIMING_WORDS 13
enum {
    MYAGDC_T_TAG, MYAGDC_T_PCLK, MYAGDC_T_HVIS, MYAGDC_T_HSS, MYAGDC_T_HSE, MYAGDC_T_HTOT,
    MYAGDC_T_VVIS, MYAGDC_T_VSS, MYAGDC_T_VSE, MYAGDC_T_VTOT,
    MYAGDC_T_REFRESH_MHZ, MYAGDC_T_HSYNCPOS, MYAGDC_T_VSYNCPOS
};

#pragma pack(push, 1)
struct MyAGDCTiming {
    uint32_t hScaledInset, vScaledInset, scalerFlags, hScaled, vScaled, signalConfig, signalLevels;
    uint64_t pixelClock, minPixelClock, maxPixelClock;
    uint32_t hActive, hBlanking, hSyncOffset, hSyncPulseWidth;
    uint32_t vActive, vBlanking, vSyncOffset, vSyncPulseWidth;
    uint32_t hBorderLeft, hBorderRight, vBorderTop, vBorderBottom;
    uint32_t hSyncConfig, hSyncLevel, vSyncConfig, vSyncLevel;
    uint32_t numLinks, vBlankingExtension;
    uint16_t pixelEncoding, bitsPerColorComponent, colorimetry, dynamicRange;
    uint16_t dscBitsPerPixel, dscSliceHeight, dscSliceWidth, field8a;
    uint8_t  tail[8];
};
struct MyAGDCLinkConfig {
    int32_t  id;
    int32_t  groupID;
    uint64_t flags;
    struct MyAGDCTiming timing;
    uint32_t port, stream;
    uint32_t state;
};
struct MyAGDCFBExtCap {
    uint32_t fbIndex, type, count;
    uint8_t  entry[8][0x32c];
};
#pragma pack(pop)
static_assert(sizeof(MyAGDCTiming)   == 0x94,   "MyAGDCTiming size");
static_assert(sizeof(MyAGDCLinkConfig) == 0xb0, "MyAGDCLinkConfig size");
static_assert(sizeof(MyAGDCFBExtCap) == 0x196c, "MyAGDCFBExtCap size");

static inline void myagdc_put32(uint8_t *e, unsigned off, uint32_t v) {
    e[off]=v; e[off+1]=v>>8; e[off+2]=v>>16; e[off+3]=v>>24;
}

/* Fill LinkConfig from a 13-word timing array.  Returns false if timing bad. */
static bool myAgdcFillLink(MyAGDCLinkConfig *l, const uint32_t *t, unsigned long bytes, uint32_t port)
{
    if (!t || bytes != MYAGDC_TIMING_WORDS * sizeof(uint32_t)) return false;
    if (t[MYAGDC_T_TAG]  != MYAGDC_TIMING_TAG) return false;
    if (!t[MYAGDC_T_PCLK] || !t[MYAGDC_T_HVIS] || !t[MYAGDC_T_VVIS]) return false;
    if (!(t[MYAGDC_T_HVIS] <= t[MYAGDC_T_HSS] && t[MYAGDC_T_HSS] < t[MYAGDC_T_HSE] && t[MYAGDC_T_HSE] <= t[MYAGDC_T_HTOT])) return false;
    if (!(t[MYAGDC_T_VVIS] <= t[MYAGDC_T_VSS] && t[MYAGDC_T_VSS] < t[MYAGDC_T_VSE] && t[MYAGDC_T_VSE] <= t[MYAGDC_T_VTOT])) return false;
    int32_t id = l->id;
    uint8_t *p = (uint8_t *)l; for (unsigned i = 0; i < sizeof(*l); i++) p[i] = 0;
    l->id = id; l->groupID = -1; l->flags = 0x8 | 0x1 | 0x2;
    MyAGDCTiming *g = &l->timing;
    g->pixelClock = g->minPixelClock = g->maxPixelClock = t[MYAGDC_T_PCLK];
    g->hActive = t[MYAGDC_T_HVIS]; g->hBlanking = t[MYAGDC_T_HTOT] - t[MYAGDC_T_HVIS];
    g->hSyncOffset = t[MYAGDC_T_HSS] - t[MYAGDC_T_HVIS]; g->hSyncPulseWidth = t[MYAGDC_T_HSE] - t[MYAGDC_T_HSS];
    g->vActive = t[MYAGDC_T_VVIS]; g->vBlanking = t[MYAGDC_T_VTOT] - t[MYAGDC_T_VVIS];
    g->vSyncOffset = t[MYAGDC_T_VSS] - t[MYAGDC_T_VVIS]; g->vSyncPulseWidth = t[MYAGDC_T_VSE] - t[MYAGDC_T_VSS];
    g->hSyncConfig = t[MYAGDC_T_HSYNCPOS] ? 1 : 0; g->vSyncConfig = t[MYAGDC_T_VSYNCPOS] ? 1 : 0;
    /* 5.0.445: polarity words are assumed +1 by the framebuffer (not read from HW) */
    static bool sPolarityLogged = false;
    if (!sPolarityLogged) { sPolarityLogged = true; IOLog("MGPU [AGDC] timing: sync polarity assumed +1\n"); }
    g->numLinks = 1; g->pixelEncoding = 0x0001; g->bitsPerColorComponent = 0x0002;
    g->colorimetry = 0x0001; g->dynamicRange = 0x0001;
    l->port = port; l->stream = 0; l->state = 1;
    return true;
}

/* Fill plane-scaler FBExtCap from timing array. */
static void myAgdcFillScaler(MyAGDCFBExtCap *c, const uint32_t *t)
{
    uint32_t idx = c->fbIndex, type = c->type;
    uint8_t *p = (uint8_t *)c; for (unsigned i = 0; i < sizeof(*c); i++) p[i] = 0;
    c->fbIndex = idx; c->type = type; c->count = 1;
    uint8_t *e = c->entry[0];
    uint32_t w = t[MYAGDC_T_HVIS], h = t[MYAGDC_T_VVIS];
    myagdc_put32(e, 0x000, 0x80004); myagdc_put32(e, 0x004, 0); myagdc_put32(e, 0x01c, 1);
    myagdc_put32(e, 0x024, h); myagdc_put32(e, 0x028, w); myagdc_put32(e, 0x02c, h); myagdc_put32(e, 0x030, w);
    myagdc_put32(e, 0x034, 0x70007); myagdc_put32(e, 0x038, 0);
    myagdc_put32(e, 0x1a4, 1);
    myagdc_put32(e, 0x1ac, h); myagdc_put32(e, 0x1b0, w); myagdc_put32(e, 0x1b4, h); myagdc_put32(e, 0x1b8, w);
    myagdc_put32(e, 0x1bc, 0x70007); myagdc_put32(e, 0x1c0, 0);
}

/* Built-in panel fallback timing: 1920×1080 @60Hz eDP (KDB0924, A7AC native).
 * Used when IOFBTimingWords is absent from the framebuffer node.
 * Values: pclk=148500000 Hz, htot=2200, vtot=1125, sync polarity pos/pos. */
static const uint32_t kBuiltinTiming[MYAGDC_TIMING_WORDS] = {
    MYAGDC_TIMING_TAG,
    148500000u,     /* PCLK Hz */
    1920u,          /* HVIS */
    2008u,          /* HSS */
    2052u,          /* HSE */
    2200u,          /* HTOT */
    1080u,          /* VVIS */
    1084u,          /* VSS */
    1089u,          /* VSE */
    1125u,          /* VTOT */
    60000u,         /* refresh mHz (60.000) */
    1u,             /* HSYNCPOS */
    1u              /* VSYNCPOS */
};

/* ── AppleGraphicsDeviceControl re-engineered header ──────────────────────
 * sizeof from SystemKernelExtensions.kc vtable analysis (15.7.x, 23.6.0):
 *   AppleGraphicsDeviceControl object = 0x110 bytes.
 * vendor_doDeviceAttribute is a pure-virtual that the kext overrides.
 * The _RESERVED slots must stay to match the vtable layout exactly.
 * ──────────────────────────────────────────────────────────────────────── */
struct AGDCClientState_t;
struct IOExternalMethodArguments;

class AppleGraphicsDeviceControl : public IOService {
    OSDeclareDefaultStructors(AppleGraphicsDeviceControl)
    uint8_t _agdc_private[0x110 - sizeof(IOService)];
public:
    virtual bool     start(IOService *provider) APPLE_KEXT_OVERRIDE;
    virtual void     stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    virtual IOReturn message(UInt32 type, IOService *provider, void *argument = 0) APPLE_KEXT_OVERRIDE;
    virtual bool     terminate(IOOptionBits options = 0) APPLE_KEXT_OVERRIDE;
    virtual IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                   OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
    virtual IOReturn vendor_doDeviceAttribute(unsigned int cmd,
                                              unsigned long *in, unsigned long inSize,
                                              unsigned long *out, unsigned long *outSize,
                                              IOExternalMethodArguments *args) = 0;
    virtual IOReturn vendor_doDeviceAttribute(unsigned int cmd,
                                              unsigned long *in, unsigned long inSize,
                                              unsigned long *out, unsigned long *outSize,
                                              AGDCClientState_t *state);
    virtual void _RESERVEDAppleGraphicsDeviceControl0();
    virtual void _RESERVEDAppleGraphicsDeviceControl1();
    virtual void _RESERVEDAppleGraphicsDeviceControl2();
    virtual void _RESERVEDAppleGraphicsDeviceControl3();
    virtual void _RESERVEDAppleGraphicsDeviceControl4();
    virtual void _RESERVEDAppleGraphicsDeviceControl5();
    virtual void _RESERVEDAppleGraphicsDeviceControl6();
    virtual void _RESERVEDAppleGraphicsDeviceControl7();
};
static_assert(sizeof(AppleGraphicsDeviceControl) == 0x110,
              "AppleGraphicsDeviceControl size mismatch — check macOS 14/15 kc");

/* ── _kmod_info — required symbol for kmutil/kernelmanagerd ──────────────
 * libkmod.a (MacKernelSDK) วาง __start/__stop wrapper ไว้ให้แล้ว และอ้างถึง
 * _kmod_info ที่นี่โดยตรง ห้ามประกาศ _start/_stop เองซ้ำ (duplicate symbol)
 * Layout: { next, info_version, id, name, version,
 *           ref_count, ref_list, addr, size, hdr_size, start, stop }
 * ──────────────────────────────────────────────────────────────────────── */
extern "C" {
static kern_return_t myagdc_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
static kern_return_t myagdc_stop(kmod_info_t *, void *)  { return KERN_SUCCESS; }

/* Version string: the build script passes -DMYAGDC_VERSION=<CFBundleVersion>
 * so kmod_info and Info.plist can never disagree. */
#ifndef MYAGDC_VERSION
#define MYAGDC_VERSION "5.0.463"
#endif

kmod_info_t kmod_info = {
    0,                              /* next            */
    1,                              /* info_version    = KMOD_INFO_VERSION */
    static_cast<uint32_t>(-1),     /* id              */
    "com.pongpan-bk.MyIntelAGDC",  /* name            = CFBundleIdentifier */
    MYAGDC_VERSION,                 /* version         = CFBundleVersion   */
    -1,                             /* reference_count */
    0,                              /* reference_list  */
    0,                              /* address         */
    0,                              /* size            */
    0,                              /* hdr_size        */
    myagdc_start,                   /* start           */
    myagdc_stop                     /* stop            */
};
} /* extern "C" */

#define AGDCLOG(fmt, ...) IOLog("MGPU [AGDC] " fmt "\n", ##__VA_ARGS__)
#define AGDC_FB_CLASS   "IONDRVFramebuffer"
#define AGDC_VENDOR_ID  0x8086u

/* ── AGDC vendor structures (from AGDC binary RE + nvrm-agdc.cpp) ─────── */
#pragma pack(push, 1)
struct MyAGDCVendorInfo {
    uint32_t version;
    char     vendor[0x20];
    uint32_t vendorID;
    uint32_t vendorClass;
};
struct MyAGDCGPUCapability {
    uint64_t  portMask;
    uint64_t  portFeatureA;
    uint64_t  portFeatureB;
    uint64_t  portFeatureC;
    uint32_t  countA, countB, countC, countD;
    uint32_t  maxFramebuffers;
    IOService *pciDevice;
    IOService *framebuffer[20];
};
#pragma pack(pop)
static_assert(sizeof(MyAGDCVendorInfo)     == 0x2c, "AGDCVendorInfo mismatch");
static_assert(sizeof(MyAGDCGPUCapability)  == 0xdc, "AGDCGPUCapability mismatch");

/* ── Global state ─────────────────────────────────────────────────────── */
enum { kAgdcMaxFB = 4 };
static IOService  *gAgdcFB[kAgdcMaxFB]  = {};
static unsigned    gAgdcNFB             = 0;
static IOService  *gAgdcFBRef           = nullptr;   /* retained boot FB */
static SInt64      gAgdcCmds            = 0;
static SInt64      gAgdcUnsupported     = 0;
static SInt64      gAgdcKnownFallback   = 0;   /* 0x941/0x3 explicitly classified */
static int         gAgdcLastRefused     = 0;
static int         gAgdcLogged          = 0;
static SInt64      gAgdcClientSet       = 0;
static int         gAgdcState           = 0;         /* 0=idle, 1=up, <0=fail step */
static int         gAgdcWant            = 0;
static SInt32      gAgdcBusy            = 0;
static thread_call_t gAgdcCall          = nullptr;

/* 5.0.444 — K5 state: ring of 2 last unknown cmds + K5 telemetry */
static int         gAgdcK5Enable        = 1;         /* boot-arg myagdck5=0 disables */
static SInt64      gAgdcK5Cmds          = 0;         /* 0x921/0x711 answered */
static SInt64      gAgdcK5Refused       = 0;         /* 0x921/0x711 refused */
/* AGDCUnsupportedCmd0/1: ring buffer (newest overwrites index 0, shifts 1) */
static uint32_t    gAgdcUnsupCmd[2]     = {0, 0};
/* 5.0.445: inSize/outSize recorded alongside the same 2-slot ring */
static uint32_t    gAgdcUnsupIn[2]      = {0, 0};
static uint32_t    gAgdcUnsupOut[2]     = {0, 0};
static int         gAgdcUnsupIdx        = 0;         /* next write slot (0 or 1) */

/* ── MyIntelAGDC — the AppleGraphicsDeviceControl subclass ──────────────
 * Handles vendor_doDeviceAttribute calls from WindowServer / IOPresentment.
 * fPci  = the IOPCIDevice the AGDC is attached to (Intel 0xA7AC node).
 * fFB   = the IONDRVFramebuffer found under that PCI device.
 * ──────────────────────────────────────────────────────────────────────── */
class MyIntelAGDC : public AppleGraphicsDeviceControl {
    OSDeclareDefaultStructors(MyIntelAGDC)
public:
    IOService *fPci;
    IOService *fFB;
    using AppleGraphicsDeviceControl::vendor_doDeviceAttribute;
    virtual IOReturn vendor_doDeviceAttribute(unsigned int cmd,
                                              unsigned long *in, unsigned long inSize,
                                              unsigned long *out, unsigned long *outSize,
                                              IOExternalMethodArguments *args) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(MyIntelAGDC, AppleGraphicsDeviceControl)

static MyIntelAGDC *gAgdc = nullptr;

/* 5.0.448 diagnostics: bounded raw payload ring for the unsupported commands
 * (0x941 arrives with 48 B in/out; 0x3 arrives with inSize = 0, so `in` may be
 * null) plus an ordered trace of the first 32 commands.
 * Payloads are capped at 64 B to keep the IORegistry tiny. */
enum { kAgdcDataMax = 64, kAgdcTraceMax = 32 };
#pragma pack(push, 1)
struct MyAGDCTraceEntry {
    uint32_t cmd;
    uint16_t inSz;
    uint16_t outSz;
    uint32_t ret;
};
#pragma pack(pop)
static_assert(sizeof(MyAGDCTraceEntry) == 12, "AGDC trace entry size");

static MyAGDCTraceEntry gAgdcTrace[kAgdcTraceMax];
static unsigned         gAgdcTraceN = 0;

/* Store a raw buffer as OSData, never reading more than kAgdcDataMax bytes.
 * The caller must have already checked the pointer; this also re-checks it. */
static void myAgdcSetData(IOService *svc, const char *key, const void *buf, unsigned long bytes)
{
    if (!svc) return;
    if (!buf || bytes == 0) {
        OSData *empty = OSData::withCapacity(0);
        if (empty) { svc->setProperty(key, empty); empty->release(); }
        return;
    }
    if (bytes > kAgdcDataMax) bytes = kAgdcDataMax;
    OSData *d = OSData::withBytes(buf, (unsigned)bytes);
    if (d) { svc->setProperty(key, d); d->release(); }
}

/* Shift the 2-slot ring: current -> previous. */
static void myAgdcShiftData(IOService *svc, const char *cur, const char *prev)
{
    if (!svc) return;
    OSObject *o = svc->copyProperty(cur);
    if (o) { svc->setProperty(prev, o); o->release(); }
}

static void myAgdcTraceCommand(uint32_t cmd, unsigned long inSz,
                               unsigned long outSz, IOReturn ret)
{
    if (gAgdcTraceN < kAgdcTraceMax) {
        MyAGDCTraceEntry *e = &gAgdcTrace[gAgdcTraceN++];
        e->cmd   = cmd;
        e->inSz  = (uint16_t)(inSz  > 0xFFFFul ? 0xFFFFul : inSz);
        e->outSz = (uint16_t)(outSz > 0xFFFFul ? 0xFFFFul : outSz);
        e->ret   = (uint32_t)ret;
    }
    if (gAgdc) {
        OSData *d = OSData::withBytes(gAgdcTrace, gAgdcTraceN * sizeof(MyAGDCTraceEntry));
        if (d) { gAgdc->setProperty("AGDCCmdTrace", d); d->release(); }
    }
}

/* ── K5 timing helper: get timing words from IOFBTimingWords property
 * or fall back to the built-in 1920×1080@60 panel constant.
 * 5.0.447: in THIN_BRIDGE mode the framebuffer node under GFX0 is Apple's
 * IONDRVFramebuffer (.Display_boot), which carries no IOFBTimingWords.
 * MyIntelGPU publishes the words on the Intel PCI node instead, so when the
 * FB node is empty read GFX0 and mirror the value back onto the FB node. ── */
static bool myAgdcCopyTiming(IOService *node, uint32_t tw[MYAGDC_TIMING_WORDS])
{
    if (!node) return false;
    OSObject *o = node->copyProperty("IOFBTimingWords");
    OSData   *d = OSDynamicCast(OSData, o);
    bool ok = false;
    if (d && d->getLength() == MYAGDC_TIMING_WORDS * sizeof(uint32_t)) {
        const uint32_t *t = (const uint32_t *)d->getBytesNoCopy();
        for (unsigned i = 0; i < MYAGDC_TIMING_WORDS; i++) tw[i] = t[i];
        ok = (tw[MYAGDC_T_TAG] == MYAGDC_TIMING_TAG);
    }
    OSSafeReleaseNULL(o);
    return ok;
}

static void myAgdcGetTiming(IOService *fb, IOService *pci, uint32_t tw[MYAGDC_TIMING_WORDS])
{
    if (myAgdcCopyTiming(fb, tw)) return;

    if (myAgdcCopyTiming(pci, tw)) {
        /* Mirror onto the FB node so later readers (and ioreg) see it. */
        if (fb) {
            OSData *d = OSData::withBytes(tw, MYAGDC_TIMING_WORDS * sizeof(uint32_t));
            if (d) { fb->setProperty("IOFBTimingWords", d); d->release(); }
        }
        return;
    }

    for (unsigned i = 0; i < MYAGDC_TIMING_WORDS; i++) tw[i] = kBuiltinTiming[i];
}

IOReturn MyIntelAGDC::vendor_doDeviceAttribute(unsigned int cmd,
                                               unsigned long *in, unsigned long inSize,
                                               unsigned long *out, unsigned long *outSize,
                                               IOExternalMethodArguments *)
{
    /* 5.0.448: keep the existing body untouched inside a lambda so every early
     * return can be traced with its final IOReturn in one place. */
    auto body = [&]() -> IOReturn {
    SInt64 nowCmds = OSAddAtomic64(1, &gAgdcCmds) + 1;
    setProperty("AGDCLastCmd", (unsigned long long)cmd, 32);
    setProperty("AGDCCmds",    (unsigned long long)nowCmds, 64);

    /* 0x0001 — NVAGDCVendorInfo */
    if (cmd == 1) {
        if (!out || !outSize || *outSize != sizeof(MyAGDCVendorInfo))
            return kIOReturnBadArgument;
        MyAGDCVendorInfo *v = (MyAGDCVendorInfo *)out;
        bzero(v, sizeof *v);
        v->version     = 0x30000;
        snprintf(v->vendor, sizeof v->vendor, "%s", "Intel");
        v->vendorID    = AGDC_VENDOR_ID;
        v->vendorClass = 2;
        return kIOReturnSuccess;
    }

    /* 0x0980 — NVAGDCGPUCapability */
    if (cmd == 0x980) {
        if (!out || !outSize || *outSize != sizeof(MyAGDCGPUCapability))
            return kIOReturnBadArgument;
        MyAGDCGPUCapability *c = (MyAGDCGPUCapability *)out;
        bzero(c, sizeof *c);
        unsigned n = gAgdcNFB;
        if (n == 0 || n > kAgdcMaxFB) {
            c->portMask = 1ull << 1;
            c->countA = c->countB = c->countC = c->countD = 1;
            c->maxFramebuffers = 1;
            c->pciDevice      = fPci;
            c->framebuffer[0] = fFB;
        } else {
            for (unsigned i = 0; i < n; i++) {
                c->framebuffer[i] = gAgdcFB[i];
                c->portMask |= 1ull << (1 + i);
            }
            c->countA = c->countB = c->countC = c->countD = n;
            c->maxFramebuffers = n;
            c->pciDevice = fPci;
        }
        setProperty("AGDCSlotCount", (unsigned long long)c->maxFramebuffers, 32);
        return kIOReturnSuccess;
    }

    /* 0x2001 — WindowServer client-set acknowledge */
    if (cmd == 0x2001) {
        if (!in || inSize != 4)
            return kIOReturnBadArgument;
        OSAddAtomic64(1, &gAgdcClientSet);
        return kIOReturnSuccess;
    }

    /* ── 5.0.444: K5 cmds (0x921 LinkConfig + 0x711 FBExtCap) ───────── */

    /* 0x0921 — NVAGDCLinkConfig: timing+link info for display head index l->id.
     * Answer slot 0 (built-in eDP) only; refuse other indices.
     * WindowServer uses pixel clock, blanking and sync polarity to validate
     * the display pipe before it lowers compositing CPU load. */
    if (cmd == MYAGDC_CMD_LINKCONFIG && gAgdcK5Enable) {
        if (!in || !out || !outSize ||
            inSize  != sizeof(MyAGDCLinkConfig) ||
            *outSize != sizeof(MyAGDCLinkConfig))
            return kIOReturnBadArgument;
        /* safe copy: in and out may alias */
        if (in != out) {
            const uint8_t *s = (const uint8_t *)in;
            uint8_t       *d = (uint8_t *)out;
            for (unsigned i = 0; i < sizeof(MyAGDCLinkConfig); i++) d[i] = s[i];
        }
        MyAGDCLinkConfig *l = (MyAGDCLinkConfig *)out;
        int32_t idx = l->id;
        if (idx != 0) {
            OSAddAtomic64(1, &gAgdcK5Refused);
            setProperty("AGDCK5Refused", (unsigned long long)(OSAddAtomic64(0, &gAgdcK5Refused)), 32);
            return kIOReturnNotFound;
        }
        IOService *fb = (gAgdcNFB > 0) ? gAgdcFB[0] : fFB;
        uint32_t tw[MYAGDC_TIMING_WORDS];
        myAgdcGetTiming(fb, fPci, tw);
        bool ok = myAgdcFillLink(l, tw, sizeof tw, 1u + (uint32_t)idx);
        if (!ok) {
            OSAddAtomic64(1, &gAgdcK5Refused);
            setProperty("AGDCK5Refused", (unsigned long long)(OSAddAtomic64(0, &gAgdcK5Refused)), 32);
            return kIOReturnNotFound;
        }
        SInt64 k5 = OSAddAtomic64(1, &gAgdcK5Cmds) + 1;
        setProperty("AGDCK5Cmds", (unsigned long long)k5, 32);
        return kIOReturnSuccess;
    }

    /* 0x0711 — NVAGDCFBExtCap: advertise plane-scaler capability (type 0x10)
     * for fbIndex 0.  Other types (colour-matrix, gamma, linearisation) return
     * Unsupported so CoreDisplay uses its own software paths — avoids
     * unintended colour shifts from stub data. */
    if (cmd == MYAGDC_CMD_FBCAPEX && gAgdcK5Enable) {
        if (!in || !out || !outSize ||
            inSize  != sizeof(MyAGDCFBExtCap) ||
            *outSize != sizeof(MyAGDCFBExtCap))
            return kIOReturnBadArgument;
        const uint32_t fbIdx  = ((const MyAGDCFBExtCap *)in)->fbIndex;
        const uint32_t fbType = ((const MyAGDCFBExtCap *)in)->type;
        if (fbIdx != 0 || fbType != MYAGDC_CAP_PLANESCALER) {
            OSAddAtomic64(1, &gAgdcK5Refused);
            setProperty("AGDCK5Refused", (unsigned long long)(OSAddAtomic64(0, &gAgdcK5Refused)), 32);
            return kIOReturnUnsupported;
        }
        if (in != out) {
            const uint8_t *s = (const uint8_t *)in;
            uint8_t       *d = (uint8_t *)out;
            for (unsigned i = 0; i < sizeof(MyAGDCFBExtCap); i++) d[i] = s[i];
        }
        MyAGDCFBExtCap *c = (MyAGDCFBExtCap *)out;
        IOService *fb = (gAgdcNFB > 0) ? gAgdcFB[0] : fFB;
        uint32_t tw[MYAGDC_TIMING_WORDS];
        myAgdcGetTiming(fb, fPci, tw);
        myAgdcFillScaler(c, tw);
        SInt64 k5 = OSAddAtomic64(1, &gAgdcK5Cmds) + 1;
        setProperty("AGDCK5Cmds", (unsigned long long)k5, 32);
        return kIOReturnSuccess;
    }

    /* ── 2026-12-31: explicitly classified known commands ─────────────
     * cmd 0x0003 (in 0 B / out 4 B) and cmd 0x0941 (in/out 48 B; captured
     * input all-zero) were the two codes in the unknown ring
     * (AGDCUnsupportedCmd0=2369). The exact reply structs are not defined in
     * the available AGDC reverse headers / PRM, so per the hardware-first rule
     * we do NOT fabricate capability payloads. Preserve the previous
     * kIOReturnUnsupported result that CoreDisplay already handles, but route
     * them through a dedicated counter so the unknown-command alarm/ring stops
     * tracking them. A future struct decode replaces this with a real reply. */
    if (cmd == 3 || cmd == 0x941) {
        const unsigned long need = (cmd == 3) ? 4ul : 48ul;
        if (!out || !outSize || *outSize < need)
            return kIOReturnBadArgument;
        /* Never leak uninitialised reply bytes back to the caller. The struct
         * semantics are unavailable, so the buffer is zeroed and the same
         * kIOReturnUnsupported as before is preserved (oracle 2026-12-31). */
        bzero(out, need);
        *outSize = need;
        SInt64 kf = OSAddAtomic64(1, &gAgdcKnownFallback) + 1;
        setProperty("AGDCKnownFallback", (unsigned long long)kf, 32);
        AGDCLOG("cmd %#x known safe-fallback (in=%lu out=%lu) -> Unsupported",
                cmd, inSize, need);
        return kIOReturnUnsupported;
    }

    /* Unknown commands — record last 2 in IORegistry ring so ioreg reveals
     * the exact codes without IOLog (macOS 26 suppresses IOLog from kexts). */
    SInt64 nowUnsup = OSAddAtomic64(1, &gAgdcUnsupported) + 1;
    setProperty("AGDCUnsupported", (unsigned long long)nowUnsup, 32);
    gAgdcLastRefused = (int)cmd;

    /* 5.0.444: ring of 2 — newest always in Cmd0, previous in Cmd1 */
    gAgdcUnsupCmd[1] = gAgdcUnsupCmd[0];
    gAgdcUnsupCmd[0] = (uint32_t)cmd;
    setProperty("AGDCUnsupportedCmd0", (unsigned long long)gAgdcUnsupCmd[0], 32);
    setProperty("AGDCUnsupportedCmd1", (unsigned long long)gAgdcUnsupCmd[1], 32);

    /* 5.0.445: keep inSize/outSize of the same 2 commands (0x941/0x3 analysis) */
    gAgdcUnsupIn[1]  = gAgdcUnsupIn[0];
    gAgdcUnsupOut[1] = gAgdcUnsupOut[0];
    gAgdcUnsupIn[0]  = (uint32_t)inSize;
    gAgdcUnsupOut[0] = outSize ? (uint32_t)*outSize : 0;
    setProperty("AGDCUnsupportedIn0", (unsigned long long)gAgdcUnsupIn[0], 32);
    setProperty("AGDCUnsupportedOut0", (unsigned long long)gAgdcUnsupOut[0], 32);
    setProperty("AGDCUnsupportedIn1", (unsigned long long)gAgdcUnsupIn[1], 32);
    setProperty("AGDCUnsupportedOut1", (unsigned long long)gAgdcUnsupOut[1], 32);

    /* 5.0.448: bounded raw payload ring (<= 64 B) for 0x941 / 0x3 decode.
     * Strict null checks: 0x3 has inSize = 0 and `in` may be null; `out` is
     * only read when outSize says there is a buffer. */
    myAgdcShiftData(this, "AGDCUnsupportedInData0",  "AGDCUnsupportedInData1");
    myAgdcSetData(this,   "AGDCUnsupportedInData0",  in,
                      (in  && inSize  > 0) ? inSize  : 0);
    myAgdcShiftData(this, "AGDCUnsupportedOutData0", "AGDCUnsupportedOutData1");
    myAgdcSetData(this,   "AGDCUnsupportedOutData0", out,
                      (out && outSize && *outSize > 0) ? *outSize : 0);

    if (gAgdcLogged < 40) {
        gAgdcLogged++;
        AGDCLOG("cmd %#x (in %lu B) unsupported [%d/40]", cmd, inSize, gAgdcLogged);
    }
    return kIOReturnUnsupported;
    };
    IOReturn ret = body();
    myAgdcTraceCommand(cmd, inSize, outSize ? *outSize : 0, ret);
    return ret;
}

/* ── Slot scanner: collect IOFramebuffer nodes under pci ─────────────
 * 5.0.443 fixes:
 *   1. Match "IOFramebuffer" (superclass) instead of "IONDRVFramebuffer"
 *      so MyIntelFramebuffer (IOFramebuffer subclass) is found.
 *   2. When IOFBDependentIndex is absent (-1), place the FB at slot 0
 *      instead of skipping it — covers the deferred-start case where
 *      the property has not been set yet at AGDC scan time.
 *   3. Publish IOFBDependentID + IOFBDependentIndex on the framebuffer
 *      node so ioreg -rc IOFramebuffer shows the slot values.
 * ──────────────────────────────────────────────────────────────────── */
#define AGDC_FB_SCAN_CLASS "IOFramebuffer"
static void myAgdcDropTable(void)
{
    unsigned n = gAgdcNFB; gAgdcNFB = 0;
    __asm__ __volatile__("" ::: "memory");
    for (unsigned i = 0; i < kAgdcMaxFB; i++) {
        IOService *f = gAgdcFB[i]; gAgdcFB[i] = nullptr;
        if (f) f->release();
    }
}
static void myAgdcDropFB(void)
{
    if (gAgdcFBRef) { gAgdcFBRef->release(); gAgdcFBRef = nullptr; }
    myAgdcDropTable();
}

static void myAgdcScan(IOService *pci)
{
    myAgdcDropTable();
    IOService *tab[kAgdcMaxFB] = {};
    unsigned seen = 0;

    OSDictionary *m = IOService::serviceMatching(AGDC_FB_SCAN_CLASS);
    OSIterator   *it = m ? IOService::getMatchingServices(m) : nullptr;
    OSSafeReleaseNULL(m);
    if (!it) {
        AGDCLOG("slot scan: no IOFramebuffer iterator — boot FB only");
        return;
    }

    OSObject *o;
    while (seen < 16 && (o = it->getNextObject())) {
        seen++;
        IOService *f = OSDynamicCast(IOService, o);
        if (!f) continue;

        /* Only framebuffers attached to our Intel PCI device */
        IOService *p = f->getProvider(); int hops = 0;
        while (p && !p->metaCast("IOPCIDevice") && hops++ < 8)
            p = p->getProvider();
        if (p != pci) continue;

        /* Read slot index; fall back to 0 if the property is absent
         * (MyIntelFramebuffer sets it in start() which may run after us). */
        OSObject *io  = f->copyProperty("IOFBDependentIndex");
        OSNumber *num = OSDynamicCast(OSNumber, io);
        int32_t   ix  = num ? (int32_t)num->unsigned32BitValue() : 0;
        OSSafeReleaseNULL(io);

        if (ix < 0 || ix >= (int32_t)kAgdcMaxFB) ix = 0;
        if (tab[ix]) { ix = 0; }         /* collision → slot 0 */
        if (tab[ix]) continue;           /* slot 0 already taken */

        /* Stamp IOFBDependentIndex + IOFBDependentID on the FB node so that
         * ioreg -rc IOFramebuffer -d 1 shows them (mirrors what macOS AGDC
         * does for real NDRVFB nodes). */
        if (!f->getProperty("IOFBDependentIndex"))
            f->setProperty("IOFBDependentIndex", (unsigned long long)ix, 32);
        if (!f->getProperty("IOFBDependentID"))
            f->setProperty("IOFBDependentID", (unsigned long long)pci->getRegistryEntryID(), 64);

        f->retain(); tab[ix] = f;
    }
    it->release();

    unsigned n = 0;
    while (n < kAgdcMaxFB && tab[n]) n++;
    /* Drop slots beyond a hole */
    for (unsigned i = n; i < kAgdcMaxFB; i++) {
        if (tab[i]) { tab[i]->release(); tab[i] = nullptr; }
    }
    for (unsigned i = 0; i < n; i++) gAgdcFB[i] = tab[i];
    gAgdcNFB = n;
    AGDCLOG("slot scan: %u IOFramebuffer(s) under Intel PCI node (%u seen)", n, seen);
}

/* Find the first IOFramebuffer whose ancestor is an Intel IOPCIDevice */
static void myAgdcTargets(IOService **pci, IOService **fb)
{
    *pci = *fb = nullptr;
    OSDictionary *m = IOService::serviceMatching(AGDC_FB_SCAN_CLASS);
    if (!m) return;
    IOService *f = IOService::copyMatchingService(m);
    m->release();
    if (!f) return;

    IOService *p = f->getProvider(); int hops = 0;
    while (p && !p->metaCast("IOPCIDevice") && hops++ < 8)
        p = p->getProvider();
    if (!p || !p->metaCast("IOPCIDevice")) { f->release(); return; }

    /* Confirm it is an Intel device */
    OSData *v = OSDynamicCast(OSData, p->getProperty("vendor-id"));
    if (!v || v->getLength() < 2 ||
        *(const uint16_t *)v->getBytesNoCopy() != (uint16_t)AGDC_VENDOR_ID) {
        f->release();
        return;
    }

    gAgdcFBRef = f; *fb = f; *pci = p;
}

/* ── Worker body (runs on thread_call) ────────────────────────────────── */
static void myAgdcWorkBody(void);
static void myAgdcWork(thread_call_param_t, thread_call_param_t)
{
    OSIncrementAtomic(&gAgdcBusy);
    myAgdcWorkBody();
    OSDecrementAtomic(&gAgdcBusy);
}
static void myAgdcWorkBody(void)
{
    if (gAgdcWant == 1 && !gAgdc) {
        IOService *pci = nullptr, *fb = nullptr;
        myAgdcTargets(&pci, &fb);
        if (!pci || !fb) {
            gAgdcState = -1;
            AGDCLOG("no Intel IOPCIDevice or no IONDRVFramebuffer yet (pci=%p fb=%p)", pci, fb);
            return;
        }
        myAgdcScan(pci);

        MyIntelAGDC *d = OSTypeAlloc(MyIntelAGDC);
        if (!d) { gAgdcState = -2; AGDCLOG("alloc failed"); myAgdcDropFB(); return; }
        if (!d->init(nullptr)) { gAgdcState = -3; AGDCLOG("init failed"); d->release(); myAgdcDropFB(); return; }

        d->fPci = pci; d->fFB = fb;

        if (!d->attach(pci)) {
            gAgdcState = -4;
            AGDCLOG("attach(%s) failed", pci->getName());
            d->release(); myAgdcDropFB(); return;
        }
        if (!d->start(pci)) {
            gAgdcState = -5;
            AGDCLOG("AppleGraphicsDeviceControl::start failed on %s", pci->getName());
            d->detach(pci); d->release(); myAgdcDropFB(); return;
        }

        d->setProperty("AGDCRegistered", true);
        d->setProperty("AGDCSlotCount",  (unsigned long long)(gAgdcNFB ? gAgdcNFB : 1u), 32);
        d->setProperty("AGDCLastCmd",    (unsigned long long)0, 32);
        d->setProperty("AGDCMode",       (unsigned long long)1, 32);
        d->setProperty("AGDCCmds",       (unsigned long long)gAgdcCmds, 64);
        d->setProperty("AGDCUnsupported",(unsigned long long)gAgdcUnsupported, 32);

        gAgdc = d; gAgdcState = 1;
        AGDCLOG("UP on %s — %u FB slot(s)", pci->getName(), gAgdcNFB ? gAgdcNFB : 1u);

    } else if (gAgdcWant == 0 && gAgdc) {
        MyIntelAGDC *d = gAgdc; gAgdc = nullptr;
        d->terminate(kIOServiceRequired | kIOServiceSynchronous);
        d->release();
        myAgdcDropFB();
        gAgdcState = 2;
        AGDCLOG("terminated");
    }
}

/* ── MyIntelAGDCLoader — the IOKit personality that starts on IOResources ─
 * On start() it fires a thread_call after 500 ms so that IONDRVFramebuffer
 * nodes have time to publish before the AGDC scan runs.
 * boot-arg myagdc=0 disables the whole companion kext.
 * ──────────────────────────────────────────────────────────────────────── */
class MyIntelAGDCLoader : public IOService {
    OSDeclareDefaultStructors(MyIntelAGDCLoader)
public:
    virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(MyIntelAGDCLoader, IOService)

bool MyIntelAGDCLoader::start(IOService *provider)
{
    int arg = 0;
    if (PE_parse_boot_argn("myagdc", &arg, sizeof arg) && arg == 0) {
        AGDCLOG("disabled via myagdc=0 — not starting");
        return false;
    }
    /* 5.0.444: boot-arg myagdck5=0 disables K5 (0x921/0x711) handling */
    int k5arg = 1;
    if (PE_parse_boot_argn("myagdck5", &k5arg, sizeof k5arg))
        gAgdcK5Enable = (k5arg != 0) ? 1 : 0;
    if (!IOService::start(provider))
        return false;

    /* Arm the thread_call: fire once to create the AGDC service. */
    gAgdcCall = thread_call_allocate(myAgdcWork, nullptr);
    if (!gAgdcCall) {
        AGDCLOG("thread_call_allocate failed — AGDC not armed");
        IOService::stop(provider);
        return false;
    }
    gAgdcWant = 1;
    /* Delay 500 ms so IONDRVFramebuffer nodes have published. */
    uint64_t delay = 0;
    nanoseconds_to_absolutetime(500000000ull, &delay);
    uint64_t fire = 0; clock_get_uptime(&fire); fire += delay;
    thread_call_enter_delayed(gAgdcCall, fire);

    AGDCLOG("loaded — AGDC arm in 500 ms");
    return true;
}

void MyIntelAGDCLoader::stop(IOService *provider)
{
    if (gAgdcCall) {
        thread_call_cancel(gAgdcCall);
        int spins = 0;
        while (gAgdcBusy && spins++ < 200) IOSleep(10);
        if (!gAgdcBusy) { thread_call_free(gAgdcCall); gAgdcCall = nullptr; }
    }
    if (gAgdc && !gAgdcBusy) {
        gAgdcWant = 0; myAgdcWorkBody();
    }
    IOService::stop(provider);
}
