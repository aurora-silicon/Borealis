"""Trace Mu DXE image starts under m1n1 without interactive single-stepping.

This file is loaded with run_guest.py's ``-m`` option.  It installs a
hardware breakpoint on CoreStartImage, identifies the EFI image from its
loaded-image protocol, emulates the function's first instruction, and resumes
the guest.  Emulation avoids the architectural single-step path, which is not
reliable on the T8142 resident monitor yet.
"""

import os
import struct

from m1n1.sysreg import DBGBCR, DBGBCRn_EL1, DBGBVRn_EL1, MDSCR, MDSCR_EL1


# DxeCore image base 0x103d968e000 + CoreStartImage RVA 0xd3c0 for the
# instrumented J813 build.  Keep both components explicit so the RVA can be
# updated from DxeCore.map without accidentally changing the load base.
DXE_CORE_BASE = int(os.environ.get("AURORA_DXE_CORE_BASE", "0x103d968e000"), 0)
CORE_START_IMAGE_RVA = int(os.environ.get("AURORA_CORE_START_IMAGE_RVA", "0xd3c0"), 0)
CORE_START_IMAGE = DXE_CORE_BASE + CORE_START_IMAGE_RVA
LOADED_IMAGE_PRIVATE_SIGNATURE = 0x6972646C  # SIGNATURE_32('l', 'd', 'r', 'i')

_dxe_start_count = 0


def _u64(data, offset=0):
    return struct.unpack_from("<Q", data, offset)[0]


def _loaded_image_from_handle(image_handle):
    """Return (PDB path, image base, image size, entry point) for ImageHandle."""
    list_head = image_handle + 24  # IHANDLE.Protocols
    current = _u64(iface.readmem(list_head, 8))
    seen = set()

    while current != list_head and current not in seen:
        seen.add(current)
        protocol_interface = current - 8  # PROTOCOL_INTERFACE.Link
        record = iface.readmem(protocol_interface, 88)
        current = _u64(record, 8)
        interface = _u64(record, 56)

        try:
            private = iface.readmem(interface - 40, 160)
        except Exception:
            continue

        if (_u64(private) & 0xFFFFFFFF) != LOADED_IMAGE_PRIVATE_SIGNATURE:
            continue

        entry_point = _u64(private, 32)
        image_base = _u64(private, 104)
        image_size = _u64(private, 112)
        image = iface.readmem(image_base, min(image_size, 0x200000))
        codeview = image.find(b"RSDS")
        if codeview < 0:
            path = "<no CodeView path>"
        else:
            start = codeview + 24
            end = image.find(b"\0", start)
            path = image[start:end].decode("utf-8", "replace")

        return path, image_base, image_size, entry_point

    return "<unknown image>", 0, 0, 0


def _rearm_breakpoints_without_single_step(ctx):
    """Emulate CoreStartImage's first instruction and re-arm its breakpoint.

    The instruction at CoreStartImage is:
        stp x19, x20, [sp, #-0x60]!
    """
    # Mu is executing at EL1h, so its active stack is SP_EL1 (slot 1 in
    # m1n1's exc_info.sp array).
    new_sp = ctx.sp[1] - 0x60
    iface.writemem(new_sp, struct.pack("<QQ", ctx.regs[19], ctx.regs[20]))
    ctx.sp[1] = new_sp
    ctx.elr += 4

    # handle_break() requested single-step before invoking this hook.  Clear it
    # because T8142 routes that step into the resident monitor and crashes it.
    ctx.spsr.SS = 0
    u.msr(MDSCR_EL1, MDSCR(MDE=1).value)

    for index, address in enumerate(hv._bps):
        if address is None:
            continue
        u.msr(DBGBVRn_EL1(index), address)
        u.msr(
            DBGBCRn_EL1(index),
            DBGBCR(
                E=1,
                PMC=0b11,
                HMC=hv._bp_hmc[index],
                BAS=0xF,
            ).value,
        )


def trace_dxe_start(ctx):
    global _dxe_start_count
    _dxe_start_count += 1

    path, image_base, image_size, entry_point = _loaded_image_from_handle(
        ctx.regs[0]
    )
    print(
        "DXE_START "
        f"#{_dxe_start_count:03d} "
        f"{os.path.basename(path)} "
        f"base={image_base:#x} size={image_size:#x} entry={entry_point:#x} "
        f"pdb={path}"
    )

    _rearm_breakpoints_without_single_step(ctx)
    return True


hv.add_hw_bp(CORE_START_IMAGE, hook=trace_dxe_start)
print(f"DXE trace armed at CoreStartImage {CORE_START_IMAGE:#x}")

if os.environ.get("AURORA_DXE_WATCHDOG"):
    hv.wdt_cpu = int(os.environ.get("AURORA_HV_WDT_CPU", "1"), 0)
    print(f"Armed EL2 DXE watchdog on CPU {hv.wdt_cpu}")
