# Makefile for MyIntelAGDC.kext
# สร้าง _kmod_info โดยลิงก์ libkmod.a จาก MacKernelSDK (เหมือน MyIntelGPU หลัก)
# build: make -C MyIntelAGDC KERNEL_SDK_DIR=<path>

TARGET  = MyIntelAGDC
BUNDLE  = $(TARGET).kext
BINDIR  = $(BUNDLE)/Contents/MacOS
BINARY  = $(BINDIR)/$(TARGET)

# ─── SDK Resolution (ตาม pattern ใน Makefile หลัก) ────────────────────────
SDK_DIR ?= $(HOME)/MacKernelSDK
ifneq ($(KERNEL_SDK_DIR),)
    SDK_DIR := $(KERNEL_SDK_DIR)
endif
ifeq ($(wildcard $(SDK_DIR)/Headers/IOKit/IOService.h),)
    ifneq ($(wildcard /opt/MacKernelSDK/Headers/IOKit/IOService.h),)
        SDK_DIR := /opt/MacKernelSDK
    else
        SDK_DIR := $(shell xcrun --show-sdk-path 2>/dev/null)
    endif
endif

ifeq ($(wildcard $(SDK_DIR)/Headers/IOKit/IOService.h),)
    USE_MKS :=
    SDK_XCRUN := $(SDK_DIR)
else
    USE_MKS := 1
    SDK_XCRUN := $(shell xcrun --show-sdk-path 2>/dev/null)
endif

ifeq ($(USE_MKS),1)
    KERNEL_HEADERS = -I$(SDK_DIR)/Headers \
                     -I$(SDK_XCRUN)/usr/include
    KMOD_LIB       = $(SDK_DIR)/Library/x86_64/libkmod.a
else
    KERNEL_HEADERS = -I$(SDK_XCRUN)/System/Library/Frameworks/Kernel.framework/Headers \
                     -I$(SDK_XCRUN)/usr/include
    KMOD_LIB       =
endif

# ─── Compiler Flags (เหมือน MyIntelGPU หลัก — ห้ามเพิ่ม/เอาออก) ──────────
CXXFLAGS = -std=c++14 \
           -mkernel \
           -fapple-kext \
           -mmacosx-version-min=12.0 \
           -arch x86_64 \
           -Oz \
           -flto \
           -ffunction-sections \
           -fdata-sections \
           -nostdlib \
           -fno-builtin \
           -fno-exceptions \
           -fno-rtti \
           -fno-stack-protector \
           -fno-stack-check \
           -fno-unwind-tables \
           -fno-asynchronous-unwind-tables \
           -fomit-frame-pointer \
           -D_FORTIFY_SOURCE=0 \
           -DKERNEL \
           -D__STRICT_BSD__ \
           -Wno-deprecated-declarations \
           -Wno-inconsistent-missing-override \
           $(KERNEL_HEADERS)

# ─── Linker Flags ────────────────────────────────────────────────────────────
# -Xlinker -kext  : บอก ld ว่าเป็น kernel extension (inject __TEXT,__info_plist etc.)
# libkmod.a       : ให้ __start/__stop wrapper ที่ kmutil ต้องการ (เหมือน MyIntelGPU)
# -exported_symbols_list : export เฉพาะ _kmod_info ทำให้ nm เห็น "D _kmod_info"
LDFLAGS = -flto \
          -Xlinker -kext \
          -Xlinker -dead_strip \
          -Xlinker -x \
          -Xlinker -exported_symbols_list \
          -Xlinker $(CURDIR)/exported_symbols_agdc.txt

SRC = MyIntelAGDC.cpp
OBJ = MyIntelAGDC.o

# ─── Version ────────────────────────────────────────────────────────────────
# The All-in-One build script passes AGDC_VERSION=<same CFBundleVersion as
# MyIntelGPU>, so kmod_info and Info.plist always agree with the GPU kext.
# A manual build without AGDC_VERSION keeps the source plist value.
AGDC_VERSION ?= $(shell /usr/libexec/PlistBuddy -c "Print :CFBundleVersion" Contents/Info.plist 2>/dev/null)

CXXFLAGS += -DMYAGDC_VERSION=\"$(AGDC_VERSION)\"

.PHONY: all clean

all: $(BINARY)
	@echo "✅  $(BINARY) ready"
	@nm $(BINARY) | grep _kmod_info

$(BINDIR):
	@mkdir -p $(BINDIR)

$(OBJ): $(SRC)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(BINARY): $(OBJ) | $(BINDIR)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $(OBJ) $(KMOD_LIB)
	@# Info.plist อยู่ที่ Contents/ (source tree) — ก็อปเข้า bundle ทุก build
	@cp ../MyIntelAGDC/Contents/Info.plist $(BUNDLE)/Contents/Info.plist 2>/dev/null || \
	 cp Contents/Info.plist $(BUNDLE)/Contents/Info.plist 2>/dev/null || true
	@# Stamp the requested version into the built bundle (never the source plist).
	@if [ -n "$(AGDC_VERSION)" ] && [ -f $(BUNDLE)/Contents/Info.plist ]; then \
	    /usr/libexec/PlistBuddy -c "Set :CFBundleVersion $(AGDC_VERSION)" $(BUNDLE)/Contents/Info.plist; \
	    /usr/libexec/PlistBuddy -c "Set :CFBundleShortVersionString $(AGDC_VERSION)" $(BUNDLE)/Contents/Info.plist 2>/dev/null || true; \
	    echo "   AGDC version stamped: $(AGDC_VERSION)"; \
	fi

clean:
	rm -f $(OBJ) $(BINARY)
