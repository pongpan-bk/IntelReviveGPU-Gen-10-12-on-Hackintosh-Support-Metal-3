#!/bin/bash
# build-bundle.sh -- build the staged Metal plugin bundle for /Library/GPUBundles.
#
# Architecture follows WTLIntelGfx/XeGfx: on macOS 15+ the accelerator
# personality names the plugin as
#   MetalPluginName = <...>/Library/GPUBundles/<BundleName>
# so the plugin lives on the writable Data volume instead of the sealed
# /System/Library/Extensions. This script only BUILDS the staging bundle
# under tools/gpubundles/ -- it does not install anything and does not
# touch any kext property. Publishing MetalPluginName (and with it any
# IOAccelerator node) stays withheld until this plugin can actually
# receive CoreDisplay's default.metallib AIR bitcode; installing the
# bundle early is what respawn-looped WindowServer in earlier tests.
#
# Future install step (manual, next phase -- not done by this script):
#   sudo cp -R tools/gpubundles/MyIntelGPUMTLDriver.bundle /Library/GPUBundles/
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUNDLE="$ROOT/tools/gpubundles/MyIntelGPUMTLDriver.bundle"
BIN="$BUNDLE/Contents/MacOS/MyIntelGPUMTLDriver"
PLIST_SRC="$ROOT/tools/gpubundles/MyIntelGPUMTLDriver.Info.plist"
PLIST_DST="$BUNDLE/Contents/Info.plist"

mkdir -p "$BUNDLE/Contents/MacOS" "$ROOT/build/wtl"
test -f "$PLIST_SRC" || { echo "ERROR: missing canonical Info.plist: $PLIST_SRC" >&2; exit 1; }
cp -f "$PLIST_SRC" "$PLIST_DST"
plutil -lint "$PLIST_DST" >/dev/null

# The XGDR runtime is plain C: compile it as C so the dylib never depends on a
# C++ interpretation of it (clang++ would treat a .c input as C++).
clang -std=c11 -O2 -arch x86_64 -Itools \
  -c "$ROOT/tools/wtl_runtime.c" -o "$ROOT/build/wtl/wtl_runtime.o"

# Compile myintel_rcs3d.c for MTLDevice symbol support (Phase 3 fix)
clang -std=c11 -O2 -arch x86_64 -Itools \
  -c "$ROOT/tools/myintel_rcs3d.c" -o "$ROOT/build/wtl/rcs3d.o"

clang++ -fobjc-arc -O2 -arch x86_64 -dynamiclib -fno-objc-arc-exceptions \
  -Itools -I"$ROOT" -I"$ROOT/tools/gpubundles" \
  -framework Metal -framework Foundation -framework IOKit -framework IOSurface -framework CoreFoundation \
  -install_name @rpath/MyIntelGPUMTLDriver \
  -o "$BIN.tmp" "$ROOT/MyIntelGPUMTLDriver.mm" \
                "$ROOT/tools/gpubundles/myintel_xgdr_cycle.mm" \
                "$ROOT/tools/gpubundles/myintel_mtlb_parser.mm" \
                "$ROOT/build/wtl/wtl_runtime.o" \
                "$ROOT/build/wtl/rcs3d.o"
mv -f "$BIN.tmp" "$BIN"
# Sign the BUNDLE, not the bare binary: once the executable sits in a .bundle
# with an Info.plist, codesign validates it as bundle code and a binary-only
# signature fails verification ("code has no resources but signature indicates
# they must be present"). Signing the bundle writes the resource envelope too.
codesign --force --deep --sign - --timestamp=none "$BUNDLE"
codesign -v "$BUNDLE" && echo "codesign verify: OK"

echo "built: $BIN"
file "$BIN"
ls -la "$BIN"
echo "staged only -- NOT installed to /Library/GPUBundles"
