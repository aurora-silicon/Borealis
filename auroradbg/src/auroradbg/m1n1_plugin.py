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

from auroradbg.usb_handoff import install as install_usb_handoff

auroradbg_usb = install_usb_handoff(hv)
hv.shell_locals["auroradbg_usb"] = auroradbg_usb

from auroradbg.windows_storage import WindowsStorageHandoff

auroradbg_storage = WindowsStorageHandoff(hv)
auroradbg_storage_state = auroradbg_storage.install()

from auroradbg.windows_debug_preload import load as load_windows_debug

auroradbg_windows_debug = load_windows_debug(
    globals(), repository=os.environ["AURORADBG_DRIVERS"]
)

from auroradbg.hv_control import install

auroradbg_control = install(hv)
