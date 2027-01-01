#!/usr/bin/env bash
# build.sh — Build MyIntelGPUMTLDriver.bundle from Metal3Bundle-Modular.
#
# Non-overwrite contract (6.1.2: Metal3Bundle-Modular is the canonical bundle):
#   - Writes ONLY inside Metal3Bundle-Modular/build/ (and refreshes
#     Metal3Bundle-Modular/src/mesa_registry/gen12_pack.h from bundled gen12.xml).
#   - NEVER touches Metal3Bundle-New, repo MyIntelGPUMTLDriver.mm, tools/, Makefile, kexts, git,
#     /Library/GPUBundles, /Library/Extensions, EFI, NVRAM, or WindowServer.
#   - NEVER compiles as root: if launched as root, re-execs as user ppbk.

set -euo pipefail

NEW_DIR="$(cd "$(dirname "$0")" && pwd)"
BUILD_DIR="$NEW_DIR/build"
BUNDLE="$BUILD_DIR/MyIntelGPUMTLDriver.bundle"
BIN="$BUNDLE/Contents/MacOS/MyIntelGPUMTLDriver"
PLIST_SRC="$NEW_DIR/Info.plist"
PLIST_DST="$BUNDLE/Contents/Info.plist"

if [ "$(id -u)" -eq 0 ]; then
  mkdir -p "$BUILD_DIR/tmp"
  chown -R ppbk:staff "$BUILD_DIR" 2>/dev/null || true
  exec sudo -H -u ppbk env TMPDIR="$BUILD_DIR/tmp" /bin/bash "$0" "$@"
fi

export TMPDIR="$BUILD_DIR/tmp"
mkdir -p "$BUILD_DIR/tmp" "$BUILD_DIR/ModuleCache" "$BUILD_DIR/obj" \
         "$BUNDLE/Contents/MacOS" "$BUNDLE/Contents/Resources/mtlb"

# 1) Info.plist lint + copy
plutil -lint "$PLIST_SRC"
cp -f "$PLIST_SRC" "$PLIST_DST"
plutil -lint "$PLIST_DST"

# 2) Regenerate Gen12 packet header deterministically from bundled Mesa genxml
#    (origin: /Users/ppbk/Documents/คลังข้อมูล/Mesa-3D-master/src/intel/genxml/gen12.xml)
echo "[mesa] generating gen12_pack.h from bundled reference/genxml/gen12.xml..."
( cd "$NEW_DIR/reference/genxml" && python3 -B gen_pack_header.py gen12.xml > "$BUILD_DIR/gen12_pack.h.tmp" )
cmp -s "$BUILD_DIR/gen12_pack.h.tmp" "$NEW_DIR/src/mesa_registry/gen12_pack.h" || \
  cp -f "$BUILD_DIR/gen12_pack.h.tmp" "$NEW_DIR/src/mesa_registry/gen12_pack.h"
rm -f "$BUILD_DIR/gen12_pack.h.tmp"
ls -l "$NEW_DIR/src/mesa_registry/gen12_pack.h" "$NEW_DIR/src/mesa_registry/isl_format.h"

# 3) Compile C11 runtimes
echo "[build] compiling C11 runtimes (wtl_runtime.c, myintel_rcs3d.c)..."
clang -std=c11 -O2 -arch x86_64 -fmodules-cache-path="$BUILD_DIR/ModuleCache" \
  -I"$NEW_DIR/src" \
  -c "$NEW_DIR/src/wtl_runtime.c" -o "$BUILD_DIR/obj/wtl_runtime.o"

clang -std=c11 -O2 -arch x86_64 -fmodules-cache-path="$BUILD_DIR/ModuleCache" \
  -I"$NEW_DIR/src" \
  -c "$NEW_DIR/src/myintel_rcs3d.c" -o "$BUILD_DIR/obj/myintel_rcs3d.o"

# 4) Optional/required local static LLVM + xe_compile AIR -> Gen12 backend
EXTRA_OBJS=()
EXTRA_LDFLAGS=()
EXTRA_CXXFLAGS=()
LLVM_CFG=""
for cand in "/Users/ppbk/Documents/llvm-build/install/bin/llvm-config" \
            "$(command -v llvm-config 2>/dev/null || true)" \
            llvm-config-24 llvm-config-18 llvm-config-17 \
            /opt/homebrew/opt/llvm/bin/llvm-config /usr/local/opt/llvm/bin/llvm-config; do
  if [ -n "$cand" ] && { [ -x "$cand" ] || command -v "$cand" >/dev/null 2>&1; }; then
    LLVM_CFG="$cand"
    break
  fi
done

if [ -n "$LLVM_CFG" ] && [ -f "$NEW_DIR/src/m3_air/xe_compile.cpp" ]; then
  echo "[build] static LLVM ($LLVM_CFG) found -> building xe_compile.cpp (MYINTEL_HAS_XE_COMPILE=1)..."
  LLVM_CXXFLAGS="$("$LLVM_CFG" --cxxflags | sed -e 's/-std=[^ ]*//g' -e 's/-fno-exceptions//g' -e 's/-fexceptions//g')"
  # shellcheck disable=SC2086
  clang++ -std=c++17 -O2 -arch x86_64 -fvisibility=hidden -fvisibility-inlines-hidden \
    $LLVM_CXXFLAGS -fexceptions -fno-rtti \
    -fmodules-cache-path="$BUILD_DIR/ModuleCache" \
    -I"$NEW_DIR/src/m3_air" -I"$NEW_DIR/src" \
    -c "$NEW_DIR/src/m3_air/xe_compile.cpp" -o "$BUILD_DIR/obj/xe_compile.o"
  EXTRA_OBJS+=("$BUILD_DIR/obj/xe_compile.o")
  EXTRA_CXXFLAGS+=("-DMYINTEL_HAS_XE_COMPILE=1" "-I$NEW_DIR/src/m3_air")

  # shellcheck disable=SC2207
  LLVM_LIBFILES=($("$LLVM_CFG" --link-static --libfiles core bitreader bitwriter irreader analysis transformutils scalaropts instcombine targetparser support demangle))
  LLVM_SYSTEM_LIBS="$("$LLVM_CFG" --system-libs 2>/dev/null || true)"
  EXTRA_LDFLAGS+=("${LLVM_LIBFILES[@]}" "${LLVM_LIBFILES[@]}")
  [ -f "/usr/local/lib/liblzma.a" ] && EXTRA_LDFLAGS+=("/usr/local/lib/liblzma.a")
  for zstd_cand in /usr/local/Cellar/zstd/*/lib/libzstd.a /usr/local/opt/zstd/lib/libzstd.a /usr/local/lib/libzstd.a; do
    if [ -f "$zstd_cand" ]; then EXTRA_LDFLAGS+=("$zstd_cand"); break; fi
  done
  # shellcheck disable=SC2086
  [ -n "$LLVM_SYSTEM_LIBS" ] && EXTRA_LDFLAGS+=($LLVM_SYSTEM_LIBS)
  EXTRA_LDFLAGS+=("-lz" "-lcurses" "-lm" "-Wl,-dead_strip")
else
  echo "[build] WARNING: local static LLVM not found -> standalone build without xe_compile"
fi

# 5) Compile & link ObjC++ driver
echo "[build] compiling and linking MyIntelGPUMTLDriver.mm..."
clang++ -fobjc-arc -O2 -arch x86_64 -dynamiclib -fno-objc-arc-exceptions -mavx2 -mf16c \
  -fmodules-cache-path="$BUILD_DIR/ModuleCache" \
  ${EXTRA_CXXFLAGS[@]+"${EXTRA_CXXFLAGS[@]}"} \
  -I"$NEW_DIR/src" \
  -framework Metal -framework Foundation -framework IOKit -framework IOSurface -framework CoreFoundation -framework Accelerate \
  -install_name @rpath/MyIntelGPUMTLDriver \
  -o "$BIN.tmp" \
  "$NEW_DIR/src/MyIntelGPUMTLDriver.mm" \
  "$NEW_DIR/src/myintel_xgdr_cycle.mm" \
  "$NEW_DIR/src/myintel_mtlb_parser.mm" \
  "$NEW_DIR/src/Core/WSRenderLock.mm" \
  "$BUILD_DIR/obj/wtl_runtime.o" \
  "$BUILD_DIR/obj/myintel_rcs3d.o" \
  ${EXTRA_OBJS[@]+"${EXTRA_OBJS[@]}"} \
  ${EXTRA_LDFLAGS[@]+"${EXTRA_LDFLAGS[@]}"}

mv -f "$BIN.tmp" "$BIN"
strip -x "$BIN"

# 6) Copy AIR bitcode reference/fallback resources from คลังข้อมูล/10-ACTIVE-SUPPORT/mtlb
cp -f "$NEW_DIR/resources/mtlb/"*.bc "$BUNDLE/Contents/Resources/mtlb/"

# 7) Sign entire .bundle directory and run static binary gates
codesign --force --deep --sign - --timestamp=none "$BUNDLE"
codesign -v --strict "$BUNDLE"
codesign --verify --deep --strict "$BUNDLE"
plutil -lint "$PLIST_DST"

echo "[gate] architecture & linked libraries (x86_64, zero external libLLVM dylibs):"
file "$BIN"
otool -L "$BIN"
if otool -L "$BIN" | grep -qi "libLLVM"; then
  echo "ERROR: external libLLVM dylib leaked into bundle!" >&2
  exit 1
fi

echo "[gate] exported ObjC principal class MTLIGAccelDevice:"
nm -gU "$BIN" | grep '_OBJC_CLASS_\$_MTLIGAccelDevice'

echo "============================================================"
echo "BUILD PASS: $BUNDLE"
plutil -p "$PLIST_DST" | grep -E "CFBundleVersion|MetalPluginClassName|NSPrincipalClass"
ls -lh "$BIN"
echo "============================================================"
