# Metal3Bundle-New — ซอร์สและ Build ใหม่แยกอิสระของ MyIntelGPUMTLDriver.bundle

สร้างตามคำสั่งของ Je4B:
- รวบรวม/อ้างอิงจาก **`/Users/ppbk/Documents/untitled folder`** และ **`/Users/ppbk/Documents/คลังข้อมูล`** (รายละเอียดดู `reference/i915-gen12-refs.md`)
- วางซอร์สแยกใหม่ไว้ภายในโปรเจกต์หลักที่โฟลเดอร์นี้ (`Metal3Bundle-New/`) **โดยไม่ทับของเดิม**
  - ไม่แตะ `MyIntelGPUMTLDriver.mm` / `tools/` / `Makefile` / `tools/gpubundles/MyIntelGPUMTLDriver.bundle` เดิม
  - ไม่แตะ `/Library/GPUBundles/MyIntelGPUMTLDriver.bundle` ที่กำลังใช้งานอยู่
  - ไม่แตะ kext, AuxKC, EFI, NVRAM, NVMe, `WindowServer` และไม่รัน `make` เปล่า

## โครงสร้าง

```
Metal3Bundle-New/
├── Info.plist                 # BNDL, principal class MTLIGAccelDevice, version 5.0.469
├── build.sh                   # สร้าง build/MyIntelGPUMTLDriver.bundle (drop root -> ppbk อัตโนมัติ)
├── verify.sh                  # คอมไพล์ harness ใหม่ใน build/tests/ แล้วทดสอบกับ staged bundle เท่านั้น
├── src/                       # ซอร์ส driver ที่ self-contained (รวม myintel_gpgpu_batch.h, m3_air/, mesa_registry/)
├── resources/mtlb/            # AIR bitcode จาก คลังข้อมูล/10-ACTIVE-SUPPORT/mtlb -> แพ็กลง Contents/Resources/mtlb
├── reference/                 # genxml จาก Mesa (gen12.xml + gen_pack_header.py), snapshots จาก untitled folder, เอกสารอ้างอิง
└── tests/                     # bundle_harness.mm, m3_mtl_abi_audit.mm, m3_renderbox_probe_staged.mm, m3_slab_canary_probe.mm
```

## วิธี Build และ Verify (ทำซ้ำได้ทุกครั้ง ไม่แตะของเดิม)

```sh
cd "/Users/ppbk/Documents/GitHub/IntelReviveGPU-Gen-10-12-on-Hackintosh/Metal3Bundle-New"
bash build.sh
bash verify.sh
```

ผลลัพธ์อยู่ที่:
- Bundle ใหม่: `Metal3Bundle-New/build/MyIntelGPUMTLDriver.bundle`
- Binary: `Metal3Bundle-New/build/MyIntelGPUMTLDriver.bundle/Contents/MacOS/MyIntelGPUMTLDriver`
- ผลทดสอบ & logs: `Metal3Bundle-New/build/tests/*.log`

## Kill-switches (คงไว้ครบใน driver)

1. `/Users/Shared/myintel_nomtl` — global Metal kill-switch (priority สูงสุด)
2. `/var/tmp/myintel_ws_disable` — ปิดเฉพาะ screen group โดยไม่ต้อง reboot
3. `/var/tmp/myintel_guard_<uid>_<procname>` — crash-loop guard
4. `xgdr_mtl_ctl on|off|status` — runtime `MetalPluginName` gate (สคริปต์ในโฟลเดอร์นี้ไม่เปลี่ยนสถานะ gate นี้)

## การติดตั้ง (ทำเฉพาะเมื่อ Je4B สั่งชัดเจนเท่านั้น)

ปัจจุบันตัวใหม่ถูก build และพิสูจน์แบบ staged เท่านั้น ไม่ได้เขียนทับ `/Library/GPUBundles` เพราะเป็น bundle ที่ live WindowServer กำลัง map อยู่ หากต้องการติดตั้งทีหลังต้องสำรองของเดิมก่อน แล้วคัดลอกแบบ atomic ด้วย `root:wheel` และ `codesign --force --deep --sign -` ทั้งโฟลเดอร์ `.bundle` (ห้าม kill `WindowServer` หรือ `reboot` โดยไม่ได้รับอนุญาต)

## การแก้จุดคลาดเคลื่อนฝั่ง Userspace (2026-12-30 รอบ 2 — ไม่แตะ kernel เด็ดขาด)

แก้เฉพาะใน `Metal3Bundle-New/src/MyIntelGPUMTLDriver.mm` และ `.hpp` เท่านั้น จากผลตรวจ ABI เทียบ kernel `5.0.467` (Read-Only):

1. **Compute `dispatchThreadgroups` เปิด connection ผิดตอน `sel 29` (SubmitRawBatch):**
   - เดิม: `batchHandle`/`stateHandle` จองบน `dev->_connection` แต่ตอน submit เปิด `IOServiceOpen` connection ใหม่ที่ `fBufferCount == 0` -> kernel `case 29` pointer-compare handle กับ `fBuffers` ของ connection ผู้เรียกไม่เจอ แล้วคืน `kIOReturnBadArgument` เสมอ
   - ใหม่: ใช้ `[dev gemConnectionForCommands]` (`_connection` เดียวกับที่จอง GEM และเดียวกับ `sel 25/26/27`) ไม่มี `IOServiceOpen`/`IOServiceClose` เพิ่ม และส่ง `in[6] = batchSubOff` (offset ของ batch slice ภายใน slab, align 8B) เพราะ kernel คำนวณ BB_START จาก `batch->ggttOffset + in[6]` โดย `batch->ggttOffset` คือต้น slab (`lrcMapBatchPages` ก็ map ทุกหน้าของ slab ให้อยู่แล้ว) และมี guard `outHandle`/`outGpu`/`batchHandle` ก่อนใช้
   - คง default เป็น `VALIDATED ONLY` (ไม่เปิด `MYINTEL_COMPUTE_SUBMIT` ตอน verify เพื่อไม่เสี่ยง hang เครื่อง)

2. **เพดาน `fBuffers[16]` ต่อ connection (`kMaxClientBuffers = 16`, `sel 0` ไม่มี free จนกว่าจะปิด connection):**
   - เปลี่ยน `allocateGemLength` เป็น **GEM slab pool บน `_connection` เดียว** (sub-allocate แบบ bump-only align 4KB จาก slab สูงสุด `MYINTEL_GEM_SLAB_MAX = 6` ก้อน ขนาด `MAX(4MB, align4K(len))`, จำกัด `len <= 64MB`, `pthread_mutex_t` คุ้มกัน bump และสร้างผ่าน `@synchronized(self)`):
     - คืน `*handle = slabHandle`, `*ggtt = slabGgtt + subOff`, `*cpu = slabCpu + subOff`, `*subOffset = subOff`; เก็บ `_gemSubOff` ใน `MyIntelGPUMTLBuffer` (`gemSubOff`) และ `MyIntelGPUMTLTexture` (`_gemSubOff` + `myintelBcsSubOffset` ซึ่งคืน 0 สำหรับ `sel 27` IOSurface handle)
     - เมื่อ pool เต็มหรือขนาดเกิน/จอง slab ไม่ได้ -> คืน `NO` ให้ caller ใช้ CPU fallback เดิม (ไม่ crash)
     - **งบช่อง `fBuffers[16]`:** permanent `sel 0` สูงสุด **8 ช่อง** (slab ≤6 + `_rcsProof` dedicated 1 + `myintel_narrow_scratch` dedicated 1; `_rcs3D` ย้ายไปใช้ slab แล้ว) บวก `sel 27` IOSurface cache สูงสุด **6 ช่อง** (`gMyIntelSurfCache[6]`) = สูงสุด **14 ≤ 16** ไม่มีวันล้น
   - **Dedicated (non-slab, `subOff = 0`) เฉพาะ 2 จุดที่ kernel อ้างอิง GEM base ตรงๆ:** `_rcsProof` (`allocateDedicatedGemLength`) และ `myintel_narrow_scratch` (ทั้งคู่ใช้ `sel 25/26/3/4` เทียบต้น GEM)
     - ตอน tag-probe หา CPU mapping ของ GEM ใหม่: ล็อก `gMyIntelSurfCacheLock` กัน `sel 27 cmd=2` swap-remove เลื่อน slot กลางคัน, restore ค่าเดิมทุกครั้ง, unmap เฉพาะ candidate ที่ไม่ตรงและไม่ใช่ address ของ slab/ของเดิมที่ยังใช้งานอยู่; คืน `cpu` เป็น mapping ของ slot ที่ตรง (ไม่ unmap ทิ้ง)
   - **การแปลง offset สำหรับ kernel selectors (สำคัญ):**
     - `srcContents`/`dstContents`/`_gemCpu` และ `_gpuAddress`/`_gemGgtt` ถูก bias ด้วย `subOff` แล้ว จึงใช้ local offset ต่อท้ายได้เลยใน `myintel_cpu_copy_op` และ `clflush` (ไม่บวก `subOff` ซ้ำ)
     - `sel 26` (`submitBcsColorFill`): kernel เขียนที่ `dst->ggttOffset + inF[1]` (linear, ไม่สน `w/h`) -> ส่ง `inF[1] = dstSubOff + curOff` พร้อมเช็กขอบเขตกับขนาด slab (`myintelGemSlabSizeForHandle`) เกินก็ fallback CPU chunk
     - `sel 25` (`submitBcsRectCopy`): kernel คำนวณจาก `handle->ggttOffset + y*pitch + x*4` (มี `srcPitch` แยกใน `inS[9]`) -> แปลง byte offset สัมพัทธ์ต้น GEM `B = subOff + localOffset` เป็น `(x, y)` ด้วย pitch เดียวกัน (`srx=(Bs%srcPitch)/4`, `sry=Bs/srcPitch` และเช่นกันสำหรับ `Bd` ฝั่ง dst) ตรวจเงื่อนไข `x+w <= pitch>>2`, `<=0x7FFF`, `(y+h)*pitch <= slabSize` ครบทุกข้อ; ถ้าเป็น flat copy (`rectW==0`) ที่มี `subOff != 0` หรือ geometry ไม่ผ่าน -> `myintel_cpu_copy_op` (ซึ่งใช้ pointer ที่ bias แล้ว ถูกต้องแม่นยำ) — ใช้หลักการเดียวกันกับ narrow fill (`nfB = dstSubOff + dstOffset`)
     - 3D `sel 29` (`myintelSubmit3DBatchTargetHandle`): `_rcs3D` จองจาก slab แล้วส่ง `in[6] = _rcs3DSubOff + MY3D_STREAM_OFF` และ poll fence ด้วย `sel 4` ที่ `_rcs3DSubOff + MY3D_FENCE_OFF` (`sel 4` อ่านจาก `buf->cpuAddr + off` = ต้น slab)
     - `newBufferWithLength:` ตั้ง `gemSubOff` ให้ buffer และ `dealloc` ล้าง `sNarrowScratch*` statics ของ connection นั้นก่อน `IOServiceClose` รวมถึง `pthread_mutex_destroy`/`free` pool (ปล่อยให้ `IOServiceClose` คืน mappings ทั้งหมดของ connection ในคราวเดียว)

## ผล Verify ล่าสุดที่รันจริง (2026-12-30 รอบ 2, `bash verify.sh` -> exit `0`)

- รันตอนระบบสด `xgdr_mtl_ctl` เป็น `ARMED` ตลอด: harness ทุกตัว resolve `Class` เฉพาะใน Mach-O image ของ staged bundle (`class_getImageName` ตรงกับ `Contents/MacOS/MyIntelGPUMTLDriver` ของเรา) จึงไม่ปนกับคลาสซ้ำจาก `/Library/GPUBundles` ที่ `CIContext` ดึงเข้ามา
- **Gate A (`m3_mtl_abi_audit`):** `RESULT: 0 required method(s) with no implementation and no forwarding -> PASS`
- **Gate B (`bundle_harness <staged> 0`):** `RESULT: PASS` (`xgdr=0, mtlb=0, sysmetallib=0, compute=0` โดย log เป็น `VALIDATED ONLY` ตามดีฟอลต์, `gpgpu_validate=0`, `createDevice=0`, `bcs0=0`, `contract=0`, `unaligned stride=0`; `rcs_store=77` เป็น skipped ปกติ)
- **Gate C (`m3_renderbox_probe_staged` — RenderBox + IOSurface 3 เฟรม):** `G1 pass=57 fail=0`, `BCS0 sub=78 comp=78 pend=0`, `RCS0 HEAD==TAIL` และ `RCS0 ESR=0x00000000` ก่อน/หลัง, unknown selectors = 0 -> `STAGED RENDERBOX GATE: PASS`
- **Gate D (`m3_slab_canary_probe` — เพิ่มใหม่พิสูจน์ slab sub-allocation):** `RESULT: SLAB CANARY PASS (pass=21 fail=0)`
  - Buffer 4 ก้อน (ขนาด 8192/12288/8192/16384) แชร์ slab handle เดียวกันที่ `subOff = 0x0, 0x2000, 0x5000, 0x7000` (`cpu` ห่างตาม `subOff` เป๊ะ)
  - `fillBuffer` (`sel 26`) ยิงจริงผ่าน BCS0 (`MYINTEL_BCS_TRACE=1` เห็น `kr=0x0 out=1`, `sub=63→67 comp=63→67 pend=0`): byte ที่ได้ตรงช่วงเป้าหมาย 100% และ **canary ของเพื่อนบ้านใน slab ไม่เปลี่ยนแม้แต่ไบต์เดียว** (รวมถึง fill ที่ local offset 0 ของ slice ที่มี `subOff != 0`)
  - อ่านข้ามผ่าน kernel `sel 4` (`ReadGEM` จากต้น slab + `subOff` + local offset) ได้ค่าตรงกับ CPU mapping ทุกจุด
  - `copyFromTexture:toTexture:` (`sel 25`) ระหว่าง GEM-backed textures ที่มี `subOff != 0` ทั้งคู่ ยิงฮาร์ดแวร์จริง (`kr=0x0 out=1`, `sub=67→69 comp=67→69`, rect `y=183`/`dy=253` เป็น slab-relative) ได้ pixel ตรงทุกตำแหน่ง (`t1=0 t2=0` bad) ไม่เลอะขอบ rect และไม่ทับ buffer เพื่อนบ้านใน slab
- **Binary gates:** `codesign --verify --deep --strict` OK, `plutil -lint` OK, `x86_64`, `otool -L` ไม่มี external `libLLVM`, เจ้าของไฟล์ `ppbk:staff`
- ขนาด binary ที่ build ได้: `15,109,408 bytes` (`x86_64`, SHA256 `3ca7579c89204c63c84bf69821b79910df3a6562ce91cade505cceac6ece319c`)

## สถานะการติดตั้งลงระบบ (2026-12-30 16:40)

ติดตั้งตัว `5.0.468` นี้ลง `/Library/GPUBundles/MyIntelGPUMTLDriver.bundle` แล้วด้วย atomic `RENAME_SWAP` (`root:wheel`, codesign `--deep --sign -` ผ่าน, SHA256 `3ca7579c89204c63c84bf69821b79910df3a6562ce91cade505cceac6ece319c`) โดยสำรองตัวเดิม `5.0.467` ไว้ที่ `/Library/GPUBundles/.backup-5.0.467-20261230-164007/MyIntelGPUMTLDriver.bundle` (โฟลเดอร์ซ่อน `700` ไม่ถูก Metal scan ซ้ำ) — ตรวจสอบบนตัว live ผ่านทั้ง `MTLCopyAllDevices` และ CLI gates A–D ครบ (`WindowServer` ไม่ถูกแตะ)
