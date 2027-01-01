/*
 * MyIntelDisplayPipe.hpp — modern IOAccelDisplayMachine / IOAccelDisplayPipe
 * for the MyIntel thin-bridge accelerator.
 *
 * The display pipe is the missing piece that stops IOPresentment from falling
 * back to the EFI .Display_boot / software compositor path (error 0x2002).
 *
 * Presentment model (same proven CPU-copy stage as IrisXe v0.56):
 *   WindowServer/IOPresentment -> IOAccelDisplayPipeTransaction2
 *     -> submitTransaction returns "no GPU flip"
 *     -> family waits for the frame's GPU work then calls performTransaction
 *     -> we CPU-copy the composited BGRA IOSurface into the IOFramebuffer
 *        system aperture (the EFI scanout for .Display_boot, or our own FB)
 *     -> signalTransactionInterrupt + isTransactionComplete=true.
 *
 * No STL / exceptions / RTTI.  IOLog only.
 */

#ifndef MYINTEL_DISPLAY_PIPE_HPP
#define MYINTEL_DISPLAY_PIPE_HPP

#include "MyIntelDisplayFamily.hpp"

class MyIntelDisplayMachine;
class MyIntelDisplayPipe;

/* Allocate + init the display machine (calls the family init).  Returned
 * object has a +1 retain for the caller. */
extern "C" OSObject *MyIntelDisplayMachineCreate(IOGraphicsAccelerator2 *accel);

/* Allocate + init one display pipe for a framebuffer (called from the
 * accelerator's createDisplayPipe slot). */
extern "C" OSObject *MyIntelDisplayPipeCreate(IOGraphicsAccelerator2 *accel,
                                              IOAccelDisplayMachine *machine,
                                              IOFramebuffer *fb,
                                              unsigned int index);

/* Spawn the deferred framebuffer hand-off thread (safe to call once from
 * accelerator start).  Honours boot-arg myacceldp=0 to disable. */
extern "C" void MyIntelDisplayPipeBoot(IOGraphicsAccelerator2 *accel);

/* Boot-arg gate (default enabled). */
extern "C" int MyIntelDisplayPipeEnabled(void);

/* Publish IOAccelDisplayPipeCapabilities on the accelerator node. */
class IOService;
extern "C" void MyIntelDisplayPipePublishCapabilities(IOService *svc);

#endif /* MYINTEL_DISPLAY_PIPE_HPP */
