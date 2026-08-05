TOOLCHAINS ?= $(HOME)/toolchains
TOOLCHAIN ?= $(TOOLCHAINS)/llvm-mingw/bin
CC := $(TOOLCHAIN)/aarch64-w64-mingw32-clang
STRIP := $(TOOLCHAIN)/llvm-strip
OBJDUMP := $(TOOLCHAIN)/llvm-objdump

CFLAGS := -std=c11 -O2 -Wall -Wextra -Werror -mconsole
TARGET := aic-ipi-stress-arm64.exe

all: $(TARGET)

$(TARGET): aic-ipi-stress.c
	$(CC) $(CFLAGS) -o $@ $< -lkernel32
	$(STRIP) $@

check: $(TARGET)
	file $(TARGET)
	$(OBJDUMP) -p $(TARGET) | grep -q 'file format coff-arm64'
	@if $(OBJDUMP) -p $(TARGET) | grep -qiE 'libwinpthread|libgcc|libstdc\+\+|libc\+\+|libunwind|libssp'; then \
		echo 'unexpected non-system runtime import'; exit 1; \
	fi

clean:
	rm -f $(TARGET)

.PHONY: all check clean
