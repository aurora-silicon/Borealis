# vktests -- Vulkan execution tests for Windows-on-Apple-Silicon.
#
# Sibling of gpu/vkprobe. Same rules: pure C99, no Vulkan SDK headers (see
# vkmini.h), every Vulkan entry point resolved dynamically from vulkan-1.dll,
# -mconsole (NOT -municode: these define main(), and -municode selects the GUI
# CRT startup object, which then fails to link with `undefined symbol:
# wWinMain`).
#
#   vkcompute-{x64,arm64}.exe   headless: runs a SPIR-V compute shader and
#                               verifies the results numerically
#   vkcube-{x64,arm64}.exe      windowed: Win32 surface + swapchain + spinning
#                               cube; --frames N for a non-interactive smoke test
#
# `make check` asserts machine type and that the import table contains only
# system DLLs. That audit is not ceremony -- the equivalent one in gpu/vkprobe
# has caught three real packaging bugs here. vkcube legitimately imports
# user32/gdi32, so the audit allows those by name rather than being weakened to
# a pass-anything check: anything outside the allow-list still fails the build.

TOOLCHAINS ?= $(HOME)/toolchains
TOOLCHAIN  ?= $(TOOLCHAINS)/llvm-mingw/bin
CC_X64     := $(TOOLCHAIN)/x86_64-w64-mingw32-clang
CC_ARM64   := $(TOOLCHAIN)/aarch64-w64-mingw32-clang
STRIP      := $(TOOLCHAIN)/llvm-strip
OBJDUMP    := $(TOOLCHAIN)/llvm-objdump
GLSLANG    ?= /opt/homebrew/bin/glslangValidator

CFLAGS := -std=c99 -O2 -Wall -Wextra -mconsole

BINS := vkcompute-x64.exe vkcompute-arm64.exe vkcube-x64.exe vkcube-arm64.exe

# System DLLs these binaries are allowed to import. Anything else is a
# packaging bug: a non-system runtime DLL (libwinpthread, libunwind, ...) means
# the binary will not start on a clean target, and a static vulkan-1.dll import
# means it cannot report "no Vulkan installed" -- it would just fail to load.
ALLOWED_DLLS := KERNEL32.dll|msvcrt.dll|api-ms-win-crt|ucrtbase.dll|USER32.dll|GDI32.dll

all: $(BINS)

# --- SPIR-V --------------------------------------------------------------
# Generated headers are committed so the build does not require glslang, but
# they are always regenerable from the .comp/.vert/.frag sources next to them.
# `--vn` emits `const uint32_t NAME[]`; the sed makes it `static const` so the
# array has internal linkage and the compiler can drop it if unused.
shaders: vkcompute_comp.h vkcube_vert.h vkcube_frag.h

vkcompute_comp.h: vkcompute.comp
	$(GLSLANG) -V --vn vkcompute_spv -o $@ $<
	sed -i '' 's/^const uint32_t/static const uint32_t/' $@

vkcube_vert.h: vkcube.vert
	$(GLSLANG) -V --vn vkcube_vert_spv -o $@ $<
	sed -i '' 's/^const uint32_t/static const uint32_t/' $@

vkcube_frag.h: vkcube.frag
	$(GLSLANG) -V --vn vkcube_frag_spv -o $@ $<
	sed -i '' 's/^const uint32_t/static const uint32_t/' $@

# --- binaries ------------------------------------------------------------
vkcompute-x64.exe: vkcompute.c vkmini.h vkfault.h vkcompute_comp.h
	$(CC_X64) $(CFLAGS) -o $@ $< -lkernel32
	cp $@ $(@:.exe=.unstripped.exe)
	$(STRIP) $@

vkcompute-arm64.exe: vkcompute.c vkmini.h vkfault.h vkcompute_comp.h
	$(CC_ARM64) $(CFLAGS) -o $@ $< -lkernel32
	cp $@ $(@:.exe=.unstripped.exe)
	$(STRIP) $@

vkcube-x64.exe: vkcube.c vkmini.h vkfault.h vkcube_vert.h vkcube_frag.h
	$(CC_X64) $(CFLAGS) -o $@ $< -lkernel32 -luser32 -lgdi32
	cp $@ $(@:.exe=.unstripped.exe)
	$(STRIP) $@

vkcube-arm64.exe: vkcube.c vkmini.h vkfault.h vkcube_vert.h vkcube_frag.h
	$(CC_ARM64) $(CFLAGS) -o $@ $< -lkernel32 -luser32 -lgdi32
	cp $@ $(@:.exe=.unstripped.exe)
	$(STRIP) $@

# --- audit ---------------------------------------------------------------
check: all
	@test -x "$(OBJDUMP)" || { echo "FAIL: llvm-objdump not executable: $(OBJDUMP)"; exit 1; }
	@for f in $(BINS); do \
	  echo "== $$f"; file $$f; \
	  $(OBJDUMP) -p $$f | grep -i 'DLL Name' | sed 's/^/   /'; \
	  bad=`$(OBJDUMP) -p $$f | grep -i 'DLL Name' | sed 's/.*DLL Name: //' | \
	       grep -viE '^($(ALLOWED_DLLS))' || true`; \
	  if [ -n "$$bad" ]; then echo "   FAIL: unexpected import(s): $$bad"; exit 1; fi; \
	  if $(OBJDUMP) -p $$f | grep -qiE 'vulkan-1\.dll'; then \
	    echo "   FAIL: static vulkan-1.dll import (must be LoadLibrary-only)"; exit 1; fi; \
	done
	@echo "== machine types"
	@file vkcompute-arm64.exe vkcube-arm64.exe | grep -q 'Aarch64' || \
	  { echo "FAIL: arm64 binaries are not Aarch64"; exit 1; }
	@file vkcompute-x64.exe vkcube-x64.exe | grep -q 'x86-64' || \
	  { echo "FAIL: x64 binaries are not x86-64"; exit 1; }
	@echo "vktests: audit passed"

sha:
	@shasum -a 256 $(BINS)

clean:
	rm -f $(BINS) $(BINS:.exe=.unstripped.exe)

.PHONY: all shaders check sha clean
