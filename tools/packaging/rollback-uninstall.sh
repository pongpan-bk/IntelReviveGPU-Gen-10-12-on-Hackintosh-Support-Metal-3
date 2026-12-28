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
