/*
 * MyIntelDisplayFamily.hpp
 *
 * Minimal, ABI-faithful declarations of the private IOAcceleratorFamily2
 * display-pipe classes for macOS Tahoe 26.x (family 487.4.4), reconstructed
 * from two independent read-only references in this repository:
 *   - IrisXeMetal-Driver-macOS src/accel/apple family headers (macOS 15+)
 *   - WTLIntelGfx accel re + iofam headers (Tahoe forwarders)
 * and cross-checked against the real Tahoe AppleIntelTGLGraphics.kext symbols
 * (IntelAccelerator / IGAccelDisplayMachine / IGAccelDisplayPipe).
 *
 * The vtable ORDER of the 84 IOGraphicsAccelerator2 slots and the display
 * machine/pipe slots is load-bearing.  Return types are not encoded in Itanium
 * mangled names, so pointer-sized placeholders are safe for the virtual slots
 * we only override/call; parameter types MUST match.
 *
 * This header declares only the ABI surface we use.  The real implementations
 * live in IOAcceleratorFamily2 and are resolved at kext load.  We deliberately
 * do NOT re-declare IOService/IOAccelerator methods that already exist in the
 * MacKernelSDK headers.
 */

#ifndef MYINTEL_DISPLAY_FAMILY_HPP
#define MYINTEL_DISPLAY_FAMILY_HPP

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/graphics/IOAccelerator.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <kern/task.h>
#include <mach/mach_types.h>

/* Pointer-sized placeholder used by the reference generators for virtual
 * slots whose real return type is not needed for layout. */
#ifndef MY_DP_SLOT_RET
#define MY_DP_SLOT_RET uintptr_t
#endif

class IOAccelConfig;
class IOAccelEvent;
class IOAccelMemory;
class IOAccelMemoryMap;
class IOAccelResource2;
class IOAccelShared2;
class IOAccelSurface;
class IOAccelSysMemory;
class IOAccelTask;
class IOAccelVidMemory;
class IOAccelCommandDescriptor;
class IOAccelClientSharedRO;
class IOAccelClientSharedRW;
class IOAccelAllocationInfo;
class IOAccelDisplayPipeScaler;
class IOAccelDisplayPipeTransaction2;
class IOMemoryDescriptor;
class IOPCIDevice;
class IOSurface;

/*
 * IOGraphicsAccelerator2 — real base is IOAccelerator : IOService.
 * IOAccelerator adds NO virtual slots (verified: its vtable length equals
 * IOService's), so listing the 84 own slots here at 268..351 is correct even
 * though we name IOAccelerator as the immediate base.
 *
 * We pad the base subobject to the measured family instance extent so our
 * derived fields never overlap Apple's ivars.  0xdd8 == 3544 (measured from
 * the kernel OSMetaClass registry + metaclass ctor immediate in the WTL
 * reference).  A little extra tail guard is added by the most-derived class.
 */
enum { kMyIOGraphicsAccelerator2AppleSize = 0xdd8 };

class IOGraphicsAccelerator2 : public IOAccelerator
{
    OSDeclareDefaultStructors(IOGraphicsAccelerator2)

public:
    /* ---- slots 268..351, exact order (do not reorder) ---- */
    virtual void acceleratorDidLock(char const *, int);                                  /* 268 */
    virtual void acceleratorWillUnlock(char const *, int);                               /* 269 */
    virtual uint64_t tmpTotalVRAM();                                                     /* 270 */
    virtual uint64_t totalTextureMemory();                                               /* 271 */
    virtual bool isIdle();                                                               /* 272 */
    virtual MY_DP_SLOT_RET getStampMemory(unsigned int *) = 0;                           /* 273 PURE */
    virtual OSObject *createEventMachine();                                               /* 274 */
    virtual MY_DP_SLOT_RET newEventMachine() = 0;                                        /* 275 PURE */
    virtual OSObject *newClientSharedRO();                                               /* 276 */
    virtual OSObject *newClientSharedRW();                                               /* 277 */
    virtual void deleteClientSharedRO(IOAccelClientSharedRO *);                          /* 278 */
    virtual void deleteClientSharedRW(IOAccelClientSharedRW *);                          /* 279 */
    virtual OSObject *createShared(task_t);                                              /* 280 */
    virtual OSObject *createSysMemory();                                                 /* 281 */
    virtual OSObject *createVidMemory(IOAccelShared2 *, IOAccelResource2 *,
                                      unsigned long long, void *);                       /* 282 */
    virtual OSObject *createMemoryMap(IOAccelTask *, IOAccelMemory *, unsigned int);      /* 283 */
    virtual OSObject *createResource(IOAccelShared2 *, unsigned int);                    /* 284 */
    virtual OSObject *createCommandDescriptor();                                         /* 285 */
    virtual void deleteCommandDescriptor(IOAccelCommandDescriptor *);                    /* 286 */
    virtual OSObject *newBlockFence();                                                    /* 287 */
    virtual void scrubEvents();                                                          /* 288 */
    virtual OSObject *createDrawable(IOAccelSurface *, IOAccelShared2 *, bool);          /* 289 */
    virtual void resourceTypeForIOSurface(IOSurface *);                                  /* 290 */
    virtual OSObject *createDisplayPipe(IOFramebuffer *, unsigned int);                  /* 291 */
    virtual OSObject *createMemoryDescriptorWithAddressRange(unsigned long long,
                                                              unsigned long long,
                                                              unsigned int, task_t);     /* 292 */
    virtual OSObject *createMemoryDescriptorWithPersistentMemoryDescriptor(
        IOMemoryDescriptor *);                                                           /* 293 */
    virtual OSObject *createBufferMemoryDescriptorWithOptions(unsigned int,
                                                               unsigned long,
                                                               unsigned long);           /* 294 */
    virtual OSObject *createBufferMemoryDescriptorInTaskWithOptions(
        task_t, unsigned int, unsigned long, unsigned long);                             /* 295 */
    virtual void freeAllGPUMappings();                                                   /* 296 */
    virtual void freeWaitToPrepareVidMemory(IOAccelVidMemory *, bool, bool);             /* 297 */
    virtual void freeWaitToPrepareVidMap(IOAccelMemoryMap *, bool, bool);                /* 298 */
    virtual void unwireAllVidMemory();                                                   /* 299 */
    virtual void freeAllVidMemoryMappings();                                            /* 300 */
    virtual void pageoffSurfaceInLinear();                                               /* 301 */
    virtual void freeWaitToPrepareSysMemory(IOAccelSysMemory *, bool);                   /* 302 */
    virtual void freeWaitToPrepareSysMap(IOAccelMemoryMap *, bool);                      /* 303 */
    virtual void collectGartWirings();                                                   /* 304 */
    virtual void unwireAllSysMemory();                                                   /* 305 */
    virtual void freeAllSysMemoryMappings();                                            /* 306 */
    virtual uint64_t getMaxSingleSysMemorySize();                                       /* 307 */
    virtual uint64_t getMaxWiredSysMemorySize();                                        /* 308 */
    virtual MY_DP_SLOT_RET createUserGPUTask() = 0;                                     /* 309 PURE */
    virtual void acceleratorFinalize();                                                 /* 310 */
    virtual void submitSwapCopy(IOAccelEvent *, IOAccelResource2 *, IOAccelResource2 *); /* 311 */
    virtual void populateAccelConfig(IOAccelConfig *) = 0;                              /* 312 PURE */
    virtual uint64_t calcMaxGPUPhysicalMemoryBytes(unsigned long long);                 /* 313 */
    virtual bool configureDevice(IOPCIDevice *) = 0;                                    /* 314 PURE */
    virtual void teardownDevice(IOPCIDevice *) = 0;                                     /* 315 PURE */
    virtual MY_DP_SLOT_RET createKernelGPUTask() = 0;                                   /* 316 PURE */
    virtual void systemWillSleep();                                                     /* 317 */
    virtual void systemDidWake();                                                       /* 318 */
    virtual void systemWillChangeSpeed();                                               /* 319 */
    virtual void systemDidChangeSpeed();                                                /* 320 */
    virtual bool configIsHeadless();                                                    /* 321 */
    virtual MY_DP_SLOT_RET newDisplayMachine() = 0;                                    /* 322 PURE */
    virtual OSObject *newShared();                                                       /* 323 */
    virtual OSObject *newSharedUserClient();                                            /* 324 */
    virtual OSObject *newDevice();                                                       /* 325 */
    virtual MY_DP_SLOT_RET newGLContext() = 0;                                          /* 326 PURE */
    virtual MY_DP_SLOT_RET newCLContext() = 0;                                          /* 327 PURE */
    virtual MY_DP_SLOT_RET newSurface() = 0;                                            /* 328 PURE */
    virtual MY_DP_SLOT_RET new2DContext() = 0;                                          /* 329 PURE */
    virtual MY_DP_SLOT_RET newVideoContext() = 0;                                        /* 330 PURE */
    virtual OSObject *newDisplayPipe();                                                  /* 331 */
    virtual OSObject *newDrawable();                                                    /* 332 */
    virtual OSObject *newContext(unsigned int);                                         /* 333 */
    virtual MY_DP_SLOT_RET newSysMemory() = 0;                                          /* 334 PURE */
    virtual MY_DP_SLOT_RET newVidMemory() = 0;                                          /* 335 PURE */
    virtual MY_DP_SLOT_RET newResource() = 0;                                           /* 336 PURE */
    virtual OSObject *newCommandDescriptor();                                           /* 337 */
    virtual OSObject *newStatistics();                                                  /* 338 */
    virtual MY_DP_SLOT_RET newMemoryMap() = 0;                                          /* 339 PURE */
    virtual uint64_t getMaxResourceSize();                                              /* 340 */
    virtual OSObject *newRemoteMemory();                                                /* 341 */
    virtual OSObject *createRemoteMemory(IOAccelShared2 *, unsigned long long,
                                         unsigned int, unsigned int);                   /* 342 */
    virtual OSObject *newContextEventFence();                                          /* 343 */
    virtual OSObject *createIODMACommand();                                             /* 344 */
    virtual void triage(char **, unsigned long long *);                                 /* 345 */
    virtual void _RESERVEDIOGraphicsAccelerator3();                                     /* 346 */
    virtual void _RESERVEDIOGraphicsAccelerator4();                                     /* 347 */
    virtual void _RESERVEDIOGraphicsAccelerator5();                                     /* 348 */
    virtual void describeDriverAllocations(IOAccelAllocationInfo *);                   /* 349 */
    virtual OSObject *newCommandQueue();                                                /* 350 */
    virtual void ktraceStateChanged();                                                  /* 351 */

    /* Non-virtual exported family helper (direct call, no vtable slot). */
    void enableAccelerator();

private:
    uint8_t _mgpu_accel_opaque[kMyIOGraphicsAccelerator2AppleSize - sizeof(IOAccelerator)];
};

/*
 * IOAccelDisplayMachine — own slots 268..285.  We do not pad the fake base;
 * the most-derived machine reserves a generous Apple ivar region.
 */
class IOAccelDisplayMachine : public IOService
{
    OSDeclareDefaultStructors(IOAccelDisplayMachine)

public:
    virtual MY_DP_SLOT_RET init(IOGraphicsAccelerator2 *);                              /* 268 */
    virtual MY_DP_SLOT_RET start(IOPCIDevice *);                                        /* 269 */
    virtual MY_DP_SLOT_RET stop();                                                      /* 270 */
    virtual MY_DP_SLOT_RET displayModeWillChange() = 0;                                 /* 271 PURE */
    virtual MY_DP_SLOT_RET displayModeDidChange() = 0;                                  /* 272 PURE */
    virtual MY_DP_SLOT_RET initFramebufferResource(unsigned int, unsigned int,
                                                   IOFramebuffer *, IOAccelResource2 *);/* 273 */
    virtual MY_DP_SLOT_RET destroyFramebufferResource(unsigned int, unsigned int,
                                                        IOFramebuffer *,
                                                        IOAccelResource2 *);            /* 274 */
    virtual void triage(char **, unsigned long long *);                                 /* 275 */
    virtual void _RESERVEDIOAccelDisplayMachine1();                                     /* 276 */
    virtual void _RESERVEDIOAccelDisplayMachine2();                                     /* 277 */
    virtual void _RESERVEDIOAccelDisplayMachine3();                                     /* 278 */
    virtual void _RESERVEDIOAccelDisplayMachine4();                                     /* 279 */
    virtual void _RESERVEDIOAccelDisplayMachine5();                                     /* 280 */
    virtual void framebuffer_will_power_off(unsigned int);                              /* 281 */
    virtual void framebuffer_did_power_on(unsigned int);                                /* 282 */
    virtual void display_mode_will_change(unsigned int);                                /* 283 */
    virtual void display_mode_did_change(unsigned int);                                 /* 284 */
    virtual MY_DP_SLOT_RET found_framebuffer(IOFramebuffer *);                          /* 285 */

    /* Non-virtual exported accessors. */
    unsigned int getFramebufferCount() const;
};

/*
 * IOAccelDisplayPipe — own slots 268..307 (no pure virtuals).
 */
class IOAccelDisplayPipe : public IOService
{
    OSDeclareDefaultStructors(IOAccelDisplayPipe)

public:
    virtual MY_DP_SLOT_RET init(IOGraphicsAccelerator2 *, IOAccelDisplayMachine *,
                                IOFramebuffer *, unsigned int);                          /* 268 */
    virtual MY_DP_SLOT_RET initFramebufferResource(unsigned int, IOAccelResource2 *);   /* 269 */
    virtual MY_DP_SLOT_RET destroyFramebufferResource(unsigned int,
                                                       IOAccelResource2 *);              /* 270 */
    virtual void displayModeWillChange();                                               /* 271 */
    virtual void displayModeDidChange();                                                /* 272 */
    virtual void enableVBLInterrupt();                                                  /* 273 */
    virtual void disableVBLInterrupt();                                                 /* 274 */
    virtual void enableTransactionInterrupt();                                          /* 275 */
    virtual void disableTransactionInterrupt();                                         /* 276 */
    virtual OSObject *newDisplayPipeTransaction();                                      /* 277 */
    virtual IOReturn validateTransaction(IOAccelDisplayPipeTransaction2 *);             /* 278 */
    virtual IOReturn performTransaction(IOAccelDisplayPipeTransaction2 *);              /* 279 */
    virtual bool isTransactionComplete(IOAccelDisplayPipeTransaction2 *);               /* 280 */
    virtual MY_DP_SLOT_RET submitTransaction(IOAccelDisplayPipeTransaction2 *);         /* 281 */
    virtual void getDisplayModePipeScalerSetup(IOAccelDisplayPipeScaler *);             /* 282 */
    virtual OSObject *createWorkLoop();                                                 /* 283 */
    virtual void copyCapabilities();                                                    /* 284 */
    virtual void beginTransaction(IOAccelEvent *);                                      /* 285 */
    virtual void signalTransactionComplete(IOAccelEvent *);                            /* 286 */
    virtual void framebufferTerminated();                                               /* 287 */
    virtual void wsaaEnterDefer(int);                                                   /* 288 */
    virtual void wsaaWillExitDefer(int);                                                /* 289 */
    virtual void wsaaDidExitDefer(int);                                                 /* 290 */
    virtual void wsaaWillEnterDefer(int);                                               /* 291 */
    virtual void wsaaDidEnterDefer(int);                                                /* 292 */
    virtual void willPowerOff();                                                        /* 293 */
    virtual void didPowerOn();                                                          /* 294 */
    virtual void logTransactionTimeoutDiagnosisReport();                               /* 295 */
    virtual void getStampIndex() const;                                                 /* 296 */
    virtual void triage(char **, unsigned long long *);                                 /* 297 */
    virtual void _RESERVEDIOAccelDisplayPipe1();                                        /* 298 */
    virtual void _RESERVEDIOAccelDisplayPipe2();                                        /* 299 */
    virtual void _RESERVEDIOAccelDisplayPipe3();                                        /* 300 */
    virtual void _RESERVEDIOAccelDisplayPipe4();                                        /* 301 */
    virtual void _RESERVEDIOAccelDisplayPipe5();                                        /* 302 */
    virtual void _RESERVEDIOAccelDisplayPipe6();                                        /* 303 */
    virtual void _RESERVEDIOAccelDisplayPipe7();                                        /* 304 */
    virtual void framebuffer_will_power_off();                                          /* 305 */
    virtual void framebuffer_did_power_on();                                            /* 306 */
    virtual void framebuffer_terminated();                                              /* 307 */

    virtual void free() APPLE_KEXT_OVERRIDE;

    /* Non-virtual exported accessors / signals. */
    IOFramebuffer *getFramebuffer() const;
    bool isActive() const;
    void signalVBLInterrupt(void *);
    void signalTransactionInterrupt(void *);
};

/*
 * Transaction / IOSurface are opaque family objects we never allocate or
 * subclass: plain declarations with only the non-virtual getters we call.
 * No OSDeclare/vtable is emitted for them.  The method names + const/params
 * reproduce the exact exported mangled symbols.
 */
class IOAccelDisplayPipeTransaction2
{
public:
    IOSurface *getPlaneIOSurface(unsigned int plane, unsigned int index) const;
};

class IOSurface
{
public:
    uint64_t getPlaneWidth(unsigned int plane) const;
    uint64_t getPlaneHeight(unsigned int plane) const;
    uint64_t getPlaneBytesPerRow(unsigned int plane) const;
    uint32_t getPixelFormat() const;
    IOMemoryDescriptor *getMemoryDescriptor() const;
};

/*
 * Exported family functions whose C++ mangled names are not reachable as
 * declared methods (the lowercase resource hook and the SysMemory factory).
 * Signatures copied verbatim from the proven IrisXe port.
 */
extern "C" {
    /* IOAccelDisplayPipe::init_framebuffer_resource(IOAccelResource2*) */
    bool _ZN18IOAccelDisplayPipe25init_framebuffer_resourceEP16IOAccelResource2(
        IOAccelDisplayPipe *self, IOAccelResource2 *res);

    /* IOAccelSysMemory::withMemoryDescriptor(accel, resource, fbMemory) */
    OSObject *_ZN16IOAccelSysMemory20withMemoryDescriptorEP22IOGraphicsAccelerator2P16IOAccelResource2P18IOMemoryDescriptor(
        IOGraphicsAccelerator2 *accel, IOAccelResource2 *res, IOMemoryDescriptor *md);
}

#endif /* MYINTEL_DISPLAY_FAMILY_HPP */
