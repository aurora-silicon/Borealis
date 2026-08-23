# Copyright (c) 2026 Aurora Silicon

"""run_guest preload: install ABG hardware handoff and managed debugging."""

AURORADBG_NOT_IMPORTABLE = (
    "executed inside run_guest's globals (see boot.py WINDOWS_DEBUG_MODULE), "
    "where `hv` is bound; importing it as a module raises NameError by design"
)

import os  # noqa: E402

from auroradbg.wireless_handoff import install as install_wireless_handoff

auroradbg_gpu_pool = None
auroradbg_gpu_pool_enabled = (
    os.environ.get("AURORADBG_GPU_BACKING_POOL") == "1"
)
if auroradbg_gpu_pool_enabled:
    from auroradbg.gpu_backing_pool import reserve as reserve_gpu_backing_pool

    # This is the only operation allowed to lower the guest top. It runs
    # before wireless and GPU initdata derive their fixed physical ranges;
    # m1n1 locks the generic top allocator as soon as the authenticated
    # reservation is installed. Keep the unfinished cross-repo ABI opt-in
    # until the matching KMD resource consumer is integrated.
    auroradbg_gpu_pool = reserve_gpu_backing_pool(hv)
    hv.shell_locals["auroradbg_gpu_pool"] = auroradbg_gpu_pool

# hv.init() has already relinquished m1n1-owned PCIe. Wireless PCIe must be
# trained and its SID-1 deny-all domain published before any other handoff and
# before Mu authenticates the descriptor.
auroradbg_wireless = install_wireless_handoff(hv)
hv.shell_locals["auroradbg_wireless"] = auroradbg_wireless

from auroradbg.gpu_handoff import install as install_gpu_handoff

# Generates the AGX calibration blobs into a top-of-memory reservation and adds
# the six /arm-io/sgx properties Mu probes for them. Must run before
# hv.start(), which is what uploads the guest ADT. Refuses -- and publishes
# nothing, leaving Mu's placeholder path intact -- unless the stamp m1n1 wrote
# identifies the initdata as the exact variant/firmware AppleAgxGpu was built
# for. Gated by AURORADBG_GPU_INITDATA.
auroradbg_gpu = install_gpu_handoff(hv)
hv.shell_locals["auroradbg_gpu"] = auroradbg_gpu

if auroradbg_gpu_pool_enabled:
    from auroradbg.gpu_backing_pool import finalize as finalize_gpu_backing_pool

    auroradbg_gpu_pool = finalize_gpu_backing_pool(
        hv, auroradbg_gpu_pool, auroradbg_gpu, auroradbg_wireless
    )
    hv.shell_locals["auroradbg_gpu_pool"] = auroradbg_gpu_pool

# GPU MMIO tracing is a separate, debug-only opt-in.  Normal GPU boots must not
# trap the hot ASC mailbox path: doing so logs every RTKit message and prevents
# the GPU from running at full speed.
if (
    os.environ.get("AURORADBG_GPU_INITDATA") == "1"
    and os.environ.get("AURORADBG_GPU_MMIO_TRACE") == "1"
):
    from m1n1.hv import TraceMode
    from m1n1.utils import irange

    asc_base, _ = hv.adt["/arm-io/gfx-asc"].get_reg(0)
    sgx_base, _ = hv.adt["/arm-io/sgx"].get_reg(0)
    print(
        "GPU ASC pre-guest: "
        f"CONTROL={hv.p.read32(asc_base + 0x44):#x} "
        f"STATUS={hv.p.read32(asc_base + 0x48):#x} "
        f"A2I={hv.p.read32(asc_base + 0x8110):#x} "
        f"I2A={hv.p.read32(asc_base + 0x8114):#x}"
    )
    for name, address, size in (
        ("gpu-pmgr-afr", sgx_base + 0xE80100, 4),
        ("gpu-pmgr-gfx", sgx_base + 0xE80108, 4),
        ("gpu-asc-control", asc_base + 0x44, 4),
        ("gpu-a2i-control", asc_base + 0x8110, 4),
        ("gpu-i2a-control", asc_base + 0x8114, 4),
        ("gpu-a2i-send0", asc_base + 0x8800, 8),
        ("gpu-a2i-send1", asc_base + 0x8808, 8),
    ):
        hv.trace_range(
            irange(address, size), TraceMode.ASYNC,
            read=False, write=True, name=name,
        )

from auroradbg.usb_handoff import install as install_usb_handoff

auroradbg_usb = install_usb_handoff(hv)
hv.shell_locals["auroradbg_usb"] = auroradbg_usb

from auroradbg.windows_storage import WindowsStorageHandoff

auroradbg_storage = WindowsStorageHandoff(hv)
# Storage bring-up patches are quarantined while the external SSD is absent.
# Keep the object available for read-only diagnostics, but install no Storport,
# UASP Full64, xHCI capability, hypercall, or binary hooks during normal boot.
auroradbg_storage_state = auroradbg_storage.status()

from auroradbg.windows_debug_preload import load as load_windows_debug

auroradbg_windows_debug = load_windows_debug(
    globals(), repository=os.environ["AURORADBG_DRIVERS"]
)

from auroradbg.hv_control import install

auroradbg_control = install(hv)
