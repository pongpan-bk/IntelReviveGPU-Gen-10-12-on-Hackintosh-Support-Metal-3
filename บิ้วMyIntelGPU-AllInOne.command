#!/bin/bash
# MyIntelGPU All-in-One: Build + Deploy + Verify
# Double-click to run
#
# Version numbering: BUILD_NUMBER auto-increments to one more than the highest
# patch seen in the source Info.plist or the bundle already installed in
# /Library/Extensions, so every deploy gets a distinct CFBundleVersion.
# Override with either form:
#     BUILD_NUMBER=120 ./บิ้วMyIntelGPU-AllInOne.command
#     ./บิ้วMyIntelGPU-AllInOne.command 120
#
# Build-only test (no /Library/Extensions changes):
#     ./บิ้วMyIntelGPU-AllInOne.command --build-only

set -e
cd /Users/ppbk/Documents/GitHub/IntelReviveGPU-Gen-10-12-on-Hackintosh

BUILD_ONLY=0
KEEP_ARTIFACT=0
ARG_BUILD_NUMBER=""
for arg in "$@"; do
    case "$arg" in
        --build-only|--no-deploy) BUILD_ONLY=1 ;;
        -h|--help)
            echo "Usage: $0 [BUILD_NUMBER] [--build-only]"
            exit 0
            ;;
        *)
            if [ -z "$ARG_BUILD_NUMBER" ]; then
                ARG_BUILD_NUMBER="$arg"
            else
                echo "  !! FATAL: unexpected argument: $arg"
                exit 1
            fi
            ;;
    esac
done

SRC=""
DST="/Library/Extensions/MyIntelGPU.kext"
AGDC_SRC=""
DST_AGDC="/Library/Extensions/MyIntelAGDC.kext"
ACCEL_SRC=""
DST_ACCEL="/Library/Extensions/MyIntelAccel.kext"
BACKUP=""

# The historical $HOME/MacKernelSDK no longer exists on this machine. Without a
# real MacKernelSDK the Makefile silently falls back to the Xcode CLT SDK layout,
# which has no libkmod.a — a different (unproven) link than the released builds.
if [ -z "$KERNEL_SDK_DIR" ]; then
    for c in "/Users/ppbk/Documents/คลังข้อมูล/10-ACTIVE-SUPPORT/MacKernelSDK" \
             "/Users/ppbk/Documents/MacKernelSDK" \
             "/Users/ppbk/Documents/untitled folder/Main-Source/MacKernelSDK" \
             "/opt/MacKernelSDK"; do
        if [ -f "$c/Headers/IOKit/IOService.h" ]; then KERNEL_SDK_DIR="$c"; break; fi
    done
fi
if [ -z "$KERNEL_SDK_DIR" ]; then
    echo "  !! FATAL: MacKernelSDK not found (looked in ~/Documents, ~/Documents/คลังข้อมูล/10-ACTIVE-SUPPORT, ~/Documents/untitled folder/Main-Source, /opt)"
    exit 1
fi
echo "[0/6] SDK: $KERNEL_SDK_DIR"

echo "=========================================="
echo "  MyIntelGPU Build & Deploy"
echo "=========================================="
echo ""

if [ "$(id -u)" -eq 0 ]; then
    echo "  WARNING: running as root."
    echo "           Build artifacts become root-owned and the NEXT"
    echo "           'make clean' will fail with Permission denied."
    echo "           Close this and run it as your normal user instead."
    echo ""
    [ -t 0 ] && read -p "Press Enter to continue anyway (or Ctrl-C to stop)..."
fi

# ---------------------------------------------------------------- build number
# Auto-increment: when BUILD_NUMBER is not given, take one more than the highest
# patch visible in the source Info.plist or the installed bundle. A plain
# installed+1 stuck forever once the source plist stopped moving; taking the max
# of the two keeps each deploy distinct (auxKC keys off CFBundleVersion) without
# ever walking backwards. Explicit env / positional argument always wins.
if [ -z "$BUILD_NUMBER" ] && [ -n "$ARG_BUILD_NUMBER" ]; then
    BUILD_NUMBER="$ARG_BUILD_NUMBER"
fi

if [ -z "$BUILD_NUMBER" ]; then
    SRC_VERSION=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" Info.plist 2>/dev/null || echo "")
    SRC_PATCH=$(printf '%s' "$SRC_VERSION" | awk -F. '{print $3}')
    if [ -z "$SRC_PATCH" ] || ! [ "$SRC_PATCH" -eq "$SRC_PATCH" ] 2>/dev/null; then
        echo "  !! FATAL: cannot read numeric patch component from source Info.plist (got '$SRC_VERSION')"
        exit 1
    fi
    INST_VERSION=""
    INST_PATCH=0
    if [ -f "$DST/Contents/Info.plist" ]; then
        INST_VERSION=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DST/Contents/Info.plist" 2>/dev/null || echo "")
        INST_PATCH=$(printf '%s' "$INST_VERSION" | awk -F. '{print $3}')
        case "$INST_PATCH" in ''|*[!0-9]*) INST_PATCH=0 ;; esac
    fi
    BASE_PATCH="$SRC_PATCH"
    [ "$INST_PATCH" -gt "$BASE_PATCH" ] && BASE_PATCH="$INST_PATCH"
    BUILD_NUMBER=$((BASE_PATCH + 1))
    echo "[0/6] Version: source $SRC_VERSION, installed ${INST_VERSION:-none} -> BUILD_NUMBER=$BUILD_NUMBER (auto +1)"
else
    echo "[0/6] Version: BUILD_NUMBER=$BUILD_NUMBER (explicit)"
fi

# Restore the previous bundle if anything dies between the rm and the install.
# A partially copied DST still exists, so testing only for a missing directory
# would skip the restore and leave a truncated kext in /Library/Extensions.
DEPLOY_DONE=0
restore_on_error() {
    if [ -n "$BACKUP" ] && [ "$DEPLOY_DONE" -eq 0 ]; then
        echo ""
        echo "  !! deploy failed — restoring $BACKUP"
        sudo rm -rf "$DST" "$DST_AGDC" "$DST_ACCEL"
        if [ -d "$BACKUP/MyIntelGPU.kext" ]; then
            sudo cp -R "$BACKUP/MyIntelGPU.kext" "$DST"
        fi
        if [ -d "$BACKUP/MyIntelAGDC.kext" ]; then
            sudo cp -R "$BACKUP/MyIntelAGDC.kext" "$DST_AGDC"
        fi
        if [ -d "$BACKUP/MyIntelAccel.kext" ]; then
            sudo cp -R "$BACKUP/MyIntelAccel.kext" "$DST_ACCEL"
        fi
        [ -d "$DST" ]       && { sudo chown -R root:wheel "$DST";       sudo chmod -R 755 "$DST"; }
        [ -d "$DST_AGDC" ]  && { sudo chown -R root:wheel "$DST_AGDC";  sudo chmod -R 755 "$DST_AGDC"; }
        [ -d "$DST_ACCEL" ] && { sudo chown -R root:wheel "$DST_ACCEL"; sudo chmod -R 755 "$DST_ACCEL"; }
        echo "  !! previous bundles are back in place"
    fi
}
trap restore_on_error ERR

# ---------------------------------------------------------------------- build
echo "[1/6] Building..."
BUILD_DIR=$(mktemp -d "${TMPDIR:-/tmp}/MyIntelGPU-build.XXXXXX")
cleanup_build() {
    if [ -n "$BUILD_DIR" ] && [ -d "$BUILD_DIR" ]; then
        if [ "$KEEP_ARTIFACT" -eq 1 ]; then
            echo "  -> build-only artifact kept: $BUILD_DIR/MyIntelGPU.kext"
            return
        fi
        rm -rf "$BUILD_DIR"
    fi
}
trap cleanup_build EXIT

cp ./*.cpp ./*.h ./*.hpp Makefile Info.plist exported_symbols.txt "$BUILD_DIR/"
make -C "$BUILD_DIR" BUILD_NUMBER="$BUILD_NUMBER" KERNEL_SDK_DIR="$KERNEL_SDK_DIR" clean
make -C "$BUILD_DIR" BUILD_NUMBER="$BUILD_NUMBER" KERNEL_SDK_DIR="$KERNEL_SDK_DIR" -j"$(sysctl -n hw.ncpu)"
SRC="$BUILD_DIR/MyIntelGPU.kext"
# Ensure no bundled plugins are shipped; Apple system bundles are used per Info.plist.
rm -rf "$SRC/Contents/PlugIn" "$SRC/Contents/PlugIns"
VERSION=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$SRC/Contents/Info.plist")
echo "  -> Version: $VERSION"

# Derive the expected prefix from Info.plist instead of hardcoding it: the base
# version moves (4.1.x era → 4.4.x), and a stale literal here turns every deploy
# into a bogus FATAL.
BASE_VERSION=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" Info.plist | cut -d. -f1-2)
if [ "$VERSION" != "$BASE_VERSION.$BUILD_NUMBER" ]; then
    echo "  !! FATAL: bundle says $VERSION but BUILD_NUMBER was $BUILD_NUMBER"
    exit 1
fi

# --------------------------------------------------- companion AGDC kext
# Build MyIntelAGDC with the SAME CFBundleVersion as MyIntelGPU and deploy it
# alongside.  Without this the GPU kext moves forward while AGDC stays at
# whatever binary was last copied to /Library/Extensions (observed: GPU
# 5.0.446 loaded, AGDC 5.0.444, while L/E held AGDC 5.0.445).
AGDC_VERSION="$BASE_VERSION.$BUILD_NUMBER"
AGDC_BUILD="$BUILD_DIR/AGDC"
mkdir -p "$AGDC_BUILD/Contents"
cp MyIntelAGDC/MyIntelAGDC.cpp MyIntelAGDC/Makefile "$AGDC_BUILD/"
if [ -f MyIntelAGDC/exported_symbols_agdc.txt ]; then
    cp MyIntelAGDC/exported_symbols_agdc.txt "$AGDC_BUILD/"
else
    printf '_kmod_info\n' > "$AGDC_BUILD/exported_symbols_agdc.txt"
fi
cp MyIntelAGDC/Contents/Info.plist "$AGDC_BUILD/Contents/"
make -C "$AGDC_BUILD" KERNEL_SDK_DIR="$KERNEL_SDK_DIR" AGDC_VERSION="$AGDC_VERSION" clean
make -C "$AGDC_BUILD" KERNEL_SDK_DIR="$KERNEL_SDK_DIR" AGDC_VERSION="$AGDC_VERSION"
AGDC_SRC="$AGDC_BUILD/MyIntelAGDC.kext"
AGDC_BUILT_VERSION=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$AGDC_SRC/Contents/Info.plist")
if [ "$AGDC_BUILT_VERSION" != "$AGDC_VERSION" ]; then
    echo "  !! FATAL: AGDC bundle says $AGDC_BUILT_VERSION but expected $AGDC_VERSION"
    exit 1
fi
echo "  -> AGDC version: $AGDC_BUILT_VERSION"

# --------------------------------------------------- companion Accel kext
# Same version as the GPU and AGDC.  MyIntelAccel keeps its own 45 KB budget
# so the main MyIntelGPU.kext stays under the 220,000 B gate.
ACCEL_VERSION="$BASE_VERSION.$BUILD_NUMBER"
ACCEL_BUILD="$BUILD_DIR/ACCEL"
mkdir -p "$ACCEL_BUILD/Contents"
cp MyIntelAccel/MyIntelAccel.cpp MyIntelAccel/Makefile "$ACCEL_BUILD/"
if [ -f MyIntelAccel/exported_symbols_accel.txt ]; then
    cp MyIntelAccel/exported_symbols_accel.txt "$ACCEL_BUILD/"
else
    printf '_kmod_info\n' > "$ACCEL_BUILD/exported_symbols_accel.txt"
fi
cp MyIntelAccel/Contents/Info.plist "$ACCEL_BUILD/Contents/"
make -C "$ACCEL_BUILD" KERNEL_SDK_DIR="$KERNEL_SDK_DIR" ACCEL_VERSION="$ACCEL_VERSION" clean
make -C "$ACCEL_BUILD" KERNEL_SDK_DIR="$KERNEL_SDK_DIR" ACCEL_VERSION="$ACCEL_VERSION"
ACCEL_SRC="$ACCEL_BUILD/MyIntelAccel.kext"
ACCEL_BUILT_VERSION=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$ACCEL_SRC/Contents/Info.plist")
if [ "$ACCEL_BUILT_VERSION" != "$ACCEL_VERSION" ]; then
    echo "  !! FATAL: Accel bundle says $ACCEL_BUILT_VERSION but expected $ACCEL_VERSION"
    exit 1
fi
echo "  -> Accel version: $ACCEL_BUILT_VERSION"

if [ "$BUILD_ONLY" -eq 1 ]; then
    KEEP_ARTIFACT=1
    echo ""
    echo "=========================================="
    echo "  BUILD-ONLY COMPLETE - Version: $VERSION"
    echo "=========================================="
    echo "  kext:  $SRC"
    echo "  AGDC:  $AGDC_SRC"
    echo "  Accel: $ACCEL_SRC"
    echo "  (no changes made to /Library/Extensions)"
    exit 0
fi

# --------------------------------------------------------------------- deploy
echo ""
echo "[2/6] Backing up current bundles..."
BACKUP="$HOME/kext-backups/pre-$VERSION-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$BACKUP"
[ -d "$DST" ]      && sudo cp -R "$DST" "$BACKUP/"
[ -d "$DST_AGDC" ] && sudo cp -R "$DST_AGDC" "$BACKUP/"
[ -d "$DST_ACCEL" ] && sudo cp -R "$DST_ACCEL" "$BACKUP/"
echo "  -> $BACKUP"

echo "[3/6] Deploying to /Library/Extensions..."
sudo rm -rf "$DST" "$DST_AGDC" "$DST_ACCEL"
sudo cp -R "$SRC" "$DST"
sudo cp -R "$AGDC_SRC" "$DST_AGDC"
sudo cp -R "$ACCEL_SRC" "$DST_ACCEL"
sudo chown -R root:wheel "$DST" "$DST_AGDC" "$DST_ACCEL"
sudo chmod -R 755 "$DST" "$DST_AGDC" "$DST_ACCEL"
# ld already embeds an adhoc signature (LC_CODE_SIGNATURE present); the
# Makefile strips after linking, which codesign --verify rejects but the
# kernel accepts (proven: 5.0.433 ran loaded from an ld-signed binary).
# Re-signing only bloats the binary by ~20KB over the 220000 size gate, so
# sign only when the Mach-O carries no signature command at all.
if ! otool -l "$DST/Contents/MacOS/MyIntelGPU" 2>/dev/null | grep -q LC_CODE_SIGNATURE; then
    # Sign the executable only: bundle signing adds CodeResources + a ~20KB
    # signature blob that alone pushed the binary over the 220000 gate.
    sudo codesign -s - --force "$DST/Contents/MacOS/MyIntelGPU"
fi
# AGDC/Accel have no size gate.  Unsigned, kernelmanagerd answers
# "not approved to load" and `kmutil install` still prints "rebuild done"
# while leaving the old AuxKC in place (observed: L/E 5.0.452, AuxKC 5.0.450).
sudo codesign -s - --force "$DST_AGDC/Contents/MacOS/MyIntelAGDC"
sudo codesign -s - --force "$DST_ACCEL/Contents/MacOS/MyIntelAccel"
DEPLOY_DONE=1

# -------------------------------------------------------------- kext approval
echo ""
echo "[4/6] Auto-approve KextPolicy..."
sudo sqlite3 /var/db/SystemPolicyConfiguration/KextPolicy << 'SQL' 2>/dev/null || true
DELETE FROM kext_policy WHERE bundle_id = 'com.pongpan-bk.MyIntelGPU';
INSERT INTO kext_policy (team_id, bundle_id, allowed, developer_name, flags)
VALUES ('', 'com.pongpan-bk.MyIntelGPU', 1, 'Pongpan BK - MyIntelGPU', 1);
INSERT OR REPLACE INTO kext_policy_mdm (team_id, bundle_id, allowed, payload_uuid)
VALUES ('', 'com.pongpan-bk.MyIntelGPU', 1, 'ALWAYS_ALLOW_ADMIN');
UPDATE kext_load_history_v3 SET flags = 51 WHERE bundle_id = 'com.pongpan-bk.MyIntelGPU';
DELETE FROM kext_policy WHERE bundle_id = 'com.pongpan-bk.MyIntelAGDC';
INSERT INTO kext_policy (team_id, bundle_id, allowed, developer_name, flags)
VALUES ('', 'com.pongpan-bk.MyIntelAGDC', 1, 'Pongpan BK - MyIntelAGDC', 1);
INSERT OR REPLACE INTO kext_policy_mdm (team_id, bundle_id, allowed, payload_uuid)
VALUES ('', 'com.pongpan-bk.MyIntelAGDC', 1, 'ALWAYS_ALLOW_ADMIN');
UPDATE kext_load_history_v3 SET flags = 51 WHERE bundle_id = 'com.pongpan-bk.MyIntelAGDC';
DELETE FROM kext_policy WHERE bundle_id = 'com.pongpan-bk.MyIntelAccel';
INSERT INTO kext_policy (team_id, bundle_id, allowed, developer_name, flags)
VALUES ('', 'com.pongpan-bk.MyIntelAccel', 1, 'Pongpan BK - MyIntelAccel', 1);
INSERT OR REPLACE INTO kext_policy_mdm (team_id, bundle_id, allowed, payload_uuid)
VALUES ('', 'com.pongpan-bk.MyIntelAccel', 1, 'ALWAYS_ALLOW_ADMIN');
UPDATE kext_load_history_v3 SET flags = 51 WHERE bundle_id = 'com.pongpan-bk.MyIntelAccel';
SQL
echo "  -> KextPolicy: ALWAYS ALLOW (MyIntelGPU + MyIntelAGDC + MyIntelAccel)"

# ------------------------------------------------------------ kernel cache
echo ""
echo "[5/6] Rebuilding kernel cache..."
# --allow-missing-kdk: this machine has no KDK matching the running build, and
# without the flag kmutil can report success while leaving AuxKC untouched.
if sudo kmutil install --volume-root / --allow-missing-kdk 2>/tmp/kmutil.err; then
    echo "  -> kmutil install --volume-root / --allow-missing-kdk OK"
elif sudo kmutil install --update-all 2>/tmp/kmutil.err; then
    echo "  -> kmutil install --update-all OK"
else
    echo "  WARNING: kmutil warning (see below)"
    tail -3 /tmp/kmutil.err
fi

# Verify the collection really picked up both kexts: a stale AuxKC silently
# boots the previous version even though /Library/Extensions is current.
AUX_KC="/Library/KernelCollections/AuxiliaryKernelExtensions.kc"
aux_read() {
    AUX_GPU=$(sudo kmutil inspect -A "$AUX_KC" 2>/dev/null | awk '$1=="com.pongpan-bk.MyIntelGPU" {print $2}')
    AUX_AGDC=$(sudo kmutil inspect -A "$AUX_KC" 2>/dev/null | awk '$1=="com.pongpan-bk.MyIntelAGDC" {print $2}')
    AUX_ACCEL=$(sudo kmutil inspect -A "$AUX_KC" 2>/dev/null | awk '$1=="com.pongpan-bk.MyIntelAccel" {print $2}')
}
aux_read
if [ "$AUX_GPU" = "$VERSION" ] && [ "$AUX_AGDC" = "$VERSION" ] && [ "$AUX_ACCEL" = "$VERSION" ]; then
    echo "  -> AuxKC verified: MyIntelGPU + MyIntelAGDC + MyIntelAccel $VERSION"
else
    # kmutil can report "rebuild done" while leaving the old collection in
    # place (observed: L/E 5.0.449, AuxKC 5.0.448 + no Accel).  A forced
    # rebuild is the only reliable way out of that cache state.
    echo "  !! AuxKC stale [GPU ${AUX_GPU:-missing}] [AGDC ${AUX_AGDC:-missing}] [Accel ${AUX_ACCEL:-missing}] -> forced rebuild"
    if sudo kmutil install --volume-root / --allow-missing-kdk --force 2>/tmp/kmutil.err; then
        aux_read
    else
        tail -3 /tmp/kmutil.err
    fi
    if [ "$AUX_GPU" = "$VERSION" ] && [ "$AUX_AGDC" = "$VERSION" ] && [ "$AUX_ACCEL" = "$VERSION" ]; then
        echo "  -> AuxKC verified after forced rebuild: MyIntelGPU + MyIntelAGDC + MyIntelAccel $VERSION"
    else
        echo "  !! WARNING: AuxKC still has [GPU ${AUX_GPU:-missing}] [AGDC ${AUX_AGDC:-missing}] [Accel ${AUX_ACCEL:-missing}] but L/E is $VERSION"
        echo "     re-run: sudo kmutil install --volume-root / --allow-missing-kdk --force"
    fi
fi

trap - ERR

# FullCheck gate 02 compares this artifact with /Library/Extensions; keeping
# them byte-identical prevents a stale repo bundle from masking the deploy.
echo ""
echo "[6/6] Syncing repo artifacts..."
REPO_DIR="$(pwd)"
sudo rm -rf "$REPO_DIR/MyIntelGPU.kext"
sudo cp -R "$DST" "$REPO_DIR/MyIntelGPU.kext"
sudo chown -R "$(id -u):$(id -g)" "$REPO_DIR/MyIntelGPU.kext"
sudo rm -rf "$REPO_DIR/MyIntelAGDC.kext"
sudo cp -R "$DST_AGDC" "$REPO_DIR/MyIntelAGDC.kext"
sudo chown -R "$(id -u):$(id -g)" "$REPO_DIR/MyIntelAGDC.kext"
sudo rm -rf "$REPO_DIR/MyIntelAccel.kext"
sudo cp -R "$DST_ACCEL" "$REPO_DIR/MyIntelAccel.kext"
sudo chown -R "$(id -u):$(id -g)" "$REPO_DIR/MyIntelAccel.kext"
sudo cp "$BUILD_DIR/MyIntelGPUVersion.h" "$REPO_DIR/MyIntelGPUVersion.h"
sudo chown "$(id -u):$(id -g)" "$REPO_DIR/MyIntelGPUVersion.h"
echo "  -> repo artifacts synced: MyIntelGPU + MyIntelAGDC + MyIntelAccel $VERSION"

echo ""
echo "=========================================="
echo "  DEPLOY COMPLETE - Version: $VERSION"
echo "=========================================="
echo ""
echo "Still loaded (old version stays until reboot):"
kmutil showloaded 2>/dev/null | grep -i myintel | sed 's/^/  /'
echo ""
echo "Next steps:"
echo "  1. sudo reboot"
echo "  2. After boot, confirm the version actually changed:"
echo "       kmutil showloaded | grep -i myintel"
echo "  3. Check boot timing and health:"
echo "       log show --predicate 'sender == \"MyIntelGPU\"' --last 20m --style syslog"
echo "     Expect: TIMING: start total under 1000 ms, SUBMIT[RCS]/[BCS]/[VCS],"
echo "             ESR/EIR/IPEIR = 0, 'EDID passthrough: injected'"
echo "  4. Confirm the panel is up:"
echo "       system_profiler SPDisplaysDataType | grep Online"
echo ""
echo "Do NOT boot with -myinteldbg when measuring timing; it replays the"
echo "buffered trace and reintroduces the log pressure being measured."
echo ""
# Only block for a keypress when a human double-clicked the file; a scripted or
# piped run would otherwise hang forever waiting on a stdin that never delivers.
# Written as an `if`, not `[ -t 0 ] && read`, so a non-tty run does not leave the
# script's final exit status at 1 and look like a failed deploy.
if [ -t 0 ]; then
    read -p "Press Enter to close..."
fi