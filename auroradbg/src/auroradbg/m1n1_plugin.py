"""run_guest preload: install ABG hardware handoff and managed debugging."""

AURORADBG_NOT_IMPORTABLE = (
    "executed inside run_guest's globals (see boot.py WINDOWS_DEBUG_MODULE), "
    "where `hv` is bound; importing it as a module raises NameError by design"
)

import os  # noqa: E402

from auroradbg.wireless_handoff import install as install_wireless_handoff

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

# The initdata opt-in is a bring-up path, so retain a narrowly bounded trace of
# the ownership boundary until the GPU firmware boot is proven.  These seven
# write-only ranges catch the first PMGR transition, ASC RUN edge, mailbox
# reset, and RTKit message without trapping any polling reads or ordinary GPU
# MMIO.  ASYNC preserves the hardware write path; the host merely receives the
# event record afterward with CPU and guest PC.
if os.environ.get("AURORADBG_GPU_INITDATA") == "1":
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
auroradbg_storage_state = auroradbg_storage.install()

# Print the exact ANS mapping that will be serialized into the guest ADT.  This
# is deliberately read-only and runs after all handoff installers but before
# run_guest calls hv.start().
auroradbg_ans = hv.adt["/arm-io/ans"]
auroradbg_ans_reg3 = auroradbg_ans.get_reg(3)
auroradbg_ans_reg9 = auroradbg_ans.get_reg(9)
print(
    "J813 ANS guest handoff: "
    f"secure={'nvme-secure-bar' in auroradbg_ans._properties} "
    f"reg3={auroradbg_ans_reg3[0]:#x}/{auroradbg_ans_reg3[1]:#x} "
    f"reg9={auroradbg_ans_reg9[0]:#x}/{auroradbg_ans_reg9[1]:#x}"
)

from auroradbg.windows_debug_preload import load as load_windows_debug

auroradbg_windows_debug = load_windows_debug(
    globals(), repository=os.environ["AURORADBG_DRIVERS"]
)

from auroradbg.hv_control import install

auroradbg_control = install(hv)
