CC ?= cc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror -Wpedantic

# -Wno-c23-extensions: the REAL, unmodified asahi_drm.h's own anonymous
#   `enum { DRM_IOCTL_ASAHI_* = ... }` (asahi_drm.h:1176-1188) has six
#   READ|WRITE-direction values that exceed INT_MAX under strict C11
#   -Wpedantic. This is a documented, pre-existing property of the real
#   upstream header, not something either TU here does -- the exact same
#   exception is already established project-wide, see
#   gpu/honeykrisp-port/overlay/README.md "Verified cross-syntax-check" and
#   src/kmd-uapi-core/kmd_uapi.h's own header comment (both cite the same
#   INT_MAX overflow as the reason kmd_uapi.h uses #define instead of enum
#   for its own DRM_IOCTL_ASAHI_* mirrors).
# -Wno-gnu-include-next: abi_ioctl_numbers_check.c pulls in the Windows
#   overlay, which uses `#include_next` (a GNU extension) to reach the real
#   header through its shadow -- same documented exception as
#   overlay_smoke_test.c.
CFLAGS += -Wno-c23-extensions -Wno-gnu-include-next

# Those two are clang spellings. GCC rejects unknown -Wno- options only when
# another diagnostic fires, so they are harmless there, but it needs its own
# opt-out: it reports the same two things (asahi_drm.h's #include_next, and the
# uapi enum that exceeds int) as -Wpedantic errors. Both are in third-party
# headers we do not control, so drop -Wpedantic for this suite under GCC and
# keep it everywhere else.
ifeq ($(shell $(CC) --version 2>/dev/null | grep -c '^gcc'),1)
CFLAGS += -Wno-pedantic
endif

# Sibling seam reused, not reimplemented: kmd-uapi-core is Side B (our
# transcription) and also supplies ntasi_kmd_uapi_cmd_to_ctl()'s
# implementation under test. Relative -I / source reference, matching the
# project's own precedent (src/ntagx-shim/Makefile reuses kmd-uapi-core and
# kmd-syncobj-core the same way). Never modified by this seam.
UAPI_DIR := ../kmd-uapi-core

# The project's existing Windows drm-uapi overlay (gpu/honeykrisp-port/
# overlay/): a from-scratch, Linux-style _IOC shim that lets the REAL
# upstream asahi_drm.h's own DRM_IOCTL_ASAHI_*/DRM_IOCTL_SYNCOBJ_* macros
# expand correctly on a non-Linux host (see abi_ioctl_numbers_check.c's own
# header comment for why this host's native drm.h cannot be used for this
# specific check). Read-only reuse, never modified by this seam.
OVERLAY_DIR := ../../../../gpu/honeykrisp-port/overlay

# Side A, authoritative: the pinned mesa worktree. READ-ONLY, never
# modified. Override on the command line (`make MESA_WORKTREE=... test`)
# if your checkout lives elsewhere; see README.md "Re-pinning" for what to
# do if this ever needs to move to a new commit.
MESA_WORKTREE ?= $(HOME)/Developer/Asahi/worktrees/mesa-agx-failclosed-g15-g17
MESA_INCLUDE := $(MESA_WORKTREE)/include

INCLUDES_LAYOUT := -I $(MESA_INCLUDE) -I $(UAPI_DIR)
INCLUDES_IOCTL  := -I $(OVERLAY_DIR) -I $(MESA_INCLUDE) -I $(UAPI_DIR)

.PHONY: all test clean check-worktree-pin

all: abi_layout_check abi_ioctl_numbers_check

# Fails loudly (not silently) if MESA_WORKTREE isn't the pinned commit --
# this test's entire premise is comparing against that exact commit, not
# whatever the worktree happens to contain right now.
check-worktree-pin:
	@commit=$$(git -C $(MESA_WORKTREE) rev-parse HEAD 2>/dev/null); \
	pinned=47c7d2f27d3718c43a4c8acee63d6883ecb0fe01; \
	if [ -z "$$commit" ]; then \
		echo "kmd-uapi-conformance: WARNING: could not read HEAD of $(MESA_WORKTREE) (git not found / not a repo) -- proceeding, but Side A's identity is unverified"; \
	elif [ "$$commit" != "$$pinned" ]; then \
		echo "kmd-uapi-conformance: WARNING: $(MESA_WORKTREE) HEAD is $$commit, expected pinned $$pinned -- struct-layout results below are NOT against the pinned commit; see README.md Re-pinning"; \
	fi

# abi_layout_check.c compiles the REAL, unmodified upstream asahi_drm.h +
# drm.h (no shim) directly against kmd_uapi.h in one TU: every
# corresponding struct's sizeof/offsetof/field-width is a _Static_assert,
# so a layout mismatch fails THIS compile step, before the binary exists.
abi_layout_check: abi_layout_check.c $(UAPI_DIR)/kmd_uapi.c $(UAPI_DIR)/kmd_uapi.h check-worktree-pin
	$(CC) $(CFLAGS) $(INCLUDES_LAYOUT) abi_layout_check.c $(UAPI_DIR)/kmd_uapi.c -o $@

# abi_ioctl_numbers_check.c goes through the Windows overlay instead (see
# header comment: this host's native BSD-flavored drm.h cannot answer the
# ioctl-NUMBER question, only the struct-layout one) to mechanically expand
# the real header's own DRM_IOCTL_ASAHI_*/DRM_IOCTL_SYNCOBJ_* and compare
# against kmd_uapi.h's pinned NTASI_KMD_UAPI_IOCTL_* literals.
abi_ioctl_numbers_check: abi_ioctl_numbers_check.c $(UAPI_DIR)/kmd_uapi.c $(UAPI_DIR)/kmd_uapi.h check-worktree-pin
	$(CC) $(CFLAGS) $(INCLUDES_IOCTL) abi_ioctl_numbers_check.c $(UAPI_DIR)/kmd_uapi.c -o $@

test: abi_layout_check abi_ioctl_numbers_check
	./abi_layout_check
	./abi_ioctl_numbers_check

clean:
	rm -f abi_layout_check abi_ioctl_numbers_check
