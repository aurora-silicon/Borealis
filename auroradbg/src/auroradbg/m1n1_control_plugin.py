"""Minimal run_guest preload that exposes Aurora's live control socket.

Keep this preload deliberately hardware-neutral.  The full m1n1_plugin.py also
installs wireless, GPU, USB, and ANS handoff policy; direct J813 WinPE launches
must not opt into those unrelated state changes merely to gain observability.
"""

from auroradbg.hv_control import install


# run_guest execs this file with `hv` already in its globals; it never imports
# it.  The daemon's reload guard does the opposite -- it imports every module
# under auroradbg/ to prove the tree is loadable -- so a bare reference to the
# injected name makes a perfectly healthy preload read as broken source, and
# the daemon then refuses every RPC with reload_refused.  Guard the lookup so
# the module is importable and the preload still installs.
if "hv" in globals():
    auroradbg_control = install(hv)  # noqa: F821 -- injected by run_guest

