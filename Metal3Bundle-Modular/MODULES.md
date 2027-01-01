# Metal3Bundle-Modular — MyIntelGPUMTLDriver 6.0.0

Modular re-architecture of the Gen12/RPL-U Metal 3 userspace driver for the
`MyIntelGPU` + `MyIntelAccel` thin-bridge kexts.

**Hard isolation contract:** this tree writes only inside
`Metal3Bundle-Modular/build/`. It never modifies `Metal3Bundle-New/`,
`/Library/GPUBundles/`, `/Library/Extensions/`, EFI/NVRAM, and never kills
WindowServer. The kexts and the live bundle are used **read-only / through
their existing user-client ABI** (the same IOConnect selectors the proven
5.0.471 driver used).

---

## 1. Module layout (every module file < 600 lines)

The 7,557-line 5.0.471 monolith was decomposed by responsibility. The six
modules requested by the mission are marked **★**.

| Module file | Responsibility |
|---|---|
| **★ `src/Core/ProcessGuard.mm`** | `MyIntelCrossProcessGuard` per-UID/proc crash-loop breaker, `screenGroup` / `iconGroup` filters, `myintel_nomtl` + `myintel_ws_disable` kill-switches, in-process circuit breaker, and the crash-proof unknown-selector forwarding net (`forwardInvocation:` / `methodSignatureForSelector:`). Also holds the shared logging/timing/cache primitives. |
| **★ `src/Bridge/AccelClient.mm`** | Userspace bridge to the kexts: IOConnect selector 27 surface map/unmap cache, selector 28 BCS0 telemetry snapshot + completion drain, GEM slab pool types, `clflush` cache maintenance, narrow-fill scratch surface, CPU copy fallback. |
| `src/Bridge/GemAllocator.mm` | Dedicated + slab GEM allocation (`allocateGemLength:...subOffset:`, `allocateDedicatedGemLength:`) against the single GEM user-client connection. |
| `src/Bridge/Rcs3DSubmit.mm` | RCS0 proof batch + the real Gen12 3D batch submission path (`myintelSubmit3DBatchTargetHandle:`), preserved in full. |
| **★ `src/Device/IGAccelDevice.mm`** | `MTLIGAccelDevice` / `MyIntelGPUMTLDevice` capability core: `registryID`, **`maxTextureSize = 16384`**, Metal 3 feature profile / limits / SPI answers, sample-count & family support, queue/resource factory entry points. |
| `src/Device/DeviceLifecycle.mm` | `+createDevice`, `-init`, accelerator-port / opened-connection initializers, `ensureGEMConnection`, limit/dispatch configuration, purge. |
| `src/Device/DeviceInternal.mm` | Device internal category + `MyIntelMTLArchShim`. |
| `src/Device/DeviceFactory.mm` | Concrete `newBuffer*`, `newTexture*` (incl. IOSurface plane), `newLibrary*`, sampler/depth-stencil, pipeline-state factories. |
| `src/Device/MTLIGAccelDevice.mm` | Principal `MTLIGAccelDevice` subclass and its `+load` protocol conformance repair. |
| **★ `src/Surface/TextureBuffer.mm`** | `MyIntelGPUMTLBuffer`: GEM-slab-backed `MTLBuffer`, `gemHandle` / `gemSubOff` / `gpuAddress`, CPU `contents`, clamped `didModifyRange:`, zero-length → page rounding. |
| `src/Surface/Texture.mm` | `MyIntelGPUMTLTexture` core: descriptor/IOSurface init, properties, locked base address, GEM backing resolution. |
| `src/Surface/TexturePixelOps.mm` | `replaceRegion:` / `getBytes:` with exact row-pitch + sentinel-safe bounds, clear and copy pixel math. |
| `src/Surface/IOSurfaceBridge.mm` | Lazy IOSurface.framework symbols, plane base/bytesPerRow/lock, pixel-format byte table (1/2/4/8/16 bpp), f16↔f32. |
| **★ `src/Queue/CommandStack.mm`** | `MyIntelGPUMTLCommandQueue` stack owner + priority/QoS SPI. |
| `src/Queue/CommandBuffer.mm` | `MyIntelGPUMTLCommandBuffer` state, status, encoders, op queue. |
| `src/Queue/CommandBufferCommit.mm` | The commit engine: BCS/CPU op execution, clear/fill/copy, fence wait, shadow verification. |
| `src/Queue/CommandBufferCompletion.mm` | Scheduled/completed handler dispatch, `waitUntilCompleted`, GEM qword readback. |
| `src/Queue/CommandBufferExtras.mm` | Event/drawable presentation helpers. |
| `src/Queue/BlitEncoder.mm` | `MTLBlitCommandEncoder`: `fillBuffer:range:value:`, texture/buffer copies, synchronize. |
| `src/Queue/RenderEncoder.mm` | `MTLRenderCommandEncoder` state capture (viewport/scissor/buffers/textures/samplers/depth-stencil). |
| `src/Queue/RenderDraw3D_p1.mm`, `RenderDraw3D_p2.mm` | The preserved real Gen12 RCS0/3D draw path (`myintelDrawIndices:count:`), split only for the <600-line rule. |
| `src/Queue/RenderEncoderTail.mm` | `drawPrimitives*`, `endEncoding`, fence hooks. |
| `src/Queue/ComputeEncoder.mm` | `MTLComputeCommandEncoder` + threadgroup dispatch / GPGPU batch build. |
| `src/Queue/EncoderBase.mm` | Shared encoder base + fence bookkeeping. |
| `src/Queue/BlitCopyOp.mm` | The `MyIntelGPUMTLBlitCopyOp` value object (handle/subOff/pitch/rect geometry). |
| **★ `src/Shader/MesaPackBridge.mm`** | `MyIntelGPUMTLLibrary` / `MyIntelGPUMTLFunction` and the lazy `myintel_mtlb_parser` + Mesa `gen12_pack` / `isl_format` bridge; lightweight fallback for helper processes. |
| `src/Shader/Function.mm` | `MTLFunction` reflection/constants. |
| `src/Shader/RenderPipelineState.mm`, `ComputePipelineState.mm` | Pipeline state objects, metrics (`threadExecutionWidth=32`, `maxTotalThreadsPerThreadgroup≥256`), optional `xe_compile` block. |
| `src/State/Fence.mm`, `DepthStencilState.mm`, `SamplerState.mm` | Fence, depth/stencil and sampler state objects (non-zero `gpuResourceID`). |

Retained proven runtimes (separate C/ObjC TUs, intentionally kept whole):
`src/myintel_rcs3d.c` (Gen12 packet builder), `src/myintel_mtlb_parser.mm`,
`src/myintel_xgdr_cycle.mm`, `src/wtl_runtime.c`,
`src/myintel_gpgpu_batch.h`, `src/mesa_registry/*`, `src/m3_air/*`.

---

## 2. Composition model (important engineering note)

The Metal SPI class cluster and its ~85 file-private helper functions/globals
share one ABI graph. To decompose the file **without behavior drift**, the
module fragments are composed by a single translation unit,
`src/MyIntelGPUMTLDriver.mm` (the unity composition root), which `#import`s
every fragment in exact dependency order. The Makefile compiles that root plus
the separate C/parser/ring TUs.

This is a deliberate first step: the source tree is now modular and every
module file is < 600 lines, while the binary is byte-for-byte equivalent in
behavior to the proven 5.0.471 gate surface. Promoting fragments to fully
separate TUs later only requires moving the shared helper declarations into a
`Core/DriverInternal.h` and removing the unity `#import` root; no ABI change.

---

## 3. Build

```sh
cd Metal3Bundle-Modular
make            # lean build -> build/MyIntelGPUMTLDriver.bundle (ad-hoc signed)
make linecheck  # enforce <600 lines for every module file
make verify     # build + run Gates A-F
make clean      # remove build/ only
```

The lean Makefile build does **not** statically link LLVM (the optional
`MYINTEL_HAS_XE_COMPILE` AIR backend is off; the proven fallback/parser path is
used). The full static-LLVM build remains available via `./build.sh`
(identical flags to Metal3Bundle-New). Both produce the same bundle path.

> The agent shell may run as root on this machine. Always build/verify as the
> real user: `sudo -u ppbk -H make verify`. Never leave root-owned files in the
> tree (`sudo chown -R ppbk:staff Metal3Bundle-Modular` if needed).

---

## 4. Gates A–F (copied from Metal3Bundle-New/verify.sh, paths re-based)

`./verify.sh` builds fresh harnesses into `build/tests/` and runs them against
the **staged** bundle only (argv[1] / `MYINTEL_STAGED_BUNDLE`); it never loads
or installs into `/Library/GPUBundles`.

- **A** `m3_mtl_abi_audit` — every vendored Metal class satisfies its protocol
  methods or the forwarding contract (0 fatal).
- **B** `bundle_harness` — XGDR cycle, metallib parsing (CoreDisplay/QuartzCore/
  RenderBox/CoreImage), compute/GPGPU batch validation, IOSurface BCS0 clear +
  readback, unaligned stride, CIColorKernel/CIContext contract.
- **C** `m3_renderbox_probe_staged` — 57 G1 device/state/buffer/pipeline
  checks, IOSurface texture, 3 frames render+blit, pixel readback, RBDevice
  class contract, empty unknown-selector log.
- **D** `m3_slab_canary_probe` — GEM slab sub-allocation sharing, selector 26
  range fill isolation, kernel selector 4 readback at `subOff+off`, selector 25
  texture rect copy with neighbor canaries.
- **E** `car_flatten_probe` — CARenderer flatten into an IOSurface target plus
  A8/R8/BGRA8-sRGB/RGBA16Float replaceRegion/getBytes, clear and blit-copy
  sentinel safety.
- **F** `ca_ogl_flatten_probe` — `maxTextureSize≥4096`, BGRA8 + RGhA IOSurface
  texture contract, and the multi-context/multi-thread CARenderer flatten
  stress (the WindowServer slist-assert class) with no SIGABRT.

Success banner:

```
ALL STAGED CLI GATES PASSED (bundle 6.0.0, Gates A-F, isolated in Metal3Bundle-Modular)
```
