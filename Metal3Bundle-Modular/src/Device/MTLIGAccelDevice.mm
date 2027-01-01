// ============================================================================
// Device/MTLIGAccelDevice.mm  --  MyIntelGPUMTLDriver 6.0.0 modular composition
// Part of the proven Gen12/Metal3 ABI core. Textually composed by
// src/MyIntelGPUMTLDriver.mm (unity composition root); shared file-private
// ABI helpers/state live in Core/ProcessGuard.mm and Bridge/AccelClient.mm.
//
// ============================================================================

extern "C" void MyIntelInstallWSRenderLockIfNeeded(void);

@implementation MTLIGAccelDevice
+ (void)load {
    MyIntelInstallWSRenderLockIfNeeded();

    Protocol *mtlDeviceProto = objc_getProtocol("MTLDevice");
    Protocol *mtlDeviceSPIProto = objc_getProtocol("MTLDeviceSPI");
    if (mtlDeviceProto && !class_conformsToProtocol(self, mtlDeviceProto)) {
        class_addProtocol(self, mtlDeviceProto);
    }
    if (mtlDeviceSPIProto && !class_conformsToProtocol(self, mtlDeviceSPIProto)) {
        class_addProtocol(self, mtlDeviceSPIProto);
    }
}
@end




extern "C" __attribute__((visibility("default")))
int MyIntelGPUMTLRunRCS0StoreSmoke(uint64_t expectTag)
{
    io_service_t svc = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("MyIntelGPU"));
    io_connect_t conn = IO_OBJECT_NULL;
    if (svc) { IOServiceOpen(svc, mach_task_self(), 0, &conn); IOObjectRelease(svc); }
    if (!conn) { fprintf(stderr, "[RCS0StoreSmoke] no service\n"); return 1; }
    uint64_t in2[2] = {4096, 0}; uint64_t out2[2] = {0,0}; uint32_t oc=2;
    kern_return_t kr = IOConnectCallScalarMethod(conn, 0 /* AllocGEM */, in2, 2, out2, &oc);
    uint64_t handle = (kr == KERN_SUCCESS && oc >= 1) ? out2[0] : 0;
    if (!handle) { IOServiceClose(conn); fprintf(stderr, "[RCS0StoreSmoke] alloc failed kr=0x%x\n", kr); return 1; }
    uint64_t sIn[3] = { handle, 0 /* kMyIntelTaskTypeWriteMagic */, expectTag };
    uint64_t sOut[1] = {0}; uint32_t sOc = 1;
    kr = IOConnectCallScalarMethod(conn, 3 /* SubmitR */, sIn, 3, sOut, &sOc);
    uint64_t rIn[2] = { handle, 0x100 }; uint64_t rOut[1] = {0}; uint32_t rOc = 1;
    IOConnectCallScalarMethod(conn, 4 /* ReadGEM */, rIn, 2, rOut, &rOc);
    uint64_t got = rOut[0];
    fprintf(stderr, "[RCS0StoreSmoke] submitR kr=0x%x queued=%llu got=0x%016llx expect=0x%016llx\n",
            kr, sOc ? (unsigned long long)sOut[0] : 0ull,
            (unsigned long long)got, (unsigned long long)expectTag);
    IOServiceClose(conn);
    return (got == expectTag) ? 0 : 1;
}
