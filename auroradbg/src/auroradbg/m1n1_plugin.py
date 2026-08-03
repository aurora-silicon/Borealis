"""run_guest preload: install ABG hardware handoff and managed debugging."""

import os

from auroradbg.wireless_handoff import install as install_wireless_handoff

# hv.init() has already relinquished m1n1-owned PCIe. Wireless PCIe must be
# trained and its SID-1 deny-all domain published before any other handoff and
# before Mu authenticates the descriptor.
auroradbg_wireless = install_wireless_handoff(hv)
hv.shell_locals["auroradbg_wireless"] = auroradbg_wireless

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
