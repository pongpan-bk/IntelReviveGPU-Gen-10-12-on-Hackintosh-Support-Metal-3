# Makefile for MyIntelAccel.kext
# Companion stub accelerator kext (Phase C1 items 7-8).
# build: make -C MyIntelAccel KERNEL_SDK_DIR=<path>

TARGET  = MyIntelAccel
BUNDLE  = $(TARGET).kext
BINDIR  = $(BUNDLE)/Contents/MacOS
BINARY  = $(BINDIR)/$(TARGET)

# ─── SDK Resolution (same pattern as the AGDC / main Makefiles) ───────────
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

# ─── Compiler Flags (same set as MyIntelGPU / MyIntelAGDC) ──────────────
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

# ─── Linker Flags ────────────────────────────────────────────────────────
LDFLAGS = -flto \
          -Xlinker -kext \
          -Xlinker -dead_strip \
          -Xlinker -x \
          -Xlinker -exported_symbols_list \
          -Xlinker $(CURDIR)/exported_symbols_accel.txt

SRCS = MyIntelAccel.cpp MyIntelDisplayPipe.cpp
OBJS = MyIntelAccel.o MyIntelDisplayPipe.o

# ─── Version ────────────────────────────────────────────────────────────
# The All-in-One build passes ACCEL_VERSION=<same CFBundleVersion as the GPU>,
# so kmod_info and Info.plist can never disagree.  A manual build keeps the
# source plist value.
ACCEL_VERSION ?= $(shell /usr/libexec/PlistBuddy -c "Print :CFBundleVersion" Contents/Info.plist 2>/dev/null)

CXXFLAGS += -DMYACCEL_VERSION=\"$(ACCEL_VERSION)\"

.PHONY: all clean

all: $(BINARY)
	@echo "✅  $(BINARY) ready"
	@nm $(BINARY) | grep _kmod_info

$(BINDIR):
	@mkdir -p $(BINDIR)

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(BINARY): $(OBJS) | $(BINDIR)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $(OBJS) $(KMOD_LIB)
	@cp Contents/Info.plist $(BUNDLE)/Contents/Info.plist
	@if [ -n "$(ACCEL_VERSION)" ] && [ -f $(BUNDLE)/Contents/Info.plist ]; then \
	    /usr/libexec/PlistBuddy -c "Set :CFBundleVersion $(ACCEL_VERSION)" $(BUNDLE)/Contents/Info.plist; \
	    /usr/libexec/PlistBuddy -c "Set :CFBundleShortVersionString $(ACCEL_VERSION)" $(BUNDLE)/Contents/Info.plist 2>/dev/null || true; \
	    echo "   Accel version stamped: $(ACCEL_VERSION)"; \
	fi

clean:
	rm -f $(OBJS) $(BINARY)
