#ifndef __MY_INTEL_ACCELERATOR_HPP__
#define __MY_INTEL_ACCELERATOR_HPP__

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/graphics/IOAccelerator.h>
#include <IOKit/graphics/IOAccelSurfaceConnect.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>

#include "MyIntelGEMBuffer.hpp"

class MyIntelGPU;

/* Attach topology modes (compiled-in attach mode passed to withGPU) */
#define kMyIntelAccelAttachUnderGPU 1
#define kMyIntelAccelAttachUnderPCI 2

/* Private user-client connect types */
#define kMyIntelAccelInfoClientType 0x100
#define kMyIntelAccelMetalClientType 5
#define kMyIntelAccelSharedClientType 6
#define kMyIntelAccelCommandQueueClientType 8
#define kMyIntelAccelCommandQueueAltClientType 9

/* Diagnostic info returned by selector 0 of MyIntelAccelClient */
struct MyIntelAccelInfo {
    uint32_t accelID;       /* family-issued IOAccelID (0 if invalid) */
    uint32_t vramPoolMB;    /* GPU VRAM pool size in MB */
    uint32_t gttTotalPages; /* GGTT total pages */
    uint32_t engines;       /* bit0 = RCS, bit1 = BCS present */
};

/* Selector index for MyIntelAccelClient::externalMethod */
#define kMyIntelAccelSelectorGetInfo 0
#define kMyIntelAccelSelectorMilestoneA 0x200
/* Shared client (type 6): register userspace surface memory (e.g. an IOSurface
 * VA range) so the shmem command executor can read/write real pixels. */
#define kMyIntelAccelSelectorRegisterSurfaceMemory 0x102

struct MyIntelSurfaceMemoryReg {
    uint32_t surfaceID;
    uint32_t reserved;
    uint64_t userAddr;
    uint64_t size;
};

class MyIntelAccelerator : public IOAccelerator {
    OSDeclareDefaultStructors(MyIntelAccelerator)

public:
    static MyIntelAccelerator *withGPU(MyIntelGPU *gpu, IOOptionBits attachMode);

    virtual bool start(IOService *provider) override;
    virtual void stop(IOService *provider) override;
    virtual void free() override;

    virtual IOReturn newUserClient(task_t resettingTask, void *securityID, UInt32 type, OSDictionary *properties,
                                   IOUserClient **handler) override;

    /* 5.0.423r: live PerformanceStatistics for Stats.app. copyProperty
     * returns a fresh dictionary (refcount 1, caller-owned) — the base
     * copyProperty retains getProperty() results, so overriding
     * getProperty would leak one reference per poll (XNU
     * IORegistryEntry.cpp copyProperty macro). serializeProperties
     * refreshes the table entry so ioreg/CFProperties see live values. */
    virtual OSObject *copyProperty(const OSSymbol *aKey) const override;
    virtual bool serializeProperties(OSSerialize *s) const override;

    IOOptionBits getAttachMode(void) const { return fAttachMode; }
    IOAccelID getAccelID(void) const { return fAccelIDValid ? fAccelID : 0; }
    MyIntelGPU *getGPU(void) const { return fGPU; }

    /* 5.0.424: cumulative exec2d/exec3d work units (Stats util delta).
     * Plain aligned u64 increment from client threads; readers accept
     * a torn sample (stats-only, self-corrects next poll). */
    void noteExecWork(void) { fExecWork++; }
    uint64_t fExecWork;

    struct SurfaceEntry {
        uint32_t sid;
        uint32_t colorMode;
        uint32_t w;
        uint32_t h;
        MyIntelGEMBuffer *backing;
        IOMemoryDescriptor *memDesc;
        uint64_t bytes;
        IOMemoryDescriptor *extMD;
        IOMemoryMap *extMap;
        uint8_t *extAddr;
        uint64_t extBytes;
        uint32_t pitch;
        uint64_t userVA;
        uintptr_t userTask;
        uint32_t shapeOpts;
        uint32_t fmtMode;
    };
    SurfaceEntry *surfaceFindOrCreate(uint32_t sid);
    SurfaceEntry *surfaceLookup(uint32_t sid);
    bool surfaceAttachExternal(uint32_t sid, IOMemoryMap *map, IOMemoryDescriptor *md, uint64_t bytes);
    void surfaceReleaseByID(uint32_t sid);
    void surfaceReleaseAll(void);
    void blitSurfaceToFramebuffer(mach_vm_address_t src_user_addr, uint32_t width, uint32_t height, uint32_t stride);

private:
    bool publishProperties(void);
    OSDictionary *makePerformanceStatistics(void) const;

    MyIntelGPU *fGPU;
    IOOptionBits fAttachMode;
    IOAccelID fAccelID;
    bool fAccelIDValid;

    /* 5.0.424: PerformanceStatistics delta snapshot (mutable —
     * makePerformanceStatistics is const). */
    mutable uint64_t fUtilLastDev;
    mutable uint64_t fUtilLastRen;
    mutable uint64_t fUtilLastTime;
    mutable bool fUtilInit;

    static const int kMaxSurfaces = 16;
    SurfaceEntry fSurfaces[16];
    int fSurfEvict;
    IOLock *fSurfaceLock;
};

class MyIntelAccelClient : public IOUserClient {
    OSDeclareDefaultStructors(MyIntelAccelClient)

public:
    struct AccelResourceSlot {
        uint32_t resID;
        uint32_t iosurfaceID; /* IOSurfaceID for flags 0x82 textures, 0 otherwise */
        bool inUse;
        bool isShmem;
        IOBufferMemoryDescriptor *md;
        IOMemoryMap *userMap;
        uint64_t gpuVA;
        uint64_t dataBytes;
    };

    virtual bool initWithTask(task_t owningTask, void *securityToken, UInt32 type,
                              OSDictionary *properties) override;
    virtual bool start(IOService *provider) override;
    virtual IOReturn clientClose(void) override;
    virtual void free() override;

    virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                                    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;

    virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                                         IOMemoryDescriptor **memory) override;

    virtual IOReturn connectClient(IOUserClient *client) override;

    virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, UInt32 refCon) override;

    static IOReturn sGetInfo(MyIntelAccelClient *client, const uint64_t *input, uint32_t inputCount, uint64_t *output,
                             uint32_t outputCount);

private:
    IOReturn setupDirtyRing(IOExternalMethodArguments *arguments);
    IOReturn surfaceSetShapeBackingAndLength(IOExternalMethodArguments *arguments);
    void flushDirtyRing(void);
    IOBufferMemoryDescriptor *findResourceByID(uint32_t resID, uint64_t *outBytes, uint32_t *outIOSurfaceID = NULL);
    void executeShmemCommands(MyIntelAccelClient *shared, IOBufferMemoryDescriptor *kernMD,
                              IOBufferMemoryDescriptor *segMD);
    void execute3dDraw(MyIntelAccelClient *shared, IOBufferMemoryDescriptor *segMD);
    IOReturn createSharedResource(IOExternalMethodArguments *arguments);
    IOReturn registerSurfaceMemory(IOExternalMethodArguments *arguments);
    IOReturn deleteSharedResource(IOExternalMethodArguments *arguments);
    IOReturn createDeviceShmem(IOExternalMethodArguments *arguments);
    IOReturn destroyDeviceShmem(IOExternalMethodArguments *arguments);
    IOReturn registerQueueNotification(IOExternalMethodArguments *arguments);
    IOReturn submitCommandBuffers(IOExternalMethodArguments *arguments);
    IOReturn submitMilestoneB(IOExternalMethodArguments *arguments);
    void releaseAllSharedResources(void);
    IOReturn fillHwCapsInfo(uint8_t *out, size_t size);
    IOReturn fillMemoryInfo(uint8_t *out, size_t size);
    IOBufferMemoryDescriptor *lookupShmem(uint32_t resID);

    MyIntelAccelerator *fAccel;
    uint32_t fClientType;
    uint32_t fSurfaceID;
    uint32_t fColorMode;
    uint32_t fShapeW;
    uint32_t fShapeH;
    task_t fClientTask;
    mach_port_t fNotifyPort;

    OSAsyncReference64 fAsyncRef;
    bool fHasAsyncRef;
    uint64_t fQueueID;
    uint32_t fSubmitLogged;
    uint32_t fShmemDumpLogged;

    /* Type-6 shared client linked by connectClient(); the queue client owns
     * the only reference so there is no retain cycle. */
    MyIntelAccelClient *fSharedClient;

    IOBufferMemoryDescriptor *fDirtyRingMD;
    IOMemoryMap *fDirtyRingMap;
    IOMemoryMap *fDirtyRingKernMap;
    mach_vm_address_t fDirtyRingUserVA;

    /* Backing for IOConnectMapMemory(type=0) — see clientMemoryForType().
     * One kernel/user-shared page created lazily at client init; released in
     * free()/clientClose(). */
    IOBufferMemoryDescriptor *fMemType0MD;

    IOLock *fResLock;
    AccelResourceSlot *fResTable;
    uint32_t fResCap;
    uint32_t fNextResID;
    uint64_t fNextGpuVA;
};

#endif /* __MY_INTEL_ACCELERATOR_HPP__ */
