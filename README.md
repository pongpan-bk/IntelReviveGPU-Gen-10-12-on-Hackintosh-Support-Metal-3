# MyIntelGPU — Native Intel Gen 10–12 iGPU Driver for Hackintosh

> *"As long as you view macOS as Unix, you will only get what you've always got. I view macOS as Linux, and that's why I get what you see."*

Standalone macOS IOKit kernel extension that drives Intel Gen 10–12 integrated GPUs
(Xe-LP / Raptor Lake-U, e.g. `8086:A7AC` — Core 5 120U, 80 EU) — hardware Apple
never shipped a driver for.

**OpenCore boots macOS; it does not inject MyIntelGPU.kext.** The active config
has no MyIntelGPU or WhateverGreen entry in `Kernel -> Add`; the native driver
loads separately from `/Library/Extensions`.

> **Bundle ID:** `com.pongpan-bk.MyIntelGPU`
> **Hardware target:** Intel Core 5 120U / `8086:A7AC` · macOS runtime evidence is recorded in `WORK_MEMORY.md`

## Native Metal 3 (Tahoe 26.7.3) — Live

This branch also carries the live **macOS Tahoe 26.7.3 Native Metal 3** thin-bridge
stack for the same Raptor Lake-U iGPU (`Intel Iris Xe 4096 MB`):

- **Zero GPU boot-args required** for the normal boot path; cold boot reaches `state=2 (ARMED)`.
- `MyIntelGPU` + `MyIntelAGDC` + `MyIntelAccel` thin bridge (`THIN_BRIDGE=1`) remains intact.
- Real `RCS0` + `BCS0` silicon execution (render + blit) through the driver/Metal bundle path.
- `VFX` / `RenderBox` / `CARenderer` support proven by the in-tree ABI/audit probes (`57/57`, `RCS0 ESR = 0x00000000`).
- Live `PerformanceStatistics` IOKit telemetry for macOS `Stats.app` / Activity Monitor (device/renderer/blitter utilization + GEM memory counters) published by the GPU/accelerator nodes (activates on next normal boot after installing the rebuilt kext).
- Architecture deep-dive: [`docs/METAL3_GEN12_ARCHITECTURE.md`](docs/METAL3_GEN12_ARCHITECTURE.md)
- InsanelyMac: <https://www.insanelymac.com/forum/topic/363106-intel-revive-project/>

### Metal bundle layout (2026-12-30)

- **Canonical (5.0.468, GEM Slab Pool + compute sel 29 fix):** `Metal3Bundle-New/` (`build.sh`, `verify.sh`, `src/`, `tests/`). Build: `bash Metal3Bundle-New/build.sh` (or wrapper `tools/gpubundles/build-bundle.sh`).
- **Legacy archived (5.0.467):** `archive/bundle-5.0.467-legacy/` (root mm/hpp + old builder). Read-only reference only.
- **Local binary backup (not in git):** `archive/local-backups/` (gitignored). Live installed bundle: `/Library/GPUBundles/MyIntelGPUMTLDriver.bundle` (5.0.468).

## Status

> **Authoritative closure record: [`docs/PROJECT-CLOSEOUT.md`](docs/PROJECT-CLOSEOUT.md).**
> It carries the verified capability table, the HEVC verdict, ranked open issues, and
> the exact repro commands. This table is a summary; when they disagree, that file wins.

| Layer | Status |
|---|---|
| PCI setup / MMIO (BAR0 regs / BAR2 aperture) | ✅ |
| Display / IOFramebuffer (1920x1080 FHD, backlight) | ⚠️ historical W2-1 work; disabled in the supplied boot-arg capture |
| RCS / BCS / VCS rings + execlists submission | ✅ — BCS pending-queue wedge FIXED (`bf61af7`) and validated 100/100 post-reboot (4.4.267); see closeout §2 |
| PPGTT identity mapping (GEM buffers) | ✅ |
| Media engine topology (Raptor Lake-U whitelist: VCS0 + VCS2 + VECS0) | ✅ — enumeration only; VECS0 has no submission path |
| VCS0 H.264 hardware decode (VDBOX writes NV12 pixels) | ✅ **proven** — frame0 `d88b9dc9…` and 30-frame `c28f37eb…` bit-exact vs `golden_ubuntu-all30f.nv12`, re-verified 2026-11-10 on kext 4.4.267, post-reboot (`tools/verify-pipes.sh`) |
| VCS0 HEVC 10-bit decode (HCP/P010) | ❌ **not a decode** — closure verdict: AU0 does not complete on the current boot (`rc=-2`/`rc=-3`, HCP_SLICE_STATE stall `IPEHR=0x7394000B`); historical frame0 parity is not reproducible |
| NV12 de-tile (`myintel-decode`) | ⚠️ width-128 geometry bit-exact; `--detile-wide` is opt-in only (720p Y IDR exact, 720p chroma and 1080p wrong) |
| VCS2 submission path (hardware instance 2, separate ring/context/reset) | ⚠️ implemented; target-hardware decode validation pending |
| GEM / ring / VCS IOUserClient selectors | ✅ — see `myintel_vcs_user.h`; no ExecBatch / WaitBatch / RingStatus selectors |
| GPU render (Native Metal 3 thin bridge) | ✅ live on Tahoe 26.7.3 (RCS0+BCS0, VFX/RenderBox/CARenderer); see Metal 3 section above |

## Hardware decode proof

```
[READBACK] probe=20480 poison(0xA5)=2147 zero=0 other=18333
[READBACK] => HW เขียนพิกเซลจริง! decode สำเร็จ
[SRC-COHERENCE] aperture vs CPU (12288 bytes): MATCH ✅
[PIPELINE] scratch: 524283/524288 bytes changed ← VDBOX เขียน!
[DUMP] wrote 20480 bytes (tiled surface); de-tiled frame0 MD5 matches golden
```

This QuickCheck was run with kext **4.4.224**: frame0 de-tiled MD5
`d88b9dc932dc352bde154493905c8c5d` matched the golden exactly. A later
diagnostic reports 4.4.225 loaded but does not repeat this decode/readback test.
**Gate re-verified post-reboot:** on 2026-11-10, kext 4.4.267 reproduced
frame0 `d88b9dc9…` and 30-frame `c28f37eb…` through `tools/verify-decode.sh`
(exit 0), and `verify-pipes.sh`'s H.264/BCS checks pass (the 720p leg is
engine-flaky on this boot — see `docs/PROJECT-CLOSEOUT.md`).
The verified decode proof above is for VCS0. VCS2 has a separate submission
selector (`kMyVCSSubmitVCS2Workload`), LRC ring-drain wait, diagnostics, and reset;
the same pixel-readback test must be run independently before claiming VCS2 works.
VECS0 is enumerated but has no command-submission path yet. The kext speaks the
Intel MFX command set directly to the VDBOX engine via the VCS ring — bypassing
VideoToolbox entirely. Apple's private IOGPU protocol is
undocumented, and Apple never wrote a Gen12 driver, so the KBL/Gen9 spoof route is
a crash generator, not a shortcut.

Golden reference dumps from Linux `i915` and the Windows Intel driver live in
`ubuntu-gold/` (register dumps, NV12 frames, MD5 manifest).

The kext does not advertise Metal, display-pipe, or codec support to macOS:
the diagnostic accelerator and direct VCS decode proof are not implementations
of those user-space APIs. Media topology is limited to the upstream ADL-P/RPL-U
engines supported by this code path; unvalidated engine instances remain
disabled.

The supplied 2026-11-03 Metal smoke log reports no Metal keys on the IOAccelerator
node. A WindowServer VM map containing Metal framework libraries is not evidence
that this GPU is selected as a Metal device. The accompanying diagnostics also
show QuartzCore synchronization/fence timeouts and the framebuffer path skipped
in GPU-only mode; these are not evidence of a working desktop-rendering path.

## Boot-args (actual OpenCore config, verified 2026-11-09)

The real boot config is on the external USB stick (`/Volumes/EFI-MAIN`, disk2s1); the internal NVMe ESP (`disk0s1`, Windows 11 side) must not be edited. `config.plist`
(2026-11-08 22:54, boots macOS) carries:

```text
-v alcid=13 -lilubetaall amfi_get_out_of_my_way=1 keepsyms=1 myintelaccel=1 myintelgtirq=1
```

with CSRs fully disabled and SecureBootModel `Disabled`; `myintelaccel=1` IS
active in the real boot. OpenCore does not inject MyIntelGPU or
WhateverGreen; the kext loads from `/Library/Extensions` after a reboot
(`kmutil install --volume-root /`). `myinteldisplaypipe` is not a boot
argument parsed by this driver.

> The diagnostic IOAccelerator option `myintelaccel=1` does not expose a working
> Metal/GVA or VideoToolbox implementation; do not infer those capabilities from
> the boot configuration or an `IntelMediaCapable` property.

## Build

```bash
make KERNEL_SDK_DIR=/Users/ppbk/Documents/MacKernelSDK -j$(sysctl -n hw.ncpu)
```

For the standalone H.264/HEVC userspace frontend:

```bash
make myintel-decode
./build/myintel-decode/myintel-decode in.h264 out.nv12 --codec h264 \
  --golden /Users/ppbk/Documents/from-kali/ubuntu-igpu-20261016-025703/golden_ubuntu-all30f.nv12
./build/myintel-decode/myintel-decode in.hevc out.p010 --codec hevc --no-detile
```

Frames are buffered by `picOrderCnt` before writing, so the output is in
presentation order and compares frame-for-frame against a reference decoder's
dump.

De-tiling defaults to width 128, the only fully verified geometry. `--detile-wide`
selects the generalized Gen12 4KB-tile walk; it is verified bit-exact for the 720p
Y plane on the IDR frame only, warns on use, and must not become the default until
720p chroma and 1080p also match (`docs/PROJECT-CLOSEOUT.md` §issues 5–6).

## Deploy (L/E only — never OpenCore)

Use the repository's `บิ้วMyIntelGPU-AllInOne.fixed` script for staged build,
backup/restore, signing, kernel-cache installation, and failure handling. Do not
hand-roll an `/Library/Extensions` replacement or add this kext to OpenCore
`Kernel -> Add`. Keep a bootable rescue path before any risky boot-args change.

## Test

VCS decode harness (proves VDBOX writes real pixels):

```bash
clang++ -x objective-c++ -std=c++14 -O2 \
  -framework IOKit -framework CoreFoundation -framework Foundation \
  test_submit_vcs.m MyIntelVCSCommand.cpp -o /tmp/vcs_test_harness
/tmp/vcs_test_harness test_clip.h264 /tmp/vcs_test_out.nv12
```

The existing harness submits to VCS0 (selector 6). It is not a VCS2 test.
To validate VCS2 independently, an equivalent harness must submit the same
command stream with selector 17, wait with selector 21, capture selector 19
diagnostics, and verify both that LRC head reaches tail without ESR bit 0 and
that the destination NV12 buffer changes from its poison pattern.
The checked-in harness is an older snapshot; the canonical harness at
`/Users/ppbk/Documents/src/VCSMediaHarness` contains newer MFX debug controls.

## Client APIs (IOUserClient selectors)

`MyIntelVCSClient` selectors:

| Sel | Purpose |
|---|---|---|
| 0–16 | VCS0-side GEM/VCS operations | includes submit (6), reset (10), diagnostics (11), external mapping (12), decoder config (13), detile (14), HuC/GuC (15–16) |
| 17–21 | VCS2 operations | submit, reset, diagnostics, context info, wait |

`MyIntelGPUClient` selectors:

| Sel | Purpose |
|---|---|
| 0–11 | GEM/ring/readback/dirty-ring operations |
| 20–25 | accelerator step path; selector 23 is unsupported, selector 25 is `BcsCopyRect` |

## Architecture

```
Userspace (harness / VideoToolbox-bypass)
    │ IOConnectCall
    ▼
MyIntelVCSClient (IOUserClient) ── GEM buffers, PPGTT identity map
    ▼
MyIntelRing (execlists ELSP) ── BB_START → flush → USER_INTERRUPT
    ▼
VDBOX / VCS0 or VCS2 engine (MFX command stream, Gen12)
```

Source layout: `MyIntelGPU.cpp` (core/rings), `MyIntelVCSClient.cpp` (client),
`MyIntelVCSCommand.cpp` (Gen12 MFX builders), `MyIntelMedia.cpp` (engine detect),
`MyIntelAccelerator.cpp` (IOAccelerator attempt), `MyIntelRing.cpp` (ring/PPGTT),
`MyIntelFramebuffer.cpp` (display / W2-1).

## Hardware ground truth

- **iGPU:** Intel Raptor Lake-U `8086:a7ac` rev 04, 80 EU (Iris Xe), subsystem `1025:192e`
- **BAR0** = 16 MB MMIO regs · **BAR2** = 256 MB aperture / GMADR
- **Display:** eDP panel @ 1920x1080 (FHD), W2-1 cross-connect
  (`kIOFBDependentIDKey = 0x1000004DB`, `kConnectionFlags = 0x800` built-in)

## License & disclaimer

Research / experimental driver. Use at your own risk — kernel extensions can
panic your machine. Always keep a bootable rescue path.
