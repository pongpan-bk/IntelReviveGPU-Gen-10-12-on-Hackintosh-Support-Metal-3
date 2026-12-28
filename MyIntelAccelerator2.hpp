#ifndef __MYINTELACCELERATOR2_H__
#define __MYINTELACCELERATOR2_H__

#include "re/IOAccelerator2ABI.h"

/*
 * Compile-time vendor ABI scaffold for IOGraphicsAccelerator2 (macOS 15 x86_64).
 *
 * No data members and no virtuals beyond the 17 pure virtuals inherited from
 * the reconstructed family ABI. Every override is a default-off, non-hardware
 * stub: no IOKit registration, no MMIO, no Metal/QE-CI, no WindowServer work.
 * Definitions are inline so this header alone emits no vtable; the inherited
 * vtable slots belong to the family kext and are not linked here.
 */
class MyIntelAccelerator2 : public IOGraphicsAccelerator2
{
public:
    virtual unsigned long long getStampMemory(unsigned int *) override { return 0; }
    virtual OSObject *newEventMachine() override { return nullptr; }
    virtual OSObject *createUserGPUTask() override { return nullptr; }
    virtual void populateAccelConfig(IOAccelConfig *) override {}
    virtual bool configureDevice(IOPCIDevice *) override { return false; }
    virtual void teardownDevice(IOPCIDevice *) override {}
    virtual OSObject *createKernelGPUTask() override { return nullptr; }
    virtual OSObject *newDisplayMachine() override { return nullptr; }
    virtual OSObject *newGLContext() override { return nullptr; }
    virtual OSObject *newCLContext() override { return nullptr; }
    virtual OSObject *newSurface() override { return nullptr; }
    virtual OSObject *new2DContext() override { return nullptr; }
    virtual OSObject *newVideoContext() override { return nullptr; }
    virtual OSObject *newSysMemory() override { return nullptr; }
    virtual OSObject *newVidMemory() override { return nullptr; }
    virtual OSObject *newResource() override { return nullptr; }
    virtual OSObject *newMemoryMap() override { return nullptr; }
};

static_assert(sizeof(MyIntelAccelerator2) == sizeof(IOGraphicsAccelerator2),
              "MyIntelAccelerator2 must preserve the IOGraphicsAccelerator2 ABI size");

#endif /* __MYINTELACCELERATOR2_H__ */
