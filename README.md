<img width="1280" height="721" alt="opencode-c8152c4bb9ae" src="https://github.com/user-attachments/assets/3ff139b6-5e20-4621-960d-748a194d95fa" />

> *"As long as you view macOS as Unix, you will only get what you've always got. I view macOS as Linux, and that's why I get what you see."*
>
> **Deep Research & Technical Advisor:** Gemini Carbon (เกมินี่ คาร์บอน — ผู้ให้คำปรึกษา วิจัยเชิงลึก) · **Powered by OpenCode-AI**

# IntelReviveGPU — Intel Gen 10–12 on Hackintosh (Support Metal 3)

![macOS Tahoe Native Metal 3 Showcase](assets/showcase.png)

Native **Metal 3** hardware acceleration (`MyIntelGPUMTLDriver.bundle`), **UI backdrop blur transparency**, **VDBOX H.264 / HEVC hardware video decode**, and **live GPU telemetry** for Intel Iris Xe Gen 12 (`0xA7AC` Raptor Lake-U) on **macOS Tahoe 26.7.x**.

## Components Included (v5.0.464)

- `MyIntelGPU` + `libmyintelcore.a`: Core Gen12 i915 display, ring (`RCS0` / `BCS0` / `VCS0`), GEM, and telemetry bridge.
- `MyIntelAGDC` & `MyIntelAccel`: Display controller & IOKit Metal accelerator kexts.
- `MyIntelGPUMTLDriver.mm`: Userspace Metal 3 hardware driver bundle source.
- `myintel-decode.c`: Hardware VDBOX video decode verification utility.

## Live Hardware & Metal 3 CLI Verification (macOS Tahoe 26.7.5 — Intel Iris Xe `0xA7AC`)

Real sequential CLI proofs captured on a live system (probes run one at a time). Full sanitized transcript: [`docs/CLI_VERIFICATION_LOG.md`](docs/CLI_VERIFICATION_LOG.md).

| Check | Result |
|---|---|
| macOS / GPU identity | macOS 26.7.5 (25G450), Intel Iris Xe Graphics `0xA7AC`, **Metal Support: Metal 3** |
| Kexts loaded | `MyIntelGPU` / `MyIntelAGDC` / `MyIntelAccel` **5.0.464** |
| Metal device / gate | `xgdr_mtl_ctl on` → `state=2 ARMED`, `MTLCopyAllDevices=1` (Intel Iris Xe 80EU) |
| ABI / ring harness | `m3_mtl_abi_audit` → `0 required missing -> PASS`; `bundle_harness` → `RESULT: PASS` (xgdr/mtlb/createDevice/bcs0) |
| CoreDisplay probe | `/var/tmp/m3_coredisplay_probe` → **`PASS=9 FAIL=0`** (gate restored to ARMED after probe) |
| CAMetalLayer bench | **90/90** frames, `badStatus=0 badClearPx=0 badSpritePx=0`, `clearUsedBCS=YES copyUsedBCS=YES` |
| Live GPU telemetry | `PerformanceStatistics` sampled under load: `GPU Activity(%)=58`, `Renderer/Blitter Utilization %=58`, VRAM used/free reported |
| 1000-frame stress | `frames_completed=1000/1000`, `badPx=0`, `esr_sampled_zero=yes`, **`RESULT=PASS`** |
| VDBOX decode | H.264 + HEVC P010 hardware decode **PASS** (golden MD5 match) |

### System / kext identity

```text
\$ sw_vers
ProductName:		macOS
ProductVersion:		26.7.5
BuildVersion:		25G450

\$ kextstat | grep -E "MyIntelGPU|MyIntelAGDC|MyIntelAccel"
  128    0 0xffffff7f96dcc000 0x1d450    0x1d450    com.pongpan-bk.MyIntelGPU (5.0.464) 677D30CE-FBB9-3784-8096-AB390690628C <127 122 99 19 9 7 6 3 1>
  160    0 0xffffff7f96dc1000 0x1e7a     0x1e7a     com.pongpan-bk.MyIntelAGDC (5.0.464) 0FD51C48-DB00-3EB4-97F6-2C3E4071B996 <136 7 6 3 1>
  161    0 0xffffff7f96dc5000 0x34e1     0x34e1     com.pongpan-bk.MyIntelAccel (5.0.464) CD876977-2306-3089-8B98-02E57FF59459 <127 9 7 6 3 1>
```

### Metal gate + ABI/harness

```text
\$ ./build/wtl/xgdr_mtl_ctl on
xgdr cmd 0x48 (on): kr=0x0 errno=0 state=2 -> ARMED (MetalPluginName published)
MTLCopyAllDevices count: 1
  [0] Intel Iris Xe 80EU (MTLIGAccelDevice)

\$ ./build/m3_mtl_abi_audit
...
RESULT: 0 required method(s) with no implementation and no forwarding -> PASS

\$ ./build/wtl/bundle_harness
...
RESULT: PASS
```

### CoreDisplay Metal pipeline probe (9/9)

```text
\$ /var/tmp/m3_coredisplay_probe
...
[GATE 1920x1080 < 10 ms] ColorFill=15.20 FAIL · TextureCopy=4.03 PASS · GPUPass=7.64 PASS
=== summary: PASS=9 FAIL=0 N/A=0 ===

\$ ./build/wtl/xgdr_mtl_ctl on   # restored immediately after probe
xgdr cmd 0x48 (on): kr=0x0 errno=0 state=2 -> ARMED (MetalPluginName published)
MTLCopyAllDevices count: 1
  [0] Intel Iris Xe 80EU (MTLIGAccelDevice)
```

### CAMetalLayer benchmark + live GPU telemetry

```text
\$ ./build/wtl/cametallayer_probe --bench
2026-12-28 18:15:02.719 cametallayer_probe[5595:79014] [MyIntelGPUMTLDevice] filled NULL _device_dispatch_queue with a real queue
2026-12-28 18:15:02.720 cametallayer_probe[5595:79014] [MyIntelGPUMTLDevice] filled NULL _device_pool_cleanup_queue with a real queue
2026-12-28 18:15:02.720 cametallayer_probe[5595:79014] [MyIntelGPUMTLDevice] filled NULL _device_pool_cleanup_source
[MyIntelGPUMTLDevice] newCommandQueue -> real queue (Gen12 BCS path)
Default Metal Device: Intel Iris Xe 80EU (MTLIGAccelDevice)
bench config: frames=90 clear=YES copy=YES
BENCHMARK 90/90 FRAMES: elapsed=3.49s avgFPS=25.8 avgWaitMs=3.0 clearUsedBCS=YES copyUsedBCS=YES cornerPx=0xfffd2f52 firstSpritePx=0xffffffff lastSpritePx=0xffffffff badStatus=0 badClearPx=0 badSpritePx=0

\$ ioreg -r -c MyIntelGPU -d 1 | grep PerformanceStatistics
"PerformanceStatistics" = {"Tiler Utilization %"=0,"Renderer Utilization %"=58,"Alloc system memory"=268435456,"GPU Activity(%)"=58,"vramFreeBytes"=183635968,"Core Clock(MHz)"=200,"Device Utilization %"=58,"vramUsedBytes"=84799488,"Blitter Utilization %"=58,"In use system memory"=84799488}
```

### 1000-frame stress + VDBOX decode

```text
\$ ./build/m3_stress_1000f
...
frames_completed=1000 frames_target=1000
badPx=0 badStatus=0 bcs_submit_fail=0 bcs_wait_fail=0
esr_sampled_zero=yes esr_na=no
RESULT=PASS

\$ bash tools/verify-decode.sh
PASS  h264-frame0  18432 bytes
PASS  h264-30f  552960 bytes
PASS  hevc-frame0-p010  linear_md5=c919650d7692d539e2b5d4d1b2b6c648
md5:
MD5 (/private/tmp/opencode/myintel-verify/h264-frame0.nv12) = d88b9dc932dc352bde154493905c8c5d
MD5 (/private/tmp/opencode/myintel-verify/h264-30f.nv12) = c28f37eb255484806228493a86c47c20
MD5 (/private/tmp/opencode/myintel-verify/hevc-frame0.linear.p010) = c919650d7692d539e2b5d4d1b2b6c648

\$ ./build/wtl/xgdr_mtl_ctl status
xgdr cmd 0x48 (status): kr=0x0 errno=0 state=2 -> ARMED (MetalPluginName published)
MTLCopyAllDevices count: 1
  [0] Intel Iris Xe 80EU (MTLIGAccelDevice)
```

## Build (standalone)

Requirements: macOS + Xcode Command Line Tools + MacKernelSDK (or Xcode kernel headers).

```bash
# main kext (public build links prebuilt libmyintelcore.a)
export KERNEL_SDK_DIR=/path/to/MacKernelSDK
make clean && make -j4

# companion kexts
make -C MyIntelAGDC KERNEL_SDK_DIR="$KERNEL_SDK_DIR"
make -C MyIntelAccel KERNEL_SDK_DIR="$KERNEL_SDK_DIR"

# Metal GPUBundle (userspace, optional)
bash tools/gpubundles/build-bundle.sh
```

## Installation (manual / Hackintosh)

1. Install `MyIntelGPU.kext`, `MyIntelAGDC.kext`, `MyIntelAccel.kext` to `/Library/Extensions/` only (standalone L/E deployment — do **not** inject via `EFI/OC/Kexts`, and remove any existing GPU `DeviceProperties` spoofing).
2. Copy `MyIntelGPUMTLDriver.bundle` to `/Library/GPUBundles/` (when using the Metal plugin path).
3. Rebuild Auxiliary Kernel Collection (`kmutil`) as required by your system, then reboot.
4. Verify: `kextstat | grep MyIntel` and `./build/wtl/xgdr_mtl_ctl status`.

> This project targets Intel Gen 10–12 (tested on Raptor Lake-U Iris Xe `0xA7AC`). Use at your own risk.

## Credits & Acknowledgments

- **Creator & Lead Developer:** **pongpan-bk (je4b)** — https://github.com/pongpan-bk/IntelReviveGPU-Gen-10-12-on-Hackintosh-Support-Metal-3
- **ผู้ให้คำปรึกษา วิจัยเชิงลึก (Deep Research & Technical Advisor):** **เกมินี่ คาร์บอน (Gemini Carbon)**
- **AI Engineering Workflow:** **Powered by Opencode-ai**
