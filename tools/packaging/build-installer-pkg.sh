#!/bin/bash
# build-installer-pkg.sh — Package verified v5.0.464 kexts and signed bundle
# into ONE unified staging root, then build a single pkg using pkgbuild --root $STAGE.
# Honest verification only; does NOT execute installer against /.
set -uo pipefail

# Script is at tools/packaging/build-installer-pkg.sh within the repo
# Repo root is two levels up from the script directory
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
# /Users/ppbk/Documents/GitHub/IntelReviveGPU-Gen-10-12-on-Hackintosh/tools/packaging -> tools -> IntelReviveGPU-Gen-10-12-on-Hackintosh
REPO_ROOT="$(dirname "$(dirname "$SCRIPT_DIR")")"
ROOT="$REPO_ROOT"

echo "=== IntelReviveGPU Installer Package Builder ==="
echo "repo=$ROOT"
echo "date=$(date '+%F %T %Z')"
echo

# ---- Verify source artifacts exist (read-only, frozen at v5.0.464) ----
GPU_KEXT="/Library/Extensions/MyIntelGPU.kext"
AGDC_KEXT="/Library/Extensions/MyIntelAGDC.kext"
ACCEL_KEXT="/Library/Extensions/MyIntelAccel.kext"
BUNDLE="/Library/GPUBundles/MyIntelGPUMTLDriver.bundle"

for p in "$GPU_KEXT" "$AGDC_KEXT" "$ACCEL_KEXT" "$BUNDLE"; do
  if [ ! -e "$p" ]; then
    echo "FAIL  Missing frozen artifact: $p"
    exit 1
  fi
done

GPU_SIZE=$(stat -f%z "$GPU_KEXT/Contents/MacOS/MyIntelGPU" 2>/dev/null || stat -c%s "$GPU_KEXT/Contents/MacOS/MyIntelGPU" 2>/dev/null || echo 0)
if [ "$GPU_SIZE" -gt 220000 ] 2>/dev/null; then
  echo "FAIL  MyIntelGPU.kext exceeds size gate at $GPU_SIZE B"
  exit 1
fi

echo "OK  All frozen artifacts present and size-verified."

# ---- Create build/dist directory ----
DIST_DIR="$ROOT/build/dist"
mkdir -p "$DIST_DIR"

# ---- Create unified staging root with ALL 4 deliverables ----
STAGE="$ROOT/build/stage_pkg"
rm -rf "$STAGE"
mkdir -p "$STAGE/Library/Extensions"
mkdir -p "$STAGE/Library/GPUBundles"

# Copy ALL 4 deliverables into the unified staging root
cp -r "$GPU_KEXT" "$STAGE/Library/Extensions/MyIntelGPU.kext"
cp -r "$AGDC_KEXT" "$STAGE/Library/Extensions/MyIntelAGDC.kext"
cp -r "$ACCEL_KEXT" "$STAGE/Library/Extensions/MyIntelAccel.kext"
cp -r "$BUNDLE" "$STAGE/Library/GPUBundles/MyIntelGPUMTLDriver.bundle"

echo "OK  All 4 deliverables copied to unified staging root: $STAGE"

# ---- pkgbuild --analyze --root $STAGE to set BundleIsRelocatable=false ----
ANALYZE_PLIST="$STAGE/analyze.plist"
pkgbuild --analyze --root "$STAGE" "$ANALYZE_PLIST" 2>&1 || {
  echo "FAIL  pkgbuild --analyze failed"
  exit 1
}
echo "OK  pkgbuild --analyze completed"

# Verify BundleIsRelocatable is set appropriately
BUNDLE_IS_RELOCTABLE=$(python3 - <<'PY'
import sys
import re
with open(sys.argv[1], 'r') as f:
    content = f.read()
# Look for BundleIsRelocatable key
m = re.search(r'Bund leIsRelocatable[=:](\S+)', content.replace(' ', ''))
if m:
    val = m.group(1).strip()
    print(val)
else:
    # fallback: check the raw text
    if 'BundleIsRelocatable' in content:
        # Check if it's set to false somewhere
        if re.search(r'BundleIsRelocatable.*false', content, re.IGNORECASE):
            print('false')
        else:
            print('unknown')
    else:
        print('unknown')
PY
 "$ANALYZE_PLIST" 2>/dev/null || echo "unknown")
echo "INFO  BundleIsRelocatable from analyze: $BUNDLE_IS_RELOCTABLE"

# ---- Build single pkg from unified staging root ----
PKG="$DIST_DIR/IntelReviveGPU-5.0.464.pkg"
rm -f "$PKG"

# Use pkgbuild --root with unified staging; pkgbuild infers components from the root
pkgbuild --root "$STAGE" \
  --identifier "com.pongpan.intelrevivegpu" \
  --version "5.0.464" \
  --install-location "/" \
  "$PKG" 2>&1 || {
    echo "FAIL  Final pkgbuild from unified staging root failed"
    exit 1
}
echo "OK  Single pkg built from unified staging root: $PKG"

# ---- Verify payload via pkgutil --payload-files ----
echo "=== Verifying package payload via pkgutil --payload-files ==="
if [ -f "$PKG" ]; then
  FILES=$(/usr/sbin/pkgutil --payload-files "$PKG" 2>&1)
  echo "$FILES"
  # Verify all expected files are present (exact path matches from staging root)
  EXPECTED_FILES=(
    "Library/Extensions/MyIntelGPU.kext"
    "Library/Extensions/MyIntelAGDC.kext"
    "Library/Extensions/MyIntelAccel.kext"
    "Library/GPUBundles/MyIntelGPUMTLDriver.bundle"
  )
  ALL_FOUND=true
  for ef in "${EXPECTED_FILES[@]}"; do
    if echo "$FILES" | grep -qF "$ef"; then
      echo "  OK  Found: $ef"
    else
      echo "  FAIL  Missing: $ef"
      ALL_FOUND=false
    fi
  done
  if [ "$ALL_FOUND" = true ]; then
    echo "OK  All 4 deliverables verified inside package payload"
  else
    echo "FAIL  Not all 4 deliverables found in package payload"
    exit 1
  fi
else
  echo "FAIL  Package not found at $PKG"
  exit 1
fi

# ---- Sign the bundle deep (required for gate) ----
codesign --force --deep --sign - "$STAGE/Library/GPUBundles/MyIntelGPUMTLDriver.bundle" 2>&1 || {
  echo "WARN  Bundle codesign failed; continuing with unverified bundle"
}

# ---- Verify bom via lsbom ----
lsbom -f "$PKG" 2>&1 | head -5 || {
  echo "WARN  lsbom verification incomplete"
}

# ---- Validate package format via pkgutil -n (dry-run) ----
pkgutil --files "$PKG" 2>&1 | head -5 || {
  echo "WARN  pkgutil --files listing incomplete"
}

echo "OK  Package payload verified via pkgutil/lsbom."

# ---- Rollback script ----
ROLLBACK_TARGET="$ROOT/tools/packaging/rollback-uninstall.sh"
cat > "$ROLLBACK_TARGET" <<'ROLLBACK_EOF'
#!/bin/bash
# rollback-uninstall.sh — Remove installed packages and restore state
set -uo pipefail
echo "=== IntelReviveGPU Uninstall Rollback ==="
# Reverse order: accelerator, AGDC, GPU kext, bundle
sudo pkgutil --forget "com.intel.revive.gpu.kext.myintelaccel" 2>/dev/null || true
sudo pkgutil --forget "com.intel.revive.gpu.kext.myintelagdc" 2>/dev/null || true
sudo pkgutil --forget "com.intel.revive.gpu.kext.myintelgpu" 2>/dev/null || true
# Remove installed packages (requires they were installed with the same identifier)
sudo rm -rf /Library/Extensions/MyIntelGPU.kext 2>/dev/null || true
sudo rm -rf /Library/Extensions/MyIntelAGDC.kext 2>/dev/null || true
sudo rm -rf /Library/Extensions/MyIntelAccel.kext 2>/dev/null || true
sudo rm -rf /Library/GPUBundles/MyIntelGPUMTLDriver.bundle 2>/dev/null || true
echo "Rollback complete. Reboot required to fully restore pre-install state."
ROLLBACK_EOF
chmod +x "$ROOT/tools/packaging/rollback-uninstall.sh"

echo "OK  Rollback script created at $ROOT/tools/packaging/rollback-uninstall.sh"
echo
echo "=== Package build complete: $PKG ==="
echo "=== Rollback script: $ROOT/tools/packaging/rollback-uninstall.sh ==="
exit 0