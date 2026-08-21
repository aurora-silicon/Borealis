#!/usr/bin/env bash
# Select which DCP client path the display driver uses on the NEXT boot.
#
#   iboot  (0, default) endpoint 0x23 SET_SURFACE, IBOOT_SYNC completion.
#                       The known-working path. Scanout only: no real 120Hz
#                       timestamps, no VRR, no HDR, no proper brightness.
#   iomfb  (1)          full IOMFB AP client (A401 start_signal -> boot callback
#                       storm -> A456 first_client_open -> A472 setPowerState).
#                       Required for D589 swap_complete, 120Hz, VRR, HDR,
#                       brightness. Falls back to iboot if bring-up fails.
#
# The driver reads this at StartDevice and never caches it across boots, so a
# mode change needs a reboot but NOT a driver reinstall.
#
# WHY THE FLUSH: we end sessions with an m1n1-level reset and Windows never
# writes the registry hive on a hard reset, so a lazy write is silently lost and
# the box boots with the old value. RegistryKey.Flush() commits it. This is the
# same trap that made the GPU appear to "come back disabled" every boot.
#
# Usage: set-dcp-mode.sh <iboot|iomfb>
#        set-dcp-mode.sh            # report current value only
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

VALUE_NAME="AppleDisplayDcpClientMode"
mode="${1:-}"

if [ "${1:-}" = "--verify" ]; then
  "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/guest-ps.sh" '
$dp="HKLM:\SYSTEM\CurrentControlSet\Enum\ACPI\NTAS0024\0\Device Parameters"
if(-not (Test-Path $dp)){ "ERROR: AGX Device Parameters absent (did the GPU start?)"; exit 1 }
$o=Get-ItemProperty -LiteralPath $dp
"driver saw AgxDiagDcpClientMode = {0}  ({1})" -f $o.AgxDiagDcpClientMode, $(if($o.AgxDiagDcpClientMode -eq 1){"IOMFB"}else{"iboot"})
foreach($n in "AgxDiagIomfbOpenStep","AgxDiagIomfbBoot1Step","AgxDiagIomfbClientOpen","AgxDiagIomfbBringUpFailed","AgxDiagIomfbOpenStatus","AgxDiagIomfbOpenElapsedMs","AgxDiagIomfbDeadlineHits"){
  "{0,-30} = {1}" -f $n,$o.$n }'
  exit $?
fi

case "$mode" in
  iboot) want=0 ;;
  iomfb) want=1 ;;
  "")    want="" ;;
  *) print -u2 "usage: set-dcp-mode.sh <iboot|iomfb>"; exit 2 ;;
esac

# The driver key is the PLUGPLAY_REGKEY_DRIVER key, i.e. the Class\{GUID}\NNNN
# node the devnode's Driver value points at -- NOT the Enum key. Resolve it
# rather than hardcoding an index, because the index changes across reinstalls.
#
# RESOLVE FROM ACPI\NTAS0024 (AppleAgxWddm), NOT ACPI\NTAS0070 (AppleDisplay).
# There are two devnodes sharing the Display class GUID, and it is NOT obvious
# which one owns the knob:
#   NTAS0070 -> Class\{GUID}\0000, service AppleDisplay  -- display-ONLY driver,
#               service Stopped in the GPU profile.
#   NTAS0024 -> Class\{GUID}\0002, service AppleAgxWddm  -- the running one.
# In the GPU profile AppleDisplay is not a separate driver at all: AppleAgxWddm
# links it as a library and calls AppleDisplayLibraryInitializeEmbedded
# (km/AppleAgxWddm.c:235) against the AGX PDO, so both the knob read
# (PLUGPLAY_REGKEY_DRIVER) and the diagnostics write (PLUGPLAY_REGKEY_DEVICE)
# land on NTAS0024. Writing the knob to NTAS0070's key selects nothing.
#
# NEVER confirm the knob by reading back the value you just wrote -- that only
# proves the registry accepted it. The driver's OWN readback is
#   Enum\ACPI\NTAS0024\0\Device Parameters : AgxDiagDcpClientMode
# alongside AgxDiagIomfbOpenStep / AgxDiagIomfbBringUpFailed. Two boots were
# burned on 2026-08-14 reading the class key (which holds no breadcrumbs) and
# the wrong devnode.
read -r -d '' PS <<'PSEOF' || true
$enum = "HKLM:\SYSTEM\CurrentControlSet\Enum\ACPI\NTAS0024\0"
$drv  = (Get-ItemProperty -LiteralPath $enum -EA SilentlyContinue).Driver
if (-not $drv) { "ERROR: devnode has no Driver value (is the GPU package installed?)"; exit 1 }
$key  = "SYSTEM\CurrentControlSet\Control\Class\$drv"
$ps   = "HKLM:\$key"
"driver key : $key"
$cur = (Get-ItemProperty -LiteralPath $ps -EA SilentlyContinue).__NAME__
"current    : {0}" -f $(if ($null -eq $cur) { "(unset -> iboot)" } elseif ($cur -eq 1) { "1 (iomfb)" } else { "$cur (iboot)" })
if ("__WANT__" -ne "") {
  $k = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($key, $true)
  if (-not $k) { "ERROR: cannot open driver key for write"; exit 1 }
  $k.SetValue("__NAME__", [int]"__WANT__", [Microsoft.Win32.RegistryValueKind]::DWord)
  $k.Flush(); $k.Close()
  $now = (Get-ItemProperty -LiteralPath $ps).__NAME__
  "written    : {0} (flushed)" -f $now
  if ($now -ne [int]"__WANT__") { "ERROR: readback mismatch"; exit 1 }
}
PSEOF

PS="${PS//__NAME__/$VALUE_NAME}"
PS="${PS//__WANT__/$want}"

"$HERE/guest-ps.sh" "$PS"

if [ -n "$want" ]; then
  echo
  echo "Set for the NEXT boot. Apply with:"
  echo "  tools/gputriage/reboot-into.sh internal-storage --gpu-initdata"
  echo
  echo "Then confirm which path actually ran (do not assume the knob took):"
  echo "  tools/gputriage/set-dcp-mode.sh --verify   # reads the driver's own AgxDiagDcpClientMode"
  echo "  tools/gputriage/agx-probe.sh | grep -i DISPLAY_SCANOUT"
  echo "  completion_source=3 is IBOOT_SYNC; a D589-backed source means IOMFB is live."
fi
