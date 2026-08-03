"""Boot-critical Windows USB storage policy installed before ``hv.start()``.

The J414s guest has no RAM below 4 GiB.  Windows 26200's ARM64 UASPStor leaves
Storport's DMA capability at ``SCSI_DMA64_SYSTEM_SUPPORTED`` (0x80), causing a
32-bit allocation ceiling and INACCESSIBLE_BOOT_DEVICE.  This module carries
only the hardware-proven, exact-image guarded correction and the paired xHCI
software-stream policy; it is not a general Windows debugger.
"""
from __future__ import annotations

import hashlib
import json
import struct
from dataclasses import dataclass, field


XHCI_CONTROLLERS = (
    ("left / boot", 0x60000000, 0xB02280000),
    ("right", 0x61000000, 0xF02280000),
)

XHCI_SPEED_NAMES = {
    0: "undefined",
    1: "full-speed",
    2: "low-speed",
    3: "high-speed-usb2",
    4: "superspeed-usb3",
    5: "superspeed-plus",
}
XHCI_INTERRUPT_LINES = {"left / boot": (37, 1274), "right": (39, 1292)}
XHCI_DRD_PATHS = {
    "left / boot": "/arm-io/usb-drd1",
    "right": "/arm-io/usb-drd2",
}
HCCPARAMS1_OFFSET = 0x10
HCCPARAMS1_MAX_PSA_MASK = 0xF << 12
HCCPARAMS1_AC64 = 1

# Only the boot controller carries UASP storage and needs the software-stream
# guard.  Trapping XHC2's capability read adds a synchronous host round-trip
# while Windows is bringing XHC1's boot stack online; the right Ethernet
# controller has no stream-capable storage device and must remain native.
XHCI_STREAM_GUARD_LABELS = frozenset(("left / boot",))

# Exact 26200.8037 ntkrnlmp public-symbol layout used by the qualified image.
NT_VECTORS_RVA = 0x62F800
NT_KERNEL_WINDOW = 0x2000000
NT_PS_LOADED_MODULE_LIST_RVA = 0xD6A7E0
CANONICAL_MASK = 0xFFFF000000000000

UASP_IMAGE_SIZE = 0x1A000
UASP_FIND_ADAPTER_RVA = 0x3220
UASP_FIND_ADAPTER_SIZE = 0x178
UASP_PATCH_RVA = 0x3308
UASP_FIND_ADAPTER_SHA256 = (
    "02c87289013fec3132bd0369704669fabaabda0c305a267b7b039c409065c933"
)
UASP_BRANCH_RVAS = (0x3258, 0x3264, 0x3330, 0x3354, 0x3378)
UASP_SIGNATURES = {
    0x3220: 0xD503237F,
    0x3250: 0xAA0503F3,
    0x3254: 0xAA0603F8,
    0x32D8: 0x52800068,
    0x3308: 0x39024E7F,
    0x330C: 0x3900031F,
    0x3310: 0xF9403682,
    0x3314: 0xB4000342,
    0x332C: 0x528005A0,
    0x337C: 0x52800020,
    0x3394: 0xD65F03C0,
    0x3398: 0x000005B8,
}
UASP_HVCALL_ID = 0x5355
UASP_ORIGINAL = struct.pack("<2I", 0x39024E7F, 0x3900031F)
UASP_REPLACEMENT = struct.pack(
    "<2I",
    0x52800000 | (UASP_HVCALL_ID << 5),
    0xD4200000 | (0x4242 << 5),
)

STORPORT_IMAGE_SIZE = 0x25C000
STORPORT_PATCH_RVA = 0x92AD4
STORPORT_ORIGINAL = bytes.fromhex("681240f9280300b4")
STORPORT_REPLACEMENT = bytes.fromhex("7f1200f919000014")
STORPORT_SIGNATURES = {
    0x928A0: 0xD503237F,
    0x92ACC: 0x91210260,
    0x92AD4: 0xF9401268,
    0x92AD8: 0xB4000328,
    0x92ADC: 0x91006100,
    0x92AE0: 0x90000688,
    0x92AE4: 0xF940B108,
    0x92AEC: 0xF9400300,
    0x92B3C: 0xF94002CA,
}


def _canonical_uasp_hash(function_bytes: bytes) -> str:
    if len(function_bytes) != UASP_FIND_ADAPTER_SIZE:
        raise RuntimeError("short UaspFindAdapter identity read")
    canonical = bytearray(function_bytes)
    for branch_rva in UASP_BRANCH_RVAS:
        offset = branch_rva - UASP_FIND_ADAPTER_RVA
        word = struct.unpack_from("<I", canonical, offset)[0]
        if (word & 0xFC000000) == 0x94000000:
            canonical_word = 0x94000000
        elif word == 0xD63F0100:  # WinPE resolves the same import as BLR x8.
            canonical_word = 0x94000000
        else:
            raise RuntimeError(
                f"UASPStor loader branch identity mismatch at RVA "
                f"{branch_rva:#x}: got {word:#010x}"
            )
        struct.pack_into("<I", canonical, offset, canonical_word)
    return hashlib.sha256(canonical).hexdigest()


@dataclass(slots=True)
class WindowsStorageState:
    hooks: list[int] = field(default_factory=list)
    uasp: dict | None = None
    storport: dict | None = None
    reported: set[str] = field(default_factory=set)


class WindowsStorageHandoff:
    def __init__(self, hv):
        self.hv = hv
        self.p = hv.p
        self.state = WindowsStorageState()

    def install(self) -> WindowsStorageState:
        # Storport can materialize the provisional boot unit before xHCI's
        # first capability read.  Use the same early Windows-only checkpoint
        # as the qualified storage baseline: an AP's trapped ID-register/MSR
        # access after NT installs a canonical VBAR.  The HCCPARAMS hook below
        # refuses to continue unless this early patch actually landed.
        original_handle_msr = self.hv.handle_msr

        def handle_msr(ctx, iss=None):
            self._early_windows_checkpoint()
            if iss is None:
                return original_handle_msr(ctx)
            return original_handle_msr(ctx, iss)

        self.hv.handle_msr = handle_msr
        for label, guest, physical in XHCI_CONTROLLERS:
            if label not in XHCI_STREAM_GUARD_LABELS:
                continue
            address = guest + HCCPARAMS1_OFFSET

            def read(base, offset, width, *, _label=label, _physical=physical):
                return self._read_hccparams1(
                    base, offset, width, label=_label, physical=_physical
                )

            self.hv.map_hook(address, 4, read=read)
            self.state.hooks.append(address)
        print("Windows USB storage: Full64 guard and software-stream policy armed")
        return self.state

    def status(self) -> dict:
        """Return the current boot-storage guard state without changing it."""
        return {
            "hooks": list(self.state.hooks),
            "reported": sorted(self.state.reported),
            "storport": self.state.storport,
            "uasp": self.state.uasp,
        }

    def module(self, name: str) -> dict | None:
        """Return a loaded Windows kernel module's name, base, and image size."""
        if not isinstance(name, str) or not name.strip():
            raise ValueError("module name must be a non-empty string")
        found = self._find_module(name.strip())
        return dict(found) if found is not None else None

    def uasp_module(self) -> dict | None:
        """Confirm the Windows USB Attached SCSI miniport is loaded."""
        return self.module("UASPStor.sys")

    def left_controller(self) -> dict:
        """Read the left boot xHCI/DWC3 controller without writes."""
        return self.controller("left")

    def controller(self, name: str = "right") -> dict:
        """Read one xHCI/DWC3 controller's postmortem state without writes."""
        wanted = name.strip().casefold()
        aliases = {
            "left": "left / boot", "boot": "left / boot", "xhc1": "left / boot",
            "right": "right", "xhc2": "right",
        }
        wanted = aliases.get(wanted, wanted)
        match = next(
            (item for item in XHCI_CONTROLLERS if item[0].casefold() == wanted),
            None,
        )
        if match is None:
            raise ValueError("controller must be left/xhc1 or right/xhc2")
        label, guest, physical = match
        errors = {}

        def read32(offset, field):
            value, error = self._guarded_phys32(physical + offset)
            if error:
                errors[field] = error
            return value

        capability = read32(0x00, "capability")
        caplength = capability & 0xFF if capability is not None else None
        hcsparams1 = read32(0x04, "hcsparams1")
        rtsoff = read32(0x18, "rtsoff")
        operational = physical + caplength if caplength is not None else None
        report = {
            "name": "XHC1" if label == "left / boot" else "XHC2",
            "role": label,
            "guest_base": guest,
            "physical_base": physical,
            "caplength": caplength,
            "hciversion": capability >> 16 if capability is not None else None,
            "hcsparams1": hcsparams1,
            "hccparams1": read32(HCCPARAMS1_OFFSET, "hccparams1"),
            "max_slots": hcsparams1 & 0xFF if hcsparams1 is not None else None,
            "max_interrupters": (
                (hcsparams1 >> 8) & 0x7FF if hcsparams1 is not None else None
            ),
            "max_ports": (hcsparams1 >> 24) & 0xFF if hcsparams1 is not None else None,
            "rtsoff": rtsoff,
            "ports": [],
        }
        if operational is not None:
            for field, offset in (
                ("usbcmd", 0x00), ("usbsts", 0x04), ("pagesize", 0x08),
                ("config", 0x38),
            ):
                report[field] = read32(operational - physical + offset, field)
            lo = read32(operational - physical + 0x30, "dcbaap_lo")
            hi = read32(operational - physical + 0x34, "dcbaap_hi")
            report["dcbaap"] = None if lo is None or hi is None else (hi << 32) | lo
            max_ports = min(report["max_ports"] or 0, 8)
            for index in range(max_ports):
                value = read32(
                    operational - physical + 0x400 + index * 0x10,
                    f"portsc{index + 1}",
                )
                speed = None if value is None else (value >> 10) & 0xF
                connected = None if value is None else bool(value & 1)
                report["ports"].append({
                    "port": index + 1,
                    "portsc": value,
                    "connected": connected,
                    "enabled": None if value is None else bool(value & 2),
                    "speed": speed,
                    "speed_name": None if speed is None else XHCI_SPEED_NAMES.get(
                        speed, f"protocol-speed-id-{speed}"
                    ),
                    "transport": (
                        None if not connected or speed is None else
                        "usb3" if speed >= 4 else "usb2"
                    ),
                    "link_state": None if value is None else (value >> 5) & 0xF,
                })
        report["negotiated_links"] = [
            {
                "port": port["port"],
                "speed": port["speed_name"],
                "transport": port["transport"],
            }
            for port in report["ports"] if port["connected"]
        ]
        for field, offset in (
            ("gctl", 0xC110), ("gsts", 0xC118), ("gsnpsid", 0xC120),
            ("gbuserraddr_lo", 0xC130), ("gbuserraddr_hi", 0xC134),
            ("gusb2phycfg0", 0xC200), ("gusb3pipectl0", 0xC2C0),
        ):
            report[field] = read32(offset, field)
        report["usb2_phy_suspended"] = (
            None if report["gusb2phycfg0"] is None else
            bool(report["gusb2phycfg0"] & (1 << 6))
        )
        report["usb3_phy_suspended"] = (
            None if report["gusb3pipectl0"] is None else
            bool(report["gusb3pipectl0"] & (1 << 17))
        )
        report["usb2_phy_soft_reset"] = (
            None if report["gusb2phycfg0"] is None else
            bool(report["gusb2phycfg0"] & (1 << 31))
        )
        report["usb3_phy_soft_reset"] = (
            None if report["gusb3pipectl0"] is None else
            bool(report["gusb3pipectl0"] & (1 << 31))
        )
        try:
            pipehandler = int(self.hv.adt[XHCI_DRD_PATHS[label]].get_reg(3)[0])
            mux_ctrl, pipe_error = self._guarded_phys32(pipehandler + 0x0C)
            if pipe_error:
                errors["pipe_mux_ctrl"] = pipe_error
        except Exception as error:
            pipehandler = None
            mux_ctrl = None
            errors["pipehandler"] = f"{type(error).__name__}: {error}"
        report["pipehandler"] = pipehandler
        report["pipe_mux_ctrl"] = mux_ctrl
        report["pipe_backend"] = {
            0x08: "usb3",
            0x11: "usb4-tunnel",
            0x22: "dummy",
        }.get(mux_ctrl, None if mux_ctrl is None else "unknown")
        snpsid = report["gsnpsid"]
        report["dwc3_identity_ok"] = (
            snpsid is not None and (snpsid >> 16) in (0x5533, 0x3331)
        )
        report["dwc3_mode"] = (
            None if report["gsts"] is None else report["gsts"] & 0x3
        )
        report["dwc3_bus_error_address_valid"] = (
            None if report["gsts"] is None else bool(report["gsts"] & (1 << 4))
        )
        # Compatibility spelling retained for callers of the first snapshot
        # API; bit 4 means BUSERRADDRVLD, not a generic error summary.
        report["dwc3_bus_error"] = report["dwc3_bus_error_address_valid"]
        report["xhci_host_system_error"] = (
            None if report.get("usbsts") is None else bool(report["usbsts"] & 0x4)
        )
        report["classification"] = (
            "boot-controller-dma-fabric-error"
            if label == "left / boot"
            and report["xhci_host_system_error"]
            and report["dwc3_bus_error_address_valid"]
            else None
        )
        lo, hi = report["gbuserraddr_lo"], report["gbuserraddr_hi"]
        report["gbuserraddr"] = None if lo is None or hi is None else (hi << 32) | lo
        report["interrupt"] = self._interrupt_state(label)
        report["errors"] = errors
        return report

    def controllers(self) -> list[dict]:
        """Read both xHCI controllers, with XHC1 retained as the control."""
        return [self.controller("left"), self.controller("right")]

    def _guarded_phys32(self, address: int) -> tuple[int | None, str | None]:
        """Read MMIO under m1n1's exception guard when the API supports it."""
        guard_enabled = False
        guard = None
        try:
            try:
                from m1n1.proxy import GUARD as guard
            except ImportError:
                # Unit tests and API consumers may provide a minimal proxy
                # without importing the m1n1 Python package. The direct read
                # remains useful there; live targets use the guard below.
                pass

            if guard is not None and hasattr(self.p, "set_exc_guard") and hasattr(self.p, "get_exc_count"):
                self.p.set_exc_guard(guard.SKIP | guard.SILENT)
                guard_enabled = True
            value = int(self.p.read32(address)) & 0xFFFFFFFF
            if guard_enabled and int(self.p.get_exc_count()):
                return None, f"MMIO fault at {address:#x}"
            return value, None
        except Exception as error:
            return None, f"{type(error).__name__}: {error}"
        finally:
            if guard_enabled:
                try:
                    self.p.set_exc_guard(guard.OFF)
                except Exception:
                    pass

    def _interrupt_state(self, label: str) -> dict:
        gsiv, line = XHCI_INTERRUPT_LINES[label]
        try:
            aic = int(self.hv.adt["/arm-io/aic"].get_reg(0)[0])
        except Exception:
            try:
                aic = int(self.hv.adt["/arm-io/aic2"].get_reg(0)[0])
            except Exception as error:
                return {"gsiv": gsiv, "line": line, "error": str(error)}
        word = (line >> 5) * 4
        bit = 1 << (line & 31)
        mask, mask_error = self._guarded_phys32(aic + 0x6400 + word)
        hardware, hardware_error = self._guarded_phys32(aic + 0x6800 + word)
        return {
            "gsiv": gsiv,
            "line": line,
            "aic_base": aic,
            "masked": None if mask is None else bool(mask & bit),
            "asserted": None if hardware is None else bool(hardware & bit),
            "mask_word": mask,
            "hardware_word": hardware,
            "errors": [error for error in (mask_error, hardware_error) if error],
        }

    def _read_hccparams1(self, base, offset, width, *, label, physical):
        expected = next(
            guest + HCCPARAMS1_OFFSET
            for item_label, guest, _ in XHCI_CONTROLLERS
            if item_label == label
        )
        if base + offset != expected or width != 32:
            raise RuntimeError(
                f"unexpected {label} HCCPARAMS1 access "
                f"{base + offset:#x}/w{width}"
            )
        if self.state.storport is None:
            raise RuntimeError(
                "Storport Forwarded-I/O guard missed the pre-adapter checkpoint"
            )
        self._ensure_uasp_full64()
        raw = self.p.read32(physical + HCCPARAMS1_OFFSET)
        masked = raw & ~HCCPARAMS1_MAX_PSA_MASK
        if label not in self.state.reported:
            print(
                f"Windows xHCI HCCPARAMS1 ({label}): "
                f"{raw:#010x}->{masked:#010x} (MaxPSASize disabled)"
            )
            self.state.reported.add(label)
        return masked

    def _read(self, address: int, size: int) -> bytes | None:
        try:
            return bytes(self.hv.readmem(address, size))
        except Exception:
            return None

    def _u64(self, address):
        data = self._read(address, 8)
        return struct.unpack("<Q", data)[0] if data and len(data) == 8 else None

    def _u32(self, address):
        data = self._read(address, 4)
        return struct.unpack("<I", data)[0] if data and len(data) == 4 else None

    def _u8(self, address):
        data = self._read(address, 1)
        return data[0] if data else None

    def _write_u8(self, address, value):
        self.hv.writemem(address, bytes((value & 0xFF,)))

    @staticmethod
    def _is_kernel_pointer(value):
        return value is not None and value & CANONICAL_MASK == CANONICAL_MASK

    def _kernel_base(self):
        from m1n1.sysreg import VBAR_EL12

        vbar = int(self.hv.u.mrs(VBAR_EL12))
        candidate = vbar - NT_VECTORS_RVA
        if self._read(candidate, 2) == b"MZ":
            return candidate
        for address in range(
            vbar & ~0xFFFF, max(0, vbar - NT_KERNEL_WINDOW), -0x10000
        ):
            if self._read(address, 2) == b"MZ":
                return address
        raise RuntimeError(f"cannot derive ntoskrnl base from VBAR_EL1={vbar:#x}")

    def _unicode_string(self, address):
        data = self._read(address, 16)
        if not data or len(data) != 16:
            return None
        length, maximum, _padding, buffer = struct.unpack("<HHIQ", data)
        if not buffer or length == 0 or length > maximum or length > 1024:
            return None
        raw = self._read(buffer, length)
        return raw.decode("utf-16-le", errors="replace") if raw else None

    def _find_module(self, wanted_name):
        kernel_base = self._kernel_base()
        head = kernel_base + NT_PS_LOADED_MODULE_LIST_RVA
        current = self._u64(head)
        seen = set()
        while (
            self._is_kernel_pointer(current)
            and current != head
            and current not in seen
            and len(seen) < 256
        ):
            seen.add(current)
            dll_base = self._u64(current + 0x30)
            image_size = self._u32(current + 0x40)
            name = self._unicode_string(current + 0x58)
            if (
                name
                and name.casefold() == wanted_name.casefold()
                and self._is_kernel_pointer(dll_base)
                and image_size
            ):
                return {"name": name, "base": dll_base, "size": image_size}
            current = self._u64(current)
        return None

    def _early_windows_checkpoint(self):
        if self.state.storport is not None:
            return
        from m1n1.sysreg import VBAR_EL12

        vbar = int(self.hv.u.mrs(VBAR_EL12))
        if not self._is_kernel_pointer(vbar):
            return
        module = self._find_module("storport.sys")
        if module is None:
            return
        self._install_storport_guard(module)

    def _install_storport_guard(self, module):
        if module["size"] != STORPORT_IMAGE_SIZE:
            raise RuntimeError(
                f"unexpected storport.sys image size: {module['size']:#x}"
            )
        for rva, expected in STORPORT_SIGNATURES.items():
            actual = self._u32(module["base"] + rva)
            if actual != expected:
                raise RuntimeError(
                    f"Storport RaidUnitAllocateResources identity mismatch at "
                    f"RVA {rva:#x}: expected {expected:#010x}, got {actual!r}"
                )
        address = module["base"] + STORPORT_PATCH_RVA
        physical = self._write_executable(
            address,
            STORPORT_ORIGINAL,
            STORPORT_REPLACEMENT,
            "Storport unit ForwardIo NULL fallback",
        )
        self.state.storport = {
            "module": dict(module),
            "address": address,
            "physical": physical,
            "original": STORPORT_ORIGINAL.hex(),
            "replacement": STORPORT_REPLACEMENT.hex(),
        }
        print(
            f"WIN STORPORT UNIT FORWARDED IO NULL {address:#x} "
            f"(pa={physical:#x})"
        )

    def _write_executable(self, address, expected, replacement, label):
        if self._read(address, len(expected)) != expected:
            raise RuntimeError(f"{label} identity changed before patch")
        if (address & 0xFFF) + len(expected) > 0x1000:
            raise RuntimeError(f"{label} crosses a guest page")
        physical = self.p.hv_translate(address, False, False)
        if physical == 0:
            raise RuntimeError(f"cannot translate {label} at {address:#x}")
        self.hv.iface.writemem(physical, replacement)
        self.p.dc_cvau(physical, len(replacement))
        self.hv.u.exec("dsb ish")
        self.p.ic_ialluis()
        self.hv.u.exec("dsb ish")
        self.hv.u.exec("isb")
        if self._read(address, len(replacement)) != replacement:
            raise RuntimeError(f"{label} failed readback")
        return physical

    def _ensure_uasp_full64(self):
        if self.state.uasp is not None:
            return
        module = self._find_module("UASPStor.sys")
        if module is None:
            raise RuntimeError(
                "UASPStor full64 guard missed the pre-enumeration checkpoint"
            )
        if module["size"] != UASP_IMAGE_SIZE:
            raise RuntimeError(
                f"unexpected UASPStor.sys image size: {module['size']:#x}"
            )
        for rva, expected in UASP_SIGNATURES.items():
            actual = self._u32(module["base"] + rva)
            if actual != expected:
                raise RuntimeError(
                    f"UASPStor identity mismatch at RVA {rva:#x}: "
                    f"expected {expected:#010x}, got {actual!r}"
                )
        function = self._read(
            module["base"] + UASP_FIND_ADAPTER_RVA, UASP_FIND_ADAPTER_SIZE
        )
        digest = _canonical_uasp_hash(function or b"")
        if digest != UASP_FIND_ADAPTER_SHA256:
            raise RuntimeError(
                "UASPStor UaspFindAdapter canonical identity mismatch: "
                f"expected {UASP_FIND_ADAPTER_SHA256}, got {digest}"
            )
        hccparams1 = self.p.read32(
            XHCI_CONTROLLERS[0][2] + HCCPARAMS1_OFFSET
        )
        if not (hccparams1 & HCCPARAMS1_AC64):
            raise RuntimeError(
                f"refusing UASP Full64 correction: xHCI AC64 is clear in "
                f"HCCPARAMS1={hccparams1:#010x}"
            )
        handlers = self.hv.hvcall_handlers
        if handlers.get(UASP_HVCALL_ID) is not None:
            raise RuntimeError(f"m1n1 hvcall {UASP_HVCALL_ID:#x} is occupied")

        address = module["base"] + UASP_PATCH_RVA
        state = {
            "module": dict(module),
            "address": address,
            "hccparams1": hccparams1,
            "function_sha256": digest,
            "hits": [],
            "armed": False,
            "failure": None,
        }

        def restore_site():
            if state["armed"]:
                self._write_executable(
                    address, UASP_REPLACEMENT, UASP_ORIGINAL,
                    "UASPStor Full64 hook restore",
                )
                state["armed"] = False
            handlers.pop(UASP_HVCALL_ID, None)

        def hook(ctx):
            expected_elr = address + 4
            if int(ctx.elr) != expected_elr:
                state["failure"] = "foreign_hvcall"
                raise RuntimeError(
                    f"UASP Full64 hvcall from {int(ctx.elr):#x}, "
                    f"expected {expected_elr:#x}"
                )
            config, again = int(ctx.regs[19]), int(ctx.regs[24])

            def replay(message):
                state["failure"] = message
                ctx.elr = address
                restore_site()
                raise RuntimeError(message)

            if not self._is_kernel_pointer(config) or not self._is_kernel_pointer(again):
                replay("UaspFindAdapter callback pointers are invalid")
            dma_before = self._u8(config + 0x90)
            wmi_before = self._u8(config + 0x93)
            again_before = self._u8(again)
            if dma_before not in (0x80, 0x03):
                replay(f"UaspFindAdapter DMA64 input changed: {dma_before!r}")
            if not state["hits"] and dma_before != 0x80:
                replay(f"first UaspFindAdapter DMA64 input is {dma_before!r}")
            if wmi_before is None or again_before is None:
                replay("UaspFindAdapter displaced-store inputs are unreadable")
            try:
                self._write_u8(config + 0x90, 0x03)
                self._write_u8(config + 0x93, 0)
                self._write_u8(again, 0)
                if (
                    self._u8(config + 0x90) != 0x03
                    or self._u8(config + 0x93) != 0
                    or self._u8(again) != 0
                ):
                    raise RuntimeError("UASPStor Full64 data write failed readback")
            except Exception as error:
                rollback_ok = False
                try:
                    self._write_u8(config + 0x90, dma_before)
                    self._write_u8(config + 0x93, wmi_before)
                    self._write_u8(again, again_before)
                    rollback_ok = (
                        self._u8(config + 0x90) == dma_before
                        and self._u8(config + 0x93) == wmi_before
                        and self._u8(again) == again_before
                    )
                except Exception:
                    rollback_ok = False
                state["failure"] = {
                    "kind": "data_write", "rollback_ok": rollback_ok,
                    "message": str(error),
                }
                if rollback_ok:
                    ctx.elr = address
                    restore_site()
                raise RuntimeError(
                    "UASPStor Full64 write failed"
                    + ("; original stores will replay" if rollback_ok else "; DO NOT CONTINUE")
                ) from error
            event = {
                "cpu": int(ctx.cpu_id), "config": config, "again": again,
                "dma64_before": dma_before, "dma64_after": 0x03,
            }
            state["hits"].append(event)
            print("WIN UASP FULL64 DMA " + json.dumps(event, sort_keys=True))
            return True

        self.hv.add_hvcall(UASP_HVCALL_ID, hook)
        try:
            physical = self._write_executable(
                address, UASP_ORIGINAL, UASP_REPLACEMENT,
                "UASPStor Full64 guarded hook",
            )
            state["physical"] = physical
            state["armed"] = True
        except Exception:
            handlers.pop(UASP_HVCALL_ID, None)
            raise
        self.state.uasp = state
        print(
            f"WIN UASP FULL64 DMA armed at {address:#x} "
            f"HCCPARAMS1={hccparams1:#010x}"
        )


def install(hv) -> WindowsStorageState:
    handoff = WindowsStorageHandoff(hv)
    state = handoff.install()
    hv.shell_locals["auroradbg_storage"] = handoff
    return state
