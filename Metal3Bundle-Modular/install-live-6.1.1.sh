#!/usr/bin/env bash
# install-live-6.1.1.sh — Atomically switch /Library/GPUBundles/MyIntelGPUMTLDriver.bundle
# from 6.1.0 to the freshly verified staged 6.1.1 bundle and archive the crash-loop
# guard files under /var/tmp/myintel_guard_*.
#
# Scope / hard limits (2027-01-01, 6.1.1):
#   * Touches ONLY /Library/GPUBundles (atomic directory swap, backup alongside)
#     and /var/tmp/myintel_guard_* (moved into an archive dir, never deleted).
#   * NEVER touches /Library/Extensions, AuxKC, EFI, NVRAM, disk0, or any kext.
#   * NEVER kills/kickstarts WindowServer and NEVER reboots.
#   * Codesigns the ENTIRE .bundle directory (never just the inner binary).
#   * Refuses to run unless the staged bundle is 6.1.1 and verify.sh has passed
#     for it (build/tests/*.log present; caller is expected to have run verify.sh).
#
# Usage:
#   sudo bash Metal3Bundle-Modular/install-live-6.1.1.sh
#
# After the swap: reboot (or let Je4B reload WindowServer manually) to activate
# 6.1.1. The new bundle + cleared guards take effect when WindowServer respawns.

set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
STAGED="$HERE/build/MyIntelGPUMTLDriver.bundle"
LIVE_DIR="/Library/GPUBundles"
TARGET="$LIVE_DIR/MyIntelGPUMTLDriver.bundle"
STAMP="$(date +%Y%m%d-%H%M%S)"
# Read LIVE_VER from current target early for BACKUP name (avoid hardcoded 6.1.0 label)
if [ -d "$TARGET" ]; then
  LIVE_VER="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$TARGET/Contents/Info.plist" 2>/dev/null || echo unknown)"
else
  LIVE_VER="unknown"
fi
BACKUP="/Library/GPUBundles.bak-${LIVE_VER}-$STAMP"
GUARD_ARCHIVE="/var/tmp/myintel_guard_archived-$STAMP"
NEW_TMP="$LIVE_DIR/.MyIntelGPUMTLDriver.bundle.new.$$"

if [ "$(id -u)" -ne 0 ]; then
  echo "ERROR: run with sudo (needs root for /Library/GPUBundles and /var/tmp guards)" >&2
  exit 1
fi

# EXIT cleanup: remove temp file
cleanup() {
  rm -rf "$NEW_TMP"
}
trap cleanup EXIT

# ERR trap: restore BACKUP to TARGET if TARGET missing after backup
err_trap() {
  if [ ! -d "$TARGET" ] && [ -d "$BACKUP" ]; then
    echo "ERROR: TARGET missing after backup, restoring from $BACKUP" >&2
    mv "$BACKUP" "$TARGET"
  fi
}
trap err_trap ERR

echo "== 1) Validate staged 6.1.1 bundle =="
if [ ! -d "$STAGED" ]; then
  echo "ERROR: staged bundle missing: $STAGED (run bash Metal3Bundle-Modular/build.sh first)" >&2
  exit 1
fi
STAGED_VER="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$STAGED/Contents/Info.plist")"
if [ "$STAGED_VER" != "6.1.1" ]; then
  echo "ERROR: staged CFBundleVersion=$STAGED_VER, expected 6.1.1" >&2
  exit 1
fi
if [ ! -x "$STAGED/Contents/MacOS/MyIntelGPUMTLDriver" ]; then
  echo "ERROR: staged binary missing/not executable" >&2
  exit 1
fi
if ! file "$STAGED/Contents/MacOS/MyIntelGPUMTLDriver" | grep -q "x86_64"; then
  echo "ERROR: staged binary is not x86_64" >&2
  exit 1
fi
if [ ! -f "$HERE/build/tests/process_guard_probe.log" ] ||
   [ ! -f "$HERE/build/tests/ws_flatten_multicontext_probe.log" ] ||
   [ ! -f "$HERE/build/tests/wsrenderlock_probe.log" ]; then
  echo "ERROR: verify.sh gate logs missing under build/tests/ — run verify.sh first" >&2
  exit 1
fi
if ! grep -q "RESULT: GATE G2 PASS" "$HERE/build/tests/wsrenderlock_probe.log"; then
  echo "ERROR: Gate G2 log is not PASS — run verify.sh first" >&2
  exit 1
fi
if ! grep -q "RESULT: GATE G3 PASS" "$HERE/build/tests/ws_flatten_multicontext_probe.log"; then
  echo "ERROR: Gate G3 log is not PASS — run verify.sh first" >&2
  exit 1
fi
if ! grep -q "RESULT: GATE H PASS" "$HERE/build/tests/process_guard_probe.log"; then
  echo "ERROR: Gate H log is not PASS — run verify.sh first" >&2
  exit 1
fi
echo "staged bundle OK: version=$STAGED_VER ($(du -sh "$STAGED" | awk '{print $1}'))"

echo "== 2) Stage copy + codesign entire bundle (in /Library/GPUBundles) =="
mkdir -p "$LIVE_DIR"
rm -rf "$NEW_TMP"
ditto "$STAGED" "$NEW_TMP"
chown -R root:wheel "$NEW_TMP"
codesign --force --deep --sign - "$NEW_TMP"
codesign --verify --deep --strict --verbose=2 "$NEW_TMP"

echo "== 3) Atomic swap (backup current live bundle) =="
if [ -d "$TARGET" ]; then
  echo "current live bundle version: $LIVE_VER -> backup $BACKUP"
  mv "$TARGET" "$BACKUP"
fi
mv "$NEW_TMP" "$TARGET"
codesign --verify --deep --strict --verbose=2 "$TARGET"
FINAL_VER="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$TARGET/Contents/Info.plist")"
echo "installed CFBundleVersion=$FINAL_VER at $TARGET"
if [ "$FINAL_VER" != "6.1.1" ]; then
  echo "ERROR: post-install version mismatch ($FINAL_VER); restoring backup" >&2
  rm -rf "$TARGET"
  [ -d "$BACKUP" ] && mv "$BACKUP" "$TARGET"
  exit 1
fi

echo "== 4) Archive /var/tmp/myintel_guard_* (do not delete evidence) =="
shopt -s nullglob
GUARDS=(/var/tmp/myintel_guard_*)
if [ "${#GUARDS[@]}" -gt 0 ]; then
  mkdir -p "$GUARD_ARCHIVE"
  chmod 700 "$GUARD_ARCHIVE"
  for g in "${GUARDS[@]}"; do
    [ -e "$g" ] || continue
    # Skip our own archive if a previous run left one
    case "$g" in
      "$GUARD_ARCHIVE"|/var/tmp/myintel_guard_archived-*) continue ;;
    esac
    echo "  archive $(basename "$g"): $(cat "$g" 2>/dev/null || echo '(unreadable)')"
    mv "$g" "$GUARD_ARCHIVE/"
  done
  echo "guards archived to $GUARD_ARCHIVE"
else
  echo "no /var/tmp/myintel_guard_* files present"
fi

echo "== 5) Final state =="
ls -la "$LIVE_DIR"
ls -la "$TARGET/Contents/MacOS/"
echo ""
echo "DONE: bundle 6.1.1 installed (backup: $BACKUP)."
echo "WindowServer was NOT killed. Reboot (or have Je4B reload WindowServer manually)"
echo "to activate 6.1.1. No kext/EFI/NVRAM/disk0 changes were made."
