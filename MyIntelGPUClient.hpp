#ifndef MyIntelGPUClient_hpp
#define MyIntelGPUClient_hpp

#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include "MyIntelGPU.hpp"

/* clientMemoryForType base: userspace maps GEM slot N with memory type
 * (MyIntelGPU_GEM_MAP_BASE + N). Slots are assigned in AllocGEM order. */
#define MyIntelGPU_GEM_MAP_BASE 0x200u

class MyIntelGPUClient : public IOUserClient {
  OSDeclareDefaultStructors(MyIntelGPUClient)

      private :
      // Per-client handle registry (Oracle #1: raw-pointer deref of userspace input
      // = kernel panic primitive; registry lookup uses pointer COMPARE only, never
      // derefs a user-supplied address). Fixed-size C array because GEM buffers
      // are C structs freed with IOFree(), not OSObjects.
      static const uint32_t kMaxClientBuffers = 16;
    MyIntelGEMBuffer *fBuffers[kMaxClientBuffers];
    uint32_t fBufferCount;

    /* Selector 27 MapSurfaceBacking: surfaces this client has borrowed.
     * The backing GEM stays owned by MyIntelAccelerator (it has its own
     * eviction), we only remember the IDs so cmd=2 unmap is idempotent. */
    static const uint32_t kMaxSurfaceBorrows = 8;
    uint32_t fSurfaceBorrows[kMaxSurfaceBorrows];

    /* Selector 27 external path: caller-mapped IOSurface VA. The descriptor is
     * pinned with prepare() and the pages are bound into our GGTT; the GEM entry
     * we hand out is a lightweight registry entry (no owned pages), so it must
     * never reach gemBufferDestroy(). */
    struct ExternalSurfaceMap {
        MyIntelGEMBuffer *gem;
        IOMemoryDescriptor *mem;
        uint32_t ggttOffset;
        uint64_t baseVA;
        uint64_t byteSize;
        uint32_t surfaceID;
        bool active;
    };
    static const uint32_t kMaxExternalMaps = 8;
    ExternalSurfaceMap fExtMaps[kMaxExternalMaps];
    void releaseExternalMap(uint32_t surfaceID);

    MyIntelGPU *fProvider; // retained in start(), released in free() (Oracle #2: UAF fix)
    task_t fClientTask;
    // Dirty-ring shared memory for selector 10 (IOAccelSharedSetupDirtyRing)
    IOMemoryDescriptor *fDirtyRingMD;
    IOMemoryMap *fDirtyRingMap;
    uint64_t fDirtyRingUserVA; /* prints in MyIntelGPUClient.cpp must cast to (unsigned long long) for %llx/%llu */

  public:
    virtual bool initWithTask(task_t owningTask, void *securityToken, UInt32 type) override;
    virtual bool start(IOService *provider) override;
    virtual void stop(IOService *provider) override;
    virtual void free() override;
    virtual IOReturn clientClose() override;

    virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                                    IOExternalMethodDispatch *dispatch = NULL, OSObject *target = NULL,
                                    void *reference = NULL) override;

    virtual IOReturn clientHasPrivilege(const void *privilegeArg, OSString *privilegeType);

    virtual IOReturn clientMemoryForType(uint32_t type, uint32_t *flags, IOMemoryDescriptor **memory) override;
};

#endif /* MyIntelGPUClient_hpp */
