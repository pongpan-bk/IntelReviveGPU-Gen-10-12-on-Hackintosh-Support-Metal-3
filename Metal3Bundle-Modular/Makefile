# =============================================================================
# Makefile -- MyIntelGPUMTLDriver 6.0.2 (Metal3Bundle-Modular)
#
# Two build flavors (one source tree, same Gates A-F):
#
#   make            LLVM=1 (DEFAULT): full AIR -> Gen12 xe_compile backend,
#                   statically linked against the local LLVM install. This is
#                   the single ~14-16 MB "one-blob" bundle binary, with NO
#                   external libLLVM.dylib. It exports _irisxe_compile_air.
#
#   make LLVM=0     Lean parser-only build (~330 KB): xe_compile.cpp is not
#                   compiled and MYINTEL_HAS_XE_COMPILE is undefined; the
#                   proven MTLB/Mesa fallback paths are used. Gates A-F still
#                   pass (this is the 6.0.0 default behavior).
#
#   make verify     Build the bundle (default flavor) then run Gates A-F
#                   (verify.sh) against the STAGED bundle only.
#   make linecheck  Enforce every NEW module file is < 600 lines.
#   make registry   Regenerate src/mesa_registry/gen12_pack.h from gen12.xml.
#   make clean      Remove build/ only (never touches /Library or the kexts).
#
# The ObjC++ Metal SPI class cluster is composed by ONE translation unit,
# src/MyIntelGPUMTLDriver.mm, which #imports the focused module fragments under
# src/{Core,Bridge,Device,Surface,Queue,Shader,State}. This preserves the
# file-private ABI helper graph of the proven 5.0.471 driver with zero behavior
# drift while removing the 7,557-line monolith. The C/parser/ring runtimes are
# separate TUs. The optional static-LLVM AIR->Gen12 xe_compile backend lives in
# src/m3_air/xe_compile.cpp and is only built in the LLVM=1 flavor.
# =============================================================================

SHELL := /bin/bash

DIR         := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
SRC         := $(DIR)/src
BUILD       := $(DIR)/build
# Flavor-specific object dirs so switching LLVM=1 <-> LLVM=0 never mixes a
# driver object compiled with MYINTEL_HAS_XE_COMPILE against a lean link (and
# vice-versa). `make clean` removes the whole build/ tree. This is a recursively
# expanded variable (=, not :=) on purpose: LLVM is assigned just below and the
# suffix must resolve at use time, after the flavor is known.
OBJ         = $(BUILD)/obj-$(LLVM)
CACHE       := $(BUILD)/ModuleCache
BUNDLE      := $(BUILD)/MyIntelGPUMTLDriver.bundle
CONTENTS    := $(BUNDLE)/Contents
MACOS       := $(CONTENTS)/MacOS
RES         := $(CONTENTS)/Resources
MTLBRES     := $(RES)/mtlb
BIN         := $(MACOS)/MyIntelGPUMTLDriver
PLIST       := $(DIR)/Info.plist
VERSION     := $(shell /usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$(PLIST)" 2>/dev/null)

# ---------------------------------------------------------------------------
# Build flavor: full static LLVM by default; `make LLVM=0` selects the lean
# parser-only build. LLVM_CONFIG may be overridden on the command line / env.
# ---------------------------------------------------------------------------
LLVM        ?= 1
LLVM_CONFIG ?= auto

ARCH        := x86_64
FRAMEWORKS  := -framework Metal -framework Foundation -framework IOKit \
               -framework IOSurface -framework CoreFoundation -framework Accelerate
INCLUDES    := -I"$(SRC)"
AIR_INC     := -I"$(SRC)/m3_air"
CACHEFLAG   := -fmodules-cache-path="$(CACHE)"

COMMON      := -O2 -arch $(ARCH) $(CACHEFLAG) $(INCLUDES)
CXXFLAGS    := -std=gnu++17 -fobjc-arc -fno-objc-arc-exceptions -mavx2 -mf16c $(COMMON)
CFLAGS      := -std=c11 $(COMMON)
LDFLAGS     := -dynamiclib -install_name @rpath/MyIntelGPUMTLDriver $(FRAMEWORKS)

DRIVER_ROOT := $(SRC)/MyIntelGPUMTLDriver.mm
DRIVER_HPP  := $(SRC)/MyIntelGPUMTLDriver.hpp
DRIVER_FRAGMENTS := $(shell find "$(SRC)/Core" "$(SRC)/Bridge" "$(SRC)/Device" \
                              "$(SRC)/Surface" "$(SRC)/Queue" "$(SRC)/Shader" \
                              "$(SRC)/State" -name '*.mm' 2>/dev/null)

OBJC_SRCS   := $(DRIVER_ROOT) \
               $(SRC)/myintel_xgdr_cycle.mm \
               $(SRC)/myintel_mtlb_parser.mm
C_SRCS      := $(SRC)/wtl_runtime.c \
               $(SRC)/myintel_rcs3d.c

OBJS        := $(patsubst $(SRC)/%.mm,$(OBJ)/%.o,$(OBJC_SRCS)) \
               $(patsubst $(SRC)/%.c,$(OBJ)/%.o,$(C_SRCS))

# ---------------------------------------------------------------------------
# Static LLVM + xe_compile backend (LLVM=1 only)
#
# Mirrors the proven recipe in Metal3Bundle-New/build.sh:
#   * llvm-config --cxxflags for the xe_compile TU (exceptions re-enabled,
#     RTTI stays off, LLVM's own -std is replaced by c++17)
#   * llvm-config --link-static --libfiles ... listed TWICE to resolve the
#     static archive cycle, plus liblzma/libzstd and the system libs.
# ---------------------------------------------------------------------------
XE_OBJ      :=
XE_LDLIBS   :=
XE_DEFINES  :=
LLVM_VER    :=

ifeq ($(LLVM),1)

ifeq ($(LLVM_CONFIG),auto)
LLVM_CONFIG := $(shell \
  c=""; \
  for cand in \
    /Users/ppbk/Documents/llvm-build/install/bin/llvm-config \
    llvm-config \
    llvm-config-24 llvm-config-18 llvm-config-17 \
    /opt/homebrew/opt/llvm/bin/llvm-config \
    /usr/local/opt/llvm/bin/llvm-config ; do \
    if [ -x "$$cand" ]; then c="$$cand"; break; \
    elif command -v "$$cand" >/dev/null 2>&1; then c="$$(command -v "$$cand")"; break; fi; \
  done; \
  printf '%s' "$$c")
endif

ifeq ($(LLVM_CONFIG),)
$(error LLVM=1 (default full build) but no llvm-config was found. Install the static LLVM tree, pass LLVM_CONFIG=/path/to/llvm-config, or build the lean parser-only flavor with: make LLVM=0)
endif

LLVM_VER      := $(shell "$(LLVM_CONFIG)" --version 2>/dev/null)
LLVM_CXX_RAW  := $(shell "$(LLVM_CONFIG)" --cxxflags)
# Drop LLVM's own -std and -fno-exceptions: xe_compile.cpp uses exceptions and
# we set the standard explicitly below (same sed as build.sh).
LLVM_CXXFLAGS := $(filter-out -std=% -fno-exceptions,$(LLVM_CXX_RAW))
LLVM_LIBFILES := $(shell "$(LLVM_CONFIG)" --link-static --libfiles core bitreader bitwriter irreader analysis transformutils scalaropts instcombine targetparser support demangle)
LLVM_SYSLIBS  := $(shell "$(LLVM_CONFIG)" --system-libs 2>/dev/null)

XE_DEFINES  := -DMYINTEL_HAS_XE_COMPILE=1 $(AIR_INC)
XE_OBJ      := $(OBJ)/m3_air/xe_compile.o
# The LLVM static archives are listed twice to close inter-archive cycles.
XE_LDLIBS   := $(LLVM_LIBFILES) $(LLVM_LIBFILES)
XE_LDLIBS   += $(wildcard /usr/local/lib/liblzma.a)
XE_LDLIBS   += $(firstword $(wildcard /usr/local/Cellar/zstd/*/lib/libzstd.a \
                                            /usr/local/opt/zstd/lib/libzstd.a \
                                            /usr/local/lib/libzstd.a))
XE_LDLIBS   += $(LLVM_SYSLIBS) -lz -lcurses -lm -Wl,-dead_strip

# The unity driver TU (and only it needs the define) sees the AIR backend.
CXXFLAGS    += $(XE_DEFINES)
OBJS        += $(XE_OBJ)

endif # LLVM=1

.PHONY: all bundle verify gates clean linecheck registry info

all: bundle

info:
	@echo "Building MyIntelGPUMTLDriver $(VERSION) (modular)"
	@echo "Flavor: LLVM=$(LLVM)  llvm-config=$(LLVM_CONFIG)  llvm-version=$(LLVM_VER)"
	@echo "Fragments: $(words $(DRIVER_FRAGMENTS)) module files"

# ---------------------------------------------------------------------------
# Compile rules (object files live under build/obj only)
# ---------------------------------------------------------------------------
$(OBJ)/%.o: $(SRC)/%.mm
	@mkdir -p "$(dir $@)"
	@echo "[cxx] $(patsubst $(DIR)/%,%,$<)"
	clang++ $(CXXFLAGS) -c "$(SRC)/$*.mm" -o "$@"

$(OBJ)/%.o: $(SRC)/%.c
	@mkdir -p "$(dir $@)"
	@echo "[cc ] $(patsubst $(DIR)/%,%,$<)"
	clang $(CFLAGS) -c "$(SRC)/$*.c" -o "$@"

# xe_compile.cpp needs the LLVM headers/flags and exceptions (separate rule).
$(OBJ)/m3_air/xe_compile.o: $(SRC)/m3_air/xe_compile.cpp $(SRC)/m3_air/xe_compile.h
	@mkdir -p "$(dir $@)"
	@echo "[cxx] src/m3_air/xe_compile.cpp (static LLVM $(LLVM_VER))"
	clang++ -O2 -arch $(ARCH) -fvisibility=hidden -fvisibility-inlines-hidden \
	  $(LLVM_CXXFLAGS) -std=c++17 -fexceptions -fno-rtti \
	  $(CACHEFLAG) -I"$(SRC)/m3_air" -I"$(SRC)" \
	  -c "$(SRC)/m3_air/xe_compile.cpp" -o "$@"

# The unity driver object must rebuild when ANY module fragment or the shared
# header changes.
$(OBJ)/MyIntelGPUMTLDriver.o: $(DRIVER_ROOT) $(DRIVER_HPP) $(DRIVER_FRAGMENTS)

# ---------------------------------------------------------------------------
# Link the bundle binary
# ---------------------------------------------------------------------------
$(BIN): $(OBJS) | dirs
	@mkdir -p "$(MACOS)"
	@echo "[ld ] MyIntelGPUMTLDriver (LLVM=$(LLVM), $(words $(OBJS)) objects)"
	clang++ -arch $(ARCH) -dynamiclib -o "$(BIN).tmp" $(OBJS) $(LDFLAGS) $(XE_LDLIBS)
	mv -f "$(BIN).tmp" "$(BIN)"
	strip -x "$(BIN)"

dirs:
	@mkdir -p "$(OBJ)" "$(CACHE)" "$(MACOS)" "$(MTLBRES)" "$(BUILD)/tests/tmp"

# ---------------------------------------------------------------------------
# Bundle assembly: Info.plist + AIR resources + ad-hoc deep sign + gates
# ---------------------------------------------------------------------------
bundle: $(BIN)
	@echo "[plist] $(VERSION)"
	plutil -lint "$(PLIST)"
	cp -f "$(PLIST)" "$(CONTENTS)/Info.plist"
	plutil -lint "$(CONTENTS)/Info.plist"
	@if ls "$(DIR)/resources/mtlb/"*.bc >/dev/null 2>&1; then \
		cp -f "$(DIR)/resources/mtlb/"*.bc "$(MTLBRES)/"; \
	fi
	@echo "[sign] ad-hoc deep sign"
	codesign --force --deep --sign - --timestamp=none "$(BUNDLE)"
	codesign -v --strict "$(BUNDLE)"
	codesign --verify --deep --strict "$(BUNDLE)"
	@echo "[gate] architecture:"
	@file "$(BIN)"
	@echo "[gate] no external libLLVM dylib:"
	@if otool -L "$(BIN)" | grep -qi libLLVM; then \
		echo "ERROR: external libLLVM dylib leaked" >&2; exit 1; \
	else echo "  ok (none)"; fi
	@echo "[gate] principal class MTLIGAccelDevice:"
	@nm -gU "$(BIN)" | grep '_OBJC_CLASS_.*MTLIGAccelDevice'
ifeq ($(LLVM),1)
	@echo "[gate] xe_compile AIR->Gen12 backend symbol (_irisxe_compile_air):"
	@nm "$(BIN)" | grep -E ' T _irisxe_compile_air$$'
	@echo "[gate] static LLVM backend present (single-blob full build)"
else
	@echo "[gate] lean flavor: MYINTEL_HAS_XE_COMPILE off (parser/fallback only)"
endif
	@echo "============================================================"
	@echo "BUILD PASS: $(BUNDLE) ($(VERSION), modular, LLVM=$(LLVM))"
	@ls -lh "$(BIN)"
	@echo "============================================================"

# ---------------------------------------------------------------------------
# Verification (Gates A-F, staged bundle only; never touches /Library)
# ---------------------------------------------------------------------------
verify gates: bundle
	@echo "[verify] running Gates A-F against staged bundle..."
	bash "$(DIR)/verify.sh"

# ---------------------------------------------------------------------------
# Source hygiene: every NEW module file must stay under 600 lines.
# The retained proven C/parser runtimes (rcs3d/parser) are exempt helpers.
# ---------------------------------------------------------------------------
linecheck:
	@fail=0; \
	for f in $(DRIVER_FRAGMENTS) $(DRIVER_ROOT); do \
		n=$$(wc -l < "$$f" | tr -d ' '); \
		if [ "$$n" -ge 600 ]; then echo "OVER 600: $$f ($$n)"; fail=1; \
		else printf "  ok %4d  %s\n" "$$n" "$${f#$(DIR)/}"; fi; \
	done; \
	echo "  retained helpers (exempt, proven runtimes):"; \
	for h in $(SRC)/myintel_rcs3d.c $(SRC)/myintel_mtlb_parser.mm; do \
		printf "       %4d  %s\n" "$$(wc -l < "$$h" | tr -d ' ')" "$${h#$(DIR)/}"; done; \
	if [ "$$fail" -ne 0 ]; then echo "LINECHECK FAIL"; exit 1; fi; \
	echo "linecheck PASS: all module files < 600 lines"

# ---------------------------------------------------------------------------
# Deterministic Gen12 packet registry regeneration (optional)
# ---------------------------------------------------------------------------
registry:
	@mkdir -p "$(BUILD)"
	( cd "$(DIR)/reference/genxml" && python3 -B gen_pack_header.py gen12.xml ) \
		> "$(BUILD)/gen12_pack.h.new"
	@if cmp -s "$(BUILD)/gen12_pack.h.new" "$(SRC)/mesa_registry/gen12_pack.h"; then \
		echo "gen12_pack.h already up to date"; \
	else \
		cp -f "$(BUILD)/gen12_pack.h.new" "$(SRC)/mesa_registry/gen12_pack.h"; \
		echo "gen12_pack.h regenerated"; \
	fi
	@rm -f "$(BUILD)/gen12_pack.h.new"

clean:
	rm -rf "$(BUILD)"
	@echo "cleaned $(BUILD)"
