"""Minimal run_guest preload that exposes Aurora's live control socket.

Keep this preload deliberately hardware-neutral.  The full m1n1_plugin.py also
installs wireless, GPU, USB, and ANS handoff policy; direct J813 WinPE launches
must not opt into those unrelated state changes merely to gain observability.
"""

from auroradbg.hv_control import install


auroradbg_control = install(hv)

