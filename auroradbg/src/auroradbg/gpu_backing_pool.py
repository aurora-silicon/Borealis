# Copyright (c) 2026 Aurora Silicon

"""Reserve and authenticate the hidden native-16K AGX backing pool."""

from __future__ import annotations

import os
import struct
import zlib
from dataclasses import dataclass
from typing import Mapping

SIGNATURE = 0x50424741
VERSION = 1
STRUCT_SIZE = 128
PAGE_SIZE = 0x4000
DATA_SIZE = 0x40000000
RESERVATION_SIZE = PAGE_SIZE + DATA_SIZE
PAGE_COUNT = 65536
REQUIRED_FINAL_FLAGS = 0x1F
HEADER_FORMAT = "<IHHIIQQQQQQQIIIHBBQQQQQ"
ADT_PROPERTIES = ("gpu-backing-pool-base", "gpu-backing-pool-size")


@dataclass(frozen=True, slots=True)
class GpuBackingPoolState:
    reservation_base: int
    reservation_size: int
    data_base: int
    data_size: int
    original_guest_top: int
    guest_memory_base: int
    physical_memory_top: int


def _enabled(environment: Mapping[str, str]) -> bool:
    value = environment.get("AURORADBG_GPU_INITDATA", "0")
    if value not in ("0", "1"):
        raise RuntimeError("AURORADBG_GPU_INITDATA must be 0 or 1")
    return value == "1"


def _bootargs_bytes(ba) -> bytes:
    from m1n1.tgtypes import BootArgs_r1, BootArgs_r2, BootArgs_r3

    if ba.revision <= 1:
        return BootArgs_r1.build(ba)
    if ba.revision == 2:
        return BootArgs_r2.build(ba)
    if ba.revision == 3:
        return BootArgs_r3.build(ba)
    raise RuntimeError(f"unsupported guest boot_args revision {ba.revision}")


def reserve(hv, *, environment: Mapping[str, str] | None = None) -> GpuBackingPoolState | None:
    """Shrink both authoritative bootargs before any fixed-top handoff runs."""
    environment = os.environ if environment is None else environment
    if not _enabled(environment):
        return None

    m1n1_top = int(hv.u.ba.phys_base) + int(hv.u.ba.mem_size)
    guest_top = int(hv.tba.phys_base) + int(hv.tba.mem_size)
    if m1n1_top != guest_top:
        raise RuntimeError(
            f"GPU pool bootargs disagree before reservation: m1n1={m1n1_top:#x}, Mu={guest_top:#x}"
        )
    loaded_top = int(hv.tba.top_of_kernel_data)
    base = hv.p.gpu_backing_pool_reserve(int(hv.tba.phys_base), guest_top, loaded_top)
    if base < 0:
        raise RuntimeError(f"m1n1 GPU backing-pool reservation failed: status={base}")
    if base != guest_top - RESERVATION_SIZE:
        raise RuntimeError(
            f"m1n1 returned non-canonical GPU pool base {base:#x}, expected "
            f"{guest_top - RESERVATION_SIZE:#x}"
        )

    # Keep both host-side views coherent with m1n1's persisted original
    # boot_args, then rewrite and verify the separate Mu boot_args copy.
    hv.u.ba.mem_size = base - int(hv.u.ba.phys_base)
    hv.tba.mem_size = base - int(hv.tba.phys_base)
    bootargs_address = int(hv.guest_base) + int(hv.bootargs_off)
    raw = _bootargs_bytes(hv.tba)
    hv.iface.writemem(bootargs_address, raw)
    hv.p.dc_cvau(bootargs_address, len(raw))
    readback = bytes(hv.iface.readmem(bootargs_address, len(raw)))
    if readback != raw:
        raise RuntimeError("Mu boot_args readback differs after GPU pool shrink")

    physical_top = (int(hv.u.ba.phys_base) & ~0xFFFFFFFF) + int(hv.u.ba.mem_size_actual)
    return GpuBackingPoolState(
        base, RESERVATION_SIZE, base + PAGE_SIZE, DATA_SIZE, guest_top,
        int(hv.tba.phys_base), physical_top
    )


def _validate_header(raw: bytes, state: GpuBackingPoolState) -> tuple[int, ...]:
    if len(raw) != PAGE_SIZE or raw[STRUCT_SIZE:] != bytes(PAGE_SIZE - STRUCT_SIZE):
        raise RuntimeError("AGBP header page was short or contains non-ABI trailing bytes")
    values = struct.unpack_from(HEADER_FORMAT, raw)
    (signature, version, size, flags, crc, base, total, data_base, data_size,
     guest_base, original_top, physical_top, shift, count, chip, generation,
     variant, reserved0, _gpu_base, _gpu_size, _wlan_base, _wlan_size, reserved1) = values
    expected = (
        signature == SIGNATURE and version == VERSION and size == STRUCT_SIZE and
        (flags & REQUIRED_FINAL_FLAGS) == REQUIRED_FINAL_FLAGS and (flags & ~0x7F) == 0 and
        base == state.reservation_base and total == RESERVATION_SIZE and
        data_base == state.data_base and data_size == DATA_SIZE and
        guest_base == state.guest_memory_base and original_top == state.original_guest_top and
        physical_top == state.physical_memory_top and shift == 14 and count == PAGE_COUNT and
        chip == 0x6020 and generation == 14 and variant == ord("S") and
        reserved0 == 0 and reserved1 == 0 and
        bool(_gpu_size) == bool(flags & 0x20) and bool(_wlan_size) == bool(flags & 0x40) and
        (not _gpu_size or (original_top <= _gpu_base <= physical_top - _gpu_size)) and
        (not _wlan_size or (original_top <= _wlan_base <= physical_top - _wlan_size))
    )
    copy = bytearray(raw[:STRUCT_SIZE])
    struct.pack_into("<I", copy, 12, 0)
    if not expected or not crc or zlib.crc32(copy) & 0xFFFFFFFF != crc:
        raise RuntimeError("AGBP final header identity, geometry, flags, or CRC is invalid")
    return values


def finalize(hv, state, gpu_state, wireless_state) -> GpuBackingPoolState | None:
    """Seal after fixed-top handoffs, read back, then publish the ADT range."""
    if state is None:
        return None
    gpu_base = 0 if gpu_state is None else gpu_state.reservation_base
    gpu_size = 0 if gpu_state is None else gpu_state.reservation_size
    wlan_base = 0 if wireless_state is None else wireless_state.reservation_base
    wlan_size = 0 if wireless_state is None else wireless_state.reservation_size
    status = hv.p.gpu_backing_pool_finalize(gpu_base, gpu_size, wlan_base, wlan_size)
    if status != 0:
        raise RuntimeError(f"m1n1 GPU backing-pool finalize failed: status={status}")
    raw = bytes(hv.iface.readmem(state.reservation_base, PAGE_SIZE))
    _validate_header(raw, state)

    sgx = hv.adt["arm-io"]["sgx"]
    existing = [name for name in ADT_PROPERTIES if sgx.getprop(name) is not None]
    if existing:
        raise RuntimeError(f"refusing to overwrite existing AGBP ADT properties: {existing}")
    before = len(hv.adt.build())
    budget = (int(hv.u.ba.devtree_size) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1)
    setattr(sgx, ADT_PROPERTIES[0], struct.pack("<Q", state.reservation_base))
    setattr(sgx, ADT_PROPERTIES[1], struct.pack("<Q", state.reservation_size))
    after = len(hv.adt.build())
    if after > budget:
        for name in ADT_PROPERTIES:
            delattr(sgx, name)
        raise RuntimeError(f"AGBP ADT publication grows {before:#x}->{after:#x} past {budget:#x}")
    print(
        f"Windows GPU backing pool: PASS ({state.data_base:#x}+{state.data_size:#x}, "
        "native 16K, hidden from guest RAM, authenticated)"
    )
    return state
