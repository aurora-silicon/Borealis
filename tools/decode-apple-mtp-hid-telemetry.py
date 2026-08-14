#!/usr/bin/env python3
"""Decode AppleMtpHid's telemetry page from the staging-window tail.

The driver publishes its bootstrap state machine into the last 4 KiB of the
MTP firmware staging window (drivers/AppleMtpHid/AppleMtpTelemetry.h):

  driver VA : FirmwareStaging.Base + 0xFF000
  guest IPA : 0x18FF000
  physical  : 0x100200FF000   (J813 carveout 0x10020000000 + 0xFF000)

Every offset here is pinned by TestTelemetryLayout() in
drivers/AppleMtpHid/tests/AppleMtpHidTests.c, which compiles the C header and
asserts the exact numbers this file hardcodes; a layout drift fails the host
tests, not the debugging session.

The guest writes the page through a NonCacheable mapping while m1n1/EL2 reads
DRAM through a cacheable one, so every live dump MUST invalidate the range
first.  --live does this unconditionally via the proxy's dc_civac.

Input modes:
  --live        connect to the m1n1 proxy (machine must not have an external
                proxyclient owner; while a managed hv guest is running, prefer
                the abg one-liners below, which reuse the hv shell's proxy)
  --raw FILE    a 4 KiB binary dump
  (stdin)       hex string (whitespace/0x tolerated)

abg one-liners while the guest runs:
  abg hv eval 'p.dc_civac(0x100200FF000, 0x1000)'
  abg hv eval 'iface.readmem(0x100200FF000, 0x1000).hex()' \
      | python3 tools/decode-apple-mtp-hid-telemetry.py
"""

from __future__ import annotations

import argparse
import re
import struct
import sys

PHYS = 0x100200FF000
PAGE_SIZE = 0x1000

MAGIC = 0x5450544D  # 'MTPT' little-endian
VERSION = 5
RING_OFFSET = 2048
RING_ENTRIES = 128
ENDPOINT_OFFSET = 96
ENDPOINT_COUNT = 4
ENDPOINT_STRIDE = 16  # v2 widened the snapshot for per-endpoint counters

# APPLE_MTP_BOOTSTRAP_STATE
STATES = [
    "Uninitialized", "NeedResources", "NeedEnable", "WaitEnable",
    "NeedFirmware", "WaitFirmware", "NeedResetAssertWill",
    "WaitResetAssertWill", "NeedResetAssertHas", "WaitResetAssertHas",
    "NeedResetReleaseWill", "WaitResetReleaseWill", "NeedResetReleaseHas",
    "WaitResetReleaseHas", "WaitReady", "Ready", "Failed",
]

# APPLE_MTP_TELEMETRY_KIND
KINDS = [
    "None", "CmdSent", "CmdComplete", "Rewind", "Fail", "InitFail", "Ready",
    "StmReady", "VhfCreate", "PrepareHw", "D0Entry", "D0Exit", "SendFail",
    "ResourceFail",
]

# APPLE_MTP_TELEMETRY_SITE
SITES = [
    "None", "SendCmd", "AckComplete", "AckMalformed", "AckDeviceNak",
    "AckStateMismatch", "TimeoutSweep", "InitIterator", "InitDescriptor",
    "InitGpioRecord", "InitReportIds", "InitPrecision", "ControlReady",
    "StmLatch", "VhfCreate", "SendNotReady", "SendFail", "Resources",
    "D0Entry", "D0Exit", "D0ExitRewind", "GpioService", "PrecisionRebuild",
    "VhfChildSeed",
]

# APPLE_MTP_BOOTSTRAP_COMMAND (Aux for Cmd* / TimeoutSweep events)
COMMANDS = [
    "None", "Enable", "Firmware", "ResetAssertWill", "ResetAssertHas",
    "ResetReleaseWill", "ResetReleaseHas",
]

# APPLE_MTP_HID_ENDPOINT_KIND
ENDPOINT_KINDS = ["Control", "Keyboard", "MultiTouch", "Actuator"]

FLAGS = [
    (0x01, "Present"),
    (0x02, "DescriptorComplete"),
    (0x04, "Ready"),
    (0x08, "FirmwarePrepared"),
    (0x10, "CreatePending"),
    (0x20, "VhfCreateStarted"),
    (0x40, "VhfLive"),
]

GLOBALS = [
    "InterruptCount", "PacketCount", "FramingErrors", "ReportsSubmitted",
    "ReportsDropped", "Active", "StmReady", "LastNtStatus",
    "PrepareHardwareStatus", "D0EntryCount", "D0ExitCount",
    "TimeoutSweepHits", "WorkItemPasses",
    # 0 = host never selected multitouch, so the pad speaks the mouse
    # collection.  That is the expected steady state wherever the Precision
    # Touchpad stack is not loaded, e.g. Setup.
    "PrecisionInputMode",
    # VhfUpstreamCalls proves an upper driver is bound (async feature/output
    # operations only arrive from one).  VhfReadyCallbacks is structurally
    # pinned at zero -- the callback is deliberately unregistered -- so it is
    # evidence of nothing.  Do not read it as "nothing is listening".
    "VhfReadyCallbacks",
    "VhfUpstreamCalls",
]

# Offset 160, added in version 4.  Answers whether a submitted report actually
# carried movement: MouseReportsWithMotion near zero against a large
# ReportsSubmitted means the frames are empty; near-parity means the reports
# are good and something above VHF is discarding them.
MOTION_OFFSET = 160
# Offset 176, added in version 5: the raw wire frames, exactly as the device
# sent them.  Every counter above is a summary, and the two live explanations
# for dead input (the device sends empty frames / it sends good frames we
# mis-parse) produce identical summaries.  Only these bytes separate them.
RAW_OFFSET = 176
RAW_FRAMES = 8
RAW_FRAME_MAX = 108
RAW_FRAME_STRIDE = 116
MOTION = ["MouseReportsWithMotion", "LastMouseDx", "LastMouseDy",
          "LastContactCount"]


def name(table: list[str], value: int) -> str:
    return table[value] if 0 <= value < len(table) else f"?{value}"


def flags_str(value: int) -> str:
    parts = [text for bit, text in FLAGS if value & bit]
    return "|".join(parts) if parts else "-"


def read_live() -> bytes:
    from m1n1.proxy import M1N1Proxy, UartInterface
    from m1n1.proxyutils import bootstrap_port

    iface = UartInterface()
    proxy = M1N1Proxy(iface, debug=False)
    bootstrap_port(iface, proxy)
    # Guest writes are uncached; a stale clean line at EL2 would otherwise
    # satisfy this read.  Invalidate first, unconditionally.
    proxy.dc_civac(PHYS, PAGE_SIZE)
    return iface.readmem(PHYS, PAGE_SIZE)


def read_hex_stream(stream) -> bytes:
    text = stream.read()
    text = re.sub(r"0x", "", text)
    text = re.sub(r"[^0-9a-fA-F]", "", text)
    if len(text) < 2:
        raise SystemExit("no hex payload on input")
    return bytes.fromhex(text[: PAGE_SIZE * 2])


def decode(page: bytes) -> int:
    if len(page) < PAGE_SIZE:
        page = page + b"\x00" * (PAGE_SIZE - len(page))

    magic, version, page_size, ring_offset, ring_entries, write_seq = (
        struct.unpack_from("<IHHIII", page, 0)
    )
    if magic != MAGIC:
        print(f"BAD MAGIC 0x{magic:08x} (want 0x{MAGIC:08x} 'MTPT') -- "
              "driver never initialized the page, or wrong address/dump")
        return 1
    ok = version == VERSION and page_size == PAGE_SIZE and \
        ring_offset == RING_OFFSET and ring_entries == RING_ENTRIES
    print(f"magic OK  version={version} pagesize={page_size} "
          f"ring@{ring_offset}x{ring_entries} writeseq={write_seq}"
          f"{'' if ok else '  ** HEADER MISMATCH **'}")

    values = struct.unpack_from(f"<{len(GLOBALS)}I", page, 32)
    print("\n-- globals --")
    for label, value in zip(GLOBALS, values):
        if "Status" in label:
            print(f"  {label:<22} 0x{value:08x}")
        else:
            print(f"  {label:<22} {value}")

    motion = struct.unpack_from("<IiiI", page, MOTION_OFFSET)
    print("\n-- motion --")
    for label, value in zip(MOTION, motion):
        print(f"  {label:<22} {value}")

    raw_count, raw_dropped = struct.unpack_from("<II", page, RAW_OFFSET)
    print("\n-- raw wire frames --")
    print(f"  RawFrameCount          {raw_count}  (truncated: {raw_dropped})")
    frames = []
    for slot in range(RAW_FRAMES):
        base = RAW_OFFSET + 8 + RAW_FRAME_STRIDE * slot
        seq, length, iface_num, captured = struct.unpack_from("<IHBB", page, base)
        if seq == 0:
            continue
        data = page[base + 8:base + 8 + min(captured, RAW_FRAME_MAX)]
        frames.append((seq, iface_num, length, data))
    if not frames:
        print("  (none captured -- no input frame ever reached the driver)")
    for seq, iface_num, length, data in sorted(frames):
        print(f"  #{seq} if{iface_num} len={length}")
        print(f"      {data.hex()}")

    print("\n-- endpoints --")
    for index in range(ENDPOINT_COUNT):
        (state, attempts, kind, iface_num, flags, _rsvd, desclen,
         submitted, dropped) = struct.unpack_from(
            "<6BH2I", page, ENDPOINT_OFFSET + ENDPOINT_STRIDE * index)
        if not flags and not state:
            continue
        print(f"  [{index}] {name(ENDPOINT_KINDS, kind):<10} if={iface_num} "
              f"state={name(STATES, state):<20} attempts={attempts} "
              f"desclen={desclen:<4} sent={submitted} drop={dropped} "
              f"{flags_str(flags)}")

    print("\n-- ring (oldest -> newest) --")
    entries = []
    for slot in range(RING_ENTRIES):
        seq, iface_num, kind, site, state, status, aux = struct.unpack_from(
            "<IBBBBII", page, RING_OFFSET + 16 * slot)
        if seq != 0 and (write_seq - seq) % (1 << 32) < RING_ENTRIES:
            entries.append((seq, iface_num, kind, site, state, status, aux))
    for seq, iface_num, kind, site, state, status, aux in sorted(entries):
        iface_text = "dev " if iface_num == 0xFF else f"if{iface_num:<2}"
        kind_text = name(KINDS, kind)
        aux_text = f"aux=0x{aux:x}"
        if kind_text in ("CmdSent", "CmdComplete") or \
                name(SITES, site) == "TimeoutSweep":
            aux_text = f"cmd={name(COMMANDS, aux)}"
        elif kind_text in ("Rewind", "Fail") and aux < 16:
            aux_text = f"attempts={aux}"
        print(f"  #{seq:<5} {iface_text} {kind_text:<12} "
              f"{name(SITES, site):<17} -> {name(STATES, state):<20} "
              f"status=0x{status:08x} {aux_text}")
    if not entries:
        print("  (empty -- no events recorded yet)")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--live", action="store_true",
                        help="dump via the m1n1 proxy (dc_civac + readmem)")
    parser.add_argument("--raw", type=argparse.FileType("rb"),
                        help="4 KiB binary dump file")
    args = parser.parse_args()

    if args.live:
        page = read_live()
    elif args.raw:
        page = args.raw.read(PAGE_SIZE)
    else:
        page = read_hex_stream(sys.stdin)
    return decode(page)


if __name__ == "__main__":
    sys.exit(main())
