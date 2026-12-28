# IntelReviveGPU — Intel Gen 10–12 on Hackintosh (Support Metal 3)

![macOS Tahoe Native Metal 3 Showcase](assets/showcase.png)

Native **Metal 3** hardware acceleration (`MyIntelGPUMTLDriver.bundle`), **UI backdrop blur transparency**, **VDBOX H.264 / HEVC hardware video decode**, and **live GPU telemetry** for Intel Iris Xe Gen 12 (`0xA7AC` Raptor Lake-U) on **macOS Tahoe 26.7.3**.

## Components Included (v5.0.464)
- `MyIntelGPU` + `libmyintelcore.a`: Core Gen12 i915 display, ring (`RCS0` / `BCS0` / `VCS0`), GEM, and telemetry bridge.
- `MyIntelAGDC` & `MyIntelAccel`: Display controller & IOKit Metal accelerator kexts.
- `MyIntelGPUMTLDriver.mm`: Userspace Metal 3 hardware driver bundle source.
- `myintel-decode.c`: Hardware VDBOX video decode verification utility.
