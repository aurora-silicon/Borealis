# CPU paging DDI replay

Run from the repository root with the existing WDK/SDK dependencies and LLVM:

```sh
python3 integration/agx-wddm-paging/run.py --output build/agx-wddm-paging-new
AURORA_ASAHI_WORKSPACE=/Users/mcruz/Developer/aurora-silicon/asahi-workspace \
  OUT_DIR="$PWD/build/agx-wddm-driver-new" zsh drivers/AppleAgxWddm/build-macos.sh
```

The first command requires `qemu-system-aarch64` and uses TCG, not attached
hardware. `--workspace`, `CLANG_CL`, and `LINKER` select existing dependencies.
The output directory must be new. `result.json` records actual source/header
hashes, commands and cases; `console.log`, `replay.exe`, and `replay.bin` allow
repeatable review. The second command verifies normal /W4 /WX driver linkage.

The harness compiles the actual DDI table source, paging implementation, caps,
and UAT core against real WDK structures. It replaces only kernel services with
bounded local implementations and runs the resulting ARM64 code in QEMU.
Forty-one checks cover geometry, DDI-to-UAT three-level translation, effective
GPU permissions, unmap, malformed/unsupported requests, allocation failure,
whole-request rollback and unchanged disabled mode. The previous scalar paging
tests were removed because they asserted incorrect AP/XN bit assignments while
missing the actual loss of GPU access that this replay detects.

Initial behavioral red: `build/agx-wddm-paging-red07/result.json` (12 failures).
The implementation must not be called hardware-qualified based on this replay.
It neither starts dxgkrnl nor exercises real GPU cache/TLB behavior.

Implemented: CPU-virtual UpdatePageTable for physical system-memory PTEs, full
16 KiB groups at leaf level, one-to-one upper table pointers, repeated invalid
initialization, and a scratch-staged commit. Segment-relative addresses fail
until the residency map exists. GPU NoExecute is not claimed because the public
UAT matrix establishes R/W ownership, not a shader NX bit. Full driver mode is
still disabled. No unsupported operation, particularly FlushTlb, returns success.
