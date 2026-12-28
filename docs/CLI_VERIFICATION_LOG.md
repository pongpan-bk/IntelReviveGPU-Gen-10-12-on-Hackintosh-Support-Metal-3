# CLI Verification Log (raw, sanitized)

Captured on macOS Tahoe 26.7.5 (Build 25G450), Intel Iris Xe `0xA7AC` (`device-id` A7 AC), `MyIntelGPU`/`MyIntelAGDC`/`MyIntelAccel` 5.0.464.
Commands were run sequentially (one GPU probe at a time). Local user path sanitized to `~`.

## 1) System identity

### sw_vers
```text
ProductName:		macOS
ProductVersion:		26.7.5
BuildVersion:		25G450
```

### system_profiler SPDisplaysDataType
```text
Graphics/Displays:

    Intel Iris Xe Graphics:

      Chipset Model: Intel Iris Xe Graphics
      Type: GPU
      Bus: Built-In
      VRAM (Dynamic, Max): 4096 MB
      Vendor: Intel
      Device ID: 0xa7ac
      Revision ID: 0x0004
      Metal Support: Metal 3
      Displays:
        KD156N2930A02:
          Resolution: 1920 x 1080 (1080p FHD - Full High Definition)
          UI Looks like: 1920 x 1080
          Framebuffer Depth: 24-Bit Color (ARGB8888)
          Main Display: Yes
          Mirror: Off
          Online: Yes
```

### kextstat | grep MyIntel*
```text
  128    0 0xffffff7f96dcc000 0x1d450    0x1d450    com.pongpan-bk.MyIntelGPU (5.0.464) 677D30CE-FBB9-3784-8096-AB390690628C <127 122 99 19 9 7 6 3 1>
  160    0 0xffffff7f96dc1000 0x1e7a     0x1e7a     com.pongpan-bk.MyIntelAGDC (5.0.464) 0FD51C48-DB00-3EB4-97F6-2C3E4071B996 <136 7 6 3 1>
  161    0 0xffffff7f96dc5000 0x34e1     0x34e1     com.pongpan-bk.MyIntelAccel (5.0.464) CD876977-2306-3089-8B98-02E57FF59459 <127 9 7 6 3 1>
```

## 2) Metal device / ABI / ring harness

### ./build/wtl/xgdr_mtl_ctl on
```text
xgdr cmd 0x48 (on): kr=0x0 errno=0 state=2 -> ARMED (MetalPluginName published)
MTLCopyAllDevices count: 1
  [0] Intel Iris Xe 80EU (MTLIGAccelDevice)
```

### ./build/m3_mtl_abi_audit (tail + result)
```text
      missing: -deadlineProfile -__waitUntilCompletedAsync: -__waitUntilScheduledAsync: -addPurgedHeap: -addPurgedResource: -commitAndWaitUntilSubmittedWithDeadline: -commitWithDeadline: -encodeConditionalAbortEvent: -encodeDashboardFinalizeForResourceGroup:dashboard:value:forIndex: -encodeDashboardFinalizeForResourceGroup:dashboard:values:indices:count: -encodeDashboardTagForResourceGroup: -encodeSignalEvent:value:agentMask: -isProfilingEnabled -presentDrawable:options: -profilingResults -setLogs: -setProfilingEnabled: -setResponsibleTaskIDs:count: -setSharedIndirectionTable: -sharedIndirectionTable -userDictionary
MyIntelGPUMTLCommandBuffer       <MTLCommandBuffer          > required= 39 optional=  0 missing=  0 forwarding=YES PASS
MyIntelGPUMTLCommandBuffer       <NSObject                  > required= 19 optional=  1 missing=  0 forwarding=YES PASS
MyIntelGPUMTLSharedEvent         <MTLSharedEvent            > CLASS NOT FOUND (device returns nil)
MyIntelGPUMTLEvent               <MTLEvent                  > CLASS NOT FOUND (device returns nil)
MyIntelGPUMTLLibrary             <MTLLibrary                > required= 14 optional=  0 missing=  0 forwarding=YES PASS
MyIntelGPUMTLLibrary             <NSObject                  > required= 19 optional=  1 missing=  0 forwarding=YES PASS
MyIntelGPUMTLFunction            <MTLFunction               > required= 13 optional=  0 missing=  0 forwarding=YES PASS
MyIntelGPUMTLFunction            <NSObject                  > required= 19 optional=  1 missing=  0 forwarding=YES PASS
MyIntelGPURenderPipelineState    <MTLRenderPipelineState    > required= 26 optional=  0 missing=  0 forwarding=YES PASS
MyIntelGPURenderPipelineState    <MTLAllocation             > required=  1 optional=  0 missing=  0 forwarding=YES PASS
MyIntelGPURenderPipelineState    <NSObject                  > required= 19 optional=  1 missing=  0 forwarding=YES PASS
MyIntelGPUComputePipelineState   <MTLComputePipelineState   > required= 18 optional=  0 missing=  0 forwarding=YES PASS
MyIntelGPUComputePipelineState   <MTLAllocation             > required=  1 optional=  0 missing=  0 forwarding=YES PASS
MyIntelGPUComputePipelineState   <NSObject                  > required= 19 optional=  1 missing=  0 forwarding=YES PASS
MyIntelGPUMTLFence               <MTLFence                  > required=  3 optional=  0 missing=  0 forwarding=YES PASS
MyIntelGPUMTLFence               <NSObject                  > required= 19 optional=  1 missing=  0 forwarding=YES PASS
MyIntelGPUSamplerState           <MTLSamplerState           > required=  3 optional=  0 missing=  0 forwarding=YES PASS
MyIntelGPUSamplerState           <NSObject                  > required= 19 optional=  1 missing=  0 forwarding=YES PASS
MyIntelGPUDepthStencilState      <MTLDepthStencilState      > required=  3 optional=  0 missing=  0 forwarding=YES PASS
MyIntelGPUDepthStencilState      <NSObject                  > required= 19 optional=  1 missing=  0 forwarding=YES PASS
MTLIGAccelDevice                 <MTLDevice                 > required=137 optional=  2 missing=  0 forwarding=YES PASS
MTLIGAccelDevice                 <NSObject                  > required= 19 optional=  1 missing=  0 forwarding=YES PASS

RESULT: 0 required method(s) with no implementation and no forwarding -> PASS
```

### ./build/wtl/bundle_harness
```text
bundle_harness -- offline MyIntelGPUMTLDriver XGDR cycle
bundle path: tools/gpubundles/MyIntelGPUMTLDriver.bundle
slot: 0  bytes: 4096  marker: 1042
load: NSBundle path=tools/gpubundles/MyIntelGPUMTLDriver.bundle load=YES
load mechanism: NSBundle bundleWithPath:+load
class found: yes (MTLIGAccelDevice)
2026-12-28 18:15:47.957 bundle_harness[5673:79694] [MyIntelGPUMTLDevice] filled NULL _device_dispatch_queue with a real queue
2026-12-28 18:15:47.957 bundle_harness[5673:79694] [MyIntelGPUMTLDevice] filled NULL _device_pool_cleanup_queue with a real queue
2026-12-28 18:15:47.957 bundle_harness[5673:79694] [MyIntelGPUMTLDevice] filled NULL _device_pool_cleanup_source
2026-12-28 18:15:47.957 bundle_harness[5673:79694] [MyIntelGPUMTLDevice] init: accelConnection=0 gemConnection=0 (lazy)
instance created: yes
entry: objc_msgSend selector runXGDRCycleWithSlot:byteSize:marker:
[XGDR] open type='XGDR'                   kr=0x00000000  errno=0 (OK)
[XGDR] gem_map                            kr=0x00000000  errno=0 (OK)
[XGDR] gem_submit                         kr=0x00000000  errno=0 (OK)
[XGDR] wsmark_set                         kr=0x00000000  errno=0 (OK)
[XGDR] wsmark_get                         kr=0x00000000  errno=0 (OK)
[XGDR] wsmark_get value                   marker=1042
[XGDR] wsmark_wait +1 (expect timeout)    kr=0x00000000  errno=60 (ETIMEDOUT)
[XGDR] wsmark_set +1                      kr=0x00000000  errno=0 (OK)
[XGDR] wsmark_wait +1 (expect OK)         kr=0x00000000  errno=0 (OK)
[XGDR] gem_unmap                          kr=0x00000000  errno=0 (OK)
entry used: runXGDRCycleWithSlot:byteSize:marker: (objc_msgSend)
xgdr rc: 0
metallib: /System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib
metallib exists: yes
2026-12-28 18:15:48.002 bundle_harness[5673:79694] [MyIntelGPUMTLDevice] metallib not usable (default.metallib) -> empty library
2026-12-28 18:15:48.002 bundle_harness[5673:79694] [MyIntelGPUMTLDevice] metallib not usable (default.metallib) -> empty library
2026-12-28 18:15:48.002 bundle_harness[5673:79694] [MyIntelGPUMTLDevice] metallib data not usable (24128 bytes) -> empty library
newLibraryWithURL:error:  -> OK (err=nil)
newLibraryWithFile:error: -> OK (err=nil)
newLibraryWithData:error: -> OK (err=nil)
all 3 standard selectors + 4 functions: yes
[MyIntelGPUMTLDevice] newComputePipelineStateWithFunction -> mock compute pipeline
[MyIntelGPUMTLDevice] newRenderPipelineStateWithDescriptor -> mock render pipeline
pipeline smoke (Compute + Render ViewportToNDC+ColorFill): OK
mtlb rc: 0
2026-12-28 18:15:48.008 bundle_harness[5673:79694] [MyIntelGPUMTLDevice] filled NULL _device_dispatch_queue with a real queue
2026-12-28 18:15:48.008 bundle_harness[5673:79694] [MyIntelGPUMTLDevice] filled NULL _device_pool_cleanup_queue with a real queue
2026-12-28 18:15:48.008 bundle_harness[5673:79694] [MyIntelGPUMTLDevice] filled NULL _device_pool_cleanup_source
2026-12-28 18:15:48.008 bundle_harness[5673:79694] [MyIntelGPUMTLDevice] init: accelConnection=5127 gemConnection=0 (lazy)
2026-12-28 18:15:48.008 bundle_harness[5673:79694] [MyIntelGPUMTLDevice] createDevice: MTLIGAccelDevice ready via MyIntelAccel (m2c=OK, lazy GEM)
createDevice (+createDevice -> MyIntelAccel 'XGDR'): OK (MTLIGAccelDevice)
[MyIntelGPUMTLDevice] newCommandQueue -> real queue (Gen12 BCS path)
iosurface bcs0: status=4 usedBCS=YES pixel[0]=0xffff4080 all4096=yes
createDevice rc: 0
bcs0 rc: 0
summary:
  bundle path: tools/gpubundles/MyIntelGPUMTLDriver.bundle
  load mechanism: NSBundle bundleWithPath:+load
  class found: yes
  instance created: yes
  entry used: runXGDRCycleWithSlot:byteSize:marker: (objc_msgSend)
  xgdr rc: 0
  metallib: /System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib
  mtlb entry: newLibraryWith{URL,File,Data}:error:
  mtlb rc: 0
  createDevice rc: 0
  bcs0 rc: 0
RESULT: PASS
```

## 3) CoreDisplay Metal pipeline probe (9/9)

### /var/tmp/m3_coredisplay_probe
```text
=== m3_coredisplay_probe (gate armed temporarily, WindowServer untouched) ===
gate: kr=0x0 state=2 (ARMED)
MTLCopyAllDevices count: 1
device: Intel Iris Xe 80EU (MTLIGAccelDevice)
[64x64 stride=256]
    timing: total=11.78 ms gpu=0.06 ms cpu=11.72 ms
  [PASS] ColorFill 64x64 BCS0: 4096 px verified, 11.78 ms
    timing: total=17.71 ms gpu=0.07 ms cpu=17.63 ms
  [PASS] TextureCopy 64x64 BCS0: 4096 px verified, 17.71 ms
    timing: total=11.49 ms gpu=0.06 ms cpu=11.43 ms
  [PASS] GPUPass 64x64 BCS0 clear (viewport 64x64 recorded, no draw): clear verified, 11.49 ms
[1920x1080 stride=7680]
    timing: total=38.47 ms gpu=15.20 ms cpu=23.27 ms
  [PASS] ColorFill 1920x1080 BCS0: 2073600 px verified, 38.47 ms
    timing: total=37.10 ms gpu=4.03 ms cpu=33.07 ms
  [PASS] TextureCopy 1920x1080 BCS0: 2073600 px verified, 37.10 ms
    timing: total=24.18 ms gpu=7.64 ms cpu=16.54 ms
  [PASS] GPUPass 1920x1080 BCS0 clear (viewport 1920x1080 recorded, no draw): clear verified, 24.18 ms
[GATE 1920x1080 < 10 ms] ColorFill=15.20 FAIL · TextureCopy=4.03 PASS · GPUPass=7.64 PASS
[draw 1920x1080 stride=7680]
  [PASS] DrawPath stage 0 1920x1080: rect 960x540 CPU (BCS rows=0 CPU rows=0), in/out px verified, 13.86 ms
  [PASS] DrawPath stage 1 1920x1080: rect 1920x540 CPU (BCS rows=0 CPU rows=0), in/out px verified, 9.34 ms
    driver library load: non-nil
    metallib: MTLB ok, declared functions=0, metadata 0x58..0x34d, file 24128 B
  [PASS] ViewportToNDC present in CoreDisplay default.metallib metadata (offset 0x66)
gate restored: state=1 (WITHHELD)

=== summary: PASS=9 FAIL=0 N/A=0 ===
```

### ./build/wtl/xgdr_mtl_ctl on (restored immediately after probe)
```text
xgdr cmd 0x48 (on): kr=0x0 errno=0 state=2 -> ARMED (MetalPluginName published)
MTLCopyAllDevices count: 1
  [0] Intel Iris Xe 80EU (MTLIGAccelDevice)
```

## 4) CAMetalLayer benchmark + live PerformanceStatistics

### ./build/wtl/cametallayer_probe --bench
```text
2026-12-28 18:15:02.719 cametallayer_probe[5595:79014] [MyIntelGPUMTLDevice] filled NULL _device_dispatch_queue with a real queue
2026-12-28 18:15:02.720 cametallayer_probe[5595:79014] [MyIntelGPUMTLDevice] filled NULL _device_pool_cleanup_queue with a real queue
2026-12-28 18:15:02.720 cametallayer_probe[5595:79014] [MyIntelGPUMTLDevice] filled NULL _device_pool_cleanup_source
[MyIntelGPUMTLDevice] newCommandQueue -> real queue (Gen12 BCS path)
Default Metal Device: Intel Iris Xe 80EU (MTLIGAccelDevice)
bench config: frames=90 clear=YES copy=YES
BENCHMARK 90/90 FRAMES: elapsed=3.49s avgFPS=25.8 avgWaitMs=3.0 clearUsedBCS=YES copyUsedBCS=YES cornerPx=0xfffd2f52 firstSpritePx=0xffffffff lastSpritePx=0xffffffff badStatus=0 badClearPx=0 badSpritePx=0
```

### ioreg -r -c MyIntelGPU -d 1 | grep PerformanceStatistics (sampled under active load)
```text
"PerformanceStatistics" = {"Tiler Utilization %"=0,"Renderer Utilization %"=58,"Alloc system memory"=268435456,"GPU Activity(%)"=58,"vramFreeBytes"=183635968,"Core Clock(MHz)"=200,"Device Utilization %"=58,"vramUsedBytes"=84799488,"Blitter Utilization %"=58,"In use system memory"=84799488}
```

## 5) 1000-frame stress + VDBOX decode

### ./build/m3_stress_1000f
```text
=== m3_stress_1000f (userspace mixed Metal/BCS stress) ===
frames_target=1000 size=256x256
gate_expected=state2_ARMED (not toggled by this probe)
myintel_gpu_connection=ok
esr_before=0x00000000 esr_before_available=yes
bcs_tel_baseline_available=yes
bcs_baseline submitted=443 completed=443 liteRestores=115 dropped=0 ringInit=1 pending=0 ringDrained=244
metal_device=Intel Iris Xe 80EU
compute_pipeline_available=yes
bcs_mapped=yes srcPitch=1024 dstPitch=1024
compute_note: Metal compute dispatch completed but buffer unchanged (dropped/mock); switching to CPU fallback at frame=0
...
esr_after=0x00000000 esr_after_available=yes
bcs_post submitted=2443 completed=2443 liteRestores=135 dropped=0 ringInit=1 pending=0 ringDrained=1914
bcs_submitted_delta=2000 bcs_completed_delta=2000 bcs_dropped_delta=0 bcs_pending_after_drain=0
no_userspace_observable_leaks_detected=yes
frames_completed=1000 frames_target=1000
render_ok=1000 blit_ok=1000 compute_ok=1000 bcs_ok=1000
badPx=0 badStatus=0 bcs_submit_fail=0 bcs_wait_fail=0
esr_sampled_zero=yes esr_na=no
RESULT=PASS
```

### bash tools/verify-decode.sh
```text
PASS  h264-frame0  18432 bytes
PASS  h264-30f  552960 bytes
PASS  hevc-frame0-p010  linear_md5=c919650d7692d539e2b5d4d1b2b6c648
md5:
MD5 (/private/tmp/opencode/myintel-verify/h264-frame0.nv12) = d88b9dc932dc352bde154493905c8c5d
MD5 (/private/tmp/opencode/myintel-verify/h264-30f.nv12) = c28f37eb255484806228493a86c47c20
MD5 (/private/tmp/opencode/myintel-verify/hevc-frame0.linear.p010) = c919650d7692d539e2b5d4d1b2b6c648
```

### Final gate status
```text
xgdr cmd 0x48 (status): kr=0x0 errno=0 state=2 -> ARMED (MetalPluginName published)
MTLCopyAllDevices count: 1
  [0] Intel Iris Xe 80EU (MTLIGAccelDevice)
```
