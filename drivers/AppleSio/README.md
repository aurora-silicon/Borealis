# Apple SIO Driver

ARM64 KMDF scaffold for **Apple SIO**, the peripheral-DMA coprocessor's
firmware-configuration staging step. This is a scaffold, not a working
driver: the portable firmware-parameter contract is host-tested, but the
KMDF integration is an honest stub (see "Portable vs. hardware-gated"
below) — there is no live hardware bring-up here.

## What SIO is

Unlike the other RTKit-endpoint drivers in this porting effort (SMC, NVMe),
`sio.c` never builds or parses a single RTKit mailbox message. It runs once,
on the host/bootloader side, **before** RTKit is started: it walks a fixed
table of "copy rules", copies firmware configuration bytes out of Apple
Device Tree (ADT) properties into a handful of page-granular DMA mappings,
and emits a flat list of `(key, value)` firmware parameters. m1n1 hands both
the mapping list and the parameter list to the OS via FDT properties
(`sio-firmware-data@...`, `apple,sio-firmware-params`) — see
`repos/m1n1/src/kboot.c:2123-2187`, `dt_set_sio_fwdata()`. The RTKit
handshake and DMA-descriptor programming that actually *use* this data at
runtime live in the OS-side SIO driver (Linux
`drivers/soc/apple/apple-sio.c`), not in `sio.c` — there is no "SIO message
subtype" to model because `sio.c` sends no messages at all.

## Provenance

`AppleSioCore.c` / `AppleSioCore.h` are ported, MIT-licensed, from the
MIT-licensed m1n1 driver `repos/m1n1/src/sio.c` / `sio.h`. Every constant,
struct, and arithmetic expression is copied verbatim from the WindowsASi
`apple-sio-core` seam, itself checked line by line against `sio.c`; see the
citations inline. SIO rides on RTKit (`../apple-rtkit-core` in the seam
tree, not yet integrated into this repo layout), but `sio.c` itself is
standalone and depends on nothing else.

## Portable vs. hardware-gated

**Portable and host-tested** (`AppleSioCore.c`/`.h`, exercised by
`tests/AppleSioCoreTests.c`):

- the seven-entry `fw_param` ID table and `copy_rules[]` table (`sio.c:75-134`);
- the big-endian 4-character key codec (`sio.c:13-14, 136-146`);
- keyed-blob ADT-property-length validation and key→slot lookup (`sio.c:188-211`);
- the `(key, value)` firmware-parameter pair encoding `add_fwdata()` builds
  for every placed blob (`sio.c:64-70`), including this seam's deliberate
  "reject rather than truncate" departure from `sio.c`'s silent `u32`
  truncation;
- the page-granular bump-allocator/merge placement math
  (`alloc_mapped_data()` / `mapping_fixup()`, `sio.c:16-51`), including the
  `MERGE_SIO_FWDATA` slack-reuse heuristic m1n1 builds with by default.

**Hardware-gated work** (`AppleSio.c`'s `AppleSioEvtPrepareHardware`):

- the SIO/RTKit mailbox MMIO physical base and length;
- the RTKit doorbell/status register offsets and boot handshake
  (`apple-rtkit-core` is a separate seam, not yet integrated here);
- walking the real Apple Device Tree to read the `copy_rules[]` source
  properties (`asio-ascwrap-tunables`, `map-range`, `dmashim`,
  `device-type`) — Windows ACPI does not expose the ADT, so this needs a
  documented translation strategy before it can be written, not a guess;
- actually driving `ntasi_sio_place_fwdata()` / `ntasi_sio_fwparam_encode()`
  over that real ADT data and handing the result to RTKit.

`AppleSioEvtPrepareHardware` therefore counts the resources for diagnostics
and returns `STATUS_NOT_IMPLEMENTED` without mapping an unidentified range.

## Left to runtime (carried over from the seam's own README, unresolved)

- **ADT parsing** (`adt_path_offset()`, `adt_getprop()`) and **FDT
  emission** (`fdt_appendprop_u32()`, `kboot.c`'s `dt_set_sio_fwdata()`):
  reading the real device tree and writing the real boot artifact are
  host/firmware I/O, not modeled.
- **Physical memory allocation** (`top_of_memory_alloc()`, `memset64()`,
  `memcpy8()`): the IOVA/size bookkeeping is modeled
  (`ntasi_sio_place_fwdata()`), but the actual backing allocation and byte
  copy are not.
- **The "asio-ascwrap-tunables" blob's size**: unlike every other copy
  rule, its destination size *is* the ADT property's length — a hardware
  fact `ntasi_sio_copy_rule_dest_size()` honestly reports as unknown
  (returns `false`) rather than guessing.
- **Raw ADT record key decoding endianness**: `sio.c`'s scan loop reads
  each ADT record's key with a native-endianness raw memory read and
  compares it against `find_key_index()`'s big-endian-packed reference
  keys. This seam models only the latter (the reference key packing `sio.c`
  explicitly spells out); how a real ADT blob's raw key bytes resolve
  against it is a target-endianness fact this host seam does not resolve.

## Running the host tests

```sh
tests/run-host-tests.sh
```

Builds and runs `AppleSioCore.c` + `tests/AppleSioCoreTests.c` under
`-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror` (the verbatim-ported
core compiles clean under the full AppleSpiHid-style flag set, so no
flag-relaxation fallback was needed), and repeats under Clang
`-fsanitize=address,undefined` when Clang is available.

## Status

KMDF build (`AppleSio.vcxproj` / `Build-Arm64.ps1`) is **unverified on this
host** — it requires a Windows 11 WDK and cannot be built on macOS. Only the
host test suite above has actually run. This is a scaffold: no ADT capture,
no hardware bring-up, no claim that `AppleSioEvtPrepareHardware` does
anything beyond generic resource enumeration.
