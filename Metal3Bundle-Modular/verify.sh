#!/usr/bin/env bash
# verify.sh — Build fresh test harnesses into build/tests/ and run them against
# the STAGED bundle (Metal3Bundle-Modular/build/MyIntelGPUMTLDriver.bundle) ONLY.
#
# Never loads /Library/GPUBundles, never modifies /Library/GPUBundles,
# never kills WindowServer, never changes xgdr_mtl_ctl state.

set -euo pipefail

NEW_DIR="$(cd "$(dirname "$0")" && pwd)"
BUILD_DIR="$NEW_DIR/build"
TEST_DIR="$BUILD_DIR/tests"
BUNDLE="$BUILD_DIR/MyIntelGPUMTLDriver.bundle"

if [ "$(id -u)" -eq 0 ]; then
  mkdir -p "$TEST_DIR/tmp"
  chown -R ppbk:staff "$BUILD_DIR" 2>/dev/null || true
  exec sudo -H -u ppbk env TMPDIR="$TEST_DIR/tmp" /bin/bash "$0" "$@"
fi

export TMPDIR="$TEST_DIR/tmp"
mkdir -p "$TEST_DIR/tmp" "$TEST_DIR/ModuleCache"
cd "$NEW_DIR"

if [ ! -x "$BUNDLE/Contents/MacOS/MyIntelGPUMTLDriver" ]; then
  echo "ERROR: staged bundle not built yet: $BUNDLE (run ./build.sh first)" >&2
  exit 1
fi

echo "============================================================"
echo "Target staged bundle: $BUNDLE"
/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$BUNDLE/Contents/Info.plist"

# Assert CFBundleVersion is 6.1.1
STAGED_VER="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$BUNDLE/Contents/Info.plist")"
if [ "$STAGED_VER" != "6.1.2" ]; then
  echo "ERROR: staged CFBundleVersion=$STAGED_VER, expected 6.1.2" >&2
  exit 1
fi

# Stale-bundle check: binary mtime must be >= newest source mtime under src/ (mm/m/c/h)
NEWEST_SRC_MT=$(find "$NEW_DIR/src" \( -name '*.mm' -o -name '*.m' -o -name '*.c' -o -name '*.h' \) -type f -exec stat -f '%m' {} + 2>/dev/null | sort -n | tail -1)
BIN_MT=$(stat -f '%m' "$BUNDLE/Contents/MacOS/MyIntelGPUMTLDriver" 2>/dev/null || stat -c '%Y' "$BUNDLE/Contents/MacOS/MyIntelGPUMTLDriver")
if [ -n "$NEWEST_SRC_MT" ] && [ "$BIN_MT" -lt "$NEWEST_SRC_MT" ]; then
  echo "ERROR: staged bundle binary is older than newest source file (stale bundle)" >&2
  exit 1
fi

echo "============================================================"

# 1) Build fresh harness binaries from NEW/tests + NEW/src
echo "[verify] building fresh bundle_harness..."
clang++ -fobjc-arc -O2 -arch x86_64 \
  -fmodules-cache-path="$TEST_DIR/ModuleCache" \
  -I"$NEW_DIR/src" -DMYINTEL_MTLB_PARSER_NO_OBJC \
  -o "$TEST_DIR/bundle_harness" \
  "$NEW_DIR/tests/bundle_harness.mm" "$NEW_DIR/src/myintel_mtlb_parser.mm" \
  -framework Foundation -framework IOSurface -framework Metal \
  -framework CoreGraphics -framework CoreImage -framework IOKit

echo "[verify] building fresh m3_mtl_abi_audit..."
clang++ -fobjc-arc -O2 -arch x86_64 \
  -fmodules-cache-path="$TEST_DIR/ModuleCache" \
  -o "$TEST_DIR/m3_mtl_abi_audit" \
  "$NEW_DIR/tests/m3_mtl_abi_audit.mm" \
  -framework Foundation -framework Metal -framework IOKit

echo "[verify] building fresh m3_renderbox_probe_staged..."
clang++ -fobjc-arc -O2 -arch x86_64 \
  -fmodules-cache-path="$TEST_DIR/ModuleCache" \
  -o "$TEST_DIR/m3_renderbox_probe_staged" \
  "$NEW_DIR/tests/m3_renderbox_probe_staged.mm" \
  -framework Foundation -framework Metal -framework IOSurface -framework IOKit

# 2) Gate A: Metal protocol ABI audit (0 missing selectors)
echo ""
echo "=== GATE A: m3_mtl_abi_audit (staged bundle path argv[1]) ==="
"$TEST_DIR/m3_mtl_abi_audit" "$BUNDLE" 2>&1 | tee "$TEST_DIR/m3_mtl_abi_audit.log"

# 3) Gate B: Offline bundle_harness against staged bundle (slot 0)
echo ""
echo "=== GATE B: bundle_harness <staged_bundle> 0 ==="
"$TEST_DIR/bundle_harness" "$BUNDLE" 0 2>&1 | tee "$TEST_DIR/bundle_harness.log"
grep -q "RESULT: PASS" "$TEST_DIR/bundle_harness.log"

# 4) Gate C: RenderBox RBDevice + IOSurface draw against staged bundle (forked child)
#    MYINTEL_STAGED_BUNDLE forces loading our staged bundle, NOT /Library/GPUBundles.
echo ""
echo "=== GATE C: RenderBox RBDevice staged probe (budget 20000 ms, 3 frames) ==="
MYINTEL_STAGED_BUNDLE="$BUNDLE" "$TEST_DIR/m3_renderbox_probe_staged" 20000 3 2>&1 \
  | tee "$TEST_DIR/m3_renderbox_probe_staged.log"
grep -q "STAGED RENDERBOX GATE: PASS" "$TEST_DIR/m3_renderbox_probe_staged.log"

# 5) Gate D: GEM slab sub-allocation canary + HW sel-26/sel-25 subOff math
echo ""
echo "=== GATE D: m3_slab_canary_probe (slab subOff + neighbor canaries) ==="
clang++ -fobjc-arc -O2 -arch x86_64 \
  -fmodules-cache-path="$TEST_DIR/ModuleCache" \
  -o "$TEST_DIR/m3_slab_canary_probe" \
  "$NEW_DIR/tests/m3_slab_canary_probe.mm" \
  -framework Foundation -framework Metal -framework IOSurface -framework IOKit

"$TEST_DIR/m3_slab_canary_probe" "$BUNDLE" 2>&1 | tee "$TEST_DIR/m3_slab_canary_probe.log"
grep -q "RESULT: SLAB CANARY PASS" "$TEST_DIR/m3_slab_canary_probe.log"

# 6) Gate E: CARenderer flatten/push_surface + narrow-fill/blit safety
echo ""
echo "=== GATE E: car_flatten_probe (CARenderer + narrow-fill/blit) ==="
clang++ -fobjc-arc -O2 -arch x86_64 \
  -fmodules-cache-path="$TEST_DIR/ModuleCache" \
  -o "$TEST_DIR/car_flatten_probe" \
  "$NEW_DIR/tests/car_flatten_probe.mm" \
  -framework Foundation -framework Metal -framework IOSurface -framework QuartzCore -framework CoreGraphics

"$TEST_DIR/car_flatten_probe" "$BUNDLE" 2>&1 | tee "$TEST_DIR/car_flatten_probe.log"
grep -q "RESULT PASS" "$TEST_DIR/car_flatten_probe.log"

# 7) Gate F: CA::OGL FlattenNode/push_surface slist contract + flatten stress
#    (reproduces the WindowServer 2026-12-30 assert class outside WindowServer).
echo ""
echo "=== GATE F: ca_ogl_flatten_probe (CA::OGL slist contract + flatten stress) ==="
clang++ -fobjc-arc -O2 -arch x86_64 \
  -fmodules-cache-path="$TEST_DIR/ModuleCache" \
  -o "$TEST_DIR/ca_ogl_flatten_probe" \
  "$NEW_DIR/tests/ca_ogl_flatten_probe.mm" \
  -framework Foundation -framework Metal -framework IOSurface -framework QuartzCore -framework CoreGraphics

"$TEST_DIR/ca_ogl_flatten_probe" "$BUNDLE" 2>&1 | tee "$TEST_DIR/ca_ogl_flatten_probe.log"
grep -q "RESULT: GATE F PASS" "$TEST_DIR/ca_ogl_flatten_probe.log"

# 8) Gate G: CGL-backed CA::OGL flatten stress. Gate F uses Metal CARenderer
#    (CA::Metal); the live WS assert is in CA::OGL::Context::push_surface via
#    CARenderOGLRender/CGLayerKit, so drive the real CGL/CA::OGL path here.
echo ""
echo "=== GATE G: ca_ogl_cgl_flatten_probe (CGL/CA::OGL flatten + context churn) ==="
clang++ -fobjc-arc -O2 -arch x86_64 \
  -fmodules-cache-path="$TEST_DIR/ModuleCache" \
  -o "$TEST_DIR/ca_ogl_cgl_flatten_probe" \
  "$NEW_DIR/tests/ca_ogl_cgl_flatten_probe.mm" \
  -framework Foundation -framework QuartzCore -framework CoreGraphics -framework OpenGL

"$TEST_DIR/ca_ogl_cgl_flatten_probe" "$BUNDLE" 2>&1 | tee "$TEST_DIR/ca_ogl_cgl_flatten_probe.log"
grep -q "RESULT: GATE G PASS" "$TEST_DIR/ca_ogl_cgl_flatten_probe.log"

echo ""
echo "=== GATE G2: wsrenderlock_probe (real SkyLight __stubs decode + recursive hook) ==="
clang++ -fobjc-arc -O2 -arch x86_64 \
  -fmodules-cache-path="$TEST_DIR/ModuleCache" \
  -o "$TEST_DIR/wsrenderlock_probe" \
  "$NEW_DIR/tests/wsrenderlock_probe.mm" \
  "$NEW_DIR/src/Core/WSRenderLock.mm" \
  -framework Foundation -framework QuartzCore -framework CoreGraphics
MYINTEL_FORCE_WSLOCK_TEST=1 "$TEST_DIR/wsrenderlock_probe" 2>&1 | tee "$TEST_DIR/wsrenderlock_probe.log"
grep -q "RESULT: GATE G2 PASS" "$TEST_DIR/wsrenderlock_probe.log"

echo ""
echo "=== GATE G3: ws_flatten_multicontext_probe (multi-context slist model + live QuartzCore patch) ==="
clang++ -fobjc-arc -O2 -arch x86_64 \
  -fmodules-cache-path="$TEST_DIR/ModuleCache" \
  -Wno-deprecated-declarations \
  -o "$TEST_DIR/ws_flatten_multicontext_probe" \
  "$NEW_DIR/tests/ws_flatten_multicontext_probe.mm" \
  "$NEW_DIR/src/Core/WSRenderLock.mm" \
  -framework Foundation -framework QuartzCore -framework CoreGraphics -framework OpenGL
"$TEST_DIR/ws_flatten_multicontext_probe" 2>&1 | tee "$TEST_DIR/ws_flatten_multicontext_probe.log"
grep -q "RESULT: GATE G3 PASS" "$TEST_DIR/ws_flatten_multicontext_probe.log"

echo ""
echo "=== GATE H: process_guard_probe (Chromium GPU-process filter) ==="
clang++ -fobjc-arc -O2 -arch x86_64 \
  -fmodules-cache-path="$TEST_DIR/ModuleCache" \
  -I"$NEW_DIR/src" \
  -o "$TEST_DIR/process_guard_probe" \
  "$NEW_DIR/tests/process_guard_probe.mm" \
  -framework Foundation -framework Metal -framework IOKit -framework IOSurface -framework CoreGraphics
"$TEST_DIR/process_guard_probe" 2>&1 | tee "$TEST_DIR/process_guard_probe.log"
grep -q "RESULT: GATE H PASS" "$TEST_DIR/process_guard_probe.log"

echo ""
echo "============================================================"
echo "ALL STAGED CLI GATES PASSED (bundle 6.1.2, Gates A-G + G2 + G3 + H, isolated in Metal3Bundle-Modular)"
echo "Logs: $TEST_DIR/*.log"
echo "============================================================"
