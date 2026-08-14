"""Minimal run_guest preload that exposes Aurora's live control socket.

Keep this preload deliberately hardware-neutral.  The full m1n1_plugin.py also
installs wireless, GPU, USB, and ANS handoff policy; direct J813 WinPE launches
must not opt into those unrelated state changes merely to gain observability.
"""

from auroradbg.hv_control import install
from auroradbg.windows_debug_preload import load as load_windows_debug


# run_guest execs this file with `hv` already in its globals; it never imports
# it.  The daemon's reload guard does the opposite -- it imports every module
# under auroradbg/ to prove the tree is loadable -- so a bare reference to the
# injected name makes a perfectly healthy preload read as broken source, and
# the daemon then refuses every RPC with reload_refused.  Guard the lookup so
# the module is importable and the preload still installs.
if "hv" in globals():
    # The read-only Windows kernel readers.  Only m1n1_plugin.py used to load
    # these, so every WinPE boot -- the exact case with no SSH, no PowerShell
    # and no disk to log to -- answered `abg windows debug` with "unavailable
    # in the active preload".  That reads as a broken build rather than a
    # missing preload, and it cost a hardware boot: a guest held at a HAL
    # bugcheck, with its memory still intact, could not be inspected at all.
    #
    # windows_debug_preload.load() is AST-filtered to imports, literal
    # constants and function definitions, so this adds observability without
    # any of the wireless/GPU/USB/ANS handoff policy that keeps the full
    # plugin out of a WinPE launch.  It must stay inside this guard: the
    # reader snapshot imports m1n1.proxy, which only exists once run_guest has
    # put the proxyclient on sys.path.
    auroradbg_windows_debug = load_windows_debug(globals())
    auroradbg_control = install(hv)  # noqa: F821 -- injected by run_guest

